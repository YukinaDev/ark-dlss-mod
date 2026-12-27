#pragma once

#include <cstdint>

namespace ArkDLSS::Payload {

constexpr uint32_t kLzmsHeaderMagic = 0x534D5A4Cu; // "LZMS"
constexpr uint32_t kArchiveMagic    = 0x4B524144u; // "DARK"

#pragma pack(push, 1)
struct LzmsPayloadHeader {
    uint32_t magic;
    uint32_t reserved;
    uint64_t uncompressedSize;
};

struct ArchiveHeader {
    uint32_t magic;
    uint32_t fileCount;
};
#pragma pack(pop)

// Archive record layout (immediately following ArchiveHeader):
//   uint32_t pathLenBytes;
//   char     utf8RelativePath[pathLenBytes];
//   uint64_t dataLenBytes;
//   uint8_t  data[dataLenBytes];

} // namespace ArkDLSS::Payload
