#include "pipeline/velocity_combine.h"
#include "core/logger.h"

#include <d3dcompiler.h>
#include <cstring>

namespace ArkDLSS {

namespace {

struct alignas(16) CameraConstantsCB {
    float clipToPrevClip[16];
    uint32_t renderWidth;
    uint32_t renderHeight;
    float invRenderWidth;
    float invRenderHeight;
    float invertSignX;
    float invertSignY;
    float pad0;
    float pad1;
};

struct alignas(16) DebugConstantsCB {
    int mode;
    float pad[3];
};

constexpr const char* kVelocityCombineHLSL = R"(
cbuffer CameraConstants : register(b0) {
    row_major float4x4 g_ClipToPrevClip;
    uint2    g_RenderSize;
    float2   g_InvRenderSize;
    float2   g_InvertSign;
    float2   g_Padding;
};

Texture2D<float>    g_SceneDepth      : register(t0);
Texture2D<float2>   g_DynamicVelocity : register(t1);
RWTexture2D<float2> g_FullMotionVecs  : register(u0);
RWTexture2D<float>  g_CleanDepthOut   : register(u1);

float2 DecodeUE4Velocity(float2 encoded) {
    static const float kCenter = 32767.0f / 65535.0f;
    static const float kInvDiv = 1.0f / (0.499f * 0.5f);
    return (encoded - kCenter) * kInvDiv;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint2 pixel = dispatchThreadId.xy;
    if (pixel.x >= g_RenderSize.x || pixel.y >= g_RenderSize.y) {
        return;
    }

    const float2 uv = (float2(pixel) + 0.5f) * g_InvRenderSize;
    const float depth = g_SceneDepth.Load(int3(pixel, 0));

    const float2 currNdc = float2(uv.x * 2.0f - 1.0f, (1.0f - uv.y) * 2.0f - 1.0f);
    const float2 encodedDynVel = g_DynamicVelocity.Load(int3(pixel, 0));

    float2 prevNdc;
    if (encodedDynVel.x > 1e-5f || encodedDynVel.y > 1e-5f) {
        const float2 dynNdcDelta = DecodeUE4Velocity(encodedDynVel);
        prevNdc = currNdc - dynNdcDelta;
    } else {
        const float4 prevClip = mul(float4(currNdc, depth, 1.0f), g_ClipToPrevClip);
        prevNdc = (abs(prevClip.w) > 1e-6f) ? (prevClip.xy / prevClip.w) : currNdc;
    }

    const float2 deltaNdc = prevNdc - currNdc;
    float2 motionPixels = float2(
        deltaNdc.x * 0.5f * float(g_RenderSize.x) * g_InvertSign.x,
        -deltaNdc.y * 0.5f * float(g_RenderSize.y) * g_InvertSign.y
    );

    g_FullMotionVecs[pixel] = motionPixels;
    g_CleanDepthOut[pixel] = depth;
}
)";

constexpr const char* kDebugVisHLSL = R"(
cbuffer DebugConstants : register(b0) {
    int g_Mode;
    float3 g_Pad;
};

Texture2D<float>  g_Depth   : register(t0);
Texture2D<float2> g_DynVel  : register(t1);
Texture2D<float2> g_FullMV  : register(t2);
SamplerState      g_Sampler : register(s0);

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
    if (g_Mode == 1) {
        // Reversed-Z Depth visualization (boost near/mid range logarithmically)
        float d = g_Depth.SampleLevel(g_Sampler, i.uv, 0);
        float vis = saturate(pow(max(d, 0.0f), 0.25f) * 2.0f);
        return float4(vis, vis, vis, 1.0f);
    } else if (g_Mode == 2) {
        // UE 4.5 Dynamic SceneVelocity
        float2 enc = g_DynVel.SampleLevel(g_Sampler, i.uv, 0);
        if (enc.x <= 1e-5f && enc.y <= 1e-5f) {
            return float4(0.05f, 0.05f, 0.08f, 1.0f);
        }
        float2 vel = (enc - (32767.0f / 65535.0f)) * (1.0f / (0.499f * 0.5f));
        return float4(saturate(abs(vel.x) * 25.0f), saturate(abs(vel.y) * 25.0f), 0.15f, 1.0f);
    } else {
        // Full Motion Vectors (R = X dir, G = Y dir, B = magnitude)
        float2 mv = g_FullMV.SampleLevel(g_Sampler, i.uv, 0);
        float2 scaled = mv * 0.08f;
        float mag = saturate(length(mv) * 0.05f);
        return float4(saturate(scaled.x * 0.5f + 0.5f), saturate(scaled.y * 0.5f + 0.5f), mag, 1.0f);
    }
}
)";

