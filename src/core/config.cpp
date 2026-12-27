#include "core/config.h"
#include "core/logger.h"

#include <algorithm>
#include <string>

namespace ArkDLSS::Config {

namespace {
ModConfig g_config;
std::wstring g_iniPath;

constexpr const wchar_t* kSectionGeneral = L"General";
constexpr const wchar_t* kSectionDLSS = L"DLSS";
constexpr const wchar_t* kSectionInterop = L"Interop";
constexpr const wchar_t* kSectionFG = L"FrameGeneration";
constexpr const wchar_t* kSectionDebug = L"Debug";

bool ReadBool(const wchar_t* section, const wchar_t* key, bool defaultVal, const std::wstring& path) {
    return GetPrivateProfileIntW(section, key, defaultVal ? 1 : 0, path.c_str()) != 0;
}

int ReadInt(const wchar_t* section, const wchar_t* key, int defaultVal, const std::wstring& path) {
    return static_cast<int>(GetPrivateProfileIntW(section, key, defaultVal, path.c_str()));
}

bool WriteInt(const wchar_t* section, const wchar_t* key, int value, const std::wstring& path) {
    const std::wstring str = std::to_wstring(value);
    return WritePrivateProfileStringW(section, key, str.c_str(), path.c_str()) != FALSE;
}
} // namespace

ModConfig& Get() {
    return g_config;
}

bool Load(const std::wstring& iniPath) {
    g_iniPath = iniPath;

    const DWORD attrs = GetFileAttributesW(iniPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        Log::Info("Config file not found; creating default ark_dlss.ini");
        return Save(iniPath);
    }

    g_config.enableMod = ReadBool(kSectionGeneral, L"EnableMod", g_config.enableMod, iniPath);
    g_config.toggleMenuKey = ReadInt(kSectionGeneral, L"ToggleMenuKey", g_config.toggleMenuKey, iniPath);

    g_config.enableDLSS = ReadBool(kSectionDLSS, L"EnableDLSS", g_config.enableDLSS, iniPath);
    g_config.bypassUE4TAA = ReadBool(kSectionDLSS, L"BypassUE4TAA", g_config.bypassUE4TAA, iniPath);
    g_config.upscalerMode = std::clamp(
        ReadInt(kSectionDLSS, L"UpscalerMode", g_config.upscalerMode, iniPath), 0, 4);
    g_config.dlssPreset = std::clamp(
        ReadInt(kSectionDLSS, L"DLSSPreset", g_config.dlssPreset, iniPath), 0, 3);
    g_config.enableReflex = ReadBool(kSectionDLSS, L"EnableReflex", g_config.enableReflex, iniPath);
    g_config.reflexMode = std::clamp(
        ReadInt(kSectionDLSS, L"ReflexMode", g_config.enableReflex ? 1 : 0, iniPath), 0, 2);
    g_config.enableReflex = (g_config.reflexMode > 0);
    g_config.reflexFpsCap = std::clamp(
        ReadInt(kSectionDLSS, L"ReflexFpsCap", g_config.reflexFpsCap, iniPath), 0, 360);

    g_config.enableDX12Bridge = ReadBool(kSectionInterop, L"EnableDX12Bridge", g_config.enableDX12Bridge, iniPath);

    g_config.enableFG = ReadBool(kSectionFG, L"EnableFG", g_config.enableFG, iniPath);
    g_config.fgMultiplier = std::clamp(
        ReadInt(kSectionFG, L"FGMultiplier", g_config.fgMultiplier, iniPath), 2, 6);

    g_config.debugVisualizer = std::clamp(
        ReadInt(kSectionDebug, L"DebugVisualizer", g_config.debugVisualizer, iniPath), 0, 3);
    g_config.debugShowVisualizer = (g_config.debugVisualizer != 0);
    g_config.invertMVX = ReadBool(kSectionDebug, L"InvertMVX", g_config.invertMVX, iniPath);
    g_config.invertMVY = ReadBool(kSectionDebug, L"InvertMVY", g_config.invertMVY, iniPath);
    g_config.invertJitterX = ReadBool(kSectionDebug, L"InvertJitterX", g_config.invertJitterX, iniPath);
    g_config.invertJitterY = ReadBool(kSectionDebug, L"InvertJitterY", g_config.invertJitterY, iniPath);

    Log::Info(
        "Config loaded: enableMod=%d dlss=%d bypassTAA=%d mode=%d preset=%d reflex=%d reflexCap=%d bridge=%d dbg=%d invMV=(%d,%d) invJit=(%d,%d)",
        g_config.enableMod ? 1 : 0,
        g_config.enableDLSS ? 1 : 0,
        g_config.bypassUE4TAA ? 1 : 0,
        g_config.upscalerMode,
        g_config.dlssPreset,
        g_config.reflexMode,
        g_config.reflexFpsCap,
        g_config.enableDX12Bridge ? 1 : 0,
        g_config.debugVisualizer,
        g_config.invertMVX ? 1 : 0,
        g_config.invertMVY ? 1 : 0,
        g_config.invertJitterX ? 1 : 0,
        g_config.invertJitterY ? 1 : 0
    );
    return true;
}

bool Save(const std::wstring& iniPath) {
    g_iniPath = iniPath;
    bool ok = true;
    ok &= WriteInt(kSectionGeneral, L"EnableMod", g_config.enableMod ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionGeneral, L"ToggleMenuKey", g_config.toggleMenuKey, iniPath);

    g_config.enableReflex = (g_config.reflexMode > 0);
    ok &= WriteInt(kSectionDLSS, L"EnableDLSS", g_config.enableDLSS ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDLSS, L"BypassUE4TAA", g_config.bypassUE4TAA ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDLSS, L"UpscalerMode", g_config.upscalerMode, iniPath);
    ok &= WriteInt(kSectionDLSS, L"DLSSPreset", g_config.dlssPreset, iniPath);
    ok &= WriteInt(kSectionDLSS, L"EnableReflex", g_config.enableReflex ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDLSS, L"ReflexMode", g_config.reflexMode, iniPath);
    ok &= WriteInt(kSectionDLSS, L"ReflexFpsCap", g_config.reflexFpsCap, iniPath);

    ok &= WriteInt(kSectionInterop, L"EnableDX12Bridge", g_config.enableDX12Bridge ? 1 : 0, iniPath);

    ok &= WriteInt(kSectionFG, L"EnableFG", g_config.enableFG ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionFG, L"FGMultiplier", g_config.fgMultiplier, iniPath);

    g_config.debugShowVisualizer = (g_config.debugVisualizer != 0);
    ok &= WriteInt(kSectionDebug, L"ShowVisualizer", g_config.debugShowVisualizer ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDebug, L"DebugVisualizer", g_config.debugVisualizer, iniPath);
    ok &= WriteInt(kSectionDebug, L"InvertMVX", g_config.invertMVX ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDebug, L"InvertMVY", g_config.invertMVY ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDebug, L"InvertJitterX", g_config.invertJitterX ? 1 : 0, iniPath);
    ok &= WriteInt(kSectionDebug, L"InvertJitterY", g_config.invertJitterY ? 1 : 0, iniPath);

    if (ok) {
        Log::Info("Config saved successfully.");
    } else {
        Log::Warn("Failed to save one or more config keys.");
    }
    return ok;
}

std::wstring GetIniPath() {
    return g_iniPath;
}

} // namespace ArkDLSS::Config
