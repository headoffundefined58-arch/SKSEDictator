#include "anim_hash_cache.h"
#include "cache_format.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace SDCacheRuntime {
namespace {

constexpr uint64_t kFileTag = 0x5344414800000000ULL; // 'SDAH'
constexpr uint64_t kMapTag  = 0x5344414D00000000ULL; // 'SDAM'
constexpr uint64_t kDirTag  = 0x5344444900000000ULL; // 'SDDI'

const uint8_t* g_base = nullptr;
HANDLE g_file = nullptr;
HANDLE g_mapping = nullptr;
SDCache::Header g_hdr{};
bool g_active = false;
std::wstring g_status = L"anim hash cache: disabled";
std::vector<SDCache::FileEntry> g_fileList;
std::unordered_map<uint64_t, uint32_t> g_fileIndex; // pathHash -> index in g_fileList
std::unordered_map<uint64_t, SDCache::DirEntry> g_dirs;

// Originals for OAR.dll IAT hooks
using FnCreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnGetFileSizeEx = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using FnCreateFileMappingW = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR);
using FnMapViewOfFile = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
using FnUnmapViewOfFile = BOOL(WINAPI*)(LPCVOID);
using FnCloseHandle = BOOL(WINAPI*)(HANDLE);
using FnGetFileAttributesExW = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FnFindFirstFileW = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FnFindFirstFileExW = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindNextFileW = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);

FnCreateFileW g_origCreateFileW = nullptr;
FnGetFileSizeEx g_origGetFileSizeEx = nullptr;
FnCreateFileMappingW g_origCreateFileMappingW = nullptr;
FnMapViewOfFile g_origMapViewOfFile = nullptr;
FnUnmapViewOfFile g_origUnmapViewOfFile = nullptr;
FnCloseHandle g_origCloseHandle = nullptr;
FnGetFileAttributesExW g_origGetFileAttributesExW = nullptr;
FnFindFirstFileW g_origFindFirstFileW = nullptr;
FnFindFirstFileExW g_origFindFirstFileExW = nullptr;
FnFindNextFileW g_origFindNextFileW = nullptr;

inline bool isTag(HANDLE h, uint64_t tag) {
    return h != nullptr && (reinterpret_cast<uintptr_t>(h) & 0xFFFFFFFF00000000ULL) == tag;
}
inline uint32_t tagIndex(HANDLE h) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h) & 0xFFFFFFFFULL);
}
inline HANDLE makeTag(uint64_t tag, uint32_t idx) {
    return reinterpret_cast<HANDLE>(tag | static_cast<uint64_t>(idx));
}

std::wstring toLowerW(std::wstring s) {
    for (auto& c : s) if (c >= L'A' && c <= L'Z') c += 32;
    return s;
}
std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}
std::wstring utf8ToWide(const char* s, size_t len) {
    if (len == 0) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), &w[0], n);
    return w;
}

// Normalize to lowercase UTF-8 key starting at "meshes\\" (or empty for data\meshes root).
std::string keyFromPathW(LPCWSTR path) {
    if (!path) return {};
    std::string s = wideToUtf8(toLowerW(path));
    for (char& c : s) if (c == '/') c = '\\';
    const std::string marker = "meshes\\";
    size_t pos = s.rfind(marker);
    if (pos == std::string::npos) return {};
    return s.substr(pos);
}

// Pattern like "data\meshes\foo\*" or "data\meshes\*.*" -> dir key.
bool dirKeyFromPatternW(LPCWSTR pattern, uint64_t& outDirHash) {
    if (!pattern) return false;
    std::string s = wideToUtf8(toLowerW(pattern));
    for (char& c : s) if (c == '/') c = '\\';
    if (s.size() < 2 || s[s.size() - 1] != '*') return false;
    s.pop_back();
    if (!s.empty() && s.back() == '\\') s.pop_back();
    if (!s.empty() && s.back() == '.') {
        // "*.*" pattern
        s.pop_back();
        if (!s.empty() && s.back() == '*') s.pop_back();
        if (!s.empty() && s.back() == '\\') s.pop_back();
    }
    const std::string marker = "meshes\\";
    size_t pos = s.rfind(marker);
    if (pos == std::string::npos) {
        if (s == "data\\meshes") { outDirHash = 0; return true; }
        return false;
    }
    std::string rel = s.substr(pos);
    if (rel == "meshes") { outDirHash = 0; return true; }
    if (!rel.empty() && rel.back() == '\\') rel.pop_back();
    outDirHash = SDCache::fnv1a64(rel.data(), rel.size());
    return true;
}

