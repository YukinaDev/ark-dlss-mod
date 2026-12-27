#include "upscaler/sl_dx12_backend.h"
#include "core/logger.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>

#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

namespace ArkDLSS {

namespace {

// Streamline core exports resolved dynamically from ark_dlss_sl\sl.interposer.dll
PFun_slInit*               g12_slInit = nullptr;
PFun_slShutdown*           g12_slShutdown = nullptr;
PFun_slIsFeatureSupported* g12_slIsFeatureSupported = nullptr;
PFun_slSetD3DDevice*       g12_slSetD3DDevice = nullptr;
PFun_slUpgradeInterface*   g12_slUpgradeInterface = nullptr;
PFun_slGetFeatureFunction* g12_slGetFeatureFunction = nullptr;
PFun_slGetNewFrameToken*   g12_slGetNewFrameToken = nullptr;
PFun_slSetTagForFrame*     g12_slSetTagForFrame = nullptr;
PFun_slSetConstants*       g12_slSetConstants = nullptr;
PFun_slEvaluateFeature*    g12_slEvaluateFeature = nullptr;
PFun_slFreeResources*      g12_slFreeResources = nullptr;

// Feature exports
PFun_slDLSSSetOptions*         g12_slDLSSSetOptions = nullptr;
PFun_slDLSSGetOptimalSettings* g12_slDLSSGetOptimalSettings = nullptr;
PFun_slDLSSGSetOptions*        g12_slDLSSGSetOptions = nullptr;
PFun_slDLSSGGetState*          g12_slDLSSGGetState = nullptr;
PFun_slReflexSetOptions*       g12_slReflexSetOptions = nullptr;
PFun_slReflexSleep*            g12_slReflexSleep = nullptr;
PFun_slPCLSetMarker*           g12_slPCLSetMarker = nullptr;

sl::FrameToken* g12_activeFrameToken = nullptr;
const sl::ViewportHandle kMainViewport12(0u);

void Streamline12LogCallback(sl::LogType type, const char* msg) {
    if (!msg) return;
    switch (type) {
    case sl::LogType::eError: Log::Error("[SL12] %s", msg); break;
    case sl::LogType::eWarn:  Log::Warn("[SL12] %s", msg); break;
    default:                  break;
    }
}

sl::DLSSMode ToSLMode12(UpscalerMode mode) {
    switch (mode) {
    case UpscalerMode::DLAA:             return sl::DLSSMode::eDLAA;
    case UpscalerMode::Quality:          return sl::DLSSMode::eMaxQuality;
    case UpscalerMode::Balanced:         return sl::DLSSMode::eBalanced;
    case UpscalerMode::Performance:      return sl::DLSSMode::eMaxPerformance;
    case UpscalerMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
    default:                             return sl::DLSSMode::eMaxQuality;
    }
}

sl::DLSSMode ResolveEffectiveSLMode12(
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

sl::DLSSPreset ToSLPreset12(DLSSPreset preset) {
    switch (preset) {
    case DLSSPreset::PresetM: return sl::DLSSPreset::ePresetM;
    case DLSSPreset::PresetL: return sl::DLSSPreset::ePresetL;
    case DLSSPreset::PresetK: return sl::DLSSPreset::ePresetK;
    default:                  return sl::DLSSPreset::eDefault;
    }
}

float FallbackScreenPercentage12(UpscalerMode mode) {
    switch (mode) {
    case UpscalerMode::DLAA:             return 100.0f;
    case UpscalerMode::Quality:          return 66.7f;
    case UpscalerMode::Balanced:         return 58.0f;
    case UpscalerMode::Performance:      return 50.0f;
    case UpscalerMode::UltraPerformance: return 33.3f;
    default:                             return 66.7f;
    }
}

std::wstring GetHostDir12() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0) return L".";
    return std::filesystem::path(std::wstring(buf, len)).parent_path().wstring();
}

void CopyFloat4x4ToSL12(const float in[16], sl::float4x4& out) {
    for (int r = 0; r < 4; ++r) {
        out.row[r] = sl::float4(in[r * 4 + 0], in[r * 4 + 1], in[r * 4 + 2], in[r * 4 + 3]);
    }
}

std::string FormatDLSSGStatus(sl::DLSSGStatus status) {
    if (status == sl::DLSSGStatus::eOk) return "OK";
    std::string out;
    if (status & sl::DLSSGStatus::eFailResolutionTooLow) out += "ResolutionTooLow ";
    if (status & sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime) out += "ReflexMissing ";
    if (status & sl::DLSSGStatus::eFailHDRFormatNotSupported) out += "HDRUnsupported ";
    if (status & sl::DLSSGStatus::eFailCommonConstantsInvalid) out += "InvalidConstants ";
    if (status & sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled) out += "NoBackBufferIdx ";
    if (out.empty()) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "Code(0x%X)", static_cast<unsigned>(status));
        return buf;
    }
    return out;
}

} // namespace

BackendCapabilities SLDX12Backend::GetCapabilities() const {
    BackendCapabilities caps{};
    caps.supportsDLSSSR = m_dlssSupported.load(std::memory_order_relaxed);
    caps.supportsDLSSG = m_dlssgSupported.load(std::memory_order_relaxed);
    caps.supportsMultiFG = caps.supportsDLSSG && (GetMaxFGMultiplier() > 2);
    caps.supportsReflex = m_reflexSupported.load(std::memory_order_relaxed);
    caps.maxFGMultiplier = GetMaxFGMultiplier();
    return caps;
}

void SLDX12Backend::SetStatus(const std::string& msg) {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    m_status = msg;
}

void SLDX12Backend::SetFGStatus(const std::string& msg) {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    m_fgStatus = msg;
}

