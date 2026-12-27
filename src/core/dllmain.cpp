#include <Windows.h>
#include <MinHook.h>
#include <filesystem>
#include <string>

#include "core/config.h"
#include "core/logger.h"
#include "hooks/dx11_hooks.h"
#include "hooks/ue4_hooks.h"
#include "ui/overlay.h"

extern "C" {
FARPROC g_orig_XInputGetState = nullptr;
FARPROC g_orig_XInputSetState = nullptr;
FARPROC g_orig_XInputGetCapabilities = nullptr;
FARPROC g_orig_XInputEnable = nullptr;
FARPROC g_orig_XInputGetDSoundAudioDeviceGuids = nullptr;
FARPROC g_orig_XInputGetBatteryInformation = nullptr;
FARPROC g_orig_XInputGetKeystroke = nullptr;
FARPROC g_orig_XInputOrdinal100 = nullptr;
FARPROC g_orig_XInputOrdinal101 = nullptr;
FARPROC g_orig_XInputOrdinal102 = nullptr;
FARPROC g_orig_XInputOrdinal103 = nullptr;
}

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realXInputDll = nullptr;
HANDLE g_initThread = nullptr;

bool LoadRealXInputDll() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }

    std::wstring dllPath(sysDir, len);
    dllPath += L"\\XINPUT1_3.dll";

    g_realXInputDll = LoadLibraryW(dllPath.c_str());
    if (!g_realXInputDll) {
        return false;
    }

    g_orig_XInputGetState = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(2));
    g_orig_XInputSetState = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(3));
    g_orig_XInputGetCapabilities = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(4));
    g_orig_XInputEnable = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(5));
    g_orig_XInputGetDSoundAudioDeviceGuids = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(6));
    g_orig_XInputGetBatteryInformation = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(7));
    g_orig_XInputGetKeystroke = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(8));
    g_orig_XInputOrdinal100 = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(100));
    g_orig_XInputOrdinal101 = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(101));
    g_orig_XInputOrdinal102 = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(102));
    g_orig_XInputOrdinal103 = GetProcAddress(g_realXInputDll, MAKEINTRESOURCEA(103));

    return (g_orig_XInputGetState != nullptr && g_orig_XInputSetState != nullptr);
}

std::wstring GetModuleDirectory(HMODULE module) {
    wchar_t buffer[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(module, buffer, MAX_PATH);
    if (len == 0) {
        return L".";
    }
    std::filesystem::path p(std::wstring(buffer, len));
    return p.parent_path().wstring();
}

DWORD WINAPI InitThread(LPVOID /*param*/) {
    const std::wstring modDir = GetModuleDirectory(g_selfModule);
    const std::wstring logPath = (std::filesystem::path(modDir) / L"ark_dlss.log").wstring();
    const std::wstring iniPath = (std::filesystem::path(modDir) / L"ark_dlss.ini").wstring();

    ArkDLSS::Log::Init(logPath);
    ArkDLSS::Log::Info("=========================================================");
    ArkDLSS::Log::Info("ARK: Survival Evolved DLSS 4.5 + FG Mod (Stage %d)", ARK_DLSS_STAGE);
    ArkDLSS::Log::Info("Proxy xinput1_3.dll loaded successfully.");
    ArkDLSS::Log::Info("=========================================================");

    ArkDLSS::Config::Load(iniPath);

    // Check host executable name (only attach hooks to ShooterGame.exe)
    wchar_t hostPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, hostPath, MAX_PATH);
    const std::wstring hostName = std::filesystem::path(hostPath).filename().wstring();
    if (_wcsicmp(hostName.c_str(), L"ShooterGame.exe") != 0) {
        ArkDLSS::Log::Warn("Host process is not ShooterGame.exe; skipping DX11 hook install.");
        return 0;
    }

    if (!ArkDLSS::Config::Get().enableMod) {
        ArkDLSS::Log::Info("Mod disabled via ark_dlss.ini (EnableMod=0).");
        return 0;
    }

    const MH_STATUS mhStatus = MH_Initialize();
    if (mhStatus != MH_OK) {
        ArkDLSS::Log::Error("MH_Initialize failed: %d", static_cast<int>(mhStatus));
        return 1;
    }

    if (!ArkDLSS::DX11Hooks::Install()) {
        ArkDLSS::Log::Error("Failed to install DX11 hooks.");
        return 1;
    }

    if (!ArkDLSS::UE4Hooks::Install()) {
        ArkDLSS::Log::Error("Failed to install UE 4.5 engine hooks.");
        return 1;
    }

    ArkDLSS::Log::Info("Stage %d initialization complete. Press F9 in-game to toggle menu.", ARK_DLSS_STAGE);
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        if (!LoadRealXInputDll()) {
            return FALSE;
        }
        g_initThread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        break;

    case DLL_PROCESS_DETACH:
        if (g_initThread) {
            if (lpReserved == nullptr) {
                // Only wait during dynamic FreeLibrary; never wait during process termination
                WaitForSingleObject(g_initThread, 2000);
            }
            CloseHandle(g_initThread);
            g_initThread = nullptr;
        }
        ArkDLSS::UE4Hooks::Shutdown();
        ArkDLSS::DX11Hooks::Shutdown();
        ArkDLSS::Overlay::Shutdown();
        MH_Uninitialize();
        ArkDLSS::Log::Info("ARK DLSS Mod shutting down.");
        ArkDLSS::Log::Shutdown();
        if (g_realXInputDll) {
            FreeLibrary(g_realXInputDll);
            g_realXInputDll = nullptr;
        }
        break;

    default:
        break;
    }
    return TRUE;
}
