#pragma once

#include "upscaler/backend_interface.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace ArkDLSS {

// Stage 3: Unified NVIDIA Streamline v2.14.16 DX12 backend running on the Companion DX12 Device.
// Hosts DLSS 4.5 Super Resolution (Preset M/L/K), DLSS-G Multi-FG (2x/3x/4x on RTX 50), and Reflex/PCL.
class SLDX12Backend final : public IFrameBackend {
public:
    const char* GetName() const override { return "Streamline 2.14.16 DX12 (DLSS 4.5 + Multi-FG + Reflex)"; }
    BackendCapabilities GetCapabilities() const override;

    // IFrameBackend interface (Stage 3 uses InitializePreSwapChain + EvaluateSRDX12 directly)
    bool Initialize(void* nativeDevice, void* nativeSwapChain) override;
    void Shutdown() override;
    bool Resize(uint32_t displayWidth, uint32_t displayHeight) override;
    bool EvaluateSR(const FrameInputs& inputs, UpscalerMode mode, DLSSPreset preset) override;
    bool EvaluateFG(const FrameInputs& inputs, int multiplier) override;
    void SetReflexMarker(ReflexMarker marker, uint64_t frameId) override;

    // Must be called BEFORE CreateSwapChainForHwnd so ioFactory & ioQueue are upgraded to Streamline proxies.
    bool InitializePreSwapChain(
        IDXGIAdapter* adapter,
        ID3D12Device* nativeDevice,
        IDXGIFactory4*& ioFactory,
        ID3D12CommandQueue*& ioQueue
    );

    void BeginNewFrame();

    bool EvaluateSRDX12(
        ID3D12GraphicsCommandList* cmdList,
        const FrameInputs& inputs,
        ID3D12Resource* colorIn,
        ID3D12Resource* colorOut,
        ID3D12Resource* depth,
        ID3D12Resource* mvec,
        UpscalerMode mode,
        DLSSPreset preset
    );

    void PreparePresentFG(
        bool wantFG,
        int fgMultiplier,
        uint32_t displayW,
        uint32_t displayH,
        uint32_t renderW,
        uint32_t renderH,
        DXGI_FORMAT backBufferFmt,
        ID3D12Resource* hudlessTex,
        ID3D12Resource* depthTex,
        ID3D12Resource* mvecTex,
        bool hasGameFrame
    );

    void OnPostPresent();
    void OnBeforeResize();
    void OnRenderResolutionChanging();

    float GetOptimalScreenPercentage(UpscalerMode mode, uint32_t displayW, uint32_t displayH);
    void UpdateReflex(int reflexMode, int fpsCap);

    bool IsInitialized() const { return m_initialized.load(std::memory_order_acquire); }
    bool IsDLSSSupported() const { return m_dlssSupported.load(std::memory_order_acquire); }
    bool IsDLSSGSupported() const { return m_dlssgSupported.load(std::memory_order_acquire); }
    bool IsReflexSupported() const { return m_reflexSupported.load(std::memory_order_acquire); }
    bool IsFGActive() const { return m_fgActive.load(std::memory_order_acquire); }
    bool IsFGVsyncSupported() const { return m_fgVsyncSupported.load(std::memory_order_acquire); }
    int GetMaxFGMultiplier() const { return static_cast<int>(m_maxFramesToGenerate.load(std::memory_order_acquire)) + 1; }
    float GetOutputFps() const { return m_outputFps.load(std::memory_order_acquire); }

    std::string GetStatusString() const;
    std::string GetFGStatusString() const;

private:
    void SetStatus(const std::string& msg);
    void SetFGStatus(const std::string& msg);

    HMODULE m_slModule = nullptr;
    ID3D12Device* m_nativeDevice = nullptr;

    std::atomic<bool> m_initialized{ false };
    bool m_slInited = false;
    std::atomic<bool> m_dlssSupported{ false };
    std::atomic<bool> m_dlssgSupported{ false };
    std::atomic<bool> m_reflexSupported{ false };
    bool m_pclSupported = false;

    std::atomic<bool> m_fgActive{ false };
    std::atomic<bool> m_fgVsyncSupported{ false };
    std::atomic<uint32_t> m_maxFramesToGenerate{ 3 }; // Updated dynamically by slDLSSGGetState (3 => up to 4x)
    uint32_t m_lastFGStatus = 0;
    uint32_t m_estimatedFGVramMB = 0;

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

    bool m_lastFGOptActive = false;
    uint32_t m_lastFGNumGen = 0;
    uint32_t m_lastFGDisplayW = 0;
    uint32_t m_lastFGDisplayH = 0;
    uint32_t m_lastFGRenderW = 0;
    uint32_t m_lastFGRenderH = 0;
    DXGI_FORMAT m_lastFGFmt = DXGI_FORMAT_UNKNOWN;
    bool m_fgOptsInitialized = false;

    uint32_t m_forceResetFrames = 0;
    uint32_t m_fgCooldownFrames = 0;
    HANDLE m_fgFenceEvent = nullptr;
    bool m_forceDefaultPresetFallback = false;
    int m_fallbackMode = -1;
    int m_fallbackRequestedPreset = -1;
    int m_lastEvalFailMode = -1;
    int m_lastEvalFailPreset = -1;

    uint32_t m_frameCounter = 0;
    bool m_simStartSent = false;

    uint32_t m_presentedAccum = 0;
    ULONGLONG m_lastFpsTick = 0;
    std::atomic<float> m_outputFps{ 0.0f };

    mutable std::mutex m_statusMutex;
    std::string m_status = "Not initialized";
    std::string m_fgStatus = "Idle";
};

} // namespace ArkDLSS