DXGI_FORMAT ResolveDepthSRVFormat(DXGI_FORMAT texFmt) {
    switch (texFmt) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return texFmt;
    }
}

bool CompileShader(const char* src, const char* entry, const char* profile, ID3DBlob** outBlob) {
    ID3DBlob* errBlob = nullptr;
    const HRESULT hr = D3DCompile(
        src, std::strlen(src), nullptr, nullptr, nullptr,
        entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, outBlob, &errBlob
    );
    if (FAILED(hr)) {
        if (errBlob) {
            Log::Error("VelocityCombine: HLSL compile error (%s/%s): %s",
                entry, profile, static_cast<const char*>(errBlob->GetBufferPointer()));
            errBlob->Release();
        } else {
            Log::Error("VelocityCombine: HLSL compile failed (%s/%s, hr=0x%08lX)", entry, profile, hr);
        }
        return false;
    }
    if (errBlob) errBlob->Release();
    return true;
}

} // namespace

bool VelocityCombine::Initialize(ID3D11Device* device) {
    if (m_initialized) return true;
    if (!device) return false;

    m_device = device;
    m_device->AddRef();

    ID3DBlob* csBlob = nullptr;
    if (!CompileShader(kVelocityCombineHLSL, "CSMain", "cs_5_0", &csBlob)) {
        Shutdown();
        return false;
    }
    if (FAILED(m_device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &m_combineCS))) {
        Log::Error("VelocityCombine: CreateComputeShader failed.");
        csBlob->Release();
        Shutdown();
        return false;
    }
    csBlob->Release();

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    if (!CompileShader(kDebugVisHLSL, "VSMain", "vs_5_0", &vsBlob) ||
        !CompileShader(kDebugVisHLSL, "PSMain", "ps_5_0", &psBlob)) {
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
        Shutdown();
        return false;
    }

    HRESULT hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_debugVS);
    hr |= m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_debugPS);
    vsBlob->Release();
    psBlob->Release();
    if (FAILED(hr)) {
        Log::Error("VelocityCombine: Failed to create debug visualizer shaders (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(CameraConstantsCB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_device->CreateBuffer(&cbDesc, nullptr, &m_cameraCB))) {
        Log::Error("VelocityCombine: Failed to create camera constant buffer.");
        Shutdown();
        return false;
    }

    cbDesc.ByteWidth = sizeof(DebugConstantsCB);
    if (FAILED(m_device->CreateBuffer(&cbDesc, nullptr, &m_debugCB))) {
        Log::Error("VelocityCombine: Failed to create debug constant buffer.");
        Shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_device->CreateSamplerState(&sampDesc, &m_pointSampler))) {
        Log::Error("VelocityCombine: Failed to create point sampler.");
        Shutdown();
        return false;
    }

    m_initialized = true;
    Log::Info("VelocityCombine: Compute shader & Debug Visualizer initialized.");
    return true;
}

void VelocityCombine::ReleaseOutputTexture() {
    if (m_cleanDepthUAV) { m_cleanDepthUAV->Release(); m_cleanDepthUAV = nullptr; }
    if (m_cleanDepthTex) { m_cleanDepthTex->Release(); m_cleanDepthTex = nullptr; }
    if (m_fullMVSRV) { m_fullMVSRV->Release(); m_fullMVSRV = nullptr; }
    if (m_fullMVUAV) { m_fullMVUAV->Release(); m_fullMVUAV = nullptr; }
    if (m_fullMVTex) { m_fullMVTex->Release(); m_fullMVTex = nullptr; }
    m_width = 0;
    m_height = 0;
}

void VelocityCombine::ReleaseCachedSRVs() {
    if (m_cachedDepthSRV) { m_cachedDepthSRV->Release(); m_cachedDepthSRV = nullptr; }
    if (m_cachedDepthTex) { m_cachedDepthTex->Release(); m_cachedDepthTex = nullptr; }
    if (m_cachedDynVelSRV) { m_cachedDynVelSRV->Release(); m_cachedDynVelSRV = nullptr; }
    if (m_cachedDynVelTex) { m_cachedDynVelTex->Release(); m_cachedDynVelTex = nullptr; }
}