uint32_t findFileIndexByPathW(LPCWSTR path) {
    std::string key = keyFromPathW(path);
    if (key.size() < 5) return 0xFFFFFFFFu;
    std::string lower = key;
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c += 32;
    if (lower.compare(lower.size() - 4, 4, ".hkx") != 0) return 0xFFFFFFFFu;
    uint64_t h = SDCache::fnv1a64(lower.data(), lower.size());
    auto it = g_fileIndex.find(h);
    return it == g_fileIndex.end() ? 0xFFFFFFFFu : it->second;
}

bool fillChildData(const SDCache::ChildEntry& ch, LPWIN32_FIND_DATAW out) {
    if (!out) return false;
    if (ch.nameOff + ch.nameLen > g_hdr.stringsBytes) return false;
    std::memset(out, 0, sizeof(*out));
    std::wstring name = utf8ToWide(reinterpret_cast<const char*>(g_base + g_hdr.stringsOff + ch.nameOff), ch.nameLen);
    if (name.size() >= MAX_PATH) return false;
    std::memcpy(out->cFileName, name.c_str(), (name.size() + 1) * sizeof(wchar_t));
    out->dwFileAttributes = ch.isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (!ch.isDir) {
        out->nFileSizeHigh = 0;
        out->nFileSizeLow = static_cast<DWORD>(SDCache::kPayloadSize);
    }
    ULONGLONG ft = 130000000000000000ULL; // 2013-ish stable timestamp
    out->ftCreationTime.dwHighDateTime = static_cast<DWORD>(ft >> 32);
    out->ftCreationTime.dwLowDateTime = static_cast<DWORD>(ft & 0xFFFFFFFF);
    out->ftLastWriteTime = out->ftCreationTime;
    out->ftLastAccessTime = out->ftCreationTime;
    return true;
}

struct DirCursor { const SDCache::DirEntry* dir; uint32_t idx; };
std::unordered_map<uint32_t, DirCursor> g_cursors;
CRITICAL_SECTION g_cursorCs;
bool g_cursorCsReady = false;

HANDLE openVirtualDir(uint64_t dirHash) {
    if (dirHash == 0) {
        // Root data\meshes: no DirEntry needed, enumerate all DirEntry records as children?
        // Builder stores root as DirEntry with pathHash == 0.
    }
    auto it = g_dirs.find(dirHash);
    if (it == g_dirs.end()) return nullptr;
    if (!g_cursorCsReady) { InitializeCriticalSection(&g_cursorCs); g_cursorCsReady = true; }
    uint32_t idx = 1;
    EnterCriticalSection(&g_cursorCs);
    for (uint32_t i = 0; i < 100000; ++i) {
        if (g_cursors.find(idx) == g_cursors.end()) break;
        ++idx;
    }
    g_cursors[idx] = { &it->second, 0 };
    LeaveCriticalSection(&g_cursorCs);
    return makeTag(kDirTag, idx);
}

// ---- hooked Win32 functions (only installed in OAR.dll IAT) ----

HANDLE WINAPI hookCreateFileW(LPCWSTR name, DWORD access, DWORD share,
                              LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    if (g_active) {
        uint32_t idx = findFileIndexByPathW(name);
        if (idx != 0xFFFFFFFFu) return makeTag(kFileTag, idx);
    }
    return g_origCreateFileW ? g_origCreateFileW(name, access, share, sa, disp, flags, tmpl) : nullptr;
}

BOOL WINAPI hookGetFileSizeEx(HANDLE h, PLARGE_INTEGER size) {
    if (isTag(h, kFileTag)) {
        if (size) { size->QuadPart = static_cast<LONGLONG>(SDCache::kPayloadSize); }
        return TRUE;
    }
    return g_origGetFileSizeEx ? g_origGetFileSizeEx(h, size) : FALSE;
}

HANDLE WINAPI hookCreateFileMappingW(HANDLE h, LPSECURITY_ATTRIBUTES sa, DWORD prot,
                                     DWORD maxHi, DWORD maxLo, LPCWSTR name) {
    if (isTag(h, kFileTag)) return makeTag(kMapTag, tagIndex(h));
    return g_origCreateFileMappingW ? g_origCreateFileMappingW(h, sa, prot, maxHi, maxLo, name) : nullptr;
}

