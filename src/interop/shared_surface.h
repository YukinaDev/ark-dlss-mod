#pragma once

#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>

namespace ArkDLSS::Interop {

// Stage 2: Zero-copy GPU texture + fence bridge between ID3D12Device and ID3D11Device5.
// Both the texture (D3D12_HEAP_FLAG_SHARED) and fence (D3D12_FENCE_FLAG_SHARED) are created
// on DX12 and opened on DX11 via NT Shared Handles (no D3D11on12, no CPU stalls).
class SharedSurface {
public:
    ~SharedSurface() { DestroyAll(); }

    bool CreateFence(ID3D11Device5* dx11Device5, ID3D12Device* dx12Device);
    bool CreateTexture(
        ID3D11Device5* dx11Device5,
        ID3D12Device* dx12Device,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT format,
        D3D12_RESOURCE_FLAGS resourceFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS
    );

    void DestroyTexture();
    void DestroyAll();

    uint64_t NextFenceValue() { return ++m_fenceValue; }

    ID3D11Texture2D* GetDX11Texture() const { return m_dx11Tex; }
    ID3D12Resource* GetDX12Resource() const { return m_dx12Tex; }
    ID3D11Fence* GetDX11Fence() const { return m_dx11Fence; }
    ID3D12Fence* GetDX12Fence() const { return m_dx12Fence; }

    HANDLE GetSharedTextureHandle() const { return m_sharedTextureHandle; }
    HANDLE GetSharedFenceHandle() const { return m_sharedFenceHandle; }

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }
    DXGI_FORMAT GetFormat() const { return m_format; }

private:
    ID3D12Resource* m_dx12Tex = nullptr;
    ID3D11Texture2D* m_dx11Tex = nullptr;
    HANDLE m_sharedTextureHandle = nullptr;

    ID3D12Fence* m_dx12Fence = nullptr;
    ID3D11Fence* m_dx11Fence = nullptr;
    HANDLE m_sharedFenceHandle = nullptr;
    uint64_t m_fenceValue = 0;

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
};

} // namespace ArkDLSS::Interop