std::string SLDX12Backend::GetStatusString() const {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    return m_status;
}

std::string SLDX12Backend::GetFGStatusString() const {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    return m_fgStatus;
}

bool SLDX12Backend::Initialize(void* /*nativeDevice*/, void* /*nativeSwapChain*/) {
    // Stage 3 uses InitializePreSwapChain() inside DX12Companion::Initialize().
    return m_initialized.load(std::memory_order_acquire);
}

bool SLDX12Backend::InitializePreSwapChain(
    IDXGIAdapter* adapter,
    ID3D12Device* nativeDevice,
    IDXGIFactory4*& ioFactory,
    ID3D12CommandQueue*& ioQueue
) {
    if (m_initialized.load(std::memory_order_acquire)) return true;
    if (!nativeDevice || !ioFactory || !ioQueue) {
        SetStatus("Invalid DX12 device/factory/queue");
        return false;
    }

    const std::wstring pluginDir = (std::filesystem::path(GetHostDir12()) / L"ark_dlss_sl").wstring();
    const std::wstring interposerPath = (std::filesystem::path(pluginDir) / L"sl.interposer.dll").wstring();
    const std::wstring logDir = (std::filesystem::path(pluginDir) / L"logs").wstring();

    if (!std::filesystem::exists(interposerPath)) {
        SetStatus("Missing ark_dlss_sl\\sl.interposer.dll (run deploy.ps1)");
        SetFGStatus("Unavailable (missing Streamline DLLs)");
        Log::Warn("SLDX12Backend: Missing %ls", interposerPath.c_str());
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(logDir, ec);

    m_slModule = LoadLibraryW(interposerPath.c_str());
    if (!m_slModule) {
        SetStatus("LoadLibrary(sl.interposer.dll) failed");
        Log::Error("SLDX12Backend: LoadLibrary failed (err=%lu)", GetLastError());
        return false;
    }

#define LOAD_SL12_SYM(name) g12_##name = reinterpret_cast<PFun_##name*>(GetProcAddress(m_slModule, #name))
    LOAD_SL12_SYM(slInit);
    LOAD_SL12_SYM(slShutdown);
    LOAD_SL12_SYM(slIsFeatureSupported);
    LOAD_SL12_SYM(slSetD3DDevice);
    LOAD_SL12_SYM(slUpgradeInterface);
    LOAD_SL12_SYM(slGetFeatureFunction);
    LOAD_SL12_SYM(slGetNewFrameToken);
    LOAD_SL12_SYM(slSetTagForFrame);
    LOAD_SL12_SYM(slSetConstants);
    LOAD_SL12_SYM(slEvaluateFeature);
    LOAD_SL12_SYM(slFreeResources);
#undef LOAD_SL12_SYM

    if (!g12_slInit || !g12_slShutdown || !g12_slSetD3DDevice || !g12_slUpgradeInterface ||
        !g12_slGetFeatureFunction || !g12_slGetNewFrameToken || !g12_slSetTagForFrame ||
        !g12_slSetConstants || !g12_slEvaluateFeature) {
        SetStatus("Failed to resolve Streamline DX12 exports");
        Log::Error("SLDX12Backend: Missing core exports in sl.interposer.dll");
        Shutdown();
        return false;
    }

    const wchar_t* pluginPaths[] = { pluginDir.c_str() };
    const sl::Feature features[] = {
        sl::kFeatureDLSS,
        sl::kFeatureDLSS_G,
        sl::kFeaturePCL,
        sl::kFeatureReflex
    };

    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eOff;
    pref.pathsToPlugins = pluginPaths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = logDir.c_str();
    pref.logMessageCallback = Streamline12LogCallback;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking
               | sl::PreferenceFlags::eUseManualHooking
               | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = _countof(features);
    pref.applicationId = 231313132;
    pref.engine = sl::EngineType::eUnreal;
    pref.engineVersion = "4.5";
    pref.renderAPI = sl::RenderAPI::eD3D12;

    sl::Result res = g12_slInit(pref, sl::kSDKVersion);
    if (res != sl::Result::eOk) {
        SetStatus("slInit(DX12) failed (" + std::to_string(static_cast<int>(res)) + ")");
        Log::Error("SLDX12Backend: slInit(DX12) failed (code=%d)", static_cast<int>(res));
        Shutdown();
        return false;
    }
    m_slInited = true;

    m_nativeDevice = nativeDevice;
    m_nativeDevice->AddRef();

    res = g12_slSetD3DDevice(m_nativeDevice);
    if (res != sl::Result::eOk) {
        SetStatus("slSetD3DDevice(DX12) failed (" + std::to_string(static_cast<int>(res)) + ")");
        Log::Error("SLDX12Backend: slSetD3DDevice(DX12) failed (code=%d)", static_cast<int>(res));
        Shutdown();
        return false;
    }

    // Upgrade Factory in-place so CreateSwapChainForHwnd returns Streamline's FG SwapChainProxy.
    // (Streamline v2.14.16 does not wrap ID3D12CommandQueue; calling slUpgradeInterface on it returns 30.)
    void* factoryPtr = ioFactory;
    res = g12_slUpgradeInterface(&factoryPtr);
    if (res == sl::Result::eOk && factoryPtr) {
        ioFactory = static_cast<IDXGIFactory4*>(factoryPtr);
        Log::Info("SLDX12Backend: IDXGIFactory4 upgraded to Streamline proxy.");
    } else {
        Log::Warn("SLDX12Backend: slUpgradeInterface(IDXGIFactory4) returned %d.", static_cast<int>(res));
    }

    // Query feature support on target adapter LUID
    sl::AdapterInfo adapterInfo{};
    LUID adapterLuid{};
    if (adapter) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            adapterLuid = desc.AdapterLuid;
            adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&adapterLuid);
            adapterInfo.deviceLUIDSizeInBytes = sizeof(adapterLuid);
            Log::Info("SLDX12Backend: Adapter = %ls", desc.Description);
        }
    }

    sl::Result dlssRes = sl::Result::eErrorNotInitialized;
    sl::Result dlssgRes = sl::Result::eErrorNotInitialized;
    sl::Result reflexRes = sl::Result::eErrorNotInitialized;
    sl::Result pclRes = sl::Result::eErrorNotInitialized;

    if (g12_slIsFeatureSupported) {
        dlssRes   = g12_slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo);
        dlssgRes  = g12_slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);
        reflexRes = g12_slIsFeatureSupported(sl::kFeatureReflex, adapterInfo);
        pclRes    = g12_slIsFeatureSupported(sl::kFeaturePCL, adapterInfo);
    }

    m_dlssSupported.store(dlssRes == sl::Result::eOk, std::memory_order_release);
    m_dlssgSupported.store(dlssgRes == sl::Result::eOk, std::memory_order_release);
    m_reflexSupported.store(reflexRes == sl::Result::eOk, std::memory_order_release);
    m_pclSupported = (pclRes == sl::Result::eOk);

    if (m_dlssSupported.load()) {
        g12_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*&>(g12_slDLSSSetOptions));
        g12_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*&>(g12_slDLSSGetOptimalSettings));
    }
    if (m_dlssgSupported.load()) {
        g12_slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", reinterpret_cast<void*&>(g12_slDLSSGSetOptions));
        g12_slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", reinterpret_cast<void*&>(g12_slDLSSGGetState));
    }
    if (m_reflexSupported.load()) {
        g12_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", reinterpret_cast<void*&>(g12_slReflexSetOptions));
        g12_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", reinterpret_cast<void*&>(g12_slReflexSleep));
    }
    if (m_pclSupported) {
        g12_slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", reinterpret_cast<void*&>(g12_slPCLSetMarker));
    }

    m_initialized.store(true, std::memory_order_release);

    if (m_dlssgSupported.load()) {
        SetFGStatus("Ready (RTX 50 Multi-FG available)");
    } else {
        SetFGStatus("Unsupported (code=" + std::to_string(static_cast<int>(dlssgRes)) + " - check HAGS / sl.dlss_g.dll)");
    }

    if (m_dlssSupported.load()) {
        SetStatus(m_dlssgSupported.load()
            ? "Ready (DX12 DLSS 4.5 + Multi-FG + Reflex)"
            : "Ready (DX12 DLSS 4.5 + Reflex; FG unavailable)");
    } else {
        SetStatus("Streamline DX12 loaded, DLSS NOT supported");
    }

    Log::Info(
        "SLDX12Backend: Init done | DLSS=%d(%d) DLSS_G=%d(%d) Reflex=%d(%d) PCL=%d(%d)",
        m_dlssSupported.load() ? 1 : 0, static_cast<int>(dlssRes),
        m_dlssgSupported.load() ? 1 : 0, static_cast<int>(dlssgRes),
        m_reflexSupported.load() ? 1 : 0, static_cast<int>(reflexRes),
        m_pclSupported ? 1 : 0, static_cast<int>(pclRes)
    );
    return true;
}