LPVOID WINAPI hookMapViewOfFile(HANDLE h, DWORD access, DWORD offHi, DWORD offLo, SIZE_T bytes) {
    if (isTag(h, kMapTag) && g_active) {
        uint32_t idx = tagIndex(h);
        if (idx < g_fileList.size()) {
            return const_cast<LPVOID>(static_cast<const void*>(g_base + g_fileList[idx].payloadOff));
        }
    }
    return g_origMapViewOfFile ? g_origMapViewOfFile(h, access, offHi, offLo, bytes) : nullptr;
}

BOOL WINAPI hookUnmapViewOfFile(LPCVOID addr) {
    const uint8_t* p = static_cast<const uint8_t*>(addr);
    if (g_active && g_base && p >= g_base + g_hdr.payloadOff &&
        p < g_base + g_hdr.payloadOff + g_hdr.payloadBytes) return TRUE;
    return g_origUnmapViewOfFile ? g_origUnmapViewOfFile(addr) : FALSE;
}

BOOL WINAPI hookCloseHandle(HANDLE h) {
    if (isTag(h, kDirTag) && g_cursorCsReady) {
        EnterCriticalSection(&g_cursorCs);
        g_cursors.erase(tagIndex(h));
        LeaveCriticalSection(&g_cursorCs);
        return TRUE;
    }
    if (isTag(h, kFileTag) || isTag(h, kMapTag)) return TRUE;
    return g_origCloseHandle ? g_origCloseHandle(h) : FALSE;
}

BOOL WINAPI hookGetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID out) {
    if (g_active && findFileIndexByPathW(name) != 0xFFFFFFFFu && level == GetFileExInfoStandard && out) {
        auto* a = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(out);
        std::memset(a, 0, sizeof(*a));
        a->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        a->nFileSizeHigh = 0;
        a->nFileSizeLow = static_cast<DWORD>(SDCache::kPayloadSize);
        ULONGLONG ft = 130000000000000000ULL;
        a->ftLastWriteTime.dwHighDateTime = static_cast<DWORD>(ft >> 32);
        a->ftLastWriteTime.dwLowDateTime = static_cast<DWORD>(ft & 0xFFFFFFFF);
        a->ftCreationTime = a->ftLastWriteTime;
        a->ftLastAccessTime = a->ftLastWriteTime;
        return TRUE;
    }
    return g_origGetFileAttributesExW ? g_origGetFileAttributesExW(name, level, out) : FALSE;
}

HANDLE WINAPI hookFindFirstFileW(LPCWSTR pattern, LPWIN32_FIND_DATAW out) {
    uint64_t dh = 0;
    if (g_active && dirKeyFromPatternW(pattern, dh)) {
        HANDLE h = openVirtualDir(dh);
        if (h) {
            auto idx = tagIndex(h);
            const auto& cur = g_cursors[idx];
            const auto& ch = reinterpret_cast<const SDCache::ChildEntry*>(g_base + g_hdr.dirTableOff)[cur.dir->firstChild];
            if (cur.dir->childCount > 0 && fillChildData(ch, out)) return h;
        }
    }
    return g_origFindFirstFileW ? g_origFindFirstFileW(pattern, out) : INVALID_HANDLE_VALUE;
}

HANDLE WINAPI hookFindFirstFileExW(LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID out,
                                   FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags) {
    uint64_t dh = 0;
    if (g_active && dirKeyFromPatternW(pattern, dh) && op == FindExSearchNameMatch) {
        HANDLE h = openVirtualDir(dh);
        if (h) {
            auto idx = tagIndex(h);
            const auto& cur = g_cursors[idx];
            const auto& ch = reinterpret_cast<const SDCache::ChildEntry*>(g_base + g_hdr.dirTableOff)[cur.dir->firstChild];
            if (cur.dir->childCount > 0 && fillChildData(ch, static_cast<LPWIN32_FIND_DATAW>(out))) return h;
        }
    }
    return g_origFindFirstFileExW ? g_origFindFirstFileExW(pattern, level, out, op, filter, flags) : INVALID_HANDLE_VALUE;
}

BOOL WINAPI hookFindNextFileW(HANDLE h, LPWIN32_FIND_DATAW out) {
    if (isTag(h, kDirTag) && g_active) {
        auto idx = tagIndex(h);
        EnterCriticalSection(&g_cursorCs);
        auto it = g_cursors.find(idx);
        if (it == g_cursors.end()) { LeaveCriticalSection(&g_cursorCs); return FALSE; }
        auto& cur = it->second;
        if (cur.idx + 1 >= cur.dir->childCount) { LeaveCriticalSection(&g_cursorCs); return FALSE; }
        ++cur.idx;
        const auto* ch = reinterpret_cast<const SDCache::ChildEntry*>(g_base + g_hdr.dirTableOff)[cur.dir->firstChild + cur.idx];
        BOOL ok = fillChildData(*ch, out) ? TRUE : FALSE;
        LeaveCriticalSection(&g_cursorCs);
        return ok;
    }
    return g_origFindNextFileW ? g_origFindNextFileW(h, out) : FALSE;
}