void VelocityCombine::Shutdown() {
    ReleaseCachedSRVs();
    ReleaseOutputTexture();
    if (m_pointSampler) { m_pointSampler->Release(); m_pointSampler = nullptr; }
    if (m_debugCB) { m_debugCB->Release(); m_debugCB = nullptr; }
    if (m_cameraCB) { m_cameraCB->Release(); m_cameraCB = nullptr; }
    if (m_debugPS) { m_debugPS->Release(); m_debugPS = nullptr; }
    if (m_debugVS) { m_debugVS->Release(); m_debugVS = nullptr; }
    if (m_combineCS) { m_combineCS->Release(); m_combineCS = nullptr; }
    if (m_device) { m_device->Release(); m_device = nullptr; }
    m_initialized = false;
}

bool VelocityCombine::EnsureOutputTexture(uint32_t width, uint32_t height) {
    if (m_fullMVTex && m_cleanDepthTex && m_width == width && m_height == height) {
        return true;
    }

    ReleaseOutputTexture();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_fullMVTex))) {
        Log::Error("VelocityCombine: CreateTexture2D(%ux%u R16G16_FLOAT) failed.", width, height);
        return false;
    }

    if (FAILED(m_device->CreateUnorderedAccessView(m_fullMVTex, nullptr, &m_fullMVUAV)) ||
        FAILED(m_device->CreateShaderResourceView(m_fullMVTex, nullptr, &m_fullMVSRV))) {
        Log::Error("VelocityCombine: Failed to create UAV/SRV for FullMotionVecs.");
        ReleaseOutputTexture();
        return false;
    }

    desc.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_cleanDepthTex)) ||
        FAILED(m_device->CreateUnorderedAccessView(m_cleanDepthTex, nullptr, &m_cleanDepthUAV))) {
        Log::Error("VelocityCombine: Failed to create CleanDepth R32_FLOAT UAV.");
        ReleaseOutputTexture();
        return false;
    }

    m_width = width;
    m_height = height;
    Log::Info("VelocityCombine: Allocated FullMotionVecs (R16G16_FLOAT) + CleanDepth (R32_FLOAT) %ux%u.", width, height);
    return true;
}

ID3D11ShaderResourceView* VelocityCombine::GetOrCreateTypedSRV(ID3D11Texture2D* tex, bool isDepth) {
    if (!tex || !m_device) return nullptr;

    ID3D11Texture2D*& cachedTex = isDepth ? m_cachedDepthTex : m_cachedDynVelTex;
    ID3D11ShaderResourceView*& cachedSRV = isDepth ? m_cachedDepthSRV : m_cachedDynVelSRV;

    if (cachedTex == tex && cachedSRV) {
        return cachedSRV;
    }

    if (cachedSRV) { cachedSRV->Release(); cachedSRV = nullptr; }
    if (cachedTex) { cachedTex->Release(); cachedTex = nullptr; }

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Format = isDepth ? ResolveDepthSRVFormat(desc.Format) : desc.Format;

    if (FAILED(m_device->CreateShaderResourceView(tex, &srvDesc, &cachedSRV))) {
        Log::Error("VelocityCombine: CreateShaderResourceView failed (isDepth=%d, fmt=%u).",
            isDepth ? 1 : 0, static_cast<unsigned>(srvDesc.Format));
        return nullptr;
    }

    cachedTex = tex;
    cachedTex->AddRef();
    return cachedSRV;
}

