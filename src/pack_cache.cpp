// SKSEDictatorPack.exe - builds the derived-data cache for OAR/DAR animation hashing.
// Usage: SKSEDictatorPack.exe <MO2_root> <profile> <game_data_dir> <output_cache_path>
#include "cache_format.h"
#include <windows.h>
#define XXH_STATIC_LINKING_ONLY
#define XXH_IMPLEMENTATION
#include "../external/xxhash.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::string toLowerUtf8(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c == '/') c = '\\';
    }
    return r;
}
static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring utf8ToWideSuppress(const std::string& s) { return utf8ToWide(s); }
static bool containsCI(const std::string& hay, const std::string& needle) {
    return toLowerUtf8(hay).find(toLowerUtf8(needle)) != std::string::npos;
}
static std::map<std::string, fs::path> readModlist(const fs::path& modlist) {
    std::ifstream in(modlist, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    // MO2 modlist.txt: highest priority first. Iterate reverse for lowest -> highest.
    std::map<std::string, fs::path> order; // key = mod name (lowercase), value = mod folder path
    size_t rank = 0;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        if (it->empty() || (*it)[0] == '#') continue;
        if ((*it)[0] != '+' && (*it)[0] != '*') continue;
        std::string name = it->substr(1);
        order[toLowerUtf8(name)] = fs::path(); // filled by caller
        ++rank;
    }
    (void)rank;
    return order;
}
static uint64_t fileStamp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return 0;
    std::vector<char> buf(65536);
    in.read(buf.data(), buf.size());
    std::streamsize got = in.gcount();
    return SDCache::fnv1a64(buf.data(), (size_t)got);
}

struct ChildRec {
    std::string nameUtf8;
    bool isDir;
};