void SLDX12Backend::BeginNewFrame() {
    if (!m_initialized.load(std::memory_order_acquire) || !g12_slGetNewFrameToken) return;

    m_frameCounter++;
    sl::FrameToken* token = nullptr;
    if (g12_slGetNewFrameToken(token, &m_frameCounter) != sl::Result::eOk || !token) {
        return;
    }
    g12_activeFrameToken = token;

    if (m_reflexSupported.load(std::memory_order_relaxed) && g12_slReflexSleep &&
        (m_lastReflexMode > 0 || m_lastReflexFpsCap > 0 || m_fgActive.load(std::memory_order_relaxed))) {
        g12_slReflexSleep(*g12_activeFrameToken);
    }

    if (m_pclSupported && g12_slPCLSetMarker) {
        g12_slPCLSetMarker(sl::PCLMarker::eSimulationStart, *g12_activeFrameToken);
        m_simStartSent = true;
    }
}

bool SLDX12Backend::EvaluateSR(const FrameInputs& /*inputs*/, UpscalerMode /*mode*/, DLSSPreset /*preset*/) {
    return false;
}

bool SLDX12Backend::EvaluateSRDX12(
    ID3D12GraphicsCommandList* cmdList,
    const FrameInputs& inputs,
    ID3D12Resource* colorIn,
    ID3D12Resource* colorOut,
    ID3D12Resource* depth,
    ID3D12Resource* mvec,
    UpscalerMode mode,
    DLSSPreset preset
) {
    if (!m_initialized.load(std::memory_order_acquire) || !m_dlssSupported.load(std::memory_order_acquire) ||
        !cmdList || !colorIn || !colorOut || !depth || !mvec) {
        return false;
    }

    if (!g12_slDLSSSetOptions || !g12_slSetConstants || !g12_slSetTagForFrame || !g12_slEvaluateFeature) {
        return false;
    }

    if (!g12_activeFrameToken) {
        BeginNewFrame();
        if (!g12_activeFrameToken) return false;
    }

    const uint32_t renderW = inputs.renderWidth;
    const uint32_t renderH = inputs.renderHeight;
    const uint32_t displayW = inputs.displayWidth;
    const uint32_t displayH = inputs.displayHeight;
    if (renderW == 0 || renderH == 0 || displayW == 0 || displayH == 0) {
        return false;
    }

    if (m_pclSupported && g12_slPCLSetMarker) {
        if (!m_simStartSent) {
            g12_slPCLSetMarker(sl::PCLMarker::eSimulationStart, *g12_activeFrameToken);
            m_simStartSent = true;
        }
        g12_slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *g12_activeFrameToken);
        g12_slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *g12_activeFrameToken);
    }

    // Set common per-frame constants shared by DLSS 4.5 SR and DLSS-G Multi-FG
    sl::Constants consts{};
    CopyFloat4x4ToSL12(inputs.cameraViewToClip, consts.cameraViewToClip);
    CopyFloat4x4ToSL12(inputs.clipToCameraView, consts.clipToCameraView);
    CopyFloat4x4ToSL12(inputs.clipToPrevClip, consts.clipToPrevClip);
    CopyFloat4x4ToSL12(inputs.prevClipToClip, consts.prevClipToClip);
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
    const bool doReset = inputs.cameraReset || (m_forceResetFrames > 0);
    consts.reset = doReset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    consts.orthographicProjection = sl::Boolean::eFalse;
    consts.motionVectorsDilated = sl::Boolean::eFalse;
    consts.motionVectorsJittered = sl::Boolean::eFalse;

    sl::Result res = g12_slSetConstants(consts, *g12_activeFrameToken, kMainViewport12);
    if (res != sl::Result::eOk) {
        SetStatus("DX12 slSetConstants failed (" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    const sl::DLSSMode effectiveMode = ResolveEffectiveSLMode12(mode, renderW, renderH, displayW, displayH);
    const int effModeInt = static_cast<int>(effectiveMode);
    const int presetInt = static_cast<int>(preset);
    const bool useDefaultFallback =
        m_forceDefaultPresetFallback &&
        m_fallbackMode == effModeInt &&
        m_fallbackRequestedPreset == presetInt;
    const sl::DLSSPreset effectivePreset = useDefaultFallback ? sl::DLSSPreset::eDefault : ToSLPreset12(preset);
    const int effPresetInt = static_cast<int>(effectivePreset);

    auto applyDLSSOptions = [&](sl::DLSSPreset slPreset) -> sl::Result {
        sl::DLSSOptions dlssOpts{};
        dlssOpts.mode = effectiveMode;
        dlssOpts.outputWidth = displayW;
        dlssOpts.outputHeight = displayH;
        dlssOpts.colorBuffersHDR = sl::Boolean::eFalse;
        dlssOpts.useAutoExposure = sl::Boolean::eTrue;
        dlssOpts.alphaUpscalingEnabled = sl::Boolean::eFalse;
        dlssOpts.dlaaPreset = slPreset;
        dlssOpts.qualityPreset = slPreset;
        dlssOpts.balancedPreset = slPreset;
        dlssOpts.performancePreset = slPreset;
        dlssOpts.ultraPerformancePreset = slPreset;
        dlssOpts.ultraQualityPreset = slPreset;
        return g12_slDLSSSetOptions(kMainViewport12, dlssOpts);
    };

    if (m_lastSLMode != effModeInt || m_lastSLPreset != effPresetInt ||
        m_lastSLOutW != displayW || m_lastSLOutH != displayH) {
        res = applyDLSSOptions(effectivePreset);
        if (res != sl::Result::eOk) {
            SetStatus("DX12 slDLSSSetOptions failed (" + std::to_string(static_cast<int>(res)) + ")");
            return false;
        }
        m_lastSLMode = effModeInt;
        m_lastSLPreset = effPresetInt;
        m_lastSLOutW = displayW;
        m_lastSLOutH = displayH;
    }

    constexpr uint32_t kSRVState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr uint32_t kUAVState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    sl::Resource colorInRes{ sl::ResourceType::eTex2d, colorIn, kSRVState };
    sl::Resource colorOutRes{ sl::ResourceType::eTex2d, colorOut, kUAVState };
    sl::Resource depthRes{ sl::ResourceType::eTex2d, depth, kSRVState };
    sl::Resource mvecRes{ sl::ResourceType::eTex2d, mvec, kSRVState };

    colorInRes.width = renderW;   colorInRes.height = renderH;   colorInRes.nativeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    colorOutRes.width = displayW; colorOutRes.height = displayH; colorOutRes.nativeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    depthRes.width = renderW;     depthRes.height = renderH;     depthRes.nativeFormat = DXGI_FORMAT_R32_FLOAT;
    mvecRes.width = renderW;      mvecRes.height = renderH;      mvecRes.nativeFormat = DXGI_FORMAT_R16G16_FLOAT;

    sl::Extent renderExtent{ 0, 0, renderW, renderH };
    sl::Extent displayExtent{ 0, 0, displayW, displayH };

    sl::ResourceTag tags[] = {
        sl::ResourceTag(&colorInRes,  sl::kBufferTypeScalingInputColor,  sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent),
        sl::ResourceTag(&colorOutRes, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &displayExtent),
        sl::ResourceTag(&depthRes,    sl::kBufferTypeDepth,              sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent),
        sl::ResourceTag(&mvecRes,     sl::kBufferTypeMotionVectors,      sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent),
    };

    res = g12_slSetTagForFrame(*g12_activeFrameToken, kMainViewport12, tags, _countof(tags), cmdList);
    if (res != sl::Result::eOk) {
        SetStatus("DX12 slSetTagForFrame(SR) failed (" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    const sl::BaseStructure* evalInputs[] = { &kMainViewport12 };
    res = g12_slEvaluateFeature(sl::kFeatureDLSS, *g12_activeFrameToken, evalInputs, _countof(evalInputs), cmdList);
    if (res != sl::Result::eOk) {
        if (m_lastEvalFailMode != effModeInt || m_lastEvalFailPreset != effPresetInt) {
            m_lastEvalFailMode = effModeInt;
            m_lastEvalFailPreset = effPresetInt;
            Log::Error(
                "SLDX12Backend: slEvaluateFeature(DLSS) failed code=%d render=%ux%u display=%ux%u mode=%d preset=%d",
                static_cast<int>(res), renderW, renderH, displayW, displayH, effModeInt, effPresetInt);
        }

        // Auto-fallback once to Default (Auto) preset if a forced preset fails on this GPU/driver/mode
        if (preset != DLSSPreset::Default && !useDefaultFallback) {
            m_forceDefaultPresetFallback = true;
            m_fallbackMode = effModeInt;
            m_fallbackRequestedPreset = presetInt;
            m_lastSLPreset = -1;
            if (applyDLSSOptions(sl::DLSSPreset::eDefault) == sl::Result::eOk) {
                m_lastSLPreset = static_cast<int>(sl::DLSSPreset::eDefault);
                res = g12_slEvaluateFeature(sl::kFeatureDLSS, *g12_activeFrameToken, evalInputs, _countof(evalInputs), cmdList);
                if (res == sl::Result::eOk) {
                    Log::Info("SLDX12Backend: Auto-fallback to Default DLSS preset succeeded (mode=%d).", effModeInt);
                }
            }
        }

        if (res != sl::Result::eOk) {
            SetStatus("DX12 slEvaluateFeature(DLSS) failed (" + std::to_string(static_cast<int>(res)) + ")");
            return false;
        }
    }

    if (m_forceResetFrames > 0) {
        --m_forceResetFrames;
    }
    SetStatus("Active - DX12 DLSS 4.5 evaluating");
    return true;
}

void SLDX12Backend::PreparePresentFG(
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
) {
    if (!m_initialized.load(std::memory_order_acquire)) return;

    if (!g12_activeFrameToken) {
        BeginNewFrame();
        if (!g12_activeFrameToken) return;
    }

    const bool dlssgReady = m_dlssgSupported.load(std::memory_order_acquire) && g12_slDLSSGSetOptions;
    const bool inCooldown = (m_fgCooldownFrames > 0);
    if (inCooldown) {
        --m_fgCooldownFrames;
    }
    const bool active = !inCooldown && dlssgReady && wantFG && hasGameFrame &&
                        hudlessTex && depthTex && mvecTex &&
                        displayW >= 320 && displayH >= 180 && renderW >= 160 && renderH >= 90;

    if (active) {
        // DLSS-G strictly requires Reflex active at runtime
        if (m_lastReflexMode <= 0) {
            UpdateReflex(1, (m_lastReflexFpsCap > 0) ? m_lastReflexFpsCap : 0);
        }
    }

    const uint32_t maxGen = (std::max)(1u, m_maxFramesToGenerate.load(std::memory_order_acquire));
    const uint32_t numGen = static_cast<uint32_t>(std::clamp(fgMultiplier - 1, 1, static_cast<int>(maxGen)));

    if (dlssgReady) {
        const bool optChanged = !m_fgOptsInitialized ||
            m_lastFGOptActive != active ||
            m_lastFGNumGen != numGen ||
            m_lastFGDisplayW != displayW ||
            m_lastFGDisplayH != displayH ||
            m_lastFGRenderW != renderW ||
            m_lastFGRenderH != renderH ||
            m_lastFGFmt != backBufferFmt;

        if (optChanged) {
            sl::DLSSGOptions opts{};
            opts.mode = active ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
            opts.numFramesToGenerate = numGen;
            opts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff | sl::DLSSGFlags::eRequestVRAMEstimate;
            opts.numBackBuffers = 3;
            opts.colorWidth = displayW;
            opts.colorHeight = displayH;
            opts.colorBufferFormat = static_cast<uint32_t>(backBufferFmt);
            opts.mvecDepthWidth = renderW;
            opts.mvecDepthHeight = renderH;
            opts.mvecBufferFormat = static_cast<uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
            opts.depthBufferFormat = static_cast<uint32_t>(DXGI_FORMAT_R32_FLOAT);
            opts.hudLessBufferFormat = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);

            const sl::Result res = g12_slDLSSGSetOptions(kMainViewport12, opts);
            if (res == sl::Result::eOk) {
                m_fgOptsInitialized = true;
                m_lastFGOptActive = active;
                m_lastFGNumGen = numGen;
                m_lastFGDisplayW = displayW;
                m_lastFGDisplayH = displayH;
                m_lastFGRenderW = renderW;
                m_lastFGRenderH = renderH;
                m_lastFGFmt = backBufferFmt;
                if (g12_slDLSSGGetState) {
                    sl::DLSSGState estState{};
                    if (g12_slDLSSGGetState(kMainViewport12, estState, &opts) == sl::Result::eOk) {
                        if (estState.estimatedVRAMUsageInBytes > 0) {
                            m_estimatedFGVramMB = static_cast<uint32_t>(estState.estimatedVRAMUsageInBytes / (1024ull * 1024ull));
                        }
                        if (estState.numFramesToGenerateMax > 0) {
                            m_maxFramesToGenerate.store(estState.numFramesToGenerateMax, std::memory_order_release);
                        }
                    }
                }
                Log::Info("SLDX12Backend: DLSS-G options updated -> mode=%s mult=%ux (%ux%u, mv=%ux%u, estVRAM=%uMB).",
                    active ? "ON" : "OFF", numGen + 1, displayW, displayH, renderW, renderH, m_estimatedFGVramMB);
            } else {
                Log::Warn("SLDX12Backend: slDLSSGSetOptions failed (code=%d).", static_cast<int>(res));
                SetFGStatus("slDLSSGSetOptions error (" + std::to_string(static_cast<int>(res)) + ")");
            }
        }

        if (active) {
            sl::Resource hudlessRes{ sl::ResourceType::eTex2d, hudlessTex, D3D12_RESOURCE_STATE_COMMON };
            sl::Resource depthRes{ sl::ResourceType::eTex2d, depthTex, D3D12_RESOURCE_STATE_COMMON };
            sl::Resource mvecRes{ sl::ResourceType::eTex2d, mvecTex, D3D12_RESOURCE_STATE_COMMON };

            hudlessRes.width = displayW; hudlessRes.height = displayH; hudlessRes.nativeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            depthRes.width = renderW;    depthRes.height = renderH;    depthRes.nativeFormat = DXGI_FORMAT_R32_FLOAT;
            mvecRes.width = renderW;     mvecRes.height = renderH;     mvecRes.nativeFormat = DXGI_FORMAT_R16G16_FLOAT;

            sl::Extent displayExtent{ 0, 0, displayW, displayH };
            sl::Extent renderExtent{ 0, 0, renderW, renderH };

            sl::ResourceTag fgTags[] = {
                sl::ResourceTag(&hudlessRes, sl::kBufferTypeHUDLessColor,  sl::ResourceLifecycle::eValidUntilPresent, &displayExtent),
                sl::ResourceTag(&depthRes,   sl::kBufferTypeDepth,         sl::ResourceLifecycle::eValidUntilPresent, &renderExtent),
                sl::ResourceTag(&mvecRes,    sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent),
            };
            const sl::Result tagRes = g12_slSetTagForFrame(*g12_activeFrameToken, kMainViewport12, fgTags, _countof(fgTags), nullptr);
            if (tagRes != sl::Result::eOk) {
                Log::Warn("SLDX12Backend: slSetTagForFrame(FG) failed (code=%d).", static_cast<int>(tagRes));
            }
        }
    }

    m_fgActive.store(active, std::memory_order_release);

    if (m_pclSupported && g12_slPCLSetMarker) {
        if (!hasGameFrame) {
            if (!m_simStartSent) {
                g12_slPCLSetMarker(sl::PCLMarker::eSimulationStart, *g12_activeFrameToken);
            }
            g12_slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *g12_activeFrameToken);
            g12_slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *g12_activeFrameToken);
        }
        g12_slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *g12_activeFrameToken);
        g12_slPCLSetMarker(sl::PCLMarker::ePresentStart, *g12_activeFrameToken);
    }
}

