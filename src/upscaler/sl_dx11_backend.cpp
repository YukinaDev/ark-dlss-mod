#include "upscaler/sl_dx11_backend.h"
#include "core/logger.h"

#include <algorithm>
#include <cmath>
#include <d3dcompiler.h>
#include <filesystem>
#include <cstring>
#include <string>

#include <sl.h>
#include <sl_dlss.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

namespace ArkDLSS {

namespace {

// Streamline core API function pointers resolved dynamically from ark_dlss_sl\sl.interposer.dll
PFun_slInit*                 g_slInit = nullptr;
PFun_slShutdown*             g_slShutdown = nullptr;
PFun_slIsFeatureSupported*   g_slIsFeatureSupported = nullptr;
PFun_slSetD3DDevice*         g_slSetD3DDevice = nullptr;
PFun_slUpgradeInterface*     g_slUpgradeInterface = nullptr;
PFun_slGetFeatureFunction*   g_slGetFeatureFunction = nullptr;
PFun_slGetNewFrameToken*     g_slGetNewFrameToken = nullptr;
PFun_slSetTagForFrame*       g_slSetTagForFrame = nullptr;
PFun_slSetConstants*         g_slSetConstants = nullptr;
PFun_slEvaluateFeature*      g_slEvaluateFeature = nullptr;
PFun_slFreeResources*        g_slFreeResources = nullptr;

// Feature-specific pointers
PFun_slDLSSSetOptions*         g_slDLSSSetOptions = nullptr;
PFun_slDLSSGetOptimalSettings* g_slDLSSGetOptimalSettings = nullptr;
PFun_slReflexSetOptions*       g_slReflexSetOptions = nullptr;
PFun_slReflexSleep*            g_slReflexSleep = nullptr;
PFun_slPCLSetMarker*           g_slPCLSetMarker = nullptr;

sl::FrameToken* g_activeFrameToken = nullptr;
const sl::ViewportHandle kMainViewport(0u);

void StreamlineLogCallback(sl::LogType type, const char* msg) {
    if (!msg) return;
    switch (type) {
    case sl::LogType::eError: Log::Error("[SL] %s", msg); break;
    case sl::LogType::eWarn:  Log::Warn("[SL] %s", msg); break;
    default:                  break; // Silence noisy INFO callbacks
    }
}

sl::DLSSMode ToSLMode(UpscalerMode mode) {
    switch (mode) {
    case UpscalerMode::DLAA:             return sl::DLSSMode::eDLAA;
    case UpscalerMode::Quality:          return sl::DLSSMode::eMaxQuality;
    case UpscalerMode::Balanced:         return sl::DLSSMode::eBalanced;
    case UpscalerMode::Performance:      return sl::DLSSMode::eMaxPerformance;
    case UpscalerMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
    default:                             return sl::DLSSMode::eMaxQuality;
    }
}

sl::DLSSMode ResolveEffectiveSLMode(
    UpscalerMode /*requested*/,
    uint32_t renderW, uint32_t renderH,
    uint32_t displayW, uint32_t displayH
) {
    if (renderW == displayW && renderH == displayH) {
        return sl::DLSSMode::eDLAA;
    }
    const float ratio = (displayW > 0)
        ? (static_cast<float>(renderW) / static_cast<float>(displayW))
        : 1.0f;
    if (ratio >= 0.95f) return sl::DLSSMode::eDLAA;
    if (ratio >= 0.62f) return sl::DLSSMode::eMaxQuality;
    if (ratio >= 0.54f) return sl::DLSSMode::eBalanced;
    if (ratio >= 0.42f) return sl::DLSSMode::eMaxPerformance;
    return sl::DLSSMode::eUltraPerformance;
}

sl::DLSSPreset ToSLPreset(DLSSPreset preset) {
    switch (preset) {
    case DLSSPreset::PresetM: return sl::DLSSPreset::ePresetM;
    case DLSSPreset::PresetL: return sl::DLSSPreset::ePresetL;
    case DLSSPreset::PresetK: return sl::DLSSPreset::ePresetK;
    default:                  return sl::DLSSPreset::eDefault;
    }
}

bool IsValidColorFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return true;
    default:
        return false;
    }
}

bool IsCopyCompatibleRGBA8(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

DXGI_FORMAT ToTypedColorFormat(DXGI_FORMAT fmt) {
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

DXGI_FORMAT ToDepthSRVFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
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
        return fmt;
    }
}

float FallbackScreenPercentage(UpscalerMode mode) {
    switch (mode) {
    case UpscalerMode::DLAA:             return 100.0f;
    case UpscalerMode::Quality:          return 66.7f;
    case UpscalerMode::Balanced:         return 58.0f;
    case UpscalerMode::Performance:      return 50.0f;
    case UpscalerMode::UltraPerformance: return 33.3f;
    default:                             return 66.7f;
    }
}

