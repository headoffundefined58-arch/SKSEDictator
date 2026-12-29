// SKSE dictator - early SKSE plugin load-order governor & load-time profiler.
// Loaded by the d3dx9_42 SKSE preloader via SKSEDictator_preload.txt.
// Hooks SKSE's IAT (FindFirstFile*/FindNextFile*/LoadLibrary*) so SKSE itself
// enumerates and initializes plugin DLLs in the computed priority order.
// No CommonLibSSE-NG / Address Library dependency; Win32-only, static CRT.

#include "anim_hash_cache.h"
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::wstring toLowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
std::string toLowerA(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
bool containsCI(const std::wstring& hay, const std::wstring& needle) {
    return toLowerW(hay).find(toLowerW(needle)) != std::wstring::npos;
}
bool containsCI(const std::string& hay, const std::string& needle) {
    return toLowerA(hay).find(toLowerA(needle)) != std::string::npos;
}
bool endsWithCI(const std::wstring& s, const std::wstring& suffix) {
    auto a = toLowerW(s), b = toLowerW(suffix);
    return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0;
}
bool startsWithCI(const std::wstring& s, const std::wstring& prefix) {
    auto a = toLowerW(s), b = toLowerW(prefix);
    return a.size() >= b.size() && a.compare(0, b.size(), b) == 0;
}
std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}
std::string wideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, nullptr, nullptr);
    return out;
}
std::vector<std::wstring> splitCSV(const std::wstring& line) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= line.size()) {
        size_t pos = line.find(L',', start);
        std::wstring item = (pos == std::wstring::npos) ? line.substr(start) : line.substr(start, pos - start);
        // trim spaces and quotes
        size_t a = item.find_first_not_of(L" \t\r\n\"");
        size_t b = item.find_last_not_of(L" \t\r\n\"");
        if (a != std::wstring::npos) out.push_back(item.substr(a, b - a + 1));
        if (pos == std::wstring::npos) break;
        start = pos + 1;
    }
    return out;
}
std::wstring getIniString(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                          const wchar_t* def = L"") {
    wchar_t buf[8192] = {0};
    DWORD n = GetPrivateProfileStringW(section, key, def, buf, (DWORD)(std::size(buf) - 1), path.c_str());
    buf[n] = L'\0';
    return buf;
}
int getIniInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(section, key, def, path.c_str());
}

bool readFileBytes(const std::wstring& path, std::vector<uint8_t>& out, size_t limit = 96u * 1024u * 1024u) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || (uint64_t)size.QuadPart > limit) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)size.QuadPart);
    DWORD read = 0;
    bool ok = ReadFile(h, out.data(), (DWORD)out.size(), &read, nullptr) && read == out.size();
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

void writeTextFile(const std::wstring& path, const std::string& text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), (DWORD)text.size(), &written, nullptr);
    CloseHandle(h);
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
                else out += (char)c;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Paths & logging
// ---------------------------------------------------------------------------

std::wstring g_gameDir;
std::wstring g_pluginsDir;
std::wstring g_dataDir;
std::wstring g_iniPath;
std::wstring g_logPath;
std::wstring g_cachePath;
CRITICAL_SECTION g_logCs;
bool g_logCsReady = false;

double qpcMs() {
    static double freq = []() {
        LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
        return (double)(f.QuadPart ? f.QuadPart : 1);
    }();
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return 1000.0 * (double)t.QuadPart / freq;
}

void logLine(const std::wstring& msg) {
    if (!g_logCsReady) return;
    EnterCriticalSection(&g_logCs);
    HANDLE h = CreateFileW(g_logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SetFilePointer(h, 0, nullptr, FILE_END);
        std::string line = "[" + std::to_string(GetTickCount64()) + "ms] " + wideToUtf8(msg) + "\r\n";
        DWORD written = 0;
        WriteFile(h, line.data(), (DWORD)line.size(), &written, nullptr);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_logCs);
}

void initPaths() {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, (DWORD)(std::size(exe) - 1));
    std::wstring p(exe);
    size_t slash = p.find_last_of(L"\\/");
    g_gameDir = (slash == std::wstring::npos) ? L"." : p.substr(0, slash);
    g_pluginsDir = g_gameDir + L"\\Data\\SKSE\\Plugins";
    g_dataDir = g_pluginsDir + L"\\SKSEDictator";
    g_iniPath = g_pluginsDir + L"\\SKSEDictator.ini";
    g_logPath = g_dataDir + L"\\SKSEDictator.log";
    g_cachePath = g_pluginsDir + L"\\SKSEDictator_AnimHash.bin";
    CreateDirectoryW(g_dataDir.c_str(), nullptr);
    InitializeCriticalSection(&g_logCs);
    g_logCsReady = true;
}

// ---------------------------------------------------------------------------
// PE import scanner (finds static DLL dependencies between SKSE plugins)
// ---------------------------------------------------------------------------

