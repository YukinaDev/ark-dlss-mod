#pragma once

#include <cstdint>

namespace ArkDLSS {

// Per-frame camera and viewport state extracted directly from UE 4.5 FViewInfo.
struct UE4FrameContext {
    bool valid = false;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;

    // Row-major UE4 matrices (row-vector convention: p' = p * M)
    float projMatrix[16]{};
    float viewMatrix[16]{};
    float translatedViewProj[16]{};
    float invTranslatedViewProj[16]{};
    float prevTranslatedViewProj[16]{};

    // High-precision double-computed reprojection matrices for VelocityCombine & Streamline
    float clipToPrevClip[16]{};
    float prevClipToClip[16]{};

    // Unjittered projection & its inverse for Streamline constants
    float cameraViewToClip[16]{};
    float clipToCameraView[16]{};

    // World-space camera basis
    float cameraPos[3]{};
    float cameraRight[3]{};
    float cameraUp[3]{};
    float cameraFwd[3]{};

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float nearPlane = 10.0f;
    float fovY = 1.0f;
    float aspect = 16.0f / 9.0f;

    bool cameraCut = false;
    uint8_t aaMethod = 0;
    uint64_t frameSequence = 0;
};

namespace UE4Hooks {

bool Install();
void Shutdown();

bool IsInVelocityPass();
bool IsInUpscalePass();
bool IsInTonemapPass();

UE4FrameContext GetLatestFrameContext();

void ApplyScreenPercentage(float percent);
float GetCurrentScreenPercentage();

void EnsureTAAEnabledForDLSS(int upscalerMode);
void RestoreTAAOnShutdown();

uint64_t GetUpscalePassCount();
uint64_t GetVelocityPassCount();

} // namespace UE4Hooks

} // namespace ArkDLSS