bool VelocityCombine::Dispatch(
    ID3D11DeviceContext* context,
    ID3D11Texture2D* depthTex,
    ID3D11Texture2D* dynamicVelocityTex,
    uint32_t renderWidth,
    uint32_t renderHeight,
    const float clipToPrevClip[16],
    bool invertMVX,
    bool invertMVY
) {
    if (!m_initialized || !context || !depthTex || !dynamicVelocityTex || renderWidth == 0 || renderHeight == 0) {
        return false;
    }

    D3D11_TEXTURE2D_DESC depthDesc{}, velDesc{};
    depthTex->GetDesc(&depthDesc);
    dynamicVelocityTex->GetDesc(&velDesc);
    if (depthDesc.Width < renderWidth || depthDesc.Height < renderHeight ||
        velDesc.Width < renderWidth || velDesc.Height < renderHeight) {
        return false;
    }

    if (!EnsureOutputTexture(renderWidth, renderHeight)) {
        return false;
    }

    ID3D11ShaderResourceView* depthSRV = GetOrCreateTypedSRV(depthTex, true);
    ID3D11ShaderResourceView* dynVelSRV = GetOrCreateTypedSRV(dynamicVelocityTex, false);
    if (!depthSRV || !dynVelSRV) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(m_cameraCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    auto* cb = static_cast<CameraConstantsCB*>(mapped.pData);
    std::memcpy(cb->clipToPrevClip, clipToPrevClip, 64);
    cb->renderWidth = renderWidth;
    cb->renderHeight = renderHeight;
    cb->invRenderWidth = 1.0f / static_cast<float>(renderWidth);
    cb->invRenderHeight = 1.0f / static_cast<float>(renderHeight);
    cb->invertSignX = invertMVX ? -1.0f : 1.0f;
    cb->invertSignY = invertMVY ? -1.0f : 1.0f;
    cb->pad0 = 0.0f;
    cb->pad1 = 0.0f;
    context->Unmap(m_cameraCB, 0);

    // Unbind any conflicting RTV/DSV before reading Depth/Velocity as SRVs
    ID3D11RenderTargetView* nullRTVs[1] = { nullptr };
    context->OMSetRenderTargets(1, nullRTVs, nullptr);

    ID3D11ShaderResourceView* srvs[2] = { depthSRV, dynVelSRV };
    ID3D11UnorderedAccessView* uavs[2] = { m_fullMVUAV, m_cleanDepthUAV };
    context->CSSetShader(m_combineCS, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &m_cameraCB);
    context->CSSetShaderResources(0, 2, srvs);
    context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

    context->Dispatch((renderWidth + 7) / 8, (renderHeight + 7) / 8, 1);

    // Unbind UAV/SRVs so subsequent passes can bind them cleanly
    ID3D11UnorderedAccessView* nullUAVs[2] = { nullptr, nullptr };
    ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
    context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
    context->CSSetShaderResources(0, 2, nullSRVs);
    context->CSSetShader(nullptr, nullptr, 0);
    return true;
}

bool VelocityCombine::RenderDebugView(
    ID3D11DeviceContext* context,
    int mode,
    ID3D11Texture2D* depthTex,
    ID3D11Texture2D* dynamicVelocityTex,
    ID3D11RenderTargetView* outputRTV,
    uint32_t displayWidth,
    uint32_t displayHeight
) {
    if (!m_initialized || !context || !outputRTV || mode < 1 || mode > 3) {
        return false;
    }

    ID3D11ShaderResourceView* depthSRV = GetOrCreateTypedSRV(depthTex, true);
    ID3D11ShaderResourceView* dynVelSRV = GetOrCreateTypedSRV(dynamicVelocityTex, false);
    if (mode == 1 && !depthSRV) return false;
    if (mode == 2 && !dynVelSRV) return false;
    if (mode == 3 && !m_fullMVSRV) return false;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(m_debugCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    auto* cb = static_cast<DebugConstantsCB*>(mapped.pData);
    cb->mode = mode;
    cb->pad[0] = cb->pad[1] = cb->pad[2] = 0.0f;
    context->Unmap(m_debugCB, 0);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(displayWidth);
    vp.Height = static_cast<float>(displayHeight);
    vp.MaxDepth = 1.0f;

    context->OMSetRenderTargets(1, &outputRTV, nullptr);
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(nullptr, 0);
    context->RSSetState(nullptr);

    context->VSSetShader(m_debugVS, nullptr, 0);
    context->PSSetShader(m_debugPS, nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &m_debugCB);
    context->PSSetSamplers(0, 1, &m_pointSampler);

    ID3D11ShaderResourceView* srvs[3] = { depthSRV, dynVelSRV, m_fullMVSRV };
    context->PSSetShaderResources(0, 3, srvs);

    context->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRVs[3] = { nullptr, nullptr, nullptr };
    context->PSSetShaderResources(0, 3, nullSRVs);
    return true;
}

} // namespace ArkDLSS
