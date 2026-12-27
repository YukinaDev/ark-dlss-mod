#pragma once

#include <Windows.h>
#include <string>

namespace ArkDLSS {

struct ModConfig {
    bool enableMod = true;

    // Stage 1: DLSS 4.5 Super Resolution (DX11)
    bool enableDLSS = true;
    bool bypassUE4TAA = true;

    // 0 = DLAA, 1 = Quality, 2 = Balanced, 3 = Performance, 4 = UltraPerf
    int upscalerMode = 1;

    // 0 = Default, 1 = PresetM (DLSS 4.5), 2 = PresetL (DLSS 4.5), 3 = PresetK (DLSS 4)
    int dlssPreset = 0;

    // 0 = Off, 1 = On (Low Latency), 2 = On + Boost
    int reflexMode = 1;
    bool enableReflex = true;
    int reflexFpsCap = 0; // 0 = Off/Uncapped, range 0..360

    // Stage 1A Debug Visualizer: 0 = Off, 1 = Depth, 2 = DynamicVelocity, 3 = FullMotionVecs
    int debugVisualizer = 0;

    // Live calibration toggles for UE4.5 -> DLSS sign conventions
    bool invertMVX = false;
    bool invertMVY = false;
    bool invertJitterX = false;
    bool invertJitterY = false;

    // Stage 2: Zero-Copy DX11 -> DX12 SwapChain Interop Bridge (restart required)
    bool enableDX12Bridge = true;

    // Stage 3: DLSS Frame Generation / Multi-FG (RTX 50)
    bool enableFG = false;
    int fgMultiplier = 2; // 2x, 3x, 4x

    int toggleMenuKey = VK_F9;
    bool debugShowVisualizer = false;
};

namespace Config {

ModConfig& Get();
bool Load(const std::wstring& iniPath);
bool Save(const std::wstring& iniPath);
std::wstring GetIniPath();

} // namespace Config

} // namespace ArkDLSS
