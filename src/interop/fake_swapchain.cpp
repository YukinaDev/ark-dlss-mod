#include "interop/fake_swapchain.h"
#include "core/config.h"
#include "core/logger.h"
#include "hooks/dx11_hooks.h"

#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>

namespace ArkDLSS::Interop {

namespace {

DXGI_FORMAT NormalizeSwapChainFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

DXGI_FORMAT ToTypedColorFormatBridge(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

void ResolveWindowSize(HWND hwnd, uint32_t& width, uint32_t& height) {
    if (width > 0 && height > 0) return;
    RECT rc{};
    if (hwnd && GetClientRect(hwnd, &rc)) {
        if (width == 0 && rc.right > rc.left) width = static_cast<uint32_t>(rc.right - rc.left);
        if (height == 0 && rc.bottom > rc.top) height = static_cast<uint32_t>(rc.bottom - rc.top);
    }
}

const char* FormatName(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R10G10B10A2_UNORM:  return "R10G10B10A2";
    case DXGI_FORMAT_B8G8R8A8_UNORM:     return "B8G8R8A8";
    case DXGI_FORMAT_R8G8B8A8_UNORM:     return "R8G8B8A8";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    default:                             return "UNKNOWN";
    }
}

constexpr const char* kBridgeBlitHLSL = R"(
cbuffer BlitCB : register(b0) {
    float2 g_UVScale;
    float2 g_Pad;
};
Texture2D<float4> g_Src : register(t0);
SamplerState      g_Sam : register(s0);
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
float4 PSMain(VSOut i) : SV_Target {
    return g_Src.SampleLevel(g_Sam, i.uv * g_UVScale, 0);
}
)";

} // namespace

FakeSwapChain* FakeSwapChain::Create(
    IDXGIFactory* parentFactory,
    ID3D11Device* dx11Device,
    const DXGI_SWAP_CHAIN_DESC* desc
) {
    if (!parentFactory || !dx11Device || !desc || !desc->OutputWindow) {
        return nullptr;
    }

    ID3D11Device5* dx11Dev5 = nullptr;
    if (FAILED(dx11Device->QueryInterface(IID_PPV_ARGS(&dx11Dev5))) || !dx11Dev5) {
        Log::Warn("FakeSwapChain: ID3D11Device5 unavailable; falling back to native DX11 SwapChain.");
        return nullptr;
    }

    ID3D11DeviceContext* baseCtx = nullptr;
    dx11Device->GetImmediateContext(&baseCtx);
    ID3D11DeviceContext4* dx11Ctx4 = nullptr;
    if (baseCtx) {
        baseCtx->QueryInterface(IID_PPV_ARGS(&dx11Ctx4));
        baseCtx->Release();
    }
    if (!dx11Ctx4) {
        dx11Dev5->Release();
        Log::Warn("FakeSwapChain: ID3D11DeviceContext4 unavailable; falling back to native DX11 SwapChain.");
        return nullptr;
    }

    IDXGIAdapter* adapter = nullptr;
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(dx11Device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev) {
        dxgiDev->GetAdapter(&adapter);
        dxgiDev->Release();
    }

    uint32_t width = desc->BufferDesc.Width;
    uint32_t height = desc->BufferDesc.Height;
    ResolveWindowSize(desc->OutputWindow, width, height);
    if (width == 0 || height == 0) {
        if (adapter) adapter->Release();
        dx11Ctx4->Release();
        dx11Dev5->Release();
        Log::Warn("FakeSwapChain: Invalid window dimensions 0x0.");
        return nullptr;
    }

    const DXGI_FORMAT fmt = NormalizeSwapChainFormat(desc->BufferDesc.Format);

    auto* self = new FakeSwapChain();
    QueryPerformanceFrequency(&self->m_qpcFreq);
    self->m_parentFactory = parentFactory;
    self->m_parentFactory->AddRef();
    self->m_dx11Device = dx11Device;
    self->m_dx11Device->AddRef();
    self->m_dx11Device5 = dx11Dev5;
    self->m_dx11Context4 = dx11Ctx4;
    self->m_desc = *desc;
    self->m_desc.BufferDesc.Width = width;
    self->m_desc.BufferDesc.Height = height;
    self->m_desc.BufferDesc.Format = fmt;
    self->m_fakeFullscreen = (desc->Windowed == FALSE);

    const bool okCompanion = self->m_companion.Initialize(adapter, desc->OutputWindow, width, height, fmt);
    if (adapter) {
        adapter->Release();
        adapter = nullptr;
    }
    if (!okCompanion) {
        delete self;
        return nullptr;
    }

    if (!self->m_sharedSurface.CreateFence(self->m_dx11Device5, self->m_companion.GetDevice()) ||
        !self->m_sharedSurface.CreateTexture(self->m_dx11Device5, self->m_companion.GetDevice(), width, height, fmt)) {
        delete self;
        return nullptr;
    }

    Log::Info(
        "FakeSwapChain: Zero-Copy DX11->DX12 Bridge ACTIVE! %ux%u %s | Flip-Discard x%u | Tearing=%d | SL12=%d FG=%d",
        width, height, FormatName(fmt), DX12Companion::kBufferCount,
        self->m_companion.IsTearingSupported() ? 1 : 0,
        self->m_companion.GetSLBackend().IsInitialized() ? 1 : 0,
        self->m_companion.GetSLBackend().IsDLSSGSupported() ? 1 : 0
    );
    return self;
}

