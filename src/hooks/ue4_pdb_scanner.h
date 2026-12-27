#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ArkDLSS {

struct PdbSymbolEntry {
    std::string name;
    uint64_t rva = 0;
    uint32_t size = 0;
};

bool ScanExecutablePdb(
    const std::wstring& exePath,
    const std::wstring& outputLogPath,
    std::vector<PdbSymbolEntry>& outMatches
);

bool DumpExecutablePdbTypes(
    const std::wstring& exePath,
    const std::wstring& outputLogPath
);

} // namespace ArkDLSS