struct HookDef { const char* name; void* detour; void** orig; };

size_t rvaToOffset(const std::vector<uint8_t>& bytes, uint32_t rva) {
    if (bytes.size() < 0x40) return 0;
    uint32_t pe = *reinterpret_cast<const uint32_t*>(bytes.data() + 0x3C);
    if (pe + 24 > bytes.size()) return 0;
    uint16_t nsec = *reinterpret_cast<const uint16_t*>(bytes.data() + pe + 6);
    uint32_t opt = pe + 24;
    uint16_t magic = *reinterpret_cast<const uint16_t*>(bytes.data() + opt);
    uint32_t secOff = opt + (magic == 0x20B ? 240 : 224);
    for (uint16_t i = 0; i < nsec; ++i) {
        uint32_t o = secOff + 40 * i;
        if (o + 40 > bytes.size()) break;
        uint32_t vsz = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 8);
        uint32_t va  = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 12);
        uint32_t rsz = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 16);
        uint32_t ro  = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 20);
        if (rva >= va && rva < va + std::max(vsz, rsz)) return ro + (rva - va);
    }
    return 0;
}

void patchModuleIat(HMODULE mod, const std::vector<uint8_t>& bytes, const HookDef* hooks, size_t count) {
    uint32_t pe = *reinterpret_cast<const uint32_t*>(bytes.data() + 0x3C);
    uint32_t opt = pe + 24;
    uint16_t magic = *reinterpret_cast<const uint16_t*>(bytes.data() + opt);
    uint32_t dd = opt + (magic == 0x20B ? 112 : 96);
    uint32_t impRva = *reinterpret_cast<const uint32_t*>(bytes.data() + dd + 8);
    size_t impOff = rvaToOffset(bytes, impRva);
    if (!impOff) return;
    uint8_t* base = reinterpret_cast<uint8_t*>(mod);
    for (size_t i = 0; i < 128; ++i) {
        size_t o = impOff + 20 * i;
        if (o + 20 > bytes.size()) break;
        uint32_t lookup = *reinterpret_cast<const uint32_t*>(bytes.data() + o);
        uint32_t nameRva = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 12);
        uint32_t iatRva  = *reinterpret_cast<const uint32_t*>(bytes.data() + o + 16);
        if (!lookup && !nameRva && !iatRva) break;
        size_t lo = rvaToOffset(bytes, lookup);
        size_t iat = rvaToOffset(bytes, iatRva);
        if (!lo || !iat) continue;
        for (size_t j = 0; j < 512; ++j) {
            uint64_t v = *reinterpret_cast<const uint64_t*>(bytes.data() + lo + 8 * j);
            if (!v) break;
            const char* fnName = nullptr;
            if (!(v & (1ULL << 63))) {
                size_t no = rvaToOffset(bytes, static_cast<uint32_t>(v));
                if (no + 2 < bytes.size()) fnName = reinterpret_cast<const char*>(bytes.data() + no + 2);
            }
            if (!fnName) continue;
            for (size_t k = 0; k < count; ++k) {
                if (std::strcmp(fnName, hooks[k].name) != 0) continue;
                void** slot = reinterpret_cast<void**>(base + iat + 8 * j);
                if (!*hooks[k].orig) *hooks[k].orig = *slot;
                if (*slot != hooks[k].detour) {
                    DWORD old = 0;
                    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                        *slot = hooks[k].detour;
                        DWORD tmp = 0;
                        VirtualProtect(slot, sizeof(void*), old, &tmp);
                        FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
                    }
                }
            }
        }
    }
}

} // namespace