FakeSwapChain::~FakeSwapChain() {
    DestroySRSharedSurfaces();
    ReleaseBlitViewCaches();
    ReleaseBlitPipeline();
    m_sharedSurface.DestroyAll();
    m_companion.Shutdown();
    if (m_dx11Context4) { m_dx11Context4->Release(); m_dx11Context4 = nullptr; }
    if (m_dx11Device5) { m_dx11Device5->Release(); m_dx11Device5 = nullptr; }
    if (m_dx11Device) { m_dx11Device->Release(); m_dx11Device = nullptr; }
    if (m_parentFactory) { m_parentFactory->Release(); m_parentFactory = nullptr; }
}

bool FakeSwapChain::EnsureBlitPipeline() {
    if (m_blitVS && m_blitPS && m_linearSampler && m_blitCB) return true;

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kBridgeBlitHLSL, std::strlen(kBridgeBlitHLSL), nullptr, nullptr, nullptr,
            "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &err))) {
        if (err) err->Release();
        return false;
    }
    if (FAILED(D3DCompile(kBridgeBlitHLSL, std::strlen(kBridgeBlitHLSL), nullptr, nullptr, nullptr,
            "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &err))) {
        if (err) err->Release();
        vsBlob->Release();
        return false;
    }

    m_dx11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_blitVS);
    m_dx11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_blitPS);
    vsBlob->Release();
    psBlob->Release();

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    m_dx11Device->CreateSamplerState(&sd, &m_linearSampler);

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 16;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    m_dx11Device->CreateBuffer(&cbDesc, nullptr, &m_blitCB);

    return m_blitVS && m_blitPS && m_linearSampler && m_blitCB;
}

void FakeSwapChain::ReleaseBlitPipeline() {
    if (m_blitCB) { m_blitCB->Release(); m_blitCB = nullptr; }
    if (m_linearSampler) { m_linearSampler->Release(); m_linearSampler = nullptr; }
    if (m_blitPS) { m_blitPS->Release(); m_blitPS = nullptr; }
    if (m_blitVS) { m_blitVS->Release(); m_blitVS = nullptr; }
    m_lastBlitUVX = -1.0f;
    m_lastBlitUVY = -1.0f;
}

void FakeSwapChain::ReleaseBlitViewCaches() {
    for (auto& e : m_srcSRVCache) {
        if (e.second) e.second->Release();
        if (e.first)  e.first->Release();
    }
    m_srcSRVCache.clear();

    for (auto& e : m_dstRTVCache) {
        if (e.second) e.second->Release();
        if (e.first)  e.first->Release();
    }
    m_dstRTVCache.clear();
}

ID3D11ShaderResourceView* FakeSwapChain::GetOrCreateSrcSRV(ID3D11Texture2D* src, DXGI_FORMAT fmt) {
    if (!src || !m_dx11Device) return nullptr;
    for (const auto& e : m_srcSRVCache) {
        if (e.first == src) return e.second;
    }
    if (m_srcSRVCache.size() >= 16) {
        for (auto& e : m_srcSRVCache) {
            if (e.second) e.second->Release();
            if (e.first)  e.first->Release();
        }
        m_srcSRVCache.clear();
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = ToTypedColorFormatBridge(fmt);
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MostDetailedMip = 0;
    d.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(m_dx11Device->CreateShaderResourceView(src, &d, &srv)) || !srv) {
        return nullptr;
    }
    src->AddRef();
    m_srcSRVCache.emplace_back(src, srv);
    return srv;
}