void SLDX12Backend::OnPostPresent() {
    if (!m_initialized.load(std::memory_order_acquire)) return;

    if (m_pclSupported && g12_slPCLSetMarker && g12_activeFrameToken) {
        g12_slPCLSetMarker(sl::PCLMarker::ePresentEnd, *g12_activeFrameToken);
    }
    m_simStartSent = false;

    uint32_t framesPresented = 1;
    if (m_dlssgSupported.load(std::memory_order_acquire) && g12_slDLSSGGetState) {
        sl::DLSSGState state{};
        if (g12_slDLSSGGetState(kMainViewport12, state, nullptr) == sl::Result::eOk) {
            if (state.numFramesToGenerateMax > 0) {
                m_maxFramesToGenerate.store(state.numFramesToGenerateMax, std::memory_order_release);
            }
            m_fgVsyncSupported.store(state.bIsVsyncSupportAvailable == sl::Boolean::eTrue, std::memory_order_release);
            m_lastFGStatus = static_cast<uint32_t>(state.status);
            if (state.numFramesActuallyPresented > 0) {
                framesPresented = state.numFramesActuallyPresented;
            }

            const uint32_t liveMB = static_cast<uint32_t>(state.estimatedVRAMUsageInBytes / (1024ull * 1024ull));
            const uint32_t vramMB = (liveMB > 0) ? liveMB : m_estimatedFGVramMB;
            if (m_fgActive.load(std::memory_order_relaxed)) {
                char buf[160]{};
                if (state.status == sl::DLSSGStatus::eOk) {
                    std::snprintf(buf, sizeof(buf), "Active (%ux) | Max: %ux | VRAM: %u MB",
                        m_lastFGNumGen + 1,
                        state.numFramesToGenerateMax + 1,
                        vramMB);
                } else {
                    std::snprintf(buf, sizeof(buf), "Active (%ux) | Max: %ux | VRAM: %u MB | %s",
                        m_lastFGNumGen + 1,
                        state.numFramesToGenerateMax + 1,
                        vramMB,
                        FormatDLSSGStatus(state.status).c_str());
                }
                SetFGStatus(buf);
            } else {
                char buf[128]{};
                if (vramMB > 0) {
                    std::snprintf(buf, sizeof(buf), "Standby | Max: %ux | VRAM: %u MB",
                        state.numFramesToGenerateMax + 1,
                        vramMB);
                } else {
                    std::snprintf(buf, sizeof(buf), "Standby | Max: %ux",
                        state.numFramesToGenerateMax + 1);
                }
                SetFGStatus(buf);
            }
        }
    }

    // Track real presented output FPS over 1-second window
    m_presentedAccum += framesPresented;
    const ULONGLONG now = GetTickCount64();
    if (m_lastFpsTick == 0) {
        m_lastFpsTick = now;
    } else if (now - m_lastFpsTick >= 1000) {
        const float secs = static_cast<float>(now - m_lastFpsTick) / 1000.0f;
        m_outputFps.store(static_cast<float>(m_presentedAccum) / secs, std::memory_order_relaxed);
        m_presentedAccum = 0;
        m_lastFpsTick = now;
    }

    BeginNewFrame();
}

