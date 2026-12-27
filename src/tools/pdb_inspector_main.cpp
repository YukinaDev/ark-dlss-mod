#include "core/logger.h"
#include "hooks/ue4_pdb_scanner.h"

#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

int wmain(int argc, wchar_t* argv[]) {
    const std::wstring defaultExe =
        L"D:\\Steam\\steamapps\\common\\ARK\\ShooterGame\\Binaries\\Win64\\ShooterGame.exe";

    const bool dumpTypesMode = (argc >= 2 && std::wcscmp(argv[1], L"--dump-types") == 0);

    if (dumpTypesMode) {
        const std::wstring exePath = (argc >= 3) ? argv[2] : defaultExe;
        const std::wstring outPath = (argc >= 4)
            ? argv[3]
            : (std::filesystem::current_path() / L"ark_dlss_pdb_types.log").wstring();

        ArkDLSS::Log::Init((std::filesystem::current_path() / L"ark_pdb_inspector.log").wstring());

        std::wprintf(L"ARK: Survival Evolved Offline PDB UDT Type Dumper\n");
        std::wprintf(L"Executable : %s\n", exePath.c_str());
        std::wprintf(L"Output Log : %s\n\n", outPath.c_str());

        const bool ok = ArkDLSS::DumpExecutablePdbTypes(exePath, outPath);
        ArkDLSS::Log::Shutdown();

        if (!ok) {
            std::wprintf(L"FAILED or 0 matching UDT types found. Check ark_pdb_inspector.log / %s\n", outPath.c_str());
            return 1;
        }

        std::wprintf(L"SUCCESS! UDT struct layout report saved to: %s\n", outPath.c_str());
        return 0;
    }

    const std::wstring exePath = (argc >= 2) ? argv[1] : defaultExe;
    const std::wstring outPath = (argc >= 3)
        ? argv[2]
        : (std::filesystem::current_path() / L"ark_dlss_pdb_symbols.log").wstring();

    ArkDLSS::Log::Init((std::filesystem::current_path() / L"ark_pdb_inspector.log").wstring());

    std::wprintf(L"ARK: Survival Evolved Offline PDB Symbol Inspector\n");
    std::wprintf(L"Executable : %s\n", exePath.c_str());
    std::wprintf(L"Output Log : %s\n\n", outPath.c_str());

    std::vector<ArkDLSS::PdbSymbolEntry> matches;
    const bool ok = ArkDLSS::ScanExecutablePdb(exePath, outPath, matches);

    ArkDLSS::Log::Shutdown();

    if (!ok) {
        std::wprintf(L"FAILED or 0 matching symbols found. Check ark_pdb_inspector.log.\n");
        return 1;
    }

    std::wprintf(L"SUCCESS! Found %zu matching UE 4.5 rendering symbols.\n", matches.size());
    std::wprintf(L"Report saved to: %s\n", outPath.c_str());
    return 0;
}
