#pragma once

#include "upscaler/backend_interface.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ArkDLSS {

// Stage 1B: NVIDIA Streamline v2.14.16 DX11 backend (DLSS 4.5 Preset K/L/M + Reflex/PCL).
// Loads ark_dlss_sl\sl.interposer.dll dynamically so the game always boots safely even without plugins.
class SLDX11Backend final : public IFrameBackend {
public:
    const char* GetName() const override { return "Streamline 2.14.16 DX11 (DLSS 4.5 + Reflex)"; }
    BackendCapabilities GetCapabilities() const override;

    bool Initialize(void* nativeDevice, void* nativeSwapChain) override;
    void Shutdown() override;
    bool Resize(uint32_t displayWidth, uint32_t displayHeight) override;

    bool EvaluateSR(const FrameInputs& inputs, UpscalerMode mode, DLSSPreset preset) override;
    bool EvaluateFG(const FrameInputs& inputs, int multiplier) override;
    void SetReflexMarker(ReflexMarker marker, uint64_t frameId) override;

    // Stage 1 helpers
    float GetOptimalScreenPercentage(UpscalerMode mode, uint32_t displayWidth, uint32_t displayHeight);
    void UpdateReflex(int reflexMode, int fpsCap);
    void ReflexSleep();
    bool PresentViaStreamline(UINT syncInterval, UINT flags, HRESULT& outHr);

    void SetAllowSwapChainUpgrade(bool allow) { m_allowSwapChainUpgrade = allow; }
    bool IsInitialized() const { return m_initialized; }
    bool IsDLSSSupported() const { return m_dlssSupported; }
    bool IsReflexSupported() const { return m_reflexSupported; }
    std::string GetStatusString() const;

private:
    bool EnsureStagingTextures(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH, DXGI_FORMAT srcFmt, DXGI_FORMAT dstFmt);
    void ReleaseStagingTextures();
    bool EnsureBlitPipeline();
    void ReleaseBlitPipeline();
    void ReleaseBlitViewCaches();
    ID3D11ShaderResourceView* GetOrCreateSrcSRV(ID3D11Texture2D* src, DXGI_FORMAT fmt);
    ID3D11RenderTargetView* GetOrCreateDstRTV(ID3D11Texture2D* dst, DXGI_FORMAT fmt);
    void BlitCached(
        ID3D11DeviceContext* ctx,
        ID3D11ShaderResourceView* srcSRV,
        ID3D11RenderTargetView* dstRTV,
        uint32_t srcW, uint32_t srcH,
        uint32_t w, uint32_t h
    );

    HMODULE m_slModule = nullptr;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    IDXGISwapChain* m_nativeSwapChain = nullptr;
    IDXGISwapChain* m_slProxySwapChain = nullptr;

    // Staging textures (guaranteed typed, non-TYPELESS, UAV-capable output for Streamline DLSS)
    ID3D11Texture2D* m_inputColorTex = nullptr;
    ID3D11RenderTargetView* m_inputColorRTV = nullptr;
    ID3D11Texture2D* m_outputColorTex = nullptr;
    ID3D11ShaderResourceView* m_outputColorSRV = nullptr;
    ID3D11Texture2D* m_depthCopyTex = nullptr;
    uint32_t m_inW = 0, m_inH = 0;
    uint32_t m_outW = 0, m_outH = 0;
    DXGI_FORMAT m_inFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_outFmt = DXGI_FORMAT_UNKNOWN;

    // Cross-format blit fallback (e.g., B8G8R8A8_UNORM -> R10G10B10A2_UNORM)
    ID3D11VertexShader* m_blitVS = nullptr;
    ID3D11PixelShader* m_blitPS = nullptr;
    ID3D11SamplerState* m_linearSampler = nullptr;
    float m_lastBlitUVX = -1.0f;
    float m_lastBlitUVY = -1.0f;
    std::vector<std::pair<ID3D11Texture2D*, ID3D11ShaderResourceView*>> m_srcSRVCache;
    std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> m_dstRTVCache;

    bool m_allowSwapChainUpgrade = true;
    bool m_initialized = false;
    bool m_slInited = false;
    bool m_dlssSupported = false;
    bool m_reflexSupported = false;
    bool m_pclSupported = false;
    int m_lastReflexMode = -1;
    int m_lastReflexFpsCap = -1;
    int m_cachedSPMode = -1;
    uint32_t m_cachedSPDisplayW = 0;
    uint32_t m_cachedSPDisplayH = 0;
    float m_cachedSPValue = 66.7f;
    int m_lastSLMode = -1;
    int m_lastSLPreset = -1;
    uint32_t m_lastSLOutW = 0;
    uint32_t m_lastSLOutH = 0;
    uint32_t m_frameCounter = 0;
    bool m_forceDefaultPresetFallback = false;
    int m_fallbackMode = -1;
    int m_fallbackRequestedPreset = -1;
    int m_lastEvalFailMode = -1;
    int m_lastEvalFailPreset = -1;
    std::string m_status = "Not initialized";
};

} // namespace ArkDLSS