void SLDX12Backend::OnRenderResolutionChanging() {
    if (!m_initialized.load(std::memory_order_acquire)) return;

    if (m_dlssgSupported.load(std::memory_order_acquire)) {
        if (g12_slDLSSGGetState) {
            sl::DLSSGState st{};
            if (g12_slDLSSGGetState(kMainViewport12, st, nullptr) == sl::Result::eOk &&
                st.inputsProcessingCompletionFence != nullptr &&
                st.lastPresentInputsProcessingCompletionFenceValue > 0) {
                auto* fgFence = static_cast<ID3D12Fence*>(st.inputsProcessingCompletionFence);
                if (fgFence->GetCompletedValue() < st.lastPresentInputsProcessingCompletionFenceValue) {
                    if (!m_fgFenceEvent) {
                        m_fgFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    }
                    if (m_fgFenceEvent &&
                        SUCCEEDED(fgFence->SetEventOnCompletion(
                            st.lastPresentInputsProcessingCompletionFenceValue, m_fgFenceEvent))) {
                        WaitForSingleObject(m_fgFenceEvent, 1000);
                    }
                }
            }
        }
        if (g12_slDLSSGSetOptions && (m_fgActive.load(std::memory_order_acquire) || m_fgOptsInitialized)) {
            sl::DLSSGOptions offOpts{};
            offOpts.mode = sl::DLSSGMode::eOff;
            offOpts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
            g12_slDLSSGSetOptions(kMainViewport12, offOpts);
        }
        m_fgActive.store(false, std::memory_order_release);
        m_fgOptsInitialized = false;
        m_fgCooldownFrames = 2;
    }

    if (m_slInited && g12_slFreeResources) {
        g12_slFreeResources(sl::kFeatureDLSS, kMainViewport12);
    }

    m_lastSLMode = -1;
    m_lastSLPreset = -1;
    m_lastEvalFailMode = -1;
    m_lastEvalFailPreset = -1;
    m_forceResetFrames = 2;
    Log::Info("SLDX12Backend: Reset DLSS/DLSS-G state for render resolution change.");
}