ID3D11RenderTargetView* FakeSwapChain::GetOrCreateDstRTV(ID3D11Texture2D* dst, DXGI_FORMAT fmt) {
    if (!dst || !m_dx11Device) return nullptr;
    for (const auto& e : m_dstRTVCache) {
        if (e.first == dst) return e.second;
    }
    if (m_dstRTVCache.size() >= 16) {
        for (auto& e : m_dstRTVCache) {
            if (e.second) e.second->Release();
            if (e.first)  e.first->Release();
        }
        m_dstRTVCache.clear();
    }

    D3D11_RENDER_TARGET_VIEW_DESC d{};
    d.Format = ToTypedColorFormatBridge(fmt);
    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipSlice = 0;

    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(m_dx11Device->CreateRenderTargetView(dst, &d, &rtv)) || !rtv) {
        return nullptr;
    }
    dst->AddRef();
    m_dstRTVCache.emplace_back(dst, rtv);
    return rtv;
}

void FakeSwapChain::BlitCached(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* srcSRV,
    ID3D11RenderTargetView* dstRTV,
    uint32_t srcW, uint32_t srcH,
    uint32_t w, uint32_t h
) {
    if (!EnsureBlitPipeline() || !srcSRV || !dstRTV || w == 0 || h == 0) return;

    float uvX = (srcW > 0) ? (static_cast<float>(w) / static_cast<float>(srcW)) : 1.0f;
    float uvY = (srcH > 0) ? (static_cast<float>(h) / static_cast<float>(srcH)) : 1.0f;
    if (uvX > 1.0f) uvX = 1.0f;
    if (uvY > 1.0f) uvY = 1.0f;

    if (uvX != m_lastBlitUVX || uvY != m_lastBlitUVY) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(m_blitCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            float* uv = static_cast<float*>(mapped.pData);
            uv[0] = uvX;
            uv[1] = uvY;
            uv[2] = 0.0f;
            uv[3] = 0.0f;
            ctx->Unmap(m_blitCB, 0);
            m_lastBlitUVX = uvX;
            m_lastBlitUVY = uvY;
        }
    }

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(w);
    vp.Height = static_cast<float>(h);
    vp.MaxDepth = 1.0f;

    ctx->OMSetRenderTargets(1, &dstRTV, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->RSSetState(nullptr);
    ctx->VSSetShader(m_blitVS, nullptr, 0);
    ctx->PSSetShader(m_blitPS, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &m_blitCB);
    ctx->PSSetShaderResources(0, 1, &srcSRV);
    ctx->PSSetSamplers(0, 1, &m_linearSampler);
    ctx->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
    ctx->PSSetShaderResources(0, 1, nullSRV);
}

void FakeSwapChain::DestroySRSharedSurfaces() {
    if (m_sharedColorInRTV) { m_sharedColorInRTV->Release(); m_sharedColorInRTV = nullptr; }
    if (m_sharedColorOutSRV) { m_sharedColorOutSRV->Release(); m_sharedColorOutSRV = nullptr; }
    m_sharedColorIn.DestroyAll();
    m_sharedColorOut.DestroyAll();
    m_sharedDepth.DestroyAll();
    m_sharedMVec.DestroyAll();
    m_srEvaluatedThisFrame = false;
    m_srAllocFailedOnce = false;
    m_lastRenderW = 0;
    m_lastRenderH = 0;
}