std::wstring GetHostDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0) return L".";
    return std::filesystem::path(std::wstring(buf, len)).parent_path().wstring();
}

void CopyFloat4x4ToSL(const float in[16], sl::float4x4& out) {
    for (int r = 0; r < 4; ++r) {
        out.row[r] = sl::float4(in[r * 4 + 0], in[r * 4 + 1], in[r * 4 + 2], in[r * 4 + 3]);
    }
}

constexpr const char* kBlitHLSL = R"(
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

ID3D11Buffer* g_blitCB = nullptr;

} // namespace

BackendCapabilities SLDX11Backend::GetCapabilities() const {
    BackendCapabilities caps{};
    caps.supportsDLSSSR = m_dlssSupported;
    caps.supportsDLSSG = false; // DX12 bridge required (Stage 2–3)
    caps.supportsMultiFG = false;
    caps.supportsReflex = m_reflexSupported;
    caps.maxFGMultiplier = 1;
    return caps;
}

bool SLDX11Backend::Initialize(void* nativeDevice, void* nativeSwapChain) {
    if (m_initialized) return true;
    if (!nativeDevice || !nativeSwapChain) {
        m_status = "Invalid D3D11 device/swapchain";
        return false;
    }

    m_device = static_cast<ID3D11Device*>(nativeDevice);
    m_device->AddRef();
    m_device->GetImmediateContext(&m_context);

    m_nativeSwapChain = static_cast<IDXGISwapChain*>(nativeSwapChain);
    m_nativeSwapChain->AddRef();

    const std::wstring pluginDir = (std::filesystem::path(GetHostDir()) / L"ark_dlss_sl").wstring();
    const std::wstring interposerPath = (std::filesystem::path(pluginDir) / L"sl.interposer.dll").wstring();
    const std::wstring logDir = (std::filesystem::path(pluginDir) / L"logs").wstring();

    if (!std::filesystem::exists(interposerPath)) {
        m_status = "Missing ark_dlss_sl\\sl.interposer.dll (run deploy.ps1)";
        Log::Warn("SLDX11Backend: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(logDir, ec);

    m_slModule = LoadLibraryW(interposerPath.c_str());
    if (!m_slModule) {
        m_status = "LoadLibrary(sl.interposer.dll) failed";
        Log::Error("SLDX11Backend: %s (err=%lu)", m_status.c_str(), GetLastError());
        Shutdown();
        return false;
    }

#define LOAD_SL_SYM(name) g_##name = reinterpret_cast<PFun_##name*>(GetProcAddress(m_slModule, #name))
    LOAD_SL_SYM(slInit);
    LOAD_SL_SYM(slShutdown);
    LOAD_SL_SYM(slIsFeatureSupported);
    LOAD_SL_SYM(slSetD3DDevice);
    LOAD_SL_SYM(slUpgradeInterface);
    LOAD_SL_SYM(slGetFeatureFunction);
    LOAD_SL_SYM(slGetNewFrameToken);
    LOAD_SL_SYM(slSetTagForFrame);
    LOAD_SL_SYM(slSetConstants);
    LOAD_SL_SYM(slEvaluateFeature);
    LOAD_SL_SYM(slFreeResources);
#undef LOAD_SL_SYM

    if (!g_slInit || !g_slShutdown || !g_slSetD3DDevice || !g_slGetFeatureFunction ||
        !g_slGetNewFrameToken || !g_slSetTagForFrame || !g_slSetConstants || !g_slEvaluateFeature) {
        m_status = "Failed to resolve core Streamline exports";
        Log::Error("SLDX11Backend: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    const wchar_t* pluginPaths[] = { pluginDir.c_str() };
    const sl::Feature features[] = { sl::kFeatureDLSS, sl::kFeaturePCL, sl::kFeatureReflex };

    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eOff;
    pref.pathsToPlugins = pluginPaths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = logDir.c_str();
    pref.logMessageCallback = StreamlineLogCallback;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking
               | sl::PreferenceFlags::eUseManualHooking
               | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = _countof(features);
    pref.applicationId = 231313132;
    pref.engine = sl::EngineType::eUnreal;
    pref.engineVersion = "4.5";
    pref.renderAPI = sl::RenderAPI::eD3D11;

    sl::Result res = g_slInit(pref, sl::kSDKVersion);
    if (res != sl::Result::eOk) {
        m_status = "slInit failed (code=" + std::to_string(static_cast<int>(res)) + ")";
        Log::Error("SLDX11Backend: %s", m_status.c_str());
        Shutdown();
        return false;
    }
    m_slInited = true;

    res = g_slSetD3DDevice(m_device);
    if (res != sl::Result::eOk) {
        m_status = "slSetD3DDevice failed (code=" + std::to_string(static_cast<int>(res)) + ")";
        Log::Error("SLDX11Backend: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    // Upgrade a proxy reference to SwapChain so Streamline's presentCommon() executes every frame.
    // Skip when running on top of Stage 2's FakeSwapChain DX11->DX12 bridge.
    if (m_allowSwapChainUpgrade && g_slUpgradeInterface) {
        void* iface = m_nativeSwapChain;
        m_nativeSwapChain->AddRef();
        if (g_slUpgradeInterface(&iface) == sl::Result::eOk && iface) {
            m_slProxySwapChain = static_cast<IDXGISwapChain*>(iface);
            Log::Info("SLDX11Backend: SwapChain upgraded for Streamline manual hooking.");
        } else {
            m_nativeSwapChain->Release();
            Log::Warn("SLDX11Backend: slUpgradeInterface(SwapChain) failed; falling back to native Present.");
        }
    } else if (!m_allowSwapChainUpgrade) {
        Log::Info("SLDX11Backend: Running on DX11->DX12 Bridge (DX11 SwapChain upgrade skipped).");
    }

    // Query adapter LUID for feature support checks
    sl::AdapterInfo adapterInfo{};
    LUID adapterLuid{};
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(m_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                adapterLuid = desc.AdapterLuid;
                adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&adapterLuid);
                adapterInfo.deviceLUIDSizeInBytes = sizeof(adapterLuid);
                Log::Info("SLDX11Backend: Adapter = %ls", desc.Description);
            }
            adapter->Release();
        }
        dxgiDev->Release();
    }

    if (g_slIsFeatureSupported) {
        m_dlssSupported   = (g_slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo) == sl::Result::eOk);
        m_reflexSupported = (g_slIsFeatureSupported(sl::kFeatureReflex, adapterInfo) == sl::Result::eOk);
        m_pclSupported    = (g_slIsFeatureSupported(sl::kFeaturePCL, adapterInfo) == sl::Result::eOk);
    }

    if (m_dlssSupported) {
        g_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*&>(g_slDLSSSetOptions));
        g_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*&>(g_slDLSSGetOptimalSettings));
    }
    if (m_reflexSupported) {
        g_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", reinterpret_cast<void*&>(g_slReflexSetOptions));
        g_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", reinterpret_cast<void*&>(g_slReflexSleep));
    }
    if (m_pclSupported) {
        g_slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", reinterpret_cast<void*&>(g_slPCLSetMarker));
    }

    EnsureBlitPipeline();

    m_initialized = true;
    m_status = m_dlssSupported
        ? (m_reflexSupported ? "Ready (DLSS 4.5 + Reflex)" : "Ready (DLSS 4.5)")
        : "Streamline loaded, DLSS NOT supported on this adapter";
    Log::Info("SLDX11Backend: %s | DLSS=%d Reflex=%d PCL=%d",
        m_status.c_str(), m_dlssSupported ? 1 : 0, m_reflexSupported ? 1 : 0, m_pclSupported ? 1 : 0);
    return m_dlssSupported;
}

