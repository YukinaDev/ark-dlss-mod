#pragma once

#include "interop/dx12_companion.h"
#include "interop/shared_surface.h"
#include "pipeline/frame_inputs.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ArkDLSS::Interop {

// Stage 2-3: COM IDXGISwapChain proxy handed to UE 4.5 DX11 so the game renders into zero-copy
// DX12-owned shared textures and presents through a 3-buffer DX12 Flip-Discard SwapChain3 wrapped
// by Streamline DX12 (DLSS 4.5 SR + RTX 50 Multi-FG 2x/3x/4x + Reflex).
class FakeSwapChain final : public IDXGISwapChain {
public:
    static FakeSwapChain* Create(
        IDXGIFactory* parentFactory,
        ID3D11Device* dx11Device,
        const DXGI_SWAP_CHAIN_DESC* desc
    );

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(
        UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    // Stage 3: Evaluates DLSS 4.5 SR on the companion DX12 device using zero-copy shared textures.
    // The upscaled R8G8B8A8_UNORM result stays in m_sharedColorOut as the HUDless buffer for DLSS-G!
    bool EvaluateBridgedSR(
        ID3D11DeviceContext* ctx,
        const FrameInputs& inputs,
        UpscalerMode mode,
        DLSSPreset preset
    );

    // Telemetry & accessors
    std::string GetStatusSummary() const;
    DX12Companion& GetCompanion() { return m_companion; }
    SharedSurface& GetSharedSurface() { return m_sharedSurface; }
    ID3D11Texture2D* GetBackBufferTexture() const { return m_sharedSurface.GetDX11Texture(); }

private:
    FakeSwapChain() = default;
    ~FakeSwapChain();

    bool EnsureSRSharedSurfaces(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH);
    void DestroySRSharedSurfaces();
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

    std::atomic<ULONG> m_refCount{ 1 };
    IDXGIFactory* m_parentFactory = nullptr;
    ID3D11Device* m_dx11Device = nullptr;
    ID3D11Device5* m_dx11Device5 = nullptr;
    ID3D11DeviceContext4* m_dx11Context4 = nullptr;

    DX12Companion m_companion;
    SharedSurface m_sharedSurface;

    // Zero-copy SR + FG shared surfaces (created on DX12, opened on DX11)
    SharedSurface m_sharedColorIn;
    SharedSurface m_sharedColorOut; // Also serves as DLSS-G kBufferTypeHUDLessColor!
    SharedSurface m_sharedDepth;
    SharedSurface m_sharedMVec;
    ID3D11RenderTargetView* m_sharedColorInRTV = nullptr;
    ID3D11ShaderResourceView* m_sharedColorOutSRV = nullptr;

    // Cached DX11 blit pipeline for UE4 <-> R8G8B8A8_UNORM shared textures
    ID3D11VertexShader* m_blitVS = nullptr;
    ID3D11PixelShader* m_blitPS = nullptr;
    ID3D11SamplerState* m_linearSampler = nullptr;
    ID3D11Buffer* m_blitCB = nullptr;
    float m_lastBlitUVX = -1.0f;
    float m_lastBlitUVY = -1.0f;
    std::vector<std::pair<ID3D11Texture2D*, ID3D11ShaderResourceView*>> m_srcSRVCache;
    std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> m_dstRTVCache;

    bool m_srEvaluatedThisFrame = false;
    bool m_srAllocFailedOnce = false;
    uint32_t m_lastRenderW = 0;
    uint32_t m_lastRenderH = 0;

    DXGI_SWAP_CHAIN_DESC m_desc{};
    bool m_fakeFullscreen = false;

    LARGE_INTEGER m_qpcFreq{};
    std::atomic<float> m_bridgeSyncMs{ 0.0f };
};

} // namespace ArkDLSS::Interop