int wmain(int argc, wchar_t** argv) {
    fs::path mo2, profileDir, gameData, outPath;
    if (argc >= 5) {
        mo2 = argv[1];
        profileDir = mo2 / argv[2];
        gameData = argv[3];
        outPath = argv[4];
    } else {
        // Auto mode: derive all Unicode paths from our own executable location (no argv encoding issues).
        wchar_t exe[MAX_PATH * 4]{};
        GetModuleFileNameW(nullptr, exe, (DWORD)(std::size(exe) - 1));
        fs::path exeDir = fs::path(exe).parent_path();
        mo2 = exeDir.parent_path();
        profileDir = mo2 / "Profiles" / "Icarus";
        gameData = mo2.parent_path() / "Skyrim Special Edition" / "Data";
        outPath = exeDir / "SKSEDictator_AnimHash.bin";
    }
    fs::path modsDir = mo2 / "AE-mods";
    fs::path modlist = profileDir / "modlist.txt";

    std::cerr << "STEP paths mo2=" << wideToUtf8(mo2.wstring())
              << " profile=" << wideToUtf8(profileDir.wstring())
              << " game=" << wideToUtf8(gameData.wstring())
              << " out=" << wideToUtf8(outPath.wstring()) << "\n";
    uint64_t stamp = fileStamp(modlist);
    std::cerr << "STEP stamp=" << stamp << "\n";
    std::ifstream ml(modlist, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(ml, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }

    std::cerr << "STEP reading lines=" << lines.size() << " modsDir=" << wideToUtf8(modsDir.wstring()) << "\n";
    // Source dirs from lowest to highest priority.
    std::vector<fs::path> sources;
    sources.push_back(gameData);
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        if (it->empty() || (*it)[0] != '+') continue;
        try {
            std::wstring modW = utf8ToWideSuppress(it->substr(1));
            fs::path p = modsDir / modW;
            std::error_code ec;
            if (fs::is_directory(p, ec)) sources.push_back(p);
        } catch (const std::exception& e) {
            std::cerr << "SKIP mod: " << e.what() << "\n";
        }
    }
    if (fs::is_directory(profileDir)) sources.push_back(profileDir); // MO2 overwrite (highest)
    std::cerr << "STEP sources=" << sources.size() << "\n";

    std::map<std::string, fs::path> winnerFiles; // relKey -> full path (last wins)
    std::map<std::string, uint64_t> winnerMtime;
    std::map<std::string, std::map<std::string, ChildRec>> dirChildren; // parentKey -> name -> child
    std::set<std::string> dirKeys;
    dirKeys.insert(""); // data\meshes root

    auto isUnderOar = [](const std::string& relLower) {
        return containsCI(relLower, "\\openanimationreplacer\\") ||
               containsCI(relLower, "\\dynamicanimationreplacer\\");
    };

    for (const auto& src : sources) {
        fs::path meshes = src / "meshes";
        std::error_code ec;
        if (!fs::is_directory(meshes, ec)) continue;
        for (fs::recursive_directory_iterator it(meshes, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::wstring fullW = it->path().wstring();
            std::wstring baseW = meshes.wstring();
            std::string rel = toLowerUtf8(wideToUtf8(
                fullW.size() > baseW.size() ? fullW.substr(baseW.size() + 1) : std::wstring()));
            std::string key = "meshes\\" + rel;
            std::string parentRel = rel;
            size_t slash = parentRel.rfind('\\');
            std::string parentKey = (slash == std::string::npos) ? "" : ("meshes\\" + parentRel.substr(0, slash));
            std::string nameUtf8 = wideToUtf8(it->path().filename().wstring());
            if (it->is_directory(ec)) {
                dirKeys.insert(key);
                dirChildren[parentKey][toLowerUtf8(nameUtf8)] = { nameUtf8, true };
            } else if (it->is_regular_file(ec)) {
                if (isUnderOar(key)) {
                    winnerFiles[key] = it->path();
                    winnerMtime[key] = (uint64_t)fs::last_write_time(it->path(), ec).time_since_epoch().count();
                    dirChildren[parentKey][toLowerUtf8(nameUtf8)] = { nameUtf8, false };
                }
            }
        }
    }

    std::cerr << "STEP scan winnerFiles=" << winnerFiles.size() << " dirKeys=" << dirKeys.size() << "\n";
    // Build file table (only .hkx under OAR/DAR - those are what OAR's PrecacheAnimationHashes hashes).
    struct BuiltFile {
        SDCache::FileEntry entry;
        uint8_t digest[SDCache::kPayloadSize];
    };
    std::vector<BuiltFile> files;
    for (const auto& kv : winnerFiles) {
        const std::string& key = kv.first;
        if (key.size() < 5 || key.compare(key.size() - 4, 4, ".hkx") != 0) continue;
        std::ifstream in(kv.second, std::ios::binary);
        if (!in) continue;
        std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        XXH128_hash_t h = XXH3_128bits(data.data(), data.size());
        BuiltFile bf{};
        bf.entry.pathHash = SDCache::fnv1a64(key.data(), key.size());
        bf.entry.fileSize = data.size();
        bf.entry.mtime = winnerMtime[key];
        uint64_t origSize = data.size();
        std::memcpy(bf.digest, &origSize, 8);
        std::memcpy(bf.digest + 8, &h.low64, 8);
        std::memcpy(bf.digest + 16, &h.high64, 8);
        files.push_back(bf);
    }
    std::cerr << "STEP hashed=" << files.size() << "\n";
    std::sort(files.begin(), files.end(), [](const BuiltFile& a, const BuiltFile& b) {
        return a.entry.pathHash < b.entry.pathHash;
    });

    // Build directory table, sorted by dir hash for deterministic binary search / lookup.
    struct BuiltDir {
        uint64_t pathHash;
        std::vector<SDCache::ChildEntry> children;
        std::vector<std::string> names;
    };
    std::vector<BuiltDir> dirs;
    for (const auto& dk : dirKeys) {
        uint64_t dh = dk.empty() ? 0 : SDCache::fnv1a64(dk.data(), dk.size());
        BuiltDir bd{};
        bd.pathHash = dh;
        auto it = dirChildren.find(dk);
        if (it != dirChildren.end()) {
            std::vector<std::string> sortedNames;
            for (const auto& c : it->second) sortedNames.push_back(c.first);
            std::sort(sortedNames.begin(), sortedNames.end());
            for (const auto& n : sortedNames) {
                const auto& rec = it->second[n];
                SDCache::ChildEntry ch{};
                ch.nameHash = SDCache::fnv1a64(rec.nameUtf8.data(), rec.nameUtf8.size());
                ch.isDir = rec.isDir ? 1 : 0;
                bd.names.push_back(rec.nameUtf8);
                bd.children.push_back(ch);
            }
        }
        dirs.push_back(std::move(bd));
    }
    std::sort(dirs.begin(), dirs.end(), [](const BuiltDir& a, const BuiltDir& b) {
        return a.pathHash < b.pathHash;
    });

    // Layout: Header | FileEntry[] | DirEntry[] | ChildEntry[] | payload[] | strings[]
    SDCache::Header hdr{};
    std::memcpy(hdr.magic, SDCache::kMagic, 8);
    hdr.version = SDCache::kVersion;
    hdr.flags = 0;
    hdr.stamp = stamp;
    hdr.fileCount = files.size();
    hdr.dirCount = dirs.size();
    hdr.payloadBytes = files.size() * SDCache::kPayloadSize;
    uint64_t childCount = 0, stringsBytes = 0;
    for (const auto& d : dirs) {
        childCount += d.children.size();
        for (const auto& n : d.names) stringsBytes += n.size();
    }
    hdr.stringsBytes = stringsBytes;
    hdr.fileTableOff = sizeof(hdr);
    hdr.dirTableOff = hdr.fileTableOff + files.size() * sizeof(SDCache::FileEntry);
    uint64_t childTableOff = hdr.dirTableOff + dirs.size() * sizeof(SDCache::DirEntry);
    hdr.payloadOff = childTableOff + childCount * sizeof(SDCache::ChildEntry);
    hdr.stringsOff = hdr.payloadOff + hdr.payloadBytes;
    uint64_t total = hdr.stringsOff + stringsBytes;

    std::vector<uint8_t> out((size_t)total, 0);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    auto* fe = reinterpret_cast<SDCache::FileEntry*>(out.data() + hdr.fileTableOff);
    auto* de = reinterpret_cast<SDCache::DirEntry*>(out.data() + hdr.dirTableOff);
    auto* ch = reinterpret_cast<SDCache::ChildEntry*>(out.data() + childTableOff);
    uint32_t childIdx = 0;
    uint32_t strOff = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        fe[i] = files[i].entry;
        fe[i].payloadOff = hdr.payloadOff + i * SDCache::kPayloadSize;
        std::memcpy(out.data() + fe[i].payloadOff, files[i].digest, SDCache::kPayloadSize);
    }
    for (size_t i = 0; i < dirs.size(); ++i) {
        de[i].pathHash = dirs[i].pathHash;
        de[i].firstChild = childIdx;
        de[i].childCount = (uint32_t)dirs[i].children.size();
        for (size_t j = 0; j < dirs[i].children.size(); ++j) {
            SDCache::ChildEntry c = dirs[i].children[j];
            c.nameOff = strOff;
            c.nameLen = (uint32_t)dirs[i].names[j].size();
            std::memcpy(out.data() + hdr.stringsOff + strOff, dirs[i].names[j].data(), c.nameLen);
            strOff += c.nameLen;
            ch[childIdx++] = c;
        }
    }

    fs::create_directories(outPath.parent_path());
    std::ofstream fo(outPath, std::ios::binary | std::ios::trunc);
    fo.write(reinterpret_cast<const char*>(out.data()), out.size());
    fo.close();

    std::cout << "SKSEDictatorPack OK\n"
              << "  sources: " << sources.size() << "\n"
              << "  hkx hashes: " << files.size() << " (" << (hdr.payloadBytes / 1024) << " KB payload)\n"
              << "  directories: " << dirs.size() << ", children: " << childCount << "\n"
              << "  total cache: " << (total / 1048576) << " MB\n"
              << "  stamp: " << stamp << "\n"
              << "  output: " << outPath.string() << "\n";
    return 0;
}