void SLDX11Backend::ReleaseStagingTextures() {
    if (m_inputColorRTV)  { m_inputColorRTV->Release();  m_inputColorRTV = nullptr; }
    if (m_inputColorTex)  { m_inputColorTex->Release();  m_inputColorTex = nullptr; }
    if (m_outputColorSRV) { m_outputColorSRV->Release(); m_outputColorSRV = nullptr; }
    if (m_outputColorTex) { m_outputColorTex->Release(); m_outputColorTex = nullptr; }
    if (m_depthCopyTex)   { m_depthCopyTex->Release();   m_depthCopyTex = nullptr; }
    m_inW = m_inH = m_outW = m_outH = 0;
    m_inFmt = m_outFmt = DXGI_FORMAT_UNKNOWN;
}

void SLDX11Backend::ReleaseBlitViewCaches() {
    for (auto& entry : m_srcSRVCache) {
        if (entry.second) entry.second->Release();
        if (entry.first)  entry.first->Release();
    }
    m_srcSRVCache.clear();

    for (auto& entry : m_dstRTVCache) {
        if (entry.second) entry.second->Release();
        if (entry.first)  entry.first->Release();
    }
    m_dstRTVCache.clear();
}

bool SLDX11Backend::EnsureBlitPipeline() {
    if (m_blitVS && m_blitPS && m_linearSampler) return true;

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kBlitHLSL, std::strlen(kBlitHLSL), nullptr, nullptr, nullptr,
            "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &err))) {
        if (err) err->Release();
        return false;
    }
    if (FAILED(D3DCompile(kBlitHLSL, std::strlen(kBlitHLSL), nullptr, nullptr, nullptr,
            "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &err))) {
        if (err) err->Release();
        vsBlob->Release();
        return false;
    }

    m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_blitVS);
    m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_blitPS);
    vsBlob->Release();
    psBlob->Release();

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    m_device->CreateSamplerState(&sd, &m_linearSampler);

    if (!g_blitCB) {
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = 16;
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        m_device->CreateBuffer(&cbDesc, nullptr, &g_blitCB);
    }

    return m_blitVS && m_blitPS && m_linearSampler && g_blitCB;
}