void init(const std::wstring& cachePath, const std::wstring& modlistPath, bool enabled) {
    if (!enabled) { g_status = L"anim hash cache: disabled by config"; return; }
    HANDLE f = CreateFileW(cachePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { g_status = L"anim hash cache: cache file not found"; return; }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(SDCache::Header))) {
        CloseHandle(f); g_status = L"anim hash cache: invalid size"; return;
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m) { CloseHandle(f); g_status = L"anim hash cache: CreateFileMapping failed"; return; }
    const uint8_t* base = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    if (!base) { CloseHandle(m); CloseHandle(f); g_status = L"anim hash cache: MapViewOfFile failed"; return; }

    SDCache::Header hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));
    if (std::memcmp(hdr.magic, SDCache::kMagic, 8) != 0 || hdr.version != SDCache::kVersion ||
        static_cast<uint64_t>(sz.QuadPart) < hdr.stringsOff + hdr.stringsBytes) {
        UnmapViewOfFile(base); CloseHandle(m); CloseHandle(f);
        g_status = L"anim hash cache: bad header/version"; return;
    }

    // Modlist stamp check: if MO2 load order changed, fall back safely to real filesystem.
    if (!modlistPath.empty()) {
        HANDLE ml = CreateFileW(modlistPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ml == INVALID_HANDLE_VALUE) {
            UnmapViewOfFile(base); CloseHandle(m); CloseHandle(f);
            g_status = L"anim hash cache: modlist unreadable, cache disabled"; return;
        }
        std::vector<char> buf(65536);
        DWORD got = 0;
        if (!ReadFile(ml, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) got = 0;
        CloseHandle(ml);
        uint64_t stamp = SDCache::fnv1a64(buf.data(), got);
        if (stamp != hdr.stamp) {
            UnmapViewOfFile(base); CloseHandle(m); CloseHandle(f);
            g_status = L"anim hash cache: modlist changed, rebuild needed (cache bypassed)"; return;
        }
    }

    g_base = base; g_file = f; g_mapping = m; g_hdr = hdr;
    g_fileList.resize(static_cast<size_t>(hdr.fileCount));
    g_fileIndex.reserve(static_cast<size_t>(hdr.fileCount));
    g_dirs.reserve(static_cast<size_t>(hdr.dirCount));
    const auto* fe = reinterpret_cast<const SDCache::FileEntry*>(base + hdr.fileTableOff);
    for (uint64_t i = 0; i < hdr.fileCount; ++i) {
        g_fileList[static_cast<size_t>(i)] = fe[i];
        g_fileIndex.emplace(fe[i].pathHash, static_cast<uint32_t>(i));
    }
    const auto* de = reinterpret_cast<const SDCache::DirEntry*>(base + hdr.dirTableOff);
    for (uint64_t i = 0; i < hdr.dirCount; ++i) g_dirs.emplace(de[i].pathHash, de[i]);

    g_active = true;
    wchar_t buf[256];
    std::swprintf(buf, 256, L"anim hash cache: ACTIVE (%llu files, %llu dirs, %llu KB payload)",
                  static_cast<unsigned long long>(hdr.fileCount),
                  static_cast<unsigned long long>(hdr.dirCount),
                  static_cast<unsigned long long>(hdr.payloadBytes / 1024));
    g_status = buf;
}

std::wstring statusLine() { return g_status; }

void patchOarIat(HMODULE oarModule) {
    if (!g_active || !oarModule) return;
    wchar_t exePath[MAX_PATH]{};
    if (!GetModuleFileNameW(oarModule, exePath, MAX_PATH)) return;
    std::vector<uint8_t> bytes;
    HANDLE f = CreateFileW(exePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < 32u * 1024u * 1024u) {
        bytes.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        ReadFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr);
    }
    CloseHandle(f);
    if (bytes.empty()) return;

    HookDef hooks[] = {
        { "CreateFileW",            (void*)&hookCreateFileW,            (void**)&g_origCreateFileW },
        { "GetFileSizeEx",          (void*)&hookGetFileSizeEx,          (void**)&g_origGetFileSizeEx },
        { "CreateFileMappingW",     (void*)&hookCreateFileMappingW,     (void**)&g_origCreateFileMappingW },
        { "MapViewOfFile",          (void*)&hookMapViewOfFile,          (void**)&g_origMapViewOfFile },
        { "UnmapViewOfFile",        (void*)&hookUnmapViewOfFile,        (void**)&g_origUnmapViewOfFile },
        { "CloseHandle",            (void*)&hookCloseHandle,            (void**)&g_origCloseHandle },
        { "GetFileAttributesExW",   (void*)&hookGetFileAttributesExW,   (void**)&g_origGetFileAttributesExW },
        { "FindFirstFileW",         (void*)&hookFindFirstFileW,         (void**)&g_origFindFirstFileW },
        { "FindFirstFileExW",       (void*)&hookFindFirstFileExW,       (void**)&g_origFindFirstFileExW },
        { "FindNextFileW",          (void*)&hookFindNextFileW,          (void**)&g_origFindNextFileW },
    };
    patchModuleIat(oarModule, bytes, hooks, sizeof(hooks) / sizeof(hooks[0]));
}

} // namespace SDCacheRuntime