void SLDX12Backend::OnBeforeResize() {
    if (!m_initialized.load(std::memory_order_acquire)) return;

    if (m_dlssgSupported.load(std::memory_order_acquire) && g12_slDLSSGSetOptions) {
        sl::DLSSGOptions offOpts{};
        offOpts.mode = sl::DLSSGMode::eOff;
        g12_slDLSSGSetOptions(kMainViewport12, offOpts);
    }
    m_fgActive.store(false, std::memory_order_release);
    m_fgOptsInitialized = false;
    m_estimatedFGVramMB = 0;
    m_forceResetFrames = 0;
    m_fgCooldownFrames = 0;
    m_forceDefaultPresetFallback = false;
    m_fallbackMode = -1;
    m_fallbackRequestedPreset = -1;
    m_lastEvalFailMode = -1;
    m_lastEvalFailPreset = -1;

    if (m_slInited && g12_slFreeResources) {
        g12_slFreeResources(sl::kFeatureDLSS, kMainViewport12);
        if (m_dlssgSupported.load(std::memory_order_acquire)) {
            g12_slFreeResources(sl::kFeatureDLSS_G, kMainViewport12);
        }
    }

    m_cachedSPMode = -1;
    m_lastSLMode = -1;
    m_lastSLPreset = -1;
    m_lastSLOutW = 0;
    m_lastSLOutH = 0;
}

