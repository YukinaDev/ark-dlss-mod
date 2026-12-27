#include "hooks/ue4_pdb_scanner.h"
#include "core/logger.h"

#include <Windows.h>
#include <DbgHelp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace ArkDLSS {

namespace {

std::mutex g_dbgHelpMutex;

constexpr const char* kTargetPatterns[] = {
    "FRCPassPostProcessTemporalAA",
    "TemporalAA",
    "PostProcessAA",
    "FPostProcessing",
    "FRCPassPostProcessUpscale",
    "FRCPassPostProcessTonemap",
    "FVelocityRendering",
    "RenderVelocities",
    "FSceneRenderTargets",
    "TemporalJitter",
    "FSceneView::",
    "FViewInfo",
    "FSlateD3D11Renderer",
    "DrawWindows",
    "ScreenPercentage",
    "RenderViewFamily",
};

std::string ToLowerAscii(const std::string& input) {
    std::string out = input;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string WideToUtf8(const std::wstring& wstr) {
    if (wstr.empty()) {
        return {};
    }
    const int sizeNeeded = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (sizeNeeded <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(sizeNeeded), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), out.data(), sizeNeeded, nullptr, nullptr);
    return out;
}

struct EnumContext {
    uint64_t moduleBase = 0;
    std::vector<std::string> lowerPatterns;
    std::vector<PdbSymbolEntry>* matches = nullptr;
    uint64_t totalVisited = 0;
};

BOOL CALLBACK EnumSymbolsCallback(PSYMBOL_INFOW pSymInfo, ULONG /*symbolSize*/, PVOID userContext) {
    auto* ctx = static_cast<EnumContext*>(userContext);
    if (!ctx || !pSymInfo || !pSymInfo->Name) {
        return TRUE;
    }

    ctx->totalVisited++;

    const std::string symName = WideToUtf8(std::wstring(pSymInfo->Name));
    const std::string symLower = ToLowerAscii(symName);

    for (const auto& pattern : ctx->lowerPatterns) {
        if (symLower.find(pattern) != std::string::npos) {
            PdbSymbolEntry entry{};
            entry.name = symName;
            entry.rva = (pSymInfo->Address >= ctx->moduleBase)
                ? (pSymInfo->Address - ctx->moduleBase)
                : pSymInfo->Address;
            entry.size = pSymInfo->Size;
            ctx->matches->push_back(std::move(entry));
            break;
        }
    }

    return TRUE;
}

} // namespace

bool ScanExecutablePdb(
    const std::wstring& exePath,
    const std::wstring& outputLogPath,
    std::vector<PdbSymbolEntry>& outMatches
) {
    std::lock_guard<std::mutex> lock(g_dbgHelpMutex);
    outMatches.clear();

    const std::filesystem::path exeFsPath(exePath);
    if (!std::filesystem::exists(exeFsPath)) {
        Log::Error("PDB Scanner: executable not found: %s", WideToUtf8(exePath).c_str());
        return false;
    }

    const std::wstring searchDir = exeFsPath.parent_path().wstring();

    // Use a synthetic handle so this works identically both in-process (DLL) and offline (CLI tool)
    HANDLE symHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1337BEEFULL));
    constexpr DWORD64 kPreferredBase = 0x140000000ULL;

    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_CASE_INSENSITIVE);

    if (!SymInitializeW(symHandle, searchDir.c_str(), FALSE)) {
        Log::Error("PDB Scanner: SymInitializeW failed (err=%lu)", GetLastError());
        return false;
    }

    const DWORD64 loadedBase = SymLoadModuleExW(
        symHandle,
        nullptr,
        exePath.c_str(),
        nullptr,
        kPreferredBase,
        0,
        nullptr,
        0
    );

    if (loadedBase == 0) {
        Log::Error("PDB Scanner: SymLoadModuleExW failed (err=%lu)", GetLastError());
        SymCleanup(symHandle);
        return false;
    }

    IMAGEHLP_MODULEW64 modInfo{};
    modInfo.SizeOfStruct = sizeof(modInfo);
    if (SymGetModuleInfoW64(symHandle, loadedBase, &modInfo)) {
        Log::Info(
            "PDB Scanner: Loaded %s | SymType=%d | PDB=%s",
            WideToUtf8(exePath).c_str(),
            static_cast<int>(modInfo.SymType),
            WideToUtf8(modInfo.LoadedPdbName).c_str()
        );
    }

    EnumContext ctx{};
    ctx.moduleBase = loadedBase;
    ctx.matches = &outMatches;
    for (const char* pat : kTargetPatterns) {
        ctx.lowerPatterns.push_back(ToLowerAscii(pat));
    }

    const BOOL enumOk = SymEnumSymbolsW(
        symHandle,
        loadedBase,
        L"*",
        EnumSymbolsCallback,
        &ctx
    );

    if (!enumOk) {
        Log::Warn("PDB Scanner: SymEnumSymbolsW returned FALSE (err=%lu)", GetLastError());
    }

    SymUnloadModule64(symHandle, loadedBase);
    SymCleanup(symHandle);

    std::sort(outMatches.begin(), outMatches.end(), [](const PdbSymbolEntry& a, const PdbSymbolEntry& b) {
        if (a.name != b.name) {
            return a.name < b.name;
        }
        return a.rva < b.rva;
    });

    std::ofstream report(outputLogPath, std::ios::out | std::ios::trunc | std::ios::binary);
    if (report.is_open()) {
        report << "# ARK: Survival Evolved UE 4.5 PDB Symbol Report\n";
        report << "# Executable: " << WideToUtf8(exePath) << "\n";
        report << "# Symbols Visited: " << ctx.totalVisited << "\n";
        report << "# Matched Symbols: " << outMatches.size() << "\n";
        report << "# Format: RVA (hex) | Size (bytes) | Symbol Name\n";
        report << "--------------------------------------------------------------------------------\n";

        char lineBuf[128]{};
        for (const auto& entry : outMatches) {
            std::snprintf(lineBuf, sizeof(lineBuf), "0x%08llX | %6u | ",
                static_cast<unsigned long long>(entry.rva), entry.size);
            report << lineBuf << entry.name << "\n";
        }
        report.flush();
        report.close();
    } else {
        Log::Warn("PDB Scanner: failed to write report to %s", WideToUtf8(outputLogPath).c_str());
    }

    Log::Info(
        "PDB Scanner: Visited %llu symbols, matched %zu targets -> %s",
        static_cast<unsigned long long>(ctx.totalVisited),
        outMatches.size(),
        WideToUtf8(outputLogPath).c_str()
    );

    return !outMatches.empty();
}