void SLDX11Backend::ReleaseBlitPipeline() {
    if (g_blitCB) { g_blitCB->Release(); g_blitCB = nullptr; }
    if (m_linearSampler) { m_linearSampler->Release(); m_linearSampler = nullptr; }
    if (m_blitPS) { m_blitPS->Release(); m_blitPS = nullptr; }
    if (m_blitVS) { m_blitVS->Release(); m_blitVS = nullptr; }
    m_lastBlitUVX = -1.0f;
    m_lastBlitUVY = -1.0f;
}

ID3D11ShaderResourceView* SLDX11Backend::GetOrCreateSrcSRV(ID3D11Texture2D* src, DXGI_FORMAT fmt) {
    if (!src || !m_device) return nullptr;
    for (const auto& entry : m_srcSRVCache) {
        if (entry.first == src) return entry.second;
    }

    if (m_srcSRVCache.size() >= 16) {
        for (auto& entry : m_srcSRVCache) {
            if (entry.second) entry.second->Release();
            if (entry.first)  entry.first->Release();
        }
        m_srcSRVCache.clear();
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = ToTypedColorFormat(fmt);
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(m_device->CreateShaderResourceView(src, &srvDesc, &srv)) || !srv) {
        return nullptr;
    }
    src->AddRef();
    m_srcSRVCache.emplace_back(src, srv);
    return srv;
}

ID3D11RenderTargetView* SLDX11Backend::GetOrCreateDstRTV(ID3D11Texture2D* dst, DXGI_FORMAT fmt) {
    if (!dst || !m_device) return nullptr;
    for (const auto& entry : m_dstRTVCache) {
        if (entry.first == dst) return entry.second;
    }

    if (m_dstRTVCache.size() >= 16) {
        for (auto& entry : m_dstRTVCache) {
            if (entry.second) entry.second->Release();
            if (entry.first)  entry.first->Release();
        }
        m_dstRTVCache.clear();
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = ToTypedColorFormat(fmt);
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;

    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(m_device->CreateRenderTargetView(dst, &rtvDesc, &rtv)) || !rtv) {
        return nullptr;
    }
    dst->AddRef();
    m_dstRTVCache.emplace_back(dst, rtv);
    return rtv;
}

