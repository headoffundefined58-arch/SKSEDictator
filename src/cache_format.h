#pragma once
#include <cstdint>
#include <cstring>

// SKSEDictator derived-data cache for OAR / DAR animation hashing and directory enumeration.
namespace SDCache {

constexpr char kMagic[8] = { 'S', 'D', 'A', 'H', '0', '0', '0', '2' };
constexpr uint32_t kVersion = 2;
constexpr uint64_t kPayloadSize = 24;  // size_t size + XXH3_128 low64 + high64

#pragma pack(push, 1)
struct Header {
    char    magic[8];
    uint32_t version;
    uint32_t flags;
    uint64_t stamp;          // FNV1a64 of modlist.txt contents
    uint64_t fileCount;
    uint64_t dirCount;
    uint64_t payloadBytes;
    uint64_t stringsBytes;
    uint64_t fileTableOff;
    uint64_t dirTableOff;
    uint64_t payloadOff;
    uint64_t stringsOff;
};

struct FileEntry {
    uint64_t pathHash;       // FNV1a64 of lowercased "meshes\\..." key
    uint64_t fileSize;       // original hkx size (diagnostics)
    uint64_t mtime;          // original file time (diagnostics)
    uint64_t payloadOff;     // absolute offset into cache file
};

struct DirEntry {
    uint64_t pathHash;       // FNV1a64 of lowercased "meshes\\..." dir, 0 = data\meshes root
    uint32_t firstChild;
    uint32_t childCount;
};

struct ChildEntry {
    uint64_t nameHash;       // FNV1a64 of lowercased child name
    uint32_t nameOff;        // offset into strings blob
    uint32_t nameLen;        // UTF-8 bytes
    uint8_t  isDir;
    uint8_t  pad[3];
};
#pragma pack(pop)

inline uint64_t fnv1a64(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
inline uint64_t fnv1a64(const char* s) { return fnv1a64(s, std::char_traits<char>::length(s)); }

} // namespace SDCache
