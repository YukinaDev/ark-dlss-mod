#pragma once

#include "upscaler/sl_dx12_backend.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <cstdint>

namespace ArkDLSS::Interop {

// Stage 2-3: Owns the companion ID3D12Device, CommandQueue, 3-buffer Flip-Discard DX12 SwapChain3,
// and unified Streamline DX12 backend (DLSS 4.5 SR + RTX 50 Multi-FG + Reflex).
class DX12Companion {
public:
    static constexpr uint32_t kBufferCount = 3;

    ~DX12Companion() { Shutdown(); }

    bool Initialize(IDXGIAdapter* adapter, HWND hwnd, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void Shutdown();
    bool Resize(uint32_t width, uint32_t height, DXGI_FORMAT format);
    void WaitForGpuIdle();

    bool ExecuteSR(
        const FrameInputs& inputs,
        ID3D12Resource* colorIn,
        ID3D12Resource* colorOut,
        ID3D12Resource* depth,
        ID3D12Resource* mvec,
        ID3D12Fence* sharedFence,
        uint64_t waitDx11Val,
        uint64_t signalDx12Val,
        UpscalerMode mode,
        DLSSPreset preset
    );

    HRESULT CopyAndPresent(
        ID3D12Resource* srcSharedTex,
        ID3D12Fence* sharedFence,
        uint64_t waitDx11Value,
        uint64_t signalDx12Value,
        UINT syncInterval,
        UINT flags,
        bool wantFG,
        int fgMultiplier,
        uint32_t renderW,
        uint32_t renderH,
        ID3D12Resource* hudlessTex,
        ID3D12Resource* depthTex,
        ID3D12Resource* mvecTex,
        bool hasGameFrame
    );

    bool IsInitialized() const { return m_initialized; }
    bool IsTearingSupported() const { return m_tearingSupported; }
    ID3D12Device* GetDevice() const { return m_device; }
    ID3D12CommandQueue* GetCommandQueue() const { return m_commandQueue; }
    IDXGISwapChain3* GetSwapChain() const { return m_swapChain; }
    SLDX12Backend& GetSLBackend() { return m_slBackend; }
    const SLDX12Backend& GetSLBackend() const { return m_slBackend; }
    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }
    DXGI_FORMAT GetFormat() const { return m_format; }

private:
    void ReleaseBackBuffers();
    bool AcquireBackBuffers();

    ID3D12Device* m_device = nullptr;
    ID3D12CommandQueue* m_commandQueue = nullptr;
    IDXGIFactory4* m_factory = nullptr;
    IDXGISwapChain3* m_swapChain = nullptr;

    ID3D12Resource* m_backBuffers[kBufferCount]{};
    ID3D12CommandAllocator* m_allocators[kBufferCount]{};
    ID3D12GraphicsCommandList* m_cmdList = nullptr;

    // Dedicated command allocator/list for DLSS 4.5 SR evaluation
    ID3D12CommandAllocator* m_srAllocator = nullptr;
    ID3D12GraphicsCommandList* m_srCmdList = nullptr;
    uint64_t m_srFenceVal = 0;

    ID3D12Fence* m_internalFence = nullptr;
    HANDLE m_fenceEvent = nullptr;
    uint64_t m_internalFenceVal = 0;
    uint64_t m_slotFenceValues[kBufferCount]{};

    SLDX12Backend m_slBackend;

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    bool m_tearingSupported = false;
    bool m_initialized = false;
};

} // namespace ArkDLSS::Interop