void SLDX11Backend::BlitCached(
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
        if (SUCCEEDED(ctx->Map(g_blitCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            float* uv = static_cast<float*>(mapped.pData);
            uv[0] = uvX;
            uv[1] = uvY;
            uv[2] = 0.0f;
            uv[3] = 0.0f;
            ctx->Unmap(g_blitCB, 0);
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
    ctx->PSSetConstantBuffers(0, 1, &g_blitCB);
    ctx->PSSetShaderResources(0, 1, &srcSRV);
    ctx->PSSetSamplers(0, 1, &m_linearSampler);
    ctx->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
    ctx->PSSetShaderResources(0, 1, nullSRV);
}

bool SLDX11Backend::EnsureStagingTextures(
    uint32_t renderW, uint32_t renderH,
    uint32_t displayW, uint32_t displayH,
    DXGI_FORMAT /*srcFmt*/, DXGI_FORMAT /*dstFmt*/
) {
    // Always use R8G8B8A8_UNORM (fmt=28): guaranteed UAV + SRV + RTV support in NGXCubinD3D11
    constexpr DXGI_FORMAT kStagingFmt = DXGI_FORMAT_R8G8B8A8_UNORM;

    if (m_inputColorTex && m_outputColorTex &&
        m_inW == renderW && m_inH == renderH && m_outW == displayW && m_outH == displayH &&
        m_inFmt == kStagingFmt && m_outFmt == kStagingFmt) {
        return true;
    }

    ReleaseStagingTextures();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = renderW;
    desc.Height = renderH;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = kStagingFmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_inputColorTex))) {
        Log::Error("SLDX11Backend: Failed to create staging input color (%ux%u R8G8B8A8_UNORM).",
            renderW, renderH);
        return false;
    }

    desc.Width = displayW;
    desc.Height = displayH;
    desc.Format = kStagingFmt;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_outputColorTex))) {
        Log::Error("SLDX11Backend: Failed to create staging output color (%ux%u R8G8B8A8_UNORM).",
            displayW, displayH);
        ReleaseStagingTextures();
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = kStagingFmt;
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;
    if (FAILED(m_device->CreateRenderTargetView(m_inputColorTex, &rtvDesc, &m_inputColorRTV))) {
        Log::Error("SLDX11Backend: Failed to create staging input RTV.");
        ReleaseStagingTextures();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = kStagingFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    if (FAILED(m_device->CreateShaderResourceView(m_outputColorTex, &srvDesc, &m_outputColorSRV))) {
        Log::Error("SLDX11Backend: Failed to create staging output SRV.");
        ReleaseStagingTextures();
        return false;
    }

    m_inW = renderW;
    m_inH = renderH;
    m_outW = displayW;
    m_outH = displayH;
    m_inFmt = kStagingFmt;
    m_outFmt = kStagingFmt;

    Log::Info("SLDX11Backend: Allocated R8G8B8A8_UNORM staging textures in=%ux%u out=%ux%u.",
        renderW, renderH, displayW, displayH);
    return true;
}

void SLDX11Backend::Shutdown() {
    ReleaseBlitViewCaches();
    ReleaseBlitPipeline();
    ReleaseStagingTextures();

    if (m_slInited && g_slFreeResources) {
        g_slFreeResources(sl::kFeatureDLSS, kMainViewport);
    }

    if (m_slProxySwapChain) {
        m_slProxySwapChain->Release();
        m_slProxySwapChain = nullptr;
    }

    if (m_slInited && g_slShutdown) {
        g_slShutdown();
        m_slInited = false;
    }

    if (m_nativeSwapChain) { m_nativeSwapChain->Release(); m_nativeSwapChain = nullptr; }
    if (m_context) { m_context->Release(); m_context = nullptr; }
    if (m_device) { m_device->Release(); m_device = nullptr; }

    if (m_slModule) {
        FreeLibrary(m_slModule);
        m_slModule = nullptr;
    }

    m_initialized = false;
    m_dlssSupported = false;
    m_reflexSupported = false;
    m_pclSupported = false;
    m_lastReflexMode = -1;
    m_lastReflexFpsCap = -1;
    m_cachedSPMode = -1;
    m_cachedSPDisplayW = 0;
    m_cachedSPDisplayH = 0;
    m_lastSLMode = -1;
    m_lastSLPreset = -1;
    m_lastSLOutW = 0;
    m_lastSLOutH = 0;
    m_forceDefaultPresetFallback = false;
    m_fallbackMode = -1;
    m_fallbackRequestedPreset = -1;
    m_lastEvalFailMode = -1;
    m_lastEvalFailPreset = -1;
    g_activeFrameToken = nullptr;
    g_slReflexSleep = nullptr;
}

bool SLDX11Backend::Resize(uint32_t /*displayWidth*/, uint32_t /*displayHeight*/) {
    if (m_slInited && g_slFreeResources) {
        g_slFreeResources(sl::kFeatureDLSS, kMainViewport);
    }
    ReleaseBlitViewCaches();
    ReleaseStagingTextures();
    m_cachedSPMode = -1;
    m_lastSLMode = -1;
    m_lastSLPreset = -1;
    m_lastSLOutW = 0;
    m_lastSLOutH = 0;
    return true;
}

float SLDX11Backend::GetOptimalScreenPercentage(UpscalerMode mode, uint32_t displayWidth, uint32_t displayHeight) {
    if (!m_dlssSupported || !g_slDLSSGetOptimalSettings || displayWidth == 0 || displayHeight == 0) {
        return FallbackScreenPercentage(mode);
    }

    if (mode == UpscalerMode::DLAA) {
        return 100.0f;
    }

    const int modeInt = static_cast<int>(mode);
    if (m_cachedSPMode == modeInt && m_cachedSPDisplayW == displayWidth && m_cachedSPDisplayH == displayHeight) {
        return m_cachedSPValue;
    }

    sl::DLSSOptions opts{};
    opts.mode = ToSLMode(mode);
    opts.outputWidth = displayWidth;
    opts.outputHeight = displayHeight;

    float result = FallbackScreenPercentage(mode);
    sl::DLSSOptimalSettings settings{};
    if (g_slDLSSGetOptimalSettings(opts, settings) == sl::Result::eOk && settings.optimalRenderWidth > 0) {
        const float spW = static_cast<float>(settings.optimalRenderWidth) / static_cast<float>(displayWidth);
        const float spH = (settings.optimalRenderHeight > 0)
            ? (static_cast<float>(settings.optimalRenderHeight) / static_cast<float>(displayHeight))
            : spW;
        float sp = (std::max)(spW, spH) * 100.0f;
        if (settings.renderHeightMax > 0 &&
            static_cast<uint32_t>(std::lround(static_cast<double>(displayHeight) * sp / 100.0)) > settings.renderHeightMax) {
            sp = 0.5f * (spW + spH) * 100.0f;
        }
        result = std::clamp(sp, 33.34f, 100.0f);
        Log::Info(
            "SLDX11Backend: OptimalSettings mode=%d display=%ux%u -> opt=%ux%u min=%ux%u max=%ux%u SP=%.2f%%",
            modeInt, displayWidth, displayHeight,
            settings.optimalRenderWidth, settings.optimalRenderHeight,
            settings.renderWidthMin, settings.renderHeightMin,
            settings.renderWidthMax, settings.renderHeightMax,
            result);
    }

    m_cachedSPMode = modeInt;
    m_cachedSPDisplayW = displayWidth;
    m_cachedSPDisplayH = displayHeight;
    m_cachedSPValue = result;
    return result;
}

void SLDX11Backend::UpdateReflex(int reflexMode, int fpsCap) {
    if (!m_reflexSupported || !g_slReflexSetOptions ||
        (reflexMode == m_lastReflexMode && fpsCap == m_lastReflexFpsCap)) {
        return;
    }

    sl::ReflexOptions opts{};
    switch (reflexMode) {
    case 1:  opts.mode = sl::ReflexMode::eLowLatency; break;
    case 2:  opts.mode = sl::ReflexMode::eLowLatencyWithBoost; break;
    default: opts.mode = sl::ReflexMode::eOff; break;
    }
    opts.frameLimitUs = (fpsCap > 0) ? (1000000u / static_cast<uint32_t>(fpsCap)) : 0u;
    opts.useMarkersToOptimize = false;

    const sl::Result res = g_slReflexSetOptions(opts);
    if (res == sl::Result::eOk) {
        m_lastReflexMode = reflexMode;
        m_lastReflexFpsCap = fpsCap;
        Log::Info("SLDX11Backend: Reflex mode=%d fpsCap=%d (limitUs=%u).", reflexMode, fpsCap, opts.frameLimitUs);
    } else {
        Log::Warn("SLDX11Backend: slReflexSetOptions failed (%d).", static_cast<int>(res));
    }
}

void SLDX11Backend::ReflexSleep() {
    if (!m_reflexSupported || !g_slReflexSleep || !g_activeFrameToken) {
        return;
    }
    if (m_lastReflexMode <= 0 && m_lastReflexFpsCap <= 0) {
        return;
    }
    g_slReflexSleep(*g_activeFrameToken);
}

void SLDX11Backend::SetReflexMarker(ReflexMarker marker, uint64_t /*frameId*/) {
    if (!m_pclSupported || !g_slPCLSetMarker || !g_activeFrameToken) {
        return;
    }

    sl::PCLMarker slMarker = sl::PCLMarker::eSimulationStart;
    switch (marker) {
    case ReflexMarker::SimulationStart:   slMarker = sl::PCLMarker::eSimulationStart; break;
    case ReflexMarker::SimulationEnd:     slMarker = sl::PCLMarker::eSimulationEnd; break;
    case ReflexMarker::RenderSubmitStart: slMarker = sl::PCLMarker::eRenderSubmitStart; break;
    case ReflexMarker::RenderSubmitEnd:   slMarker = sl::PCLMarker::eRenderSubmitEnd; break;
    case ReflexMarker::PresentStart:      slMarker = sl::PCLMarker::ePresentStart; break;
    case ReflexMarker::PresentEnd:        slMarker = sl::PCLMarker::ePresentEnd; break;
    }
    g_slPCLSetMarker(slMarker, *g_activeFrameToken);
}

bool SLDX11Backend::PresentViaStreamline(UINT syncInterval, UINT flags, HRESULT& outHr) {
    if (!m_slProxySwapChain) {
        return false;
    }
    outHr = m_slProxySwapChain->Present(syncInterval, flags);
    return true;
}

bool SLDX11Backend::EvaluateSR(const FrameInputs& inputs, UpscalerMode mode, DLSSPreset preset) {
    if (!m_initialized || !m_dlssSupported || !m_context ||
        !inputs.colorIn || !inputs.colorOut || !inputs.depth || !inputs.fullMotionVecs) {
        return false;
    }

    if (!g_slDLSSSetOptions || !g_slEvaluateFeature || !g_slSetTagForFrame || !g_slSetConstants) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{}, dstDesc{}, depthDesc{}, mvecDesc{};
    inputs.colorIn->GetDesc(&srcDesc);
    inputs.colorOut->GetDesc(&dstDesc);
    inputs.depth->GetDesc(&depthDesc);
    inputs.fullMotionVecs->GetDesc(&mvecDesc);

    // Reject invalid non-color formats (e.g. R16_FLOAT = 54) that crash NGXCubinD3D11
    if (!IsValidColorFormat(srcDesc.Format) || !IsValidColorFormat(dstDesc.Format)) {
        m_status = "Skipped invalid color format (src=" + std::to_string(static_cast<unsigned>(srcDesc.Format))
                 + " dst=" + std::to_string(static_cast<unsigned>(dstDesc.Format)) + ")";
        return false;
    }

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

    if (!EnsureStagingTextures(renderW, renderH, displayW, displayH, srcDesc.Format, dstDesc.Format)) {
        return false;
    }

    // Copy or blit active render subregion from UE4 colorIn -> R8G8B8A8_UNORM staging input
    if (IsCopyCompatibleRGBA8(srcDesc.Format)) {
        if (srcDesc.Width == renderW && srcDesc.Height == renderH) {
            m_context->CopyResource(m_inputColorTex, inputs.colorIn);
        } else {
            D3D11_BOX box{ 0, 0, 0, renderW, renderH, 1 };
            m_context->CopySubresourceRegion(m_inputColorTex, 0, 0, 0, 0, inputs.colorIn, 0, &box);
        }
    } else {
        ID3D11ShaderResourceView* srcSRV = GetOrCreateSrcSRV(inputs.colorIn, srcDesc.Format);
        if (srcSRV && m_inputColorRTV) {
            BlitCached(m_context, srcSRV, m_inputColorRTV, srcDesc.Width, srcDesc.Height, renderW, renderH);
        }
    }

    m_frameCounter++;
    sl::FrameToken* token = nullptr;
    if (g_slGetNewFrameToken(token, &m_frameCounter) != sl::Result::eOk || !token) {
        m_status = "slGetNewFrameToken failed";
        return false;
    }
    g_activeFrameToken = token;

    // Set common per-frame constants
    sl::Constants consts{};
    CopyFloat4x4ToSL(inputs.cameraViewToClip, consts.cameraViewToClip);
    CopyFloat4x4ToSL(inputs.clipToCameraView, consts.clipToCameraView);
    CopyFloat4x4ToSL(inputs.clipToPrevClip, consts.clipToPrevClip);
    CopyFloat4x4ToSL(inputs.prevClipToClip, consts.prevClipToClip);
    consts.jitterOffset = sl::float2(inputs.jitterX, inputs.jitterY);
    consts.mvecScale = sl::float2(1.0f / static_cast<float>(renderW), 1.0f / static_cast<float>(renderH));
    consts.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    consts.cameraPos = sl::float3(inputs.cameraPos[0], inputs.cameraPos[1], inputs.cameraPos[2]);
    consts.cameraRight = sl::float3(inputs.cameraRight[0], inputs.cameraRight[1], inputs.cameraRight[2]);
    consts.cameraUp = sl::float3(inputs.cameraUp[0], inputs.cameraUp[1], inputs.cameraUp[2]);
    consts.cameraFwd = sl::float3(inputs.cameraFwd[0], inputs.cameraFwd[1], inputs.cameraFwd[2]);
    consts.cameraNear = inputs.nearPlane;
    consts.cameraFar = 1000000.0f;
    consts.cameraFOV = inputs.fovY;
    consts.cameraAspectRatio = inputs.aspect;
    consts.depthInverted = sl::Boolean::eTrue;
    consts.cameraMotionIncluded = sl::Boolean::eTrue;
    consts.motionVectors3D = sl::Boolean::eFalse;
    consts.reset = inputs.cameraReset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.orthographicProjection = sl::Boolean::eFalse;
    consts.motionVectorsDilated = sl::Boolean::eFalse;
    consts.motionVectorsJittered = sl::Boolean::eFalse;

    sl::Result res = g_slSetConstants(consts, *token, kMainViewport);
    if (res != sl::Result::eOk) {
        m_status = "slSetConstants failed (" + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }

    // Resolve effective mode from actual renderW/displayW so live mode switches never trigger 0xbad00005
    const sl::DLSSMode effectiveMode = ResolveEffectiveSLMode(mode, renderW, renderH, displayW, displayH);
    const int effModeInt = static_cast<int>(effectiveMode);
    const int presetInt = static_cast<int>(preset);
    const bool useDefaultFallback =
        m_forceDefaultPresetFallback &&
        m_fallbackMode == effModeInt &&
        m_fallbackRequestedPreset == presetInt;
    const sl::DLSSPreset effectivePreset = useDefaultFallback ? sl::DLSSPreset::eDefault : ToSLPreset(preset);
    const int effPresetInt = static_cast<int>(effectivePreset);

    auto applyDLSSOptions = [&](sl::DLSSPreset slPreset) -> sl::Result {
        sl::DLSSOptions dlssOpts{};
        dlssOpts.mode = effectiveMode;
        dlssOpts.outputWidth = displayW;
        dlssOpts.outputHeight = displayH;
        dlssOpts.colorBuffersHDR = sl::Boolean::eFalse; // Post-tonemap LDR path for UE 4.5
        dlssOpts.useAutoExposure = sl::Boolean::eTrue;
        dlssOpts.alphaUpscalingEnabled = sl::Boolean::eFalse;
        dlssOpts.dlaaPreset = slPreset;
        dlssOpts.qualityPreset = slPreset;
        dlssOpts.balancedPreset = slPreset;
        dlssOpts.performancePreset = slPreset;
        dlssOpts.ultraPerformancePreset = slPreset;
        dlssOpts.ultraQualityPreset = slPreset;
        return g_slDLSSSetOptions(kMainViewport, dlssOpts);
    };

    // Only call slDLSSSetOptions when mode, preset, or output dimensions actually change
    if (m_lastSLMode != effModeInt || m_lastSLPreset != effPresetInt ||
        m_lastSLOutW != displayW || m_lastSLOutH != displayH) {
        res = applyDLSSOptions(effectivePreset);
        if (res != sl::Result::eOk) {
            m_status = "slDLSSSetOptions failed (" + std::to_string(static_cast<int>(res)) + ")";
            return false;
        }
        m_lastSLMode = effModeInt;
        m_lastSLPreset = effPresetInt;
        m_lastSLOutW = displayW;
        m_lastSLOutH = displayH;
    }

    // Tag clean non-typeless DX11 resources (R8G8B8A8_UNORM, R32_FLOAT, R16G16_FLOAT)
    sl::Resource colorInRes{ sl::ResourceType::eTex2d, m_inputColorTex, nullptr, nullptr };
    sl::Resource colorOutRes{ sl::ResourceType::eTex2d, m_outputColorTex, nullptr, nullptr };
    sl::Resource depthRes{ sl::ResourceType::eTex2d, inputs.depth, nullptr, nullptr };
    sl::Resource mvecRes{ sl::ResourceType::eTex2d, inputs.fullMotionVecs, nullptr, nullptr };
    colorInRes.nativeFormat = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
    colorOutRes.nativeFormat = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
    depthRes.nativeFormat = static_cast<uint32_t>(ToDepthSRVFormat(depthDesc.Format));
    mvecRes.nativeFormat = static_cast<uint32_t>(mvecDesc.Format);

    sl::Extent renderExtent{ 0, 0, renderW, renderH };
    sl::Extent displayExtent{ 0, 0, displayW, displayH };

    sl::ResourceTag tags[] = {
        sl::ResourceTag(&colorInRes,  sl::kBufferTypeScalingInputColor,  sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
        sl::ResourceTag(&colorOutRes, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &displayExtent),
        sl::ResourceTag(&depthRes,    sl::kBufferTypeDepth,              sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
        sl::ResourceTag(&mvecRes,     sl::kBufferTypeMotionVectors,      sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
    };

    res = g_slSetTagForFrame(*token, kMainViewport, tags, _countof(tags), m_context);
    if (res != sl::Result::eOk) {
        m_status = "slSetTagForFrame failed (" + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }

    const sl::BaseStructure* evalInputs[] = { &kMainViewport };
    res = g_slEvaluateFeature(sl::kFeatureDLSS, *token, evalInputs, _countof(evalInputs), m_context);
    if (res != sl::Result::eOk) {
        if (m_lastEvalFailMode != effModeInt || m_lastEvalFailPreset != effPresetInt) {
            m_lastEvalFailMode = effModeInt;
            m_lastEvalFailPreset = effPresetInt;
            Log::Error(
                "SLDX11Backend: slEvaluateFeature(DLSS) failed code=%d render=%ux%u display=%ux%u mode=%d preset=%d",
                static_cast<int>(res), renderW, renderH, displayW, displayH, effModeInt, effPresetInt);
        }

        if (preset != DLSSPreset::Default && !useDefaultFallback) {
            m_forceDefaultPresetFallback = true;
            m_fallbackMode = effModeInt;
            m_fallbackRequestedPreset = presetInt;
            m_lastSLPreset = -1;
            if (applyDLSSOptions(sl::DLSSPreset::eDefault) == sl::Result::eOk) {
                m_lastSLPreset = static_cast<int>(sl::DLSSPreset::eDefault);
                res = g_slEvaluateFeature(sl::kFeatureDLSS, *token, evalInputs, _countof(evalInputs), m_context);
                if (res == sl::Result::eOk) {
                    Log::Info("SLDX11Backend: Auto-fallback to Default DLSS preset succeeded (mode=%d).", effModeInt);
                }
            }
        }

        if (res != sl::Result::eOk) {
            m_status = "slEvaluateFeature(DLSS) failed (" + std::to_string(static_cast<int>(res)) + ")";
            return false;
        }
    }

    // Copy/blit upscaled output back into UE4's render target
    if (IsCopyCompatibleRGBA8(dstDesc.Format)) {
        if (dstDesc.Width == displayW && dstDesc.Height == displayH) {
            m_context->CopyResource(inputs.colorOut, m_outputColorTex);
        } else {
            D3D11_BOX box{ 0, 0, 0, displayW, displayH, 1 };
            m_context->CopySubresourceRegion(inputs.colorOut, 0, 0, 0, 0, m_outputColorTex, 0, &box);
        }
    } else {
        ID3D11RenderTargetView* dstRTV = GetOrCreateDstRTV(inputs.colorOut, dstDesc.Format);
        if (m_outputColorSRV && dstRTV) {
            BlitCached(m_context, m_outputColorSRV, dstRTV, displayW, displayH, displayW, displayH);
        }
    }

    m_status = "Active - DLSS 4.5 evaluating";
    return true;
}

bool SLDX11Backend::EvaluateFG(const FrameInputs& /*inputs*/, int /*multiplier*/) {
    return false;
}

std::string SLDX11Backend::GetStatusString() const {
    return m_status;
}

} // namespace ArkDLSS
