#include "interop/shared_surface.h"
#include "core/logger.h"

namespace ArkDLSS::Interop {

bool SharedSurface::CreateFence(ID3D11Device5* dx11Device5, ID3D12Device* dx12Device) {
    if (!dx11Device5 || !dx12Device) {
        return false;
    }

    if (m_dx12Fence && m_dx11Fence) {
        return true;
    }

    HRESULT hr = dx12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_dx12Fence));
    if (FAILED(hr) || !m_dx12Fence) {
        Log::Error("SharedSurface: DX12 CreateFence(SHARED) failed (hr=0x%08lX).", hr);
        DestroyAll();
        return false;
    }

    hr = dx12Device->CreateSharedHandle(m_dx12Fence, nullptr, GENERIC_ALL, nullptr, &m_sharedFenceHandle);
    if (FAILED(hr) || !m_sharedFenceHandle) {
        Log::Error("SharedSurface: DX12 CreateSharedHandle(Fence) failed (hr=0x%08lX).", hr);
        DestroyAll();
        return false;
    }

    hr = dx11Device5->OpenSharedFence(m_sharedFenceHandle, IID_PPV_ARGS(&m_dx11Fence));
    if (FAILED(hr) || !m_dx11Fence) {
        Log::Error("SharedSurface: DX11 OpenSharedFence failed (hr=0x%08lX).", hr);
        DestroyAll();
        return false;
    }

    m_fenceValue = 0;
    Log::Info("SharedSurface: Created shared DX12<->DX11 GPU fence successfully.");
    return true;
}

bool SharedSurface::CreateTexture(
    ID3D11Device5* dx11Device5,
    ID3D12Device* dx12Device,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    D3D12_RESOURCE_FLAGS resourceFlags
) {
    if (!dx11Device5 || !dx12Device || width == 0 || height == 0) {
        return false;
    }

    DestroyTexture();

    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = resourceFlags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    HRESULT hr = dx12Device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_SHARED,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&m_dx12Tex)
    );
    if (FAILED(hr) || !m_dx12Tex) {
        Log::Error("SharedSurface: DX12 CreateCommittedResource(%ux%u fmt=%u) failed (hr=0x%08lX).",
            width, height, static_cast<unsigned>(format), hr);
        DestroyTexture();
        return false;
    }

    hr = dx12Device->CreateSharedHandle(m_dx12Tex, nullptr, GENERIC_ALL, nullptr, &m_sharedTextureHandle);
    if (FAILED(hr) || !m_sharedTextureHandle) {
        Log::Error("SharedSurface: DX12 CreateSharedHandle(Tex) failed (hr=0x%08lX).", hr);
        DestroyTexture();
        return false;
    }

    hr = dx11Device5->OpenSharedResource1(
        m_sharedTextureHandle,
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&m_dx11Tex)
    );
    if (FAILED(hr) || !m_dx11Tex) {
        Log::Error("SharedSurface: DX11 OpenSharedResource1(%ux%u fmt=%u flags=0x%X) failed (hr=0x%08lX).",
            width, height, static_cast<unsigned>(format), static_cast<unsigned>(desc.Flags), hr);
        DestroyTexture();
        return false;
    }

    m_width = width;
    m_height = height;
    m_format = format;
    Log::Info("SharedSurface: Created shared DX12<->DX11 texture %ux%u fmt=%u.",
        width, height, static_cast<unsigned>(format));
    return true;
}

void SharedSurface::DestroyTexture() {
    if (m_dx11Tex) { m_dx11Tex->Release(); m_dx11Tex = nullptr; }
    if (m_dx12Tex) { m_dx12Tex->Release(); m_dx12Tex = nullptr; }
    if (m_sharedTextureHandle) {
        CloseHandle(m_sharedTextureHandle);
        m_sharedTextureHandle = nullptr;
    }
    m_width = 0;
    m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
}

void SharedSurface::DestroyAll() {
    DestroyTexture();
    if (m_dx11Fence) { m_dx11Fence->Release(); m_dx11Fence = nullptr; }
    if (m_dx12Fence) { m_dx12Fence->Release(); m_dx12Fence = nullptr; }
    if (m_sharedFenceHandle) {
        CloseHandle(m_sharedFenceHandle);
        m_sharedFenceHandle = nullptr;
    }
    m_fenceValue = 0;
}

} // namespace ArkDLSS::Interop
