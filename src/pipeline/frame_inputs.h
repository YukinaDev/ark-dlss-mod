#pragma once

#include <d3d11.h>
#include <cstdint>

namespace ArkDLSS {

// Canonical per-frame inputs extracted from ARK: Survival Evolved (UE 4.5 DX11).
// Shared cleanly across Stage 1B (SL DX11 SR) and Stage 3 (SL DX12 SR + DLSS-G).
struct FrameInputs {
    ID3D11Texture2D* colorIn = nullptr;         // SceneColor before Upscale / after Tonemap (DLAA)
    ID3D11Texture2D* colorOut = nullptr;        // Upscaled native resolution output
    ID3D11Texture2D* depth = nullptr;           // SceneDepth (UE4 Reversed-Z, R32G8X24_TYPELESS)
    ID3D11Texture2D* fullMotionVecs = nullptr;  // Combined Camera + Dynamic MV (R16G16_FLOAT)
    ID3D11Texture2D* hudlessColor = nullptr;    // Post-tonemap color before Slate UI (Stage 3 FG)

    float jitterX = 0.0f;                       // Sub-pixel jitter in pixels
    float jitterY = 0.0f;

    // Row-major matrices for Streamline Constants
    float cameraViewToClip[16]{};               // Unjittered projection
    float clipToCameraView[16]{};               // Inverse unjittered projection
    float clipToPrevClip[16]{};
    float prevClipToClip[16]{};

    float cameraPos[3]{};
    float cameraRight[3]{};
    float cameraUp[3]{};
    float cameraFwd[3]{};
    float nearPlane = 10.0f;
    float fovY = 1.0f;
    float aspect = 16.0f / 9.0f;

    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;

    bool cameraReset = false;
};

} // namespace ArkDLSS