bool SLDX12Backend::Resize(uint32_t /*displayWidth*/, uint32_t /*displayHeight*/) {
    OnBeforeResize();
    return m_initialized.load(std::memory_order_acquire);
}

bool SLDX12Backend::EvaluateFG(const FrameInputs& /*inputs*/, int /*multiplier*/) {
    return m_fgActive.load(std::memory_order_acquire);
}

void SLDX12Backend::SetReflexMarker(ReflexMarker marker, uint64_t /*frameId*/) {
    if (!m_pclSupported || !g12_slPCLSetMarker || !g12_activeFrameToken) return;
    sl::PCLMarker slMarker = sl::PCLMarker::eSimulationStart;
    switch (marker) {
    case ReflexMarker::SimulationStart:   slMarker = sl::PCLMarker::eSimulationStart; break;
    case ReflexMarker::SimulationEnd:     slMarker = sl::PCLMarker::eSimulationEnd; break;
    case ReflexMarker::RenderSubmitStart: slMarker = sl::PCLMarker::eRenderSubmitStart; break;
    case ReflexMarker::RenderSubmitEnd:   slMarker = sl::PCLMarker::eRenderSubmitEnd; break;
    case ReflexMarker::PresentStart:      slMarker = sl::PCLMarker::ePresentStart; break;
    case ReflexMarker::PresentEnd:        slMarker = sl::PCLMarker::ePresentEnd; break;
    }
    g12_slPCLSetMarker(slMarker, *g12_activeFrameToken);
}