bool FakeSwapChain::EnsureSRSharedSurfaces(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    const bool outOk =
        m_sharedColorOut.GetDX11Texture() &&
        m_sharedColorOut.GetWidth() == displayW &&
        m_sharedColorOut.GetHeight() == displayH &&
        m_sharedColorOutSRV != nullptr;

    const bool inOk =
        m_sharedColorIn.GetDX11Texture() &&
        m_sharedColorIn.GetWidth() == renderW &&
        m_sharedColorIn.GetHeight() == renderH &&
        m_sharedDepth.GetDX11Texture() &&
        m_sharedDepth.GetWidth() == renderW &&
        m_sharedDepth.GetHeight() == renderH &&
        m_sharedMVec.GetDX11Texture() &&
        m_sharedMVec.GetWidth() == renderW &&
        m_sharedMVec.GetHeight() == renderH &&
        m_sharedColorInRTV != nullptr;

    if (outOk && inOk) return true;
    if (m_srAllocFailedOnce) return false;

    ID3D12Device* d12 = m_companion.GetDevice();
    if (!d12) return false;

    // Synchronize and notify Streamline BEFORE destroying any shared resources that DLSS/DLSS-G
    // may still be referencing on the companion DX12 queue.
    m_dx11Context4->Flush();
    m_companion.GetSLBackend().OnRenderResolutionChanging();
    m_companion.WaitForGpuIdle();

    // Windows WDDM DX12->DX11 OpenSharedResource1 requires D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    constexpr D3D12_RESOURCE_FLAGS kRTSharedFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    if (!outOk) {
        DestroySRSharedSurfaces();

        const bool okOut = m_sharedColorOut.CreateTexture(
            m_dx11Device5, d12, displayW, displayH, DXGI_FORMAT_R8G8B8A8_UNORM,
            kRTSharedFlags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!okOut) {
            Log::Error("FakeSwapChain: Failed to allocate shared ColorOut (%ux%u).", displayW, displayH);
            DestroySRSharedSurfaces();
            m_srAllocFailedOnce = true;
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        if (FAILED(m_dx11Device->CreateShaderResourceView(m_sharedColorOut.GetDX11Texture(), &srvDesc, &m_sharedColorOutSRV))) {
            DestroySRSharedSurfaces();
            m_srAllocFailedOnce = true;
            return false;
        }
    } else {
        // Only internal render resolution changed (e.g., Quality -> Balanced/Performance/UltraPerf):
        // keep m_sharedColorOut alive so the display/HUDless buffer is never torn down mid-session.
        if (m_sharedColorInRTV) { m_sharedColorInRTV->Release(); m_sharedColorInRTV = nullptr; }
        m_sharedColorIn.DestroyAll();
        m_sharedDepth.DestroyAll();
        m_sharedMVec.DestroyAll();
        m_srEvaluatedThisFrame = false;
        m_lastRenderW = 0;
        m_lastRenderH = 0;
    }

    const bool okIn = m_sharedColorIn.CreateTexture(
        m_dx11Device5, d12, renderW, renderH, DXGI_FORMAT_R8G8B8A8_UNORM, kRTSharedFlags);
    const bool okDepth = m_sharedDepth.CreateTexture(
        m_dx11Device5, d12, renderW, renderH, DXGI_FORMAT_R32_FLOAT, kRTSharedFlags);
    const bool okMV = m_sharedMVec.CreateTexture(
        m_dx11Device5, d12, renderW, renderH, DXGI_FORMAT_R16G16_FLOAT, kRTSharedFlags);

    if (!okIn || !okDepth || !okMV) {
        Log::Error("FakeSwapChain: Failed to allocate Stage 3 shared SR/FG surfaces (in=%ux%u out=%ux%u).",
            renderW, renderH, displayW, displayH);
        DestroySRSharedSurfaces();
        m_srAllocFailedOnce = true;
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;
    if (FAILED(m_dx11Device->CreateRenderTargetView(m_sharedColorIn.GetDX11Texture(), &rtvDesc, &m_sharedColorInRTV))) {
        DestroySRSharedSurfaces();
        m_srAllocFailedOnce = true;
        return false;
    }

    Log::Info("FakeSwapChain: Allocated zero-copy SR/FG shared textures (render=%ux%u display=%ux%u, keptColorOut=%d).",
        renderW, renderH, displayW, displayH, outOk ? 1 : 0);
    return true;
}

bool FakeSwapChain::EvaluateBridgedSR(
    ID3D11DeviceContext* ctx,
    const FrameInputs& inputs,
    UpscalerMode mode,
    DLSSPreset preset
) {
    if (!ctx || !inputs.colorIn || !inputs.colorOut || !inputs.depth || !inputs.fullMotionVecs) {
        return false;
    }
    if (!m_companion.GetSLBackend().IsDLSSSupported()) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{}, dstDesc{}, depthDesc{}, mvecDesc{};
    inputs.colorIn->GetDesc(&srcDesc);
    inputs.colorOut->GetDesc(&dstDesc);
    inputs.depth->GetDesc(&depthDesc);
    inputs.fullMotionVecs->GetDesc(&mvecDesc);

    const uint32_t renderW = inputs.renderWidth > 0 ? inputs.renderWidth : srcDesc.Width;
    const uint32_t renderH = inputs.renderHeight > 0 ? inputs.renderHeight : srcDesc.Height;
    const uint32_t displayW = inputs.displayWidth > 0 ? inputs.displayWidth : dstDesc.Width;
    const uint32_t displayH = inputs.displayHeight > 0 ? inputs.displayHeight : dstDesc.Height;

    if (renderW == 0 || renderH == 0 || displayW == 0 || displayH == 0 ||
        srcDesc.Width < renderW || srcDesc.Height < renderH ||
        dstDesc.Width < displayW || dstDesc.Height < displayH ||
        depthDesc.Width < renderW || depthDesc.Height < renderH ||
        mvecDesc.Width < renderW || mvecDesc.Height < renderH) {
        return false;
    }

    if (!EnsureSRSharedSurfaces(renderW, renderH, displayW, displayH)) {
        return false;
    }

    // 1. Copy/blit DX11 render outputs into zero-copy shared surfaces
    ID3D11ShaderResourceView* srcSRV = GetOrCreateSrcSRV(inputs.colorIn, srcDesc.Format);
    if (!srcSRV || !m_sharedColorInRTV) {
        return false;
    }
    BlitCached(ctx, srcSRV, m_sharedColorInRTV, srcDesc.Width, srcDesc.Height, renderW, renderH);
    ctx->CopyResource(m_sharedDepth.GetDX11Texture(), inputs.depth);
    ctx->CopyResource(m_sharedMVec.GetDX11Texture(), inputs.fullMotionVecs);

    // 2. Signal DX11 completion + Flush BEFORE DX12 SR evaluates
    const uint64_t srInVal = m_sharedSurface.NextFenceValue();
    const uint64_t srOutVal = m_sharedSurface.NextFenceValue();
    m_dx11Context4->Signal(m_sharedSurface.GetDX11Fence(), srInVal);
    m_dx11Context4->Flush();

    // 3. Evaluate DLSS 4.5 SR natively on Companion DX12 Device
    const bool ok = m_companion.ExecuteSR(
        inputs,
        m_sharedColorIn.GetDX12Resource(),
        m_sharedColorOut.GetDX12Resource(),
        m_sharedDepth.GetDX12Resource(),
        m_sharedMVec.GetDX12Resource(),
        m_sharedSurface.GetDX12Fence(),
        srInVal,
        srOutVal,
        mode,
        preset
    );

    // 4. GPU-wait on DX11 before blitting upscaled HUDless output back to UE4
    m_dx11Context4->Wait(m_sharedSurface.GetDX11Fence(), srOutVal);

    if (!ok) {
        return false;
    }

    ID3D11RenderTargetView* dstRTV = GetOrCreateDstRTV(inputs.colorOut, dstDesc.Format);
    if (dstRTV && m_sharedColorOutSRV) {
        BlitCached(ctx, m_sharedColorOutSRV, dstRTV, displayW, displayH, displayW, displayH);
    }

    m_srEvaluatedThisFrame = true;
    m_lastRenderW = renderW;
    m_lastRenderH = renderH;
    return true;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) return E_POINTER;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain)) {
        *ppvObject = static_cast<IDXGISwapChain*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE FakeSwapChain::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE FakeSwapChain::Release() {
    const ULONG count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        DX11Hooks::NotifyBridgeDestroyed(this);
        delete this;
    }
    return count;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->SetPrivateData(Name, DataSize, pData);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->SetPrivateDataInterface(Name, pUnknown);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->GetPrivateData(Name, pDataSize, pData);
    }
    return DXGI_ERROR_NOT_FOUND;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetParent(REFIID riid, void** ppParent) {
    if (!m_parentFactory) return E_FAIL;
    return m_parentFactory->QueryInterface(riid, ppParent);
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetDevice(REFIID riid, void** ppDevice) {
    if (!m_dx11Device) return E_FAIL;
    return m_dx11Device->QueryInterface(riid, ppDevice);
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::Present(UINT SyncInterval, UINT Flags) {
    if (Flags & DXGI_PRESENT_TEST) {
        return m_companion.CopyAndPresent(
            nullptr, nullptr, 0, 0, 0, DXGI_PRESENT_TEST,
            false, 2, 0, 0, nullptr, nullptr, nullptr, false);
    }

    DX11Hooks::OnBridgePrePresent(this);

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);

    const uint64_t dx11Done = m_sharedSurface.NextFenceValue();
    const uint64_t dx12Done = m_sharedSurface.NextFenceValue();
    m_dx11Context4->Signal(m_sharedSurface.GetDX11Fence(), dx11Done);
    m_dx11Context4->Flush();

    const ModConfig& cfg = Config::Get();
    const HRESULT hr = m_companion.CopyAndPresent(
        m_sharedSurface.GetDX12Resource(),
        m_sharedSurface.GetDX12Fence(),
        dx11Done,
        dx12Done,
        SyncInterval,
        Flags,
        cfg.enableFG,
        cfg.fgMultiplier,
        m_lastRenderW,
        m_lastRenderH,
        m_sharedColorOut.GetDX12Resource(),
        m_sharedDepth.GetDX12Resource(),
        m_sharedMVec.GetDX12Resource(),
        m_srEvaluatedThisFrame
    );

    m_dx11Context4->Wait(m_sharedSurface.GetDX11Fence(), dx12Done);
    m_srEvaluatedThisFrame = false;

    QueryPerformanceCounter(&t1);
    if (m_qpcFreq.QuadPart > 0) {
        const float ms = static_cast<float>(
            static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
            static_cast<double>(m_qpcFreq.QuadPart));
        const float prev = m_bridgeSyncMs.load(std::memory_order_relaxed);
        const float ema = (prev <= 0.0f) ? ms : (prev * 0.9f + ms * 0.1f);
        m_bridgeSyncMs.store(ema, std::memory_order_relaxed);
    }

    DX11Hooks::OnBridgePostPresent();
    return hr;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) {
    if (!ppSurface) return E_POINTER;
    if (Buffer != 0 || !m_sharedSurface.GetDX11Texture()) {
        *ppSurface = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }
    return m_sharedSurface.GetDX11Texture()->QueryInterface(riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* /*pTarget*/) {
    m_fakeFullscreen = (Fullscreen != FALSE);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) {
    if (pFullscreen) *pFullscreen = m_fakeFullscreen ? TRUE : FALSE;
    if (ppTarget) *ppTarget = nullptr;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) {
    if (!pDesc) return E_POINTER;
    *pDesc = m_desc;
    pDesc->Windowed = m_fakeFullscreen ? FALSE : TRUE;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::ResizeBuffers(
    UINT /*BufferCount*/, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT /*SwapChainFlags*/
) {
    ResolveWindowSize(m_desc.OutputWindow, Width, Height);
    if (Width == 0 || Height == 0) {
        return DXGI_ERROR_INVALID_CALL;
    }

    const DXGI_FORMAT fmt = (NewFormat == DXGI_FORMAT_UNKNOWN)
        ? m_desc.BufferDesc.Format
        : NormalizeSwapChainFormat(NewFormat);

    Log::Info("FakeSwapChain: ResizeBuffers -> %ux%u fmt=%u", Width, Height, static_cast<unsigned>(fmt));
    DX11Hooks::OnBridgeBeforeResize(Width, Height);

    m_dx11Context4->Flush();
    m_companion.WaitForGpuIdle();
    DestroySRSharedSurfaces();
    ReleaseBlitViewCaches();
    m_sharedSurface.DestroyTexture();

    const bool okResize = m_companion.Resize(Width, Height, fmt);
    const bool okTex = okResize &&
        m_sharedSurface.CreateTexture(m_dx11Device5, m_companion.GetDevice(), Width, Height, fmt);

    if (okTex) {
        m_desc.BufferDesc.Width = Width;
        m_desc.BufferDesc.Height = Height;
        m_desc.BufferDesc.Format = fmt;
    }

    DX11Hooks::OnBridgeAfterResize(Width, Height);
    return okTex ? S_OK : E_FAIL;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->ResizeTarget(pNewTargetParameters);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetContainingOutput(IDXGIOutput** ppOutput) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->GetContainingOutput(ppOutput);
    }
    return DXGI_ERROR_NOT_FOUND;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->GetFrameStatistics(pStats);
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT STDMETHODCALLTYPE FakeSwapChain::GetLastPresentCount(UINT* pLastPresentCount) {
    if (auto* sc = m_companion.GetSwapChain()) {
        return sc->GetLastPresentCount(pLastPresentCount);
    }
    return DXGI_ERROR_UNSUPPORTED;
}

std::string FakeSwapChain::GetStatusSummary() const {
    char buf[192]{};
    std::snprintf(
        buf, sizeof(buf),
        "Active (Zero-Copy) %ux%u %s | 3x Flip-Discard | Tear:%s | Sync: %.2f ms",
        m_desc.BufferDesc.Width,
        m_desc.BufferDesc.Height,
        FormatName(m_desc.BufferDesc.Format),
        m_companion.IsTearingSupported() ? "ON" : "OFF",
        m_bridgeSyncMs.load(std::memory_order_relaxed)
    );
    return buf;
}

} // namespace ArkDLSS::Interop