size_t rvaToFileOffset(const std::vector<uint8_t>& bytes, uint32_t rva) {
    if (bytes.size() < sizeof(IMAGE_DOS_HEADER)) return 0;
    auto* dos = (const IMAGE_DOS_HEADER*)bytes.data();
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    if ((size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > bytes.size()) return 0;
    auto* nt = (const IMAGE_NT_HEADERS64*)(bytes.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    WORD nsec = nt->FileHeader.NumberOfSections;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nsec; ++i) {
        uint32_t va = sec[i].VirtualAddress;
        uint32_t vsz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (rva >= va && rva < va + vsz) {
            size_t off = (size_t)sec[i].PointerToRawData + (rva - va);
            return off < bytes.size() ? off : 0;
        }
    }
    return 0;
}

std::vector<std::wstring> peImportModuleNames(const std::vector<uint8_t>& bytes) {
    std::vector<std::wstring> out;
    if (bytes.size() < sizeof(IMAGE_DOS_HEADER)) return out;
    auto* dos = (const IMAGE_DOS_HEADER*)bytes.data();
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return out;
    if ((size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > bytes.size()) return out;
    auto* nt = (const IMAGE_NT_HEADERS64*)(bytes.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return out;
    const auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress || !dd.Size) return out;
    size_t off = rvaToFileOffset(bytes, dd.VirtualAddress);
    if (!off) return out;
    for (;;) {
        if (off + sizeof(IMAGE_IMPORT_DESCRIPTOR) > bytes.size()) break;
        auto* desc = (const IMAGE_IMPORT_DESCRIPTOR*)(bytes.data() + off);
        if (!desc->Name && !desc->FirstThunk) break;
        size_t nameOff = rvaToFileOffset(bytes, desc->Name);
        if (nameOff && nameOff < bytes.size()) {
            const char* name = (const char*)(bytes.data() + nameOff);
            size_t max = std::min<size_t>(260, bytes.size() - nameOff);
            size_t len = 0;
            while (len < max && name[len]) ++len;
            if (len) out.push_back(utf8ToWide(std::string(name, len)));
        }
        off += sizeof(IMAGE_IMPORT_DESCRIPTOR);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

struct Config {
    bool enabled = true;
    bool telemetry = true;
    bool prefetchDlls = true;
    bool prefetchArchives = false;
    bool prioritizePerf = true;
    bool prioritizeFrameworks = true;
    bool respectDependencies = true;
    bool autoRank = true;
    bool animHashCache = true;
    std::wstring modlistPath;
    int prefetchThreads = 4;
    int prefetchMaxMB = 48;
    std::unordered_map<std::wstring, int> tierOverride; // stem(lower) -> tier 0..4
    std::unordered_set<std::wstring> exclude;           // stem(lower)
    std::unordered_map<std::wstring, std::vector<std::wstring>> explicitDeps;
};

const wchar_t* const kPerfKeywords[] = {
    L"enginefixes", L"bugfixes", L"crashfix", L"crashlog", L"fast", L"faster",
    L"accel", L"optimi", L"perf", L"loadaccel", L"slack", L"privaterefile",
    L"skyrimcpu", L"ssedisplaytweaks", L"fasterloadscreens", L"fastdecompress",
    L"actorlimitfix", L"loadtime", L"decompress", L"cache", L"profiler", L"redirector"
};
const wchar_t* const kFrameworkKeywords[] = {
    L"openpapyrus", L"papyrusutil", L"openanimationreplacer", L"sexlabutil",
    L"skSEMENUFRAMEWORK", L"jcontainers", L"mcmhelper", L"papyrusextender",
    L"consoleutil", L"dynamicstringdistributor", L"skypatcher", L"keyworditemdistributor",
    L"spellperkitemdistributor", L"baseobjectswapper", L"communityshaders",
    L"precision", L"truehud", L"framework", L"papyrus", L"extender", L"distributor"
};

int classifyByKeyword(const std::wstring& stem) {
    std::wstring s = toLowerW(stem);
    for (const wchar_t* k : kPerfKeywords)
        if (s.find(toLowerW(k)) != std::wstring::npos) return 0;
    for (const wchar_t* k : kFrameworkKeywords)
        if (s.find(toLowerW(k)) != std::wstring::npos) return 1;
    return 3;
}

void applyTierList(Config& cfg, const std::wstring& csv, int tier) {
    for (auto& item : splitCSV(csv)) {
        std::wstring stem = toLowerW(item);
        if (endsWithCI(stem, L".dll")) stem = stem.substr(0, stem.size() - 4);
        if (!stem.empty()) cfg.tierOverride[stem] = tier;
    }
}

Config loadConfig() {
    Config c;
    c.enabled = getIniInt(g_iniPath, L"General", L"Enabled", 1) != 0;
    c.telemetry = getIniInt(g_iniPath, L"General", L"Telemetry", 1) != 0;
    c.prefetchDlls = getIniInt(g_iniPath, L"General", L"PrefetchDLLs", 1) != 0;
    c.prefetchArchives = getIniInt(g_iniPath, L"General", L"PrefetchArchives", 0) != 0;
    c.prioritizePerf = getIniInt(g_iniPath, L"Rules", L"PrioritizePerformance", 1) != 0;
    c.prioritizeFrameworks = getIniInt(g_iniPath, L"Rules", L"PrioritizeFrameworks", 1) != 0;
    c.respectDependencies = getIniInt(g_iniPath, L"Rules", L"RespectDependencies", 1) != 0;
    c.autoRank = getIniInt(g_iniPath, L"Rules", L"AutoRank", 1) != 0;
    c.prefetchThreads = std::clamp(getIniInt(g_iniPath, L"General", L"PrefetchThreads", 4), 1, 16);
    c.prefetchMaxMB = std::clamp(getIniInt(g_iniPath, L"General", L"PrefetchMaxMB", 48), 1, 256);
    c.animHashCache = getIniInt(g_iniPath, L"Cache", L"AnimHashCache", 1) != 0;
    c.modlistPath = getIniString(g_iniPath, L"Cache", L"ModlistPath");

    // Built-in whitelist (tier 0 = engine/perf, tier 1 = frameworks, tier 4 = deferred)
    const wchar_t* defaults[][2] = {
        { L"Tier0", L"EngineFixes.dll, PrivateProfileRedirector.dll, BugFixesSSE.dll, CrashFixCompendium.dll, "
                    L"CrashLogger.dll, SkyrimCPUOptimizations.dll, SSEDisplayTweaks.dll, FasterLoadscreens.dll, "
                    L"FastDecompressSkyrim.dll, FasterCellLookup.dll, LoadAccel.dll, SLACK.dll, "
                    L"00LoadTimeProfiler.dll, ActorLimitFix.dll, ConsoleUtilSSE.dll" },
        { L"Tier1", L"OpenPapyrus.dll, PapyrusUtil.dll, OpenAnimationReplacer.dll, SexLabUtil.dll, "
                    L"SKSEMenuFramework.dll, JContainers64.dll, MCMHelper.dll, "
                    L"powerofthree's Papyrus Extender.dll, DynamicStringDistributor.dll, Skypatcher.dll, "
                    L"Keyword Item Distributor.dll, Spell Perk Item Distributor.dll, Base Object Swapper.dll, "
                    L"powerofthree's Tweaks.dll, CommunityShaders.dll, Precision.dll, TrueHUD.dll, "
                    L"PapyrusIniManipulator.dll, Native EditorID Fix.dll, PapyrusUtilSE.dll" },
        { L"Defer", L"" },
        { L"Exclude", L"" }
    };
    for (auto& kv : defaults) applyTierList(c, kv[1], kv[0][0] == L'T' ? (kv[0][1] == L'0' ? 0 : 1) : 4);

    // User overrides replace defaults for the specified keys.
    auto overrideList = [&](const wchar_t* key, int tier) {
        std::wstring v = getIniString(g_iniPath, L"Whitelist", key);
        if (!v.empty()) applyTierList(c, v, tier);
    };
    overrideList(L"Tier0", 0);
    overrideList(L"Tier1", 1);
    overrideList(L"Tier2", 2);
    overrideList(L"Tier3", 3);
    overrideList(L"Defer", 4);
    applyTierList(c, getIniString(g_iniPath, L"Whitelist", L"Exclude"), 4);
    for (auto& item : splitCSV(getIniString(g_iniPath, L"Whitelist", L"Exclude"))) {
        std::wstring stem = toLowerW(item);
        if (endsWithCI(stem, L".dll")) stem = stem.substr(0, stem.size() - 4);
        if (!stem.empty()) c.exclude.insert(stem);
    }

    // [Dependencies] Foo.dll=Bar.dll,Baz.dll  (Bar/Baz load before Foo)
    wchar_t buf[8192] = {0};
    GetPrivateProfileSectionW(L"Dependencies", buf, (DWORD)(std::size(buf) - 1), g_iniPath.c_str());
    for (wchar_t* p = buf; *p; ) {
        std::wstring line(p);
        p += wcslen(p) + 1;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring left = toLowerW(line.substr(0, eq));
        if (endsWithCI(left, L".dll")) left = left.substr(0, left.size() - 4);
        for (auto& dep : splitCSV(line.substr(eq + 1))) {
            std::wstring d = toLowerW(dep);
            if (endsWithCI(d, L".dll")) d = d.substr(0, d.size() - 4);
            if (!left.empty() && !d.empty()) c.explicitDeps[left].push_back(d);
        }
    }
    return c;
}

// ---------------------------------------------------------------------------
// Telemetry (EMA of LoadLibrary time per DLL)
// ---------------------------------------------------------------------------

std::unordered_map<std::wstring, double> readTelemetryEma() {
    std::unordered_map<std::wstring, double> ema;
    std::vector<uint8_t> bytes;
    if (!readFileBytes(g_dataDir + L"\\telemetry.json", bytes, 8u * 1024u * 1024u)) return ema;
    std::string text((const char*)bytes.data(), bytes.size());
    size_t pos = 0;
    while ((pos = text.find('{', pos)) != std::string::npos) {
        size_t end = text.find('}', pos);
        if (end == std::string::npos) break;
        std::string obj = text.substr(pos, end - pos);
        auto field = [&](const char* key) -> std::string {
            size_t k = obj.find(key);
            if (k == std::string::npos) return {};
            size_t c = obj.find(':', k + strlen(key));
            if (c == std::string::npos) return {};
            size_t a = obj.find('"', c + 1);
            if (a == std::string::npos || a - c > 8) return {};
            size_t b = obj.find('"', a + 1);
            return (b == std::string::npos) ? std::string{} : obj.substr(a + 1, b - a - 1);
        };
        std::string name = field("\"name\"");
        std::string ms = field("\"ema_ms\"");
        if (!name.empty() && !ms.empty()) {
            try { ema[utf8ToWide(name)] = std::stod(ms); } catch (...) {}
        }
        pos = end + 1;
    }
    return ema;
}

// ---------------------------------------------------------------------------
// Plan computation
// ---------------------------------------------------------------------------

struct PluginInfo {
    std::wstring file;       // e.g. EngineFixes.dll
    std::wstring stem;       // lower-case stem
    std::wstring path;       // full path
    WIN32_FIND_DATAW findW{};
    WIN32_FIND_DATAA findA{};
    int tier = 3;
    int whitelisted = 0;
    bool explicitTier = false;
    double emaMs = 0.0;
    double loadMs = -1.0;
    uint64_t fileSize = 0;
    size_t importCount = 0;
    int keywordClass = 3;
    std::vector<std::wstring> deps; // stems that must load before this one
    std::string reason;
};

struct VirtualDir {
    bool isWide = false;
    size_t idx = 0;
    std::vector<WIN32_FIND_DATAW> entriesW;
    std::vector<WIN32_FIND_DATAA> entriesA;
};

constexpr uintptr_t kVirtMagic = 0xD1C7A70000000000ULL;
std::unordered_map<uintptr_t, VirtualDir> g_virtualDirs;
uintptr_t g_nextVirtId = 1;
CRITICAL_SECTION g_stateCs;

std::vector<PluginInfo> g_plan;
std::unordered_map<std::wstring, size_t> g_planIndex; // stem -> index
std::atomic<bool> g_planReady{false};
std::atomic<bool> g_planBuilding{false};
Config g_cfg;
std::atomic<uint64_t> g_prefetchCursor{0};
std::vector<HANDLE> g_prefetchThreads;
double g_t0 = 0.0, g_totalLoadMs = 0.0;

std::string normalizeSlashes(std::string s) {
    for (auto& c : s) if (c == '/') c = '\\';
    return s;
}
std::wstring normalizeSlashes(std::wstring s) {
    for (auto& c : s) if (c == L'/') c = L'\\';
    return s;
}
bool isPluginDllPath(const std::string& path) {
    std::string s = normalizeSlashes(toLowerA(path));
    return s.find("data\\skse\\plugins\\") != std::string::npos && s.find(".dll") != std::string::npos;
}
bool isPluginDllPath(const std::wstring& path) {
    return containsCI(normalizeSlashes(path), L"data\\skse\\plugins\\") && containsCI(path, L".dll");
}
bool isPluginSearchPatternA(const char* pattern) {
    if (!pattern) return false;
    std::string s = normalizeSlashes(toLowerA(pattern));
    return s.find("data\\skse\\plugins\\") != std::string::npos && s.find(".dll") != std::string::npos;
}
bool isPluginSearchPatternW(const wchar_t* pattern) {
    if (!pattern) return false;
    return containsCI(normalizeSlashes(pattern), L"data\\skse\\plugins\\") && containsCI(pattern, L".dll");
}
bool stemFromPath(const std::wstring& path, std::wstring& stem, std::wstring& file) {
    size_t slash = path.find_last_of(L"\\/");
    file = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    if (!endsWithCI(file, L".dll")) return false;
    stem = toLowerW(file.substr(0, file.size() - 4));
    return !stem.empty();
}

void prefetchWorker() {
    std::vector<uint8_t> buffer;
    const size_t chunk = 512u * 1024u;
    const size_t maxBytes = (size_t)g_cfg.prefetchMaxMB * 1024u * 1024u;
    for (;;) {
        uint64_t idx = g_prefetchCursor.fetch_add(1);
        if (idx >= g_plan.size()) break;
        const auto& p = g_plan[(size_t)idx];
        HANDLE h = CreateFileW(p.path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        buffer.resize(chunk);
        size_t remaining = maxBytes;
        DWORD got = 0;
        while (remaining > 0 && ReadFile(h, buffer.data(), (DWORD)std::min(chunk, remaining), &got, nullptr)
               && got > 0) {
            remaining -= got;
        }
        CloseHandle(h);
    }
}

void archivePrefetchWorker() {
    std::vector<uint8_t> buffer(256u * 1024u);
    std::wstring listPath = g_dataDir + L"\\archives.order";
    std::vector<uint8_t> bytes;
    if (!readFileBytes(listPath, bytes, 2u * 1024u * 1024u)) return;
    std::wstring text = utf8ToWide(std::string((const char*)bytes.data(), bytes.size()));
    size_t start = 0;
    // Strict MO2 order: read archives.txt order verbatim, warm only the OS cache.
    while (start < text.size()) {
        size_t eol = text.find_first_of(L"\r\n", start);
        std::wstring line = text.substr(start, eol == std::wstring::npos ? eol : eol - start);
        start = (eol == std::wstring::npos) ? text.size() : eol + 1;
        if (!line.empty() && endsWithCI(line, L".bsa")) {
            std::wstring full = g_gameDir + L"\\Data\\" + line;
            HANDLE h = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD got = 0;
                ReadFile(h, buffer.data(), (DWORD)buffer.size(), &got, nullptr);
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(h, &sz) && sz.QuadPart > (LONGLONG)buffer.size()) {
                    LARGE_INTEGER off{};
                    off.QuadPart = sz.QuadPart - (LONGLONG)buffer.size();
                    SetFilePointerEx(h, off, nullptr, FILE_BEGIN);
                    ReadFile(h, buffer.data(), (DWORD)buffer.size(), &got, nullptr);
                }
                CloseHandle(h);
            }
        }
    }
}

void startPrefetchThreads() {
    if (g_cfg.prefetchDlls) {
        g_prefetchCursor.store(0);
        for (int i = 0; i < g_cfg.prefetchThreads; ++i) {
            HANDLE h = CreateThread(nullptr, 0,
                [](LPVOID) -> DWORD { prefetchWorker(); return 0; }, nullptr, 0, nullptr);
            if (h) g_prefetchThreads.push_back(h);
        }
    }
    if (g_cfg.prefetchArchives) {
        HANDLE h = CreateThread(nullptr, 0,
            [](LPVOID) -> DWORD { archivePrefetchWorker(); return 0; }, nullptr, 0, nullptr);
        if (h) g_prefetchThreads.push_back(h);
    }
}

void buildPlan() {
    EnterCriticalSection(&g_stateCs);
    if (g_planReady.load() || g_planBuilding.load()) {
        LeaveCriticalSection(&g_stateCs);
        return;
    }
    g_planBuilding.store(true);
    LeaveCriticalSection(&g_stateCs);

    g_t0 = qpcMs();
    g_cfg = loadConfig();
    auto ema = g_cfg.autoRank ? readTelemetryEma() : std::unordered_map<std::wstring, double>{};

    // 1. Enumerate every plugin DLL in MO2's virtual Data\SKSE\Plugins.
    std::vector<PluginInfo> plugins;
    std::wstring pattern = g_pluginsDir + L"\\*.dll";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring full = g_pluginsDir + L"\\" + fd.cFileName;
            PluginInfo p;
            if (!stemFromPath(full, p.stem, p.file)) continue;
            if (p.stem == L"sksedictator") continue; // ourselves
            p.path = full;
            p.fileSize = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            p.keywordClass = classifyByKeyword(p.stem);
            p.findW = fd;
            // Convert W->A for FindFirstFileA consumers (ASCII-safe filenames).
            memset(&p.findA, 0, sizeof(p.findA));
            p.findA.dwFileAttributes = fd.dwFileAttributes;
            p.findA.nFileSizeHigh = fd.nFileSizeHigh;
            p.findA.nFileSizeLow = fd.nFileSizeLow;
            WideCharToMultiByte(CP_ACP, 0, fd.cFileName, -1, p.findA.cFileName,
                                (int)std::size(p.findA.cFileName), nullptr, nullptr);
            auto itTier = g_cfg.tierOverride.find(p.stem);
            if (itTier != g_cfg.tierOverride.end()) {
                p.tier = itTier->second;
                p.whitelisted = (itTier->second <= 1) ? 1 : 0;
                p.explicitTier = true;
            } else if (g_cfg.prioritizePerf || g_cfg.prioritizeFrameworks) {
                p.tier = classifyByKeyword(p.stem);
            }
            auto itEma = ema.find(p.stem);
            if (itEma != ema.end()) {
                p.emaMs = itEma->second;
                // Learned promotion: slow, heavily-used plugin behaves like a framework.
                if (g_cfg.autoRank && !p.explicitTier && p.emaMs >= 80.0 && p.tier > 1) p.tier = 2;
            }
            plugins.push_back(std::move(p));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    // Remove excludes, build stem->index map.
    std::vector<PluginInfo> kept;
    std::unordered_map<std::wstring, size_t> idx;
    for (auto& p : plugins) {
        if (g_cfg.exclude.count(p.stem)) continue;
        idx[p.stem] = kept.size();
        kept.push_back(std::move(p));
    }

    // 2. Static PE import graph: if A.dll imports B.dll, B must load before A.
    std::vector<std::unordered_set<size_t>> edges(kept.size());
    std::vector<size_t> indegree(kept.size(), 0);
    auto addEdge = [&](size_t dep, size_t importer) {
        if (dep == importer) return;
        if (edges[importer].insert(dep).second) ++indegree[importer];
    };
    for (size_t i = 0; i < kept.size(); ++i) {
        std::vector<uint8_t> bytes;
        if (!readFileBytes(kept[i].path, bytes, 64u * 1024u * 1024u)) continue;
        auto imports = peImportModuleNames(bytes);
        kept[i].importCount = imports.size();
        for (auto& mod : imports) {
            std::wstring depStem = toLowerW(mod);
            if (endsWithCI(depStem, L".dll")) depStem = depStem.substr(0, depStem.size() - 4);
            auto it = idx.find(depStem);
            if (it != idx.end()) addEdge(it->second, i);
        }
    }
    for (size_t i = 0; i < kept.size(); ++i) {
        auto it = g_cfg.explicitDeps.find(kept[i].stem);
        if (it == g_cfg.explicitDeps.end()) continue;
        for (auto& dep : it->second) {
            auto d = idx.find(dep);
            if (d != idx.end()) addEdge(d->second, i);
        }
    }
    for (size_t i = 0; i < kept.size(); ++i) {
        for (auto& dep : edges[i]) kept[i].deps.push_back(kept[dep].file);
    }

    // 3. Tier + dependency aware topological sort (Kahn with priority queue).
    //    Comparator: lower tier first, whitelisted first, higher in-degree first,
    //    heavier learned load time first (overlaps with async prefetch).
    auto better = [&](size_t a, size_t b) {
        const auto& x = kept[a]; const auto& y = kept[b];
        if (x.tier != y.tier) return x.tier < y.tier;
        if (x.whitelisted != y.whitelisted) return x.whitelisted > y.whitelisted;
        if (indegree[a] != indegree[b]) return indegree[a] > indegree[b];
        if (x.emaMs != y.emaMs) return x.emaMs > y.emaMs;
        return toLowerW(x.file) < toLowerW(y.file);
    };
    std::vector<size_t> ready;
    for (size_t i = 0; i < kept.size(); ++i) if (indegree[i] == 0) ready.push_back(i);
    std::vector<PluginInfo> ordered;
    ordered.reserve(kept.size());
    std::vector<bool> used(kept.size(), false);
    while (!ready.empty()) {
        size_t best = 0;
        for (size_t k = 1; k < ready.size(); ++k)
            if (better(ready[k], ready[best])) best = k;
        size_t cur = ready[best];
        ready.erase(ready.begin() + best);
        used[cur] = true;
        ordered.push_back(std::move(kept[cur]));
        for (size_t j = 0; j < kept.size(); ++j) {
            if (!used[j] && edges[j].count(cur)) {
                if (--indegree[j] == 0) ready.push_back(j);
            }
        }
    }
    // Cycle safety: append anything left over.
    for (size_t i = 0; i < kept.size(); ++i)
        if (!used[i]) ordered.push_back(std::move(kept[i]));

    for (auto& p : ordered) {
        const char* why = "keyword";
        if (p.tier == 0) why = p.explicitTier ? "whitelist/perf-tier0" : "perf-keyword";
        else if (p.tier == 1) why = p.explicitTier ? "whitelist/framework-tier1" : "framework-keyword";
        else if (p.tier == 4) why = "deferred";
        else if (p.emaMs > 0) why = "auto-rank/telemetry";
        p.reason = why;
    }

    g_planIndex.clear();
    for (size_t i = 0; i < ordered.size(); ++i) g_planIndex[ordered[i].stem] = i;
    g_plan.swap(ordered);

    // 4. Async cache warming while SKSE walks the ordered enumeration.
    startPrefetchThreads();

    // 5. Emit plan.json.
    std::string plan = "{\n  \"generated_ms\": " + std::to_string((uint64_t)g_t0) +
                       ",\n  \"count\": " + std::to_string(g_plan.size()) + ",\n  \"plugins\": [\n";
    for (size_t i = 0; i < g_plan.size(); ++i) {
        const auto& p = g_plan[i];
        plan += "    {\"order\": " + std::to_string(i) + ", \"name\": \"" + jsonEscape(wideToUtf8(p.file)) +
                "\", \"tier\": " + std::to_string(p.tier) +
                ", \"ema_ms\": " + std::to_string(p.emaMs) +
                ", \"reason\": \"" + jsonEscape(p.reason) + "\", \"deps\": [";
        for (size_t k = 0; k < p.deps.size(); ++k) {
            if (k) plan += ", ";
            plan += "\"" + jsonEscape(wideToUtf8(p.deps[k])) + "\"";
        }
        plan += "]}" + std::string(i + 1 < g_plan.size() ? ",\n" : "\n");
    }
    plan += "  ]\n}\n";
    if (g_cfg.telemetry) writeTextFile(g_dataDir + L"\\plan.json", plan);

    logLine(L"plan ready: " + std::to_wstring(g_plan.size()) + L" DLLs, prefetch=" +
            (g_cfg.prefetchDlls ? L"on" : L"off") + L", archive_prefetch=" +
            (g_cfg.prefetchArchives ? L"on" : L"off"));
    EnterCriticalSection(&g_stateCs);
    g_planReady.store(true);
    g_planBuilding.store(false);
    LeaveCriticalSection(&g_stateCs);
}

void finalizeTelemetry() {
    if (!g_cfg.telemetry || g_plan.empty()) return;
    auto ema = readTelemetryEma();
    std::string json = "{\n  \"total_dll_load_ms\": " + std::to_string(g_totalLoadMs) +
                       ",\n  \"count\": " + std::to_string(g_plan.size()) + ",\n  \"plugins\": [\n";
    bool anyMeasured = false;
    for (size_t i = 0; i < g_plan.size(); ++i) {
        const auto& p = g_plan[i];
        if (p.loadMs < 0) continue;
        anyMeasured = true;
        auto it = ema.find(p.stem);
        double newEma = (it == ema.end()) ? p.loadMs : (0.7 * it->second + 0.3 * p.loadMs);
        ema[p.stem] = newEma;
        json += "    {\"order\": " + std::to_string(i) + ", \"name\": \"" +
                jsonEscape(wideToUtf8(p.file)) + "\", \"tier\": " + std::to_string(p.tier) +
                ", \"load_ms\": " + std::to_string(p.loadMs) +
                ", \"ema_ms\": " + std::to_string(newEma) + "}" +
                std::string(i + 1 < g_plan.size() ? ",\n" : "\n");
    }
    json += "  ]\n}\n";
    if (anyMeasured) writeTextFile(g_dataDir + L"\\telemetry.json", json);

    // Feature vector for the AI tuner (size, PE imports, dependency degree, keyword class, cost).
    std::string feat = "{\n  \"count\": " + std::to_string(g_plan.size()) + ",\n  \"plugins\": [\n";
    for (size_t i = 0; i < g_plan.size(); ++i) {
        const auto& p = g_plan[i];
        double cost = (p.loadMs >= 0) ? p.loadMs : p.emaMs;
        auto it = ema.find(p.stem);
        double e = (it == ema.end()) ? cost : it->second;
        feat += "    {\"order\": " + std::to_string(i) + ", \"name\": \"" +
                jsonEscape(wideToUtf8(p.file)) + "\", \"tier\": " + std::to_string(p.tier) +
                ", \"size_bytes\": " + std::to_string(p.fileSize) +
                ", \"import_count\": " + std::to_string(p.importCount) +
                ", \"plugin_deps\": " + std::to_string(p.deps.size()) +
                ", \"keyword_class\": " + std::to_string(p.keywordClass) +
                ", \"ema_ms\": " + std::to_string(e) +
                ", \"load_ms\": " + std::to_string(p.loadMs) +
                ", \"reason\": \"" + jsonEscape(p.reason) + "\"}" +
                std::string(i + 1 < g_plan.size() ? ",\n" : "\n");
    }
    feat += "  ]\n}\n";
    writeTextFile(g_dataDir + L"\\features.json", feat);

    // Top-10 slowest for quick diagnosis.
    std::vector<const PluginInfo*> ranked;
    for (auto& p : g_plan) if (p.loadMs >= 0) ranked.push_back(&p);
    std::sort(ranked.begin(), ranked.end(), [](const PluginInfo* a, const PluginInfo* b) {
        return a->loadMs > b->loadMs;
    });
    std::wstring report = L"SKSE dictator: " + std::to_wstring(ranked.size()) + L" DLLs, total LoadLibrary=" +
                          std::to_wstring((uint64_t)g_totalLoadMs) + L"ms, slowest: ";
    for (size_t i = 0; i < std::min<size_t>(8, ranked.size()); ++i) {
        report += ranked[i]->file + L"(" + std::to_wstring((uint64_t)ranked[i]->loadMs) + L"ms) ";
    }
    logLine(report);
}

// ---------------------------------------------------------------------------
// IAT hooking
// ---------------------------------------------------------------------------

using FnLoadLibraryA  = HMODULE(WINAPI*)(LPCSTR);
using FnLoadLibraryW  = HMODULE(WINAPI*)(LPCWSTR);
using FnLoadLibraryExA = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using FnLoadLibraryExW = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using FnFindFirstFileA = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using FnFindFirstFileExW = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindNextFileA  = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
using FnFindNextFileW  = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FnFindClose      = BOOL(WINAPI*)(HANDLE);

FnLoadLibraryA     g_origLoadLibraryA = nullptr;
FnLoadLibraryW     g_origLoadLibraryW = nullptr;
FnLoadLibraryExA   g_origLoadLibraryExA = nullptr;
FnLoadLibraryExW   g_origLoadLibraryExW = nullptr;
FnFindFirstFileA   g_origFindFirstFileA = nullptr;
FnFindFirstFileExW g_origFindFirstFileExW = nullptr;
FnFindNextFileA    g_origFindNextFileA = nullptr;
FnFindNextFileW    g_origFindNextFileW = nullptr;
FnFindClose        g_origFindClose = nullptr;

std::atomic<size_t> g_measuredCount{0};
bool g_loadedAllReported = false;

void recordLoad(const std::wstring& path, double dt) {
    std::wstring stem, file;
    if (!stemFromPath(path, stem, file)) return;
    auto it = g_planIndex.find(stem);
    if (it != g_planIndex.end()) {
        g_plan[it->second].loadMs = dt;
        g_totalLoadMs += dt;
        g_measuredCount.fetch_add(1);
    }
    if (!g_loadedAllReported && g_measuredCount.load() >= g_plan.size() && !g_plan.empty()) {
        g_loadedAllReported = true;
        finalizeTelemetry();
    }
}

HMODULE WINAPI hookLoadLibraryA(LPCSTR name) {
    if (!g_origLoadLibraryA) return nullptr;
    if (!g_cfg.enabled || !isPluginDllPath(name ? std::string(name) : std::string())) {
        return g_origLoadLibraryA(name);
    }
    buildPlan();
    // Ensure telemetry flush after SKSE's final plugin load (best effort).
    std::wstring wname = utf8ToWide(name ? std::string(name) : std::string());
    double t0 = qpcMs();
    HMODULE h = g_origLoadLibraryA(name);
    double dt = qpcMs() - t0;
    recordLoad(wname, dt);
    if (h && containsCI(wname, L"OpenAnimationReplacer.dll")) SDCacheRuntime::patchOarIat(h);
    return h;
}
HMODULE WINAPI hookLoadLibraryW(LPCWSTR name) {
    if (!g_origLoadLibraryW) return nullptr;
    if (!g_cfg.enabled || !isPluginDllPath(name ? std::wstring(name) : std::wstring())) {
        return g_origLoadLibraryW(name);
    }
    buildPlan();
    double t0 = qpcMs();
    HMODULE h = g_origLoadLibraryW(name);
    double dt = qpcMs() - t0;
    std::wstring wname = name ? std::wstring(name) : std::wstring();
    recordLoad(wname, dt);
    if (h && containsCI(wname, L"OpenAnimationReplacer.dll")) SDCacheRuntime::patchOarIat(h);
    return h;
}
HMODULE WINAPI hookLoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) {
    if (!g_origLoadLibraryExA) return nullptr;
    if (!g_cfg.enabled || file || (flags & LOAD_LIBRARY_AS_DATAFILE) ||
        !isPluginDllPath(name ? std::string(name) : std::string())) {
        return g_origLoadLibraryExA(name, file, flags);
    }
    return hookLoadLibraryA(name);
}
HMODULE WINAPI hookLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    if (!g_origLoadLibraryExW) return nullptr;
    if (!g_cfg.enabled || file || (flags & LOAD_LIBRARY_AS_DATAFILE) ||
        !isPluginDllPath(name ? std::wstring(name) : std::wstring())) {
        return g_origLoadLibraryExW(name, file, flags);
    }
    return hookLoadLibraryW(name);
}

HANDLE makeVirtHandle(bool wide, std::vector<WIN32_FIND_DATAW>&& ew,
                      std::vector<WIN32_FIND_DATAA>&& ea) {
    EnterCriticalSection(&g_stateCs);
    uintptr_t id = kVirtMagic | (g_nextVirtId++ & 0x00000000FFFFFFFFULL);
    VirtualDir v;
    v.isWide = wide;
    v.entriesW = std::move(ew);
    v.entriesA = std::move(ea);
    g_virtualDirs[id] = std::move(v);
    LeaveCriticalSection(&g_stateCs);
    return (HANDLE)id;
}
bool isVirtHandle(HANDLE h) {
    return ((uintptr_t)h & kVirtMagic) == kVirtMagic;
}

HANDLE WINAPI hookFindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA out) {
    if (g_cfg.enabled && isPluginSearchPatternA(pattern)) {
        logLine(L"FindFirstFileA intercepted: " + utf8ToWide(pattern ? std::string(pattern) : std::string()));
        buildPlan();
        std::vector<WIN32_FIND_DATAA> ea;
        for (auto& p : g_plan) ea.push_back(p.findA);
        if (!ea.empty() && out) *out = ea[0];
        return makeVirtHandle(false, {}, std::move(ea));
    }
    return g_origFindFirstFileA(pattern, out);
}
HANDLE WINAPI hookFindFirstFileExW(LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID out,
                                   FINDEX_SEARCH_OPS op, LPVOID filter, DWORD extra) {
    if (g_cfg.enabled && level == FindExInfoStandard && op == FindExSearchNameMatch &&
        isPluginSearchPatternW(pattern)) {
        logLine(L"FindFirstFileExW intercepted: " + (pattern ? std::wstring(pattern) : L""));
        buildPlan();
        std::vector<WIN32_FIND_DATAW> ew;
        for (auto& p : g_plan) ew.push_back(p.findW);
        if (!ew.empty() && out) *(WIN32_FIND_DATAW*)out = ew[0];
        return makeVirtHandle(true, std::move(ew), {});
    }
    return g_origFindFirstFileExW(pattern, level, out, op, filter, extra);
}
BOOL WINAPI hookFindNextFileA(HANDLE h, LPWIN32_FIND_DATAA out) {
    if (isVirtHandle(h)) {
        EnterCriticalSection(&g_stateCs);
        auto it = g_virtualDirs.find((uintptr_t)h);
        if (it == g_virtualDirs.end()) { LeaveCriticalSection(&g_stateCs); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        auto& v = it->second;
        ++v.idx;
        if (v.idx >= v.entriesA.size()) { LeaveCriticalSection(&g_stateCs); SetLastError(ERROR_NO_MORE_FILES); return FALSE; }
        if (out) *out = v.entriesA[v.idx];
        LeaveCriticalSection(&g_stateCs);
        return TRUE;
    }
    return g_origFindNextFileA(h, out);
}
BOOL WINAPI hookFindNextFileW(HANDLE h, LPWIN32_FIND_DATAW out) {
    if (isVirtHandle(h)) {
        EnterCriticalSection(&g_stateCs);
        auto it = g_virtualDirs.find((uintptr_t)h);
        if (it == g_virtualDirs.end()) { LeaveCriticalSection(&g_stateCs); SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
        auto& v = it->second;
        ++v.idx;
        if (v.idx >= v.entriesW.size()) { LeaveCriticalSection(&g_stateCs); SetLastError(ERROR_NO_MORE_FILES); return FALSE; }
        if (out) *out = v.entriesW[v.idx];
        LeaveCriticalSection(&g_stateCs);
        return TRUE;
    }
    return g_origFindNextFileW(h, out);
}
BOOL WINAPI hookFindClose(HANDLE h) {
    if (isVirtHandle(h)) {
        EnterCriticalSection(&g_stateCs);
        g_virtualDirs.erase((uintptr_t)h);
        LeaveCriticalSection(&g_stateCs);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return g_origFindClose(h);
}

struct HookEntry { const char* name; void* detour; void** original; };

template <typename ModuleBytes>
void patchModuleIAT(HMODULE mod, const ModuleBytes& bytes,
                    const std::vector<HookEntry>& hooks) {
    if (!mod || bytes.size() < sizeof(IMAGE_DOS_HEADER)) return;
    auto* dos = (const IMAGE_DOS_HEADER*)bytes.data();
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    if ((size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > bytes.size()) return;
    auto* nt = (const IMAGE_NT_HEADERS64*)(bytes.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    const auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress || !dd.Size) return;
    uint8_t* base = (uint8_t*)mod;
    size_t descOff = rvaToFileOffset(bytes, dd.VirtualAddress);
    if (!descOff) return;
    for (;;) {
        if (descOff + sizeof(IMAGE_IMPORT_DESCRIPTOR) > bytes.size()) break;
        auto* desc = (const IMAGE_IMPORT_DESCRIPTOR*)(bytes.data() + descOff);
        if (!desc->Name && !desc->FirstThunk) break;
        size_t nameOff = rvaToFileOffset(bytes, desc->Name);
        if (nameOff && nameOff < bytes.size()) {
            const char* dllName = (const char*)(bytes.data() + nameOff);
            // Only patch kernel32 / api-ms-win-core-libraryloader forwards.
            if (toLowerA(dllName).find("kernel32") == std::string::npos &&
                toLowerA(dllName).find("api-ms-win-core-") == std::string::npos) {
                descOff += sizeof(IMAGE_IMPORT_DESCRIPTOR);
                continue;
            }
            uint32_t thunkRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
            uint32_t iatRva = desc->FirstThunk;
            size_t lookupOff = rvaToFileOffset(bytes, thunkRva);
            size_t iatOff = rvaToFileOffset(bytes, iatRva);
            if (lookupOff && iatOff) {
                for (size_t k = 0; k < 2048; ++k) {
                    size_t lo = lookupOff + k * sizeof(IMAGE_THUNK_DATA64);
                    size_t io = iatOff + k * sizeof(IMAGE_THUNK_DATA64);
                    if (lo + sizeof(IMAGE_THUNK_DATA64) > bytes.size() ||
                        io + sizeof(IMAGE_THUNK_DATA64) > bytes.size()) break;
                    auto* lookup = (const IMAGE_THUNK_DATA64*)(bytes.data() + lo);
                    if (!lookup->u1.AddressOfData) break;
                    if (lookup->u1.AddressOfData & IMAGE_ORDINAL_FLAG64) continue;
                    size_t hintOff = rvaToFileOffset(bytes, (uint32_t)lookup->u1.AddressOfData);
                    if (!hintOff || hintOff + sizeof(IMAGE_IMPORT_BY_NAME) > bytes.size()) continue;
                    const char* fnName = ((const IMAGE_IMPORT_BY_NAME*)(bytes.data() + hintOff))->Name;
                    void** slot = (void**)(base + io);
                    for (auto& hk : hooks) {
                        if (std::strcmp(fnName, hk.name) == 0) {
                            if (*hk.original == nullptr) *hk.original = *slot;
                            if (*slot != hk.detour) {
                                DWORD old = 0;
                                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                                    *slot = hk.detour;
                                    DWORD tmp = 0;
                                    VirtualProtect(slot, sizeof(void*), old, &tmp);
                                    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
                                    logLine(L"  IAT patched: " + utf8ToWide(hk.name));
                                } else {
                                    logLine(L"  IAT VirtualProtect FAILED: " + utf8ToWide(hk.name));
                                }
                            }
                        }
                    }
                }
            }
        }
        descOff += sizeof(IMAGE_IMPORT_DESCRIPTOR);
    }
}

void installHooks() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;
    g_origLoadLibraryA     = (FnLoadLibraryA)GetProcAddress(k32, "LoadLibraryA");
    g_origLoadLibraryW     = (FnLoadLibraryW)GetProcAddress(k32, "LoadLibraryW");
    g_origLoadLibraryExA   = (FnLoadLibraryExA)GetProcAddress(k32, "LoadLibraryExA");
    g_origLoadLibraryExW   = (FnLoadLibraryExW)GetProcAddress(k32, "LoadLibraryExW");
    g_origFindFirstFileA   = (FnFindFirstFileA)GetProcAddress(k32, "FindFirstFileA");
    g_origFindFirstFileExW = (FnFindFirstFileExW)GetProcAddress(k32, "FindFirstFileExW");
    g_origFindNextFileA    = (FnFindNextFileA)GetProcAddress(k32, "FindNextFileA");
    g_origFindNextFileW    = (FnFindNextFileW)GetProcAddress(k32, "FindNextFileW");
    g_origFindClose        = (FnFindClose)GetProcAddress(k32, "FindClose");

    std::vector<HookEntry> hooks = {
        { "LoadLibraryA",     (void*)&hookLoadLibraryA,     (void**)&g_origLoadLibraryA },
        { "LoadLibraryW",     (void*)&hookLoadLibraryW,     (void**)&g_origLoadLibraryW },
        { "LoadLibraryExA",   (void*)&hookLoadLibraryExA,   (void**)&g_origLoadLibraryExA },
        { "LoadLibraryExW",   (void*)&hookLoadLibraryExW,   (void**)&g_origLoadLibraryExW },
        { "FindFirstFileA",   (void*)&hookFindFirstFileA,   (void**)&g_origFindFirstFileA },
        { "FindFirstFileExW", (void*)&hookFindFirstFileExW, (void**)&g_origFindFirstFileExW },
        { "FindNextFileA",    (void*)&hookFindNextFileA,    (void**)&g_origFindNextFileA },
        { "FindNextFileW",    (void*)&hookFindNextFileW,    (void**)&g_origFindNextFileW },
        { "FindClose",        (void*)&hookFindClose,        (void**)&g_origFindClose }
    };

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            std::wstring name = toLowerW(me.szModule);
            bool target = (startsWithCI(name, L"skse64") && endsWithCI(name, L".dll")) ||
                          name == L"skyrimse.exe";
            if (!target) continue;
            std::vector<uint8_t> bytes;
            if (!readFileBytes(me.szExePath, bytes, 16u * 1024u * 1024u)) continue;
            patchModuleIAT(me.hModule, bytes, hooks);
            logLine(L"patched IAT: " + std::wstring(me.szModule));
            if (name == L"openanimationreplacer.dll") SDCacheRuntime::patchOarIat(me.hModule);
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
}

} // namespace

// Minimal SKSE exports: our DLL is already loaded by the d3dx9_42 preloader.
// SKSE's plugin checker assumes a valid export directory on every DLL in
// Data\SKSE\Plugins; returning false makes SKSE skip us cleanly.
extern "C" {

struct DictatorPluginInfoStub {
    uint32_t infoVersion;
    const char* name;
    uint32_t version;
};

__declspec(dllexport) bool SKSEPlugin_Query(const DictatorPluginInfoStub*, DictatorPluginInfoStub*) {
    return false;
}

__declspec(dllexport) bool SKSEPlugin_Load(const DictatorPluginInfoStub*) {
    return false;
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        initPaths();
        InitializeCriticalSection(&g_stateCs);
        g_cfg = loadConfig();
        SDCacheRuntime::init(g_cachePath, g_cfg.modlistPath, g_cfg.enabled && g_cfg.animHashCache);
        logLine(L"SKSE dictator attached (enabled=" + std::to_wstring(g_cfg.enabled) + L")");
        logLine(SDCacheRuntime::statusLine());
        if (g_cfg.enabled) installHooks();
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_cfg.telemetry) finalizeTelemetry();
        for (auto h : g_prefetchThreads) {
            WaitForSingleObject(h, 200);
            CloseHandle(h);
        }
        g_prefetchThreads.clear();
        if (g_logCsReady) DeleteCriticalSection(&g_logCs);
        DeleteCriticalSection(&g_stateCs);
    }
    return TRUE;
}