namespace {

constexpr const wchar_t* kTargetTypes[] = {
    L"FViewMatrices",
    L"FSceneView",
    L"FViewInfo",
    L"FSceneViewState",
    L"FRenderingCompositePassContext",
    L"FRCPassPostProcessAA",
    L"FRCPassPostProcessUpscale",
    L"FRCPassPostProcessTonemap",
    L"FSceneRenderTargets",
    L"FSceneRenderTargetItem",
    L"FPooledRenderTarget",
    L"FD3D11TextureBase",
    L"FD3D11Texture2D",
    L"IConsoleVariable",
    L"TAutoConsoleVariable<float>",
    L"TAutoConsoleVariable<int>",
};

struct FieldEntry {
    DWORD symTag = 0;
    DWORD offset = 0;
    ULONG64 size = 0;
    std::string name;
    std::string typeName;
};

std::string QueryTypeName(HANDLE symHandle, DWORD64 modBase, ULONG typeId) {
    WCHAR* rawName = nullptr;
    if (SymGetTypeInfo(symHandle, modBase, typeId, TI_GET_SYMNAME, &rawName) && rawName) {
        std::string res = WideToUtf8(std::wstring(rawName));
        LocalFree(rawName);
        return res;
    }
    return {};
}

} // namespace

bool DumpExecutablePdbTypes(
    const std::wstring& exePath,
    const std::wstring& outputLogPath
) {
    std::lock_guard<std::mutex> lock(g_dbgHelpMutex);

    const std::filesystem::path exeFsPath(exePath);
    if (!std::filesystem::exists(exeFsPath)) {
        Log::Error("PDB Type Dumper: executable not found: %s", WideToUtf8(exePath).c_str());
        return false;
    }

    const std::wstring searchDir = exeFsPath.parent_path().wstring();
    HANDLE symHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1337CAFEULL));
    constexpr DWORD64 kPreferredBase = 0x140000000ULL;

    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_CASE_INSENSITIVE);

    if (!SymInitializeW(symHandle, searchDir.c_str(), FALSE)) {
        Log::Error("PDB Type Dumper: SymInitializeW failed (err=%lu)", GetLastError());
        return false;
    }

    const DWORD64 loadedBase = SymLoadModuleExW(
        symHandle,
        nullptr,
        exePath.c_str(),
        nullptr,
        kPreferredBase,
        0,
        nullptr,
        0
    );

    if (loadedBase == 0) {
        Log::Error("PDB Type Dumper: SymLoadModuleExW failed (err=%lu)", GetLastError());
        SymCleanup(symHandle);
        return false;
    }

    IMAGEHLP_MODULEW64 modInfo{};
    modInfo.SizeOfStruct = sizeof(modInfo);
    const bool hasModInfo = SymGetModuleInfoW64(symHandle, loadedBase, &modInfo) != FALSE;

    std::ofstream report(outputLogPath, std::ios::out | std::ios::trunc | std::ios::binary);
    report << "# ARK: Survival Evolved UE 4.5 PDB UDT Struct Layout Report\n";
    report << "# Executable: " << WideToUtf8(exePath) << "\n";
    if (hasModInfo) {
        report << "# SymType: " << static_cast<int>(modInfo.SymType) << "\n";
        report << "# LoadedPdbName: " << WideToUtf8(modInfo.LoadedPdbName) << "\n";
    }
    report << "--------------------------------------------------------------------------------\n\n";

    size_t typesFound = 0;

    for (const wchar_t* typeName : kTargetTypes) {
        std::vector<unsigned char> symBuf(sizeof(SYMBOL_INFOW) + (MAX_SYM_NAME * sizeof(wchar_t)), 0);
        auto* symInfo = reinterpret_cast<PSYMBOL_INFOW>(symBuf.data());
        symInfo->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symInfo->MaxNameLen = MAX_SYM_NAME;

        if (!SymGetTypeFromNameW(symHandle, loadedBase, typeName, symInfo)) {
            report << "TYPE " << WideToUtf8(typeName) << " : NOT FOUND (err=" << GetLastError() << ")\n\n";
            continue;
        }

        typesFound++;
        const ULONG rootTypeId = symInfo->TypeIndex;

        ULONG64 typeLength = 0;
        SymGetTypeInfo(symHandle, loadedBase, rootTypeId, TI_GET_LENGTH, &typeLength);

        DWORD childCount = 0;
        SymGetTypeInfo(symHandle, loadedBase, rootTypeId, TI_GET_CHILDRENCOUNT, &childCount);

        report << "TYPE " << WideToUtf8(typeName)
               << " | Size=0x" << std::hex << std::uppercase << typeLength
               << " (" << std::dec << typeLength << " bytes)"
               << " | Children=" << childCount << "\n";

        if (childCount > 0) {
            std::vector<unsigned char> findBuf(
                sizeof(TI_FINDCHILDREN_PARAMS) + (childCount * sizeof(ULONG)), 0);
            auto* findParams = reinterpret_cast<TI_FINDCHILDREN_PARAMS*>(findBuf.data());
            findParams->Count = childCount;
            findParams->Start = 0;

            std::vector<FieldEntry> fields;
            if (SymGetTypeInfo(symHandle, loadedBase, rootTypeId, TI_FINDCHILDREN, findParams)) {
                for (DWORD i = 0; i < childCount; ++i) {
                    const ULONG childId = findParams->ChildId[i];

                    DWORD symTag = 0;
                    if (!SymGetTypeInfo(symHandle, loadedBase, childId, TI_GET_SYMTAG, &symTag)) {
                        continue;
                    }

                    // 3 = SymTagBaseClass, 7 = SymTagData
                    if (symTag != 3 && symTag != 7) {
                        continue;
                    }

                    FieldEntry fe{};
                    fe.symTag = symTag;

                    DWORD offset = 0;
                    if (!SymGetTypeInfo(symHandle, loadedBase, childId, TI_GET_OFFSET, &offset)) {
                        continue; // skip static/const/enum members without instance offset
                    }
                    fe.offset = offset;

                    WCHAR* rawName = nullptr;
                    if (SymGetTypeInfo(symHandle, loadedBase, childId, TI_GET_SYMNAME, &rawName) && rawName) {
                        fe.name = WideToUtf8(std::wstring(rawName));
                        LocalFree(rawName);
                    }

                    DWORD fieldTypeId = 0;
                    if (SymGetTypeInfo(symHandle, loadedBase, childId, TI_GET_TYPEID, &fieldTypeId)) {
                        SymGetTypeInfo(symHandle, loadedBase, fieldTypeId, TI_GET_LENGTH, &fe.size);
                        fe.typeName = QueryTypeName(symHandle, loadedBase, fieldTypeId);
                    }

                    fields.push_back(std::move(fe));
                }
            }

            std::sort(fields.begin(), fields.end(), [](const FieldEntry& a, const FieldEntry& b) {
                if (a.offset != b.offset) {
                    return a.offset < b.offset;
                }
                return a.name < b.name;
            });

            char lineBuf[256]{};
            for (const auto& fe : fields) {
                const char* kind = (fe.symTag == 3) ? "BASE" : "DATA";
                std::snprintf(
                    lineBuf,
                    sizeof(lineBuf),
                    "  +0x%04lX | %s | size=%4llu | ",
                    fe.offset,
                    kind,
                    static_cast<unsigned long long>(fe.size)
                );
                report << lineBuf << fe.name;
                if (!fe.typeName.empty()) {
                    report << " : " << fe.typeName;
                }
                report << "\n";
            }
        }
        report << "\n";
    }

    report.flush();
    report.close();

    SymUnloadModule64(symHandle, loadedBase);
    SymCleanup(symHandle);

    Log::Info(
        "PDB Type Dumper: Found %zu / %zu types -> %s",
        typesFound,
        std::size(kTargetTypes),
        WideToUtf8(outputLogPath).c_str()
    );
    return typesFound > 0;
}

} // namespace ArkDLSS
