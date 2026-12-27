#include "installer/payload_format.h"

#include <Windows.h>
#include <compressapi.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct PackItem {
    std::string relPathUtf8;
    std::filesystem::path srcPath;
};

void AppendBytes(std::vector<uint8_t>& dst, const void* src, size_t len) {
    const auto* p = static_cast<const uint8_t*>(src);
    dst.insert(dst.end(), p, p + len);
}

bool ReadFileAll(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        std::fprintf(stderr, "ERROR: Failed to open input file: %s\n", path.string().c_str());
        return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size < 0) {
        std::fprintf(stderr, "ERROR: Invalid file size: %s\n", path.string().c_str());
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), size)) {
        std::fprintf(stderr, "ERROR: Failed to read input file: %s\n", path.string().c_str());
        return false;
    }
    return true;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc != 4) {
        std::fprintf(stderr, "Usage: ark_payload_packer <output_payload.lzms> <xinput1_3.dll> <streamline_bin_dir>\n");
        return 1;
    }

    const std::filesystem::path outPath = argv[1];
    const std::filesystem::path proxyDll = argv[2];
    const std::filesystem::path slDir = argv[3];

    const std::vector<PackItem> items = {
        { "xinput1_3.dll", proxyDll },
        { "ark_dlss_sl\\sl.interposer.dll", slDir / L"sl.interposer.dll" },
        { "ark_dlss_sl\\sl.common.dll",     slDir / L"sl.common.dll" },
        { "ark_dlss_sl\\sl.dlss.dll",       slDir / L"sl.dlss.dll" },
        { "ark_dlss_sl\\sl.dlss_g.dll",     slDir / L"sl.dlss_g.dll" },
        { "ark_dlss_sl\\sl.pcl.dll",        slDir / L"sl.pcl.dll" },
        { "ark_dlss_sl\\sl.reflex.dll",     slDir / L"sl.reflex.dll" },
        { "ark_dlss_sl\\nvngx_dlss.dll",    slDir / L"nvngx_dlss.dll" },
        { "ark_dlss_sl\\nvngx_dlssg.dll",   slDir / L"nvngx_dlssg.dll" },
    };

    std::vector<uint8_t> archive;
    ArkDLSS::Payload::ArchiveHeader ah{};
    ah.magic = ArkDLSS::Payload::kArchiveMagic;
    ah.fileCount = static_cast<uint32_t>(items.size());
    AppendBytes(archive, &ah, sizeof(ah));

    std::vector<uint8_t> fileBuf;
    for (const auto& item : items) {
        if (!ReadFileAll(item.srcPath, fileBuf)) {
            return 2;
        }
        const uint32_t pathLen = static_cast<uint32_t>(item.relPathUtf8.size());
        const uint64_t dataLen = static_cast<uint64_t>(fileBuf.size());
        AppendBytes(archive, &pathLen, sizeof(pathLen));
        AppendBytes(archive, item.relPathUtf8.data(), pathLen);
        AppendBytes(archive, &dataLen, sizeof(dataLen));
        if (!fileBuf.empty()) {
            AppendBytes(archive, fileBuf.data(), fileBuf.size());
        }
    }

    COMPRESSOR_HANDLE compressor = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &compressor)) {
        std::fprintf(stderr, "ERROR: CreateCompressor(LZMS) failed (err=%lu)\n", GetLastError());
        return 3;
    }

    SIZE_T compressedSize = 0;
    Compress(compressor, archive.data(), archive.size(), nullptr, 0, &compressedSize);
    if (compressedSize == 0) {
        std::fprintf(stderr, "ERROR: Failed to query LZMS compressed buffer size (err=%lu)\n", GetLastError());
        CloseCompressor(compressor);
        return 4;
    }

    std::vector<uint8_t> compressed(compressedSize);
    if (!Compress(compressor, archive.data(), archive.size(), compressed.data(), compressed.size(), &compressedSize)) {
        std::fprintf(stderr, "ERROR: LZMS Compress failed (err=%lu)\n", GetLastError());
        CloseCompressor(compressor);
        return 5;
    }
    CloseCompressor(compressor);
    compressed.resize(compressedSize);

    ArkDLSS::Payload::LzmsPayloadHeader lh{};
    lh.magic = ArkDLSS::Payload::kLzmsHeaderMagic;
    lh.reserved = 0;
    lh.uncompressedSize = static_cast<uint64_t>(archive.size());

    std::error_code ec;
    std::filesystem::create_directories(outPath.parent_path(), ec);
    std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        std::fprintf(stderr, "ERROR: Failed to open output file: %s\n", outPath.string().c_str());
        return 6;
    }

    ofs.write(reinterpret_cast<const char*>(&lh), sizeof(lh));
    ofs.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    ofs.close();

    const double rawMB = static_cast<double>(archive.size()) / (1024.0 * 1024.0);
    const double cmpMB = static_cast<double>(sizeof(lh) + compressed.size()) / (1024.0 * 1024.0);
    std::printf("Packed %u files into LZMS payload: %.2f MB -> %.2f MB (%.1f%%)\n",
        ah.fileCount, rawMB, cmpMB, rawMB > 0.0 ? (cmpMB / rawMB * 100.0) : 0.0);
    return 0;
}