float SLDX12Backend::GetOptimalScreenPercentage(UpscalerMode mode, uint32_t displayW, uint32_t displayH) {
    if (!m_dlssSupported.load(std::memory_order_relaxed) || !g12_slDLSSGetOptimalSettings || displayW == 0 || displayH == 0) {
        return FallbackScreenPercentage12(mode);
    }
    if (mode == UpscalerMode::DLAA) {
        return 100.0f;
    }
    const int modeInt = static_cast<int>(mode);
    if (m_cachedSPMode == modeInt && m_cachedSPDisplayW == displayW && m_cachedSPDisplayH == displayH) {
        return m_cachedSPValue;
    }

    sl::DLSSOptions opts{};
    opts.mode = ToSLMode12(mode);
    opts.outputWidth = displayW;
    opts.outputHeight = displayH;

    float result = FallbackScreenPercentage12(mode);
    sl::DLSSOptimalSettings settings{};
    if (g12_slDLSSGetOptimalSettings(opts, settings) == sl::Result::eOk && settings.optimalRenderWidth > 0) {
        const float spW = static_cast<float>(settings.optimalRenderWidth) / static_cast<float>(displayW);
        const float spH = (settings.optimalRenderHeight > 0)
            ? (static_cast<float>(settings.optimalRenderHeight) / static_cast<float>(displayH))
            : spW;
        float sp = (std::max)(spW, spH) * 100.0f;
        if (settings.renderHeightMax > 0 &&
            static_cast<uint32_t>(std::lround(static_cast<double>(displayH) * sp / 100.0)) > settings.renderHeightMax) {
            sp = 0.5f * (spW + spH) * 100.0f;
        }
        result = std::clamp(sp, 33.34f, 100.0f);
        Log::Info(
            "SLDX12Backend: OptimalSettings mode=%d display=%ux%u -> opt=%ux%u min=%ux%u max=%ux%u SP=%.2f%%",
            modeInt, displayW, displayH,
            settings.optimalRenderWidth, settings.optimalRenderHeight,
            settings.renderWidthMin, settings.renderHeightMin,
            settings.renderWidthMax, settings.renderHeightMax,
            result);
    }

    m_cachedSPMode = modeInt;
    m_cachedSPDisplayW = displayW;
    m_cachedSPDisplayH = displayH;
    m_cachedSPValue = result;
    return result;
}

void SLDX12Backend::UpdateReflex(int reflexMode, int fpsCap) {
    if (!m_reflexSupported.load(std::memory_order_relaxed) || !g12_slReflexSetOptions) {
        return;
    }
    // Keep Reflex active whenever FG is active
    const int effectiveMode = (m_fgActive.load(std::memory_order_relaxed) && reflexMode <= 0) ? 1 : reflexMode;
    if (effectiveMode == m_lastReflexMode && fpsCap == m_lastReflexFpsCap) {
        return;
    }

    sl::ReflexOptions opts{};
    switch (effectiveMode) {
    case 1:  opts.mode = sl::ReflexMode::eLowLatency; break;
    case 2:  opts.mode = sl::ReflexMode::eLowLatencyWithBoost; break;
    default: opts.mode = sl::ReflexMode::eOff; break;
    }
    opts.frameLimitUs = (fpsCap > 0) ? (1000000u / static_cast<uint32_t>(fpsCap)) : 0u;
    opts.useMarkersToOptimize = false;

    const sl::Result res = g12_slReflexSetOptions(opts);
    if (res == sl::Result::eOk) {
        m_lastReflexMode = effectiveMode;
        m_lastReflexFpsCap = fpsCap;
        Log::Info("SLDX12Backend: Reflex mode=%d fpsCap=%d (limitUs=%u).", effectiveMode, fpsCap, opts.frameLimitUs);
    } else {
        Log::Warn("SLDX12Backend: slReflexSetOptions failed (%d).", static_cast<int>(res));
    }
}

void SLDX12Backend::Shutdown() {
    OnBeforeResize();

    if (m_slInited && g12_slShutdown) {
        g12_slShutdown();
        m_slInited = false;
    }
    if (m_nativeDevice) {
        m_nativeDevice->Release();
        m_nativeDevice = nullptr;
    }
    if (m_slModule) {
        FreeLibrary(m_slModule);
        m_slModule = nullptr;
    }
    if (m_fgFenceEvent) {
        CloseHandle(m_fgFenceEvent);
        m_fgFenceEvent = nullptr;
    }

    g12_activeFrameToken = nullptr;
    g12_slInit = nullptr;
    g12_slShutdown = nullptr;
    g12_slIsFeatureSupported = nullptr;
    g12_slSetD3DDevice = nullptr;
    g12_slUpgradeInterface = nullptr;
    g12_slGetFeatureFunction = nullptr;
    g12_slGetNewFrameToken = nullptr;
    g12_slSetTagForFrame = nullptr;
    g12_slSetConstants = nullptr;
    g12_slEvaluateFeature = nullptr;
    g12_slFreeResources = nullptr;
    g12_slDLSSSetOptions = nullptr;
    g12_slDLSSGetOptimalSettings = nullptr;
    g12_slDLSSGSetOptions = nullptr;
    g12_slDLSSGGetState = nullptr;
    g12_slReflexSetOptions = nullptr;
    g12_slReflexSleep = nullptr;
    g12_slPCLSetMarker = nullptr;

    m_initialized.store(false, std::memory_order_release);
    m_dlssSupported.store(false, std::memory_order_release);
    m_dlssgSupported.store(false, std::memory_order_release);
    m_reflexSupported.store(false, std::memory_order_release);
    m_fgActive.store(false, std::memory_order_release);
    m_pclSupported = false;
    m_lastReflexMode = -1;
    m_lastReflexFpsCap = -1;
    m_simStartSent = false;
    m_outputFps.store(0.0f, std::memory_order_relaxed);
    m_presentedAccum = 0;
    m_lastFpsTick = 0;
    m_estimatedFGVramMB = 0;
    m_forceResetFrames = 0;
    m_fgCooldownFrames = 0;
    m_forceDefaultPresetFallback = false;
    m_fallbackMode = -1;
    m_fallbackRequestedPreset = -1;
    m_lastEvalFailMode = -1;
    m_lastEvalFailPreset = -1;
}

} // namespace ArkDLSS
