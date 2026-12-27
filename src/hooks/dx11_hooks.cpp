#include "hooks/dx11_hooks.h"
#include "core/config.h"
#include "core/logger.h"
#include "hooks/ue4_hooks.h"
#include "interop/fake_swapchain.h"
#include "pipeline/frame_inputs.h"
#include "pipeline/frame_inspector.h"
#include "pipeline/velocity_combine.h"
#include "ui/overlay.h"
#include "upscaler/sl_dx11_backend.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <MinHook.h>
#include <atomic>
#include <cmath>
#include <mutex>

namespace ArkDLSS::DX11Hooks {

namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);

PresentFn g_origPresent = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;
CreateSwapChainFn g_origCreateSwapChain = nullptr;
CreateSwapChainForHwndFn g_origCreateSwapChainForHwnd = nullptr;
DrawIndexedFn g_origDrawIndexed = nullptr;
DrawFn g_origDraw = nullptr;
OMSetRenderTargetsFn g_origOMSetRenderTargets = nullptr;
DispatchFn g_origDispatch = nullptr;

void* g_targetPresent = nullptr;
void* g_targetResizeBuffers = nullptr;
void* g_targetCreateSwapChain = nullptr;
void* g_targetCreateSwapChainForHwnd = nullptr;
void* g_targetDrawIndexed = nullptr;
void* g_targetDraw = nullptr;
void* g_targetOMSetRenderTargets = nullptr;
void* g_targetDispatch = nullptr;

std::mutex g_bridgeMutex;
Interop::FakeSwapChain* g_activeFakeSwapChain = nullptr;
std::atomic<bool> g_bridgeActiveAtomic{ false };

std::atomic<bool> g_installed{ false };
std::atomic<bool> g_shuttingDown{ false };
std::atomic<bool> g_backendAttemptedInit{ false };
std::atomic<bool> g_evaluatedThisFrame{ false };
std::atomic<uint32_t> g_dlssCallsThisSecond{ 0 };
std::atomic<uint32_t> g_dlssCallsPerSec{ 0 };
ULONGLONG g_lastTelemetryTick = 0;
LARGE_INTEGER g_qpcFreq{};
LARGE_INTEGER g_lastPresentQpc{};

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
VelocityCombine g_velocityCombine;
SLDX11Backend g_slBackend;

// Tracked UE 4.5 render targets (ref-counted safely under g_rtMutex)
std::mutex g_rtMutex;
ID3D11Texture2D* g_sceneVelocityTex = nullptr;
ID3D11Texture2D* g_sceneDepthTex = nullptr;
ID3D11Texture2D* g_tonemapOutputTex = nullptr;

int g_lastAppliedMode = -1;
bool g_lastAppliedEnableDLSS = false;
uint32_t g_lastDisplayW = 0;
uint32_t g_lastDisplayH = 0;
bool g_loggedUpscaleFailOnce = false;
bool g_loggedMissingVelocityOnce = false;
bool g_loggedFirstDLSSSuccess = false;
bool g_loggedFirstDepthCapture = false;
bool g_loggedFirstVelCapture = false;
bool g_loggedFirstUpscaleDraw = false;
uint32_t g_lastLoggedUpscaleRenderW = 0;
uint32_t g_lastLoggedUpscaleRenderH = 0;
int g_lastEvalMode = -1;
int g_lastEvalPreset = -1;

DXGI_FORMAT ToTypedColorFormatLocal(DXGI_FORMAT fmt) {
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

bool IsPostTonemapLDRFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return true;
    default:
        return false;
    }
}

bool IsValidDepthFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_R32_TYPELESS;
}

ID3D11Texture2D* ExtractTexture2D(ID3D11View* view, D3D11_TEXTURE2D_DESC& outDesc) {
    if (!view) return nullptr;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res) return nullptr;

    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
        tex->GetDesc(&outDesc);
    }
    res->Release();
    return tex;
}

thread_local bool t_inSLPresent = false;
thread_local bool t_inInternalDraw = false;
thread_local int t_internalCreateSC = 0;
thread_local int t_internalPresent = 0;
thread_local int t_internalResize = 0;

// Full RAII DX11 pipeline state guard so VelocityCombine / Streamline / DebugVisualizer
// never corrupt UE 4.5's bound render targets, shaders, SRVs, UAVs, or blend/depth states.
struct DX11StateGuard {
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* rtvs[8]{};
    ID3D11DepthStencilView* dsv = nullptr;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numVPs = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11ShaderResourceView* psSRVs[8]{};
    ID3D11ShaderResourceView* csSRVs[8]{};
    ID3D11UnorderedAccessView* csUAVs[4]{};
    ID3D11Buffer* psCBs[4]{};
    ID3D11Buffer* csCBs[4]{};
    ID3D11SamplerState* psSamps[4]{};
    ID3D11InputLayout* inputLayout = nullptr;
    ID3D11BlendState* blendState = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    ID3D11DepthStencilState* dsState = nullptr;
    UINT stencilRef = 0;
    ID3D11RasterizerState* rsState = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

    explicit DX11StateGuard(ID3D11DeviceContext* c) : ctx(c) {
        if (!ctx) return;
        ctx->OMGetRenderTargets(8, rtvs, &dsv);
        ctx->RSGetViewports(&numVPs, vps);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->PSGetShaderResources(0, 8, psSRVs);
        ctx->CSGetShaderResources(0, 8, csSRVs);
        ctx->CSGetUnorderedAccessViews(0, 4, csUAVs);
        ctx->PSGetConstantBuffers(0, 4, psCBs);
        ctx->CSGetConstantBuffers(0, 4, csCBs);
        ctx->PSGetSamplers(0, 4, psSamps);
        ctx->IAGetInputLayout(&inputLayout);
        ctx->OMGetBlendState(&blendState, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&dsState, &stencilRef);
        ctx->RSGetState(&rsState);
        ctx->IAGetPrimitiveTopology(&topology);
    }

    ~DX11StateGuard() {
        if (!ctx) return;
        ID3D11UnorderedAccessView* nullUAVs[4]{};
        ctx->CSSetUnorderedAccessViews(0, 4, nullUAVs, nullptr);

        ID3D11ShaderResourceView* nullSRVs[8]{};
        ctx->CSSetShaderResources(0, 8, nullSRVs);
        ctx->PSSetShaderResources(0, 8, nullSRVs);

        ctx->OMSetRenderTargets(8, rtvs, dsv);
        ctx->RSSetViewports(numVPs, vps);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->PSSetShaderResources(0, 8, psSRVs);
        ctx->CSSetShaderResources(0, 8, csSRVs);
        ctx->CSSetUnorderedAccessViews(0, 4, csUAVs, nullptr);
        ctx->PSSetConstantBuffers(0, 4, psCBs);
        ctx->CSSetConstantBuffers(0, 4, csCBs);
        ctx->PSSetSamplers(0, 4, psSamps);
        ctx->IASetInputLayout(inputLayout);
        ctx->OMSetBlendState(blendState, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(dsState, stencilRef);
        ctx->RSSetState(rsState);
        ctx->IASetPrimitiveTopology(topology);

        for (auto*& p : rtvs) if (p) { p->Release(); p = nullptr; }
        if (dsv) dsv->Release();
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (cs) cs->Release();
        for (auto*& p : psSRVs) if (p) p->Release();
        for (auto*& p : csSRVs) if (p) p->Release();
        for (auto*& p : csUAVs) if (p) p->Release();
        for (auto*& p : psCBs) if (p) p->Release();
        for (auto*& p : csCBs) if (p) p->Release();
        for (auto*& p : psSamps) if (p) p->Release();
        if (inputLayout) inputLayout->Release();
        if (blendState) blendState->Release();
        if (dsState) dsState->Release();
        if (rsState) rsState->Release();
    }
};

void AssignTexture2D(ID3D11Texture2D*& slot, ID3D11View* view) {
    if (!view) return;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res) return;

    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
        if (slot != tex) {
            if (slot) slot->Release();
            slot = tex;
            slot->AddRef();
        }
        tex->Release();
    }
    res->Release();
}

void ReleaseTrackedTextures() {
    std::lock_guard<std::mutex> lock(g_rtMutex);
    if (g_sceneVelocityTex) { g_sceneVelocityTex->Release(); g_sceneVelocityTex = nullptr; }
    if (g_sceneDepthTex)    { g_sceneDepthTex->Release();    g_sceneDepthTex = nullptr; }
    if (g_tonemapOutputTex) { g_tonemapOutputTex->Release(); g_tonemapOutputTex = nullptr; }
}

bool ExecuteStage1Pipeline(
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* colorIn,
    ID3D11Texture2D* colorOut,
    ID3D11RenderTargetView* colorOutRTV
) {
    if (!ctx || !colorIn || !colorOut || t_inInternalDraw) {
        return false;
    }

    const ModConfig& cfg = Config::Get();
    if (!cfg.enableDLSS && cfg.debugVisualizer == 0) {
        return false;
    }

    if (g_lastEvalMode != cfg.upscalerMode || g_lastEvalPreset != cfg.dlssPreset) {
        g_loggedUpscaleFailOnce = false;
        g_lastEvalMode = cfg.upscalerMode;
        g_lastEvalPreset = cfg.dlssPreset;
    }

    UE4FrameContext frameCtx = UE4Hooks::GetLatestFrameContext();
    if (!frameCtx.valid) {
        return false;
    }

    ID3D11Texture2D* depthTex = nullptr;
    ID3D11Texture2D* velTex = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (g_sceneDepthTex) { depthTex = g_sceneDepthTex; depthTex->AddRef(); }
        if (g_sceneVelocityTex) { velTex = g_sceneVelocityTex; velTex->AddRef(); }
    }

    if (!depthTex || !velTex) {
        if (!g_loggedMissingVelocityOnce) {
            g_loggedMissingVelocityOnce = true;
            Log::Warn("DX11Hooks: Waiting for SceneDepth/SceneVelocity textures (set Anti-Aliasing=Epic).");
        }
        if (depthTex) depthTex->Release();
        if (velTex) velTex->Release();
        return false;
    }

    bool handled = false;
    {
        t_inInternalDraw = true;
        DX11StateGuard stateGuard(ctx);

        // Step 1: Compute Full Screen-Space Motion Vectors (Camera + Dynamic)
        const bool mvOk = g_velocityCombine.Dispatch(
            ctx,
            depthTex,
            velTex,
            frameCtx.renderWidth,
            frameCtx.renderHeight,
            frameCtx.clipToPrevClip,
            cfg.invertMVX,
            cfg.invertMVY
        );

        // Step 2: Live Debug Visualizer (takes priority if selected)
        if (cfg.debugVisualizer != 0 && colorOutRTV) {
            D3D11_TEXTURE2D_DESC outDesc{};
            colorOut->GetDesc(&outDesc);
            handled = g_velocityCombine.RenderDebugView(
                ctx,
                cfg.debugVisualizer,
                depthTex,
                velTex,
                colorOutRTV,
                outDesc.Width,
                outDesc.Height
            );
        } else if (cfg.enableDLSS && mvOk &&
                   (g_bridgeActiveAtomic.load(std::memory_order_acquire) || g_slBackend.IsDLSSSupported())) {
            // Step 3: Evaluate DLSS 4.5 Super Resolution (Preset M / L / K / Default)
            // Use VelocityCombine's clean non-typeless R32_FLOAT depth buffer (never raw R32G8X24_TYPELESS!)
            ID3D11Texture2D* cleanDepth = g_velocityCombine.GetCleanDepthTexture();
            ID3D11Texture2D* fullMV = g_velocityCombine.GetFullMotionVectorsTexture();
            if (cleanDepth && fullMV) {
                FrameInputs inputs{};
                inputs.colorIn = colorIn;
                inputs.colorOut = colorOut;
                inputs.depth = cleanDepth;
                inputs.fullMotionVecs = fullMV;
                inputs.jitterX = frameCtx.jitterX * (cfg.invertJitterX ? -1.0f : 1.0f);
                inputs.jitterY = frameCtx.jitterY * (cfg.invertJitterY ? -1.0f : 1.0f);
                std::memcpy(inputs.cameraViewToClip, frameCtx.cameraViewToClip, 64);
                std::memcpy(inputs.clipToCameraView, frameCtx.clipToCameraView, 64);
                std::memcpy(inputs.clipToPrevClip, frameCtx.clipToPrevClip, 64);
                std::memcpy(inputs.prevClipToClip, frameCtx.prevClipToClip, 64);
                std::memcpy(inputs.cameraPos, frameCtx.cameraPos, sizeof(inputs.cameraPos));
                std::memcpy(inputs.cameraRight, frameCtx.cameraRight, sizeof(inputs.cameraRight));
                std::memcpy(inputs.cameraUp, frameCtx.cameraUp, sizeof(inputs.cameraUp));
                std::memcpy(inputs.cameraFwd, frameCtx.cameraFwd, sizeof(inputs.cameraFwd));
                inputs.nearPlane = frameCtx.nearPlane;
                inputs.fovY = frameCtx.fovY;
                inputs.aspect = frameCtx.aspect;
                inputs.renderWidth = frameCtx.renderWidth;
                inputs.renderHeight = frameCtx.renderHeight;
                inputs.displayWidth = frameCtx.displayWidth;
                inputs.displayHeight = frameCtx.displayHeight;
                inputs.cameraReset = frameCtx.cameraCut;

                if (g_bridgeActiveAtomic.load(std::memory_order_acquire)) {
                    Interop::FakeSwapChain* bridge = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(g_bridgeMutex);
                        bridge = g_activeFakeSwapChain;
                    }
                    if (bridge) {
                        handled = bridge->EvaluateBridgedSR(
                            ctx,
                            inputs,
                            static_cast<UpscalerMode>(cfg.upscalerMode),
                            static_cast<DLSSPreset>(cfg.dlssPreset)
                        );
                    }
                } else {
                    handled = g_slBackend.EvaluateSR(
                        inputs,
                        static_cast<UpscalerMode>(cfg.upscalerMode),
                        static_cast<DLSSPreset>(cfg.dlssPreset)
                    );
                }

                if (handled) {
                    g_dlssCallsThisSecond.fetch_add(1, std::memory_order_relaxed);
                    if (!g_loggedFirstDLSSSuccess) {
                        g_loggedFirstDLSSSuccess = true;
                        Log::Info("DX11Hooks: FIRST DLSS 4.5 frame evaluated! %ux%u -> %ux%u (mode=%d preset=%d bridge=%d)",
                            frameCtx.renderWidth, frameCtx.renderHeight,
                            frameCtx.displayWidth, frameCtx.displayHeight,
                            cfg.upscalerMode, cfg.dlssPreset,
                            g_bridgeActiveAtomic.load(std::memory_order_relaxed) ? 1 : 0);
                    }
                } else if (!g_loggedUpscaleFailOnce) {
                    g_loggedUpscaleFailOnce = true;
                    Log::Warn("DX11Hooks: EvaluateSR returned false (%s) - falling back to UE4 upscale.",
                        GetBackendStatus().c_str());
                }
            }
        }

        t_inInternalDraw = false;
    }

    depthTex->Release();
    velTex->Release();
    return handled;
}

bool AcquireD3D11VTableTargets() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ArkDLSSDummyDX11Window";

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log::Error("DX11Hooks: RegisterClassExW failed (err=%lu)", GetLastError());
        return false;
    }

    HWND dummyHwnd = CreateWindowExW(
        0, wc.lpszClassName, L"ArkDLSSDummy", WS_OVERLAPPEDWINDOW,
        0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr
    );
    if (!dummyHwnd) {
        Log::Error("DX11Hooks: CreateWindowExW failed (err=%lu)", GetLastError());
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* dummyDevice = nullptr;
    ID3D11DeviceContext* dummyContext = nullptr;
    IDXGISwapChain* dummySwapChain = nullptr;
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };

    const HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &sd, &dummySwapChain, &dummyDevice, &featureLevel, &dummyContext
    );

    if (FAILED(hr) || !dummySwapChain || !dummyDevice || !dummyContext) {
        Log::Error("DX11Hooks: D3D11CreateDeviceAndSwapChain failed (hr=0x%08lX)", hr);
        if (dummyContext) dummyContext->Release();
        if (dummyDevice) dummyDevice->Release();
        if (dummySwapChain) dummySwapChain->Release();
        DestroyWindow(dummyHwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    IDXGIDevice* dxgiDevice = nullptr;
    if (SUCCEEDED(dummyDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) && dxgiDevice) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter) {
            IDXGIFactory* factory = nullptr;
            if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))) && factory) {
                void** factoryVTable = *reinterpret_cast<void***>(factory);
                g_targetCreateSwapChain = factoryVTable[10];

                IDXGIFactory2* factory2 = nullptr;
                if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))) && factory2) {
                    void** factory2VTable = *reinterpret_cast<void***>(factory2);
                    g_targetCreateSwapChainForHwnd = factory2VTable[15];
                    factory2->Release();
                }
                factory->Release();
            }
            adapter->Release();
        }
        dxgiDevice->Release();
    }

    void** swapChainVTable = *reinterpret_cast<void***>(dummySwapChain);
    void** contextVTable = *reinterpret_cast<void***>(dummyContext);

    g_targetPresent = swapChainVTable[8];
    g_targetResizeBuffers = swapChainVTable[13];
    g_targetDrawIndexed = contextVTable[12];
    g_targetDraw = contextVTable[13];
    g_targetOMSetRenderTargets = contextVTable[33];
    g_targetDispatch = contextVTable[41];

    dummyContext->Release();
    dummyDevice->Release();
    dummySwapChain->Release();
    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    Log::Info(
        "DX11Hooks: VTable targets resolved | CreateSC=%p CreateSCForHwnd=%p Present=%p Resize=%p OMSetRT=%p Draw=%p DrawIdx=%p Dispatch=%p",
        g_targetCreateSwapChain, g_targetCreateSwapChainForHwnd,
        g_targetPresent, g_targetResizeBuffers, g_targetOMSetRenderTargets,
        g_targetDraw, g_targetDrawIndexed, g_targetDispatch
    );
    return true;
}

void RunPrePresent(IDXGISwapChain* pSwapChain, bool isBridged) {
    if (!Overlay::IsInitialized()) {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);

            DXGI_SWAP_CHAIN_DESC desc{};
            pSwapChain->GetDesc(&desc);
            g_lastDisplayW = desc.BufferDesc.Width;
            g_lastDisplayH = desc.BufferDesc.Height;

            if (context && desc.OutputWindow) {
                g_device = device;
                g_device->AddRef();
                g_context = context;
                g_context->AddRef();

                Overlay::Initialize(pSwapChain, device, context, desc.OutputWindow);
            }

            if (!g_backendAttemptedInit.exchange(true) && g_device) {
                g_velocityCombine.Initialize(g_device);
                if (!isBridged) {
                    g_slBackend.SetAllowSwapChainUpgrade(true);
                    g_slBackend.Initialize(g_device, pSwapChain);
                } else {
                    Log::Info("DX11Hooks: Stage 3 unified Streamline DX12 active; skipping SLDX11Backend init.");
                }
            }

            if (context) context->Release();
            device->Release();
        }
    }

    // Frame-time QPC measurement for live frame-pacing / 1% Low graph
    if (g_qpcFreq.QuadPart == 0) {
        QueryPerformanceFrequency(&g_qpcFreq);
        QueryPerformanceCounter(&g_lastPresentQpc);
    } else {
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const float frameMs = static_cast<float>(
            static_cast<double>(nowQpc.QuadPart - g_lastPresentQpc.QuadPart) * 1000.0 /
            static_cast<double>(g_qpcFreq.QuadPart));
        g_lastPresentQpc = nowQpc;
        if (frameMs > 0.0f && frameMs < 1000.0f) {
            Overlay::RecordFrameTime(frameMs);
        }
    }

    // Telemetry counter (calls/sec)
    const ULONGLONG now = GetTickCount64();
    if (g_lastTelemetryTick == 0) {
        g_lastTelemetryTick = now;
    } else if (now - g_lastTelemetryTick >= 1000) {
        g_dlssCallsPerSec.store(g_dlssCallsThisSecond.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        g_lastTelemetryTick = now;
    }

    // Sync ScreenPercentage, TAA quality & keep enforced across menu/map transitions
    const ModConfig& cfg = Config::Get();
    if (cfg.enableDLSS && g_lastDisplayW > 0 && g_lastDisplayH > 0) {
        UE4Hooks::EnsureTAAEnabledForDLSS(cfg.upscalerMode);
        float targetSP = 66.7f;
        if (isBridged) {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            if (g_activeFakeSwapChain) {
                targetSP = g_activeFakeSwapChain->GetCompanion().GetSLBackend().GetOptimalScreenPercentage(
                    static_cast<UpscalerMode>(cfg.upscalerMode), g_lastDisplayW, g_lastDisplayH);
            }
        } else {
            targetSP = g_slBackend.GetOptimalScreenPercentage(
                static_cast<UpscalerMode>(cfg.upscalerMode), g_lastDisplayW, g_lastDisplayH);
        }
        const bool modeChanged = (g_lastAppliedEnableDLSS != cfg.enableDLSS || g_lastAppliedMode != cfg.upscalerMode);
        if (modeChanged || std::fabs(UE4Hooks::GetCurrentScreenPercentage() - targetSP) > 0.5f) {
            UE4Hooks::ApplyScreenPercentage(targetSP);
            if (modeChanged) {
                Log::Info("DX11Hooks: Applied ScreenPercentage = %.2f%% (mode=%d)", targetSP, cfg.upscalerMode);
            }
        }
        g_lastAppliedEnableDLSS = true;
        g_lastAppliedMode = cfg.upscalerMode;
    } else if (g_lastAppliedEnableDLSS != cfg.enableDLSS) {
        UE4Hooks::ApplyScreenPercentage(100.0f);
        UE4Hooks::RestoreTAAOnShutdown();
        g_lastAppliedEnableDLSS = false;
        g_lastAppliedMode = cfg.upscalerMode;
    }

    if (isBridged) {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        if (g_activeFakeSwapChain) {
            auto& sl12 = g_activeFakeSwapChain->GetCompanion().GetSLBackend();
            if (sl12.IsReflexSupported()) {
                sl12.UpdateReflex(cfg.reflexMode, cfg.reflexFpsCap);
            }
        }
    } else if (g_slBackend.IsReflexSupported()) {
        g_slBackend.UpdateReflex(cfg.reflexMode, cfg.reflexFpsCap);
    }

    // Stage 0 single-frame capture boundary
    FrameInspector::OnPresent();

    if (Overlay::IsInitialized()) {
        t_inInternalDraw = true;
        Overlay::Render();
        t_inInternalDraw = false;
    }

    if (!isBridged) {
        g_slBackend.SetReflexMarker(ReflexMarker::PresentStart, 0);
    }
}

void RunPostPresent(bool isBridged) {
    if (!isBridged) {
        g_slBackend.SetReflexMarker(ReflexMarker::PresentEnd, 0);
        g_slBackend.ReflexSleep();
        g_slBackend.SetReflexMarker(ReflexMarker::SimulationStart, 0);
    }
    // Reset per-frame DLSS evaluation latch cleanly at frame boundary
    g_evaluatedThisFrame.store(false, std::memory_order_release);
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChain(
    IDXGIFactory* pFactory,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain
) {
    if (t_internalCreateSC == 0 && !g_shuttingDown.load(std::memory_order_relaxed) &&
        Config::Get().enableDX12Bridge && pFactory && pDevice && pDesc && ppSwapChain &&
        pDesc->OutputWindow && pDesc->BufferDesc.Width >= 320 && pDesc->BufferDesc.Height >= 180) {
        ID3D11Device* d3d11Dev = nullptr;
        if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) && d3d11Dev) {
            Log::Info("DX11Hooks: Intercepted IDXGIFactory::CreateSwapChain (%ux%u fmt=%u windowed=%d).",
                pDesc->BufferDesc.Width, pDesc->BufferDesc.Height,
                static_cast<unsigned>(pDesc->BufferDesc.Format), pDesc->Windowed);

            Interop::FakeSwapChain* fakeSC = Interop::FakeSwapChain::Create(pFactory, d3d11Dev, pDesc);
            d3d11Dev->Release();
            if (fakeSC) {
                {
                    std::lock_guard<std::mutex> lock(g_bridgeMutex);
                    g_activeFakeSwapChain = fakeSC;
                }
                g_bridgeActiveAtomic.store(true, std::memory_order_release);
                *ppSwapChain = fakeSC;
                return S_OK;
            }
            Log::Warn("DX11Hooks: FakeSwapChain::Create failed; falling back to native DX11 SwapChain.");
        }
    }
    return g_origCreateSwapChain(pFactory, pDevice, pDesc, ppSwapChain);
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChainForHwnd(
    IDXGIFactory2* pFactory,
    IUnknown* pDevice,
    HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput,
    IDXGISwapChain1** ppSwapChain
) {
    if (t_internalCreateSC == 0 && !g_shuttingDown.load(std::memory_order_relaxed) && pDevice && pDesc) {
        ID3D11Device* d3d11Dev = nullptr;
        if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) && d3d11Dev) {
            Log::Info("DX11Hooks: Observed CreateSwapChainForHwnd on DX11 (%ux%u fmt=%u) — passing through.",
                pDesc->Width, pDesc->Height, static_cast<unsigned>(pDesc->Format));
            d3d11Dev->Release();
        }
    }
    return g_origCreateSwapChainForHwnd(pFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* pSwapChain, UINT syncInterval, UINT flags) {
    // CRITICAL: Immediately bypass when Stage 2-3 DX12 bridge is active so Streamline's async
    // Multi-FG pacing thread never re-enters DX11 Present logic with a DX12 SwapChain!
    if (g_bridgeActiveAtomic.load(std::memory_order_acquire) ||
        t_internalPresent > 0 || t_inSLPresent || g_shuttingDown.load(std::memory_order_relaxed) || !pSwapChain) {
        return g_origPresent(pSwapChain, syncInterval, flags);
    }

    RunPrePresent(pSwapChain, false);

    HRESULT hr = S_OK;
    t_inSLPresent = true;
    if (!g_slBackend.PresentViaStreamline(syncInterval, flags, hr)) {
        hr = g_origPresent(pSwapChain, syncInterval, flags);
    }
    t_inSLPresent = false;

    RunPostPresent(false);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedResizeBuffers(
    IDXGISwapChain* pSwapChain,
    UINT bufferCount,
    UINT width,
    UINT height,
    DXGI_FORMAT newFormat,
    UINT swapChainFlags
) {
    if (g_bridgeActiveAtomic.load(std::memory_order_acquire) ||
        t_internalResize > 0 || g_shuttingDown.load(std::memory_order_relaxed)) {
        return g_origResizeBuffers(pSwapChain, bufferCount, width, height, newFormat, swapChainFlags);
    }

    if (Overlay::IsInitialized()) {
        Overlay::OnBeforeResize();
        g_slBackend.Resize(width, height);
        ReleaseTrackedTextures();
    }

    const HRESULT hr = g_origResizeBuffers(pSwapChain, bufferCount, width, height, newFormat, swapChainFlags);

    if (SUCCEEDED(hr) && Overlay::IsInitialized()) {
        if (width > 0 && height > 0) {
            g_lastDisplayW = width;
            g_lastDisplayH = height;
        }
        Overlay::OnAfterResize();
    }

    return hr;
}

void STDMETHODCALLTYPE HookedOMSetRenderTargets(
    ID3D11DeviceContext* pContext,
    UINT numViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView
) {
    if (!t_inInternalDraw && !g_shuttingDown.load(std::memory_order_relaxed)) {
        // Fast-path: check RTV format via GetDesc BEFORE any GetResource / QueryInterface calls
        if (numViews >= 1 && ppRenderTargetViews && ppRenderTargetViews[0] && pDepthStencilView) {
            D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
            ppRenderTargetViews[0]->GetDesc(&rtvDesc);
            if (rtvDesc.Format == DXGI_FORMAT_R16G16_UNORM || rtvDesc.Format == DXGI_FORMAT_R16G16_FLOAT) {
                D3D11_TEXTURE2D_DESC velD{}, depthD{};
                ID3D11Texture2D* velTex = ExtractTexture2D(ppRenderTargetViews[0], velD);
                ID3D11Texture2D* depthTex = velTex ? ExtractTexture2D(pDepthStencilView, depthD) : nullptr;
                if (velTex && depthTex &&
                    velD.Width >= 320 && velD.Height >= 180 &&
                    velD.Width == depthD.Width && velD.Height == depthD.Height &&
                    (velD.Format == DXGI_FORMAT_R16G16_UNORM || velD.Format == DXGI_FORMAT_R16G16_FLOAT) &&
                    IsValidDepthFormat(depthD.Format)) {
                    if (velTex != g_sceneVelocityTex || depthTex != g_sceneDepthTex) {
                        std::lock_guard<std::mutex> lock(g_rtMutex);
                        if (g_sceneVelocityTex != velTex) {
                            if (g_sceneVelocityTex) g_sceneVelocityTex->Release();
                            g_sceneVelocityTex = velTex;
                            g_sceneVelocityTex->AddRef();
                        }
                        if (g_sceneDepthTex != depthTex) {
                            if (g_sceneDepthTex) g_sceneDepthTex->Release();
                            g_sceneDepthTex = depthTex;
                            g_sceneDepthTex->AddRef();
                        }
                        if (!g_loggedFirstVelCapture) {
                            g_loggedFirstVelCapture = true;
                            Log::Info("DX11Hooks: RHI-Thread captured SceneVelocity %ux%u fmt=%u",
                                velD.Width, velD.Height, static_cast<unsigned>(velD.Format));
                        }
                        if (!g_loggedFirstDepthCapture) {
                            g_loggedFirstDepthCapture = true;
                            Log::Info("DX11Hooks: RHI-Thread captured SceneDepth %ux%u fmt=%u",
                                depthD.Width, depthD.Height, static_cast<unsigned>(depthD.Format));
                        }
                    }
                }
                if (depthTex) depthTex->Release();
                if (velTex) velTex->Release();
            }
        }

        if (FrameInspector::IsCapturing()) {
            FrameInspector::OnOMSetRenderTargets(numViews, ppRenderTargetViews, pDepthStencilView);
        }
    }
    g_origOMSetRenderTargets(pContext, numViews, ppRenderTargetViews, pDepthStencilView);
}

bool TryHandleUpscaleDraw(ID3D11DeviceContext* pContext, const char* callName, UINT primCount) {
    // Fast-path exits: already ran DLSS this frame, or not a fullscreen triangle/quad draw
    if (g_evaluatedThisFrame.load(std::memory_order_relaxed)) return false;
    if (primCount != 3 && primCount != 4 && primCount != 6) return false;
    if (!pContext || g_lastDisplayW == 0 || g_lastDisplayH == 0) return false;

    const ModConfig& cfg = Config::Get();
    if (!cfg.enableDLSS && cfg.debugVisualizer == 0) {
        return false;
    }

    if (g_lastEvalMode != cfg.upscalerMode || g_lastEvalPreset != cfg.dlssPreset) {
        g_loggedUpscaleFailOnce = false;
        g_lastEvalMode = cfg.upscalerMode;
        g_lastEvalPreset = cfg.dlssPreset;
    }

    // Require DSV == nullptr BEFORE locking UE4Hooks frame mutex
    ID3D11RenderTargetView* outRTV = nullptr;
    ID3D11DepthStencilView* outDSV = nullptr;
    pContext->OMGetRenderTargets(1, &outRTV, &outDSV);
    if (outDSV) {
        outDSV->Release();
        if (outRTV) outRTV->Release();
        return false;
    }
    if (!outRTV) {
        return false;
    }

    // Cheap format check before GetResource / QueryInterface.
    // Restrict strictly to post-tonemap LDR formats so earlier HDR Bloom/Lighting/Volumetric
    // passes (whose half-res 960x540 / quarter-res sizes collide with 1080p Performance/UltraPerf)
    // are never hijacked.
    D3D11_RENDER_TARGET_VIEW_DESC outRtvDesc{};
    outRTV->GetDesc(&outRtvDesc);
    if (!IsPostTonemapLDRFormat(outRtvDesc.Format)) {
        outRTV->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC outDesc{};
    ID3D11Texture2D* outTex = ExtractTexture2D(outRTV, outDesc);
    if (!outTex || outDesc.Width != g_lastDisplayW || outDesc.Height != g_lastDisplayH ||
        !IsPostTonemapLDRFormat(outDesc.Format)) {
        if (outTex) outTex->Release();
        outRTV->Release();
        return false;
    }

    const UE4FrameContext frameCtx = UE4Hooks::GetLatestFrameContext();
    if (!frameCtx.valid || outDesc.Width != frameCtx.displayWidth || outDesc.Height != frameCtx.displayHeight) {
        outTex->Release();
        outRTV->Release();
        return false;
    }

    const bool isUpscaling = (frameCtx.renderWidth < frameCtx.displayWidth);

    // For DLAA (100%), match Pass #152 (fullscreen quad B8G8R8A8_TYPELESS / B8G8R8A8_UNORM)
    if (!isUpscaling) {
        if (primCount != 6 ||
            (outDesc.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS && outDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)) {
            outTex->Release();
            outRTV->Release();
            return false;
        }
    }

    // Scan all 16 PS SRV slots to locate the exact post-tonemap LDR color input texture
    ID3D11ShaderResourceView* srvs[16]{};
    pContext->PSGetShaderResources(0, 16, srvs);

    ID3D11Texture2D* bestInTex = nullptr;
    D3D11_TEXTURE2D_DESC bestInDesc{};
    int bestSlot = -1;

    ID3D11Texture2D* pooledInTex = nullptr;
    D3D11_TEXTURE2D_DESC pooledInDesc{};
    int pooledSlot = -1;

    for (int i = 0; i < 16; ++i) {
        if (!srvs[i]) continue;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvs[i]->GetDesc(&srvDesc);
        if (!IsPostTonemapLDRFormat(srvDesc.Format)) {
            continue;
        }

        D3D11_TEXTURE2D_DESC d{};
        ID3D11Texture2D* tex = ExtractTexture2D(srvs[i], d);
        if (!tex) continue;

        if (tex == outTex || d.Width < 320 || d.Height < 180 || !IsPostTonemapLDRFormat(d.Format)) {
            tex->Release();
            continue;
        }

        bool exactMatch = false;
        if (isUpscaling) {
            // Priority 1: UE 4.5 pads internal render targets up to +32px (e.g. 1707x961 -> 1712x968)
            exactMatch = (d.Width >= frameCtx.renderWidth && d.Width <= frameCtx.renderWidth + 32 &&
                          d.Height >= frameCtx.renderHeight && d.Height <= frameCtx.renderHeight + 32 &&
                          d.Width < frameCtx.displayWidth);
            // Priority 2 fallback: UE 4.5 FRenderTargetPool may reuse a larger pooled Tonemap texture
            // when ScreenPercentage shrinks on the Upscale fullscreen quad (slot 0, primCount == 6).
            if (!exactMatch && !pooledInTex && primCount == 6 && i == 0 &&
                d.Width >= frameCtx.renderWidth && d.Height >= frameCtx.renderHeight) {
                pooledInTex = tex;
                pooledInDesc = d;
                pooledSlot = i;
                continue;
            }
        } else {
            exactMatch = (d.Width == frameCtx.displayWidth && d.Height == frameCtx.displayHeight &&
                          (d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM));
        }

        if (exactMatch) {
            bestInTex = tex;
            bestInDesc = d;
            bestSlot = i;
            break;
        }
        tex->Release();
    }

    for (int i = 0; i < 16; ++i) {
        if (srvs[i]) srvs[i]->Release();
    }

    if (!bestInTex && pooledInTex) {
        bestInTex = pooledInTex;
        bestInDesc = pooledInDesc;
        bestSlot = pooledSlot;
        pooledInTex = nullptr;
    } else if (pooledInTex) {
        pooledInTex->Release();
        pooledInTex = nullptr;
    }

    bool replaced = false;
    if (bestInTex) {
        if (!g_loggedFirstUpscaleDraw ||
            g_lastLoggedUpscaleRenderW != frameCtx.renderWidth ||
            g_lastLoggedUpscaleRenderH != frameCtx.renderHeight) {
            g_loggedFirstUpscaleDraw = true;
            g_lastLoggedUpscaleRenderW = frameCtx.renderWidth;
            g_lastLoggedUpscaleRenderH = frameCtx.renderHeight;
            Log::Info(
                "DX11Hooks: RHI-Thread Upscale matched via %s(count=%u)! slot=%d in=%ux%u(fmt=%u) out=%ux%u(fmt=%u) render=%ux%u",
                callName, primCount, bestSlot,
                bestInDesc.Width, bestInDesc.Height, static_cast<unsigned>(bestInDesc.Format),
                outDesc.Width, outDesc.Height, static_cast<unsigned>(outDesc.Format),
                frameCtx.renderWidth, frameCtx.renderHeight
            );
        }

        replaced = ExecuteStage1Pipeline(pContext, bestInTex, outTex, outRTV);
        if (replaced) {
            g_evaluatedThisFrame.store(true, std::memory_order_release);
        }
        bestInTex->Release();
    }

    outTex->Release();
    outRTV->Release();
    return replaced;
}

void STDMETHODCALLTYPE HookedDraw(ID3D11DeviceContext* pContext, UINT vertexCount, UINT startVertexLocation) {
    if (!t_inInternalDraw && !g_shuttingDown.load(std::memory_order_relaxed)) {
        if (TryHandleUpscaleDraw(pContext, "Draw", vertexCount)) {
            return;
        }
        if (FrameInspector::IsCapturing()) {
            FrameInspector::OnDraw(vertexCount);
        }
    }
    g_origDraw(pContext, vertexCount, startVertexLocation);
}

void STDMETHODCALLTYPE HookedDrawIndexed(
    ID3D11DeviceContext* pContext,
    UINT indexCount,
    UINT startIndexLocation,
    INT baseVertexLocation
) {
    if (!t_inInternalDraw && !g_shuttingDown.load(std::memory_order_relaxed)) {
        if (TryHandleUpscaleDraw(pContext, "DrawIndexed", indexCount)) {
            return;
        }
        if (FrameInspector::IsCapturing()) {
            FrameInspector::OnDrawIndexed(indexCount);
        }
    }

    g_origDrawIndexed(pContext, indexCount, startIndexLocation, baseVertexLocation);
}

void STDMETHODCALLTYPE HookedDispatch(
    ID3D11DeviceContext* pContext,
    UINT threadGroupCountX,
    UINT threadGroupCountY,
    UINT threadGroupCountZ
) {
    if (!t_inInternalDraw && FrameInspector::IsCapturing()) {
        FrameInspector::OnDispatch(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
    }
    g_origDispatch(pContext, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
}

template <typename Fn>
bool CreateAndEnableHook(void* target, void* detour, Fn* original, const char* name) {
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK) {
        Log::Error("DX11Hooks: MH_CreateHook failed for %s", name);
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        Log::Error("DX11Hooks: MH_EnableHook failed for %s", name);
        return false;
    }
    Log::Info("DX11Hooks: Hooked %s", name);
    return true;
}

} // namespace

ScopedInternalCreateSwapChain::ScopedInternalCreateSwapChain() { ++t_internalCreateSC; }
ScopedInternalCreateSwapChain::~ScopedInternalCreateSwapChain() { --t_internalCreateSC; }
ScopedInternalPresent::ScopedInternalPresent() { ++t_internalPresent; }
ScopedInternalPresent::~ScopedInternalPresent() { --t_internalPresent; }
ScopedInternalResize::ScopedInternalResize() { ++t_internalResize; }
ScopedInternalResize::~ScopedInternalResize() { --t_internalResize; }

void OnBridgePrePresent(IDXGISwapChain* fakeSwapChain) {
    if (g_shuttingDown.load(std::memory_order_relaxed) || !fakeSwapChain) return;
    RunPrePresent(fakeSwapChain, true);
}

void OnBridgePostPresent() {
    if (g_shuttingDown.load(std::memory_order_relaxed)) return;
    RunPostPresent(true);
}

void OnBridgeBeforeResize(uint32_t width, uint32_t height) {
    if (!g_shuttingDown.load(std::memory_order_relaxed) && Overlay::IsInitialized()) {
        Overlay::OnBeforeResize();
        g_slBackend.Resize(width, height);
        ReleaseTrackedTextures();
    }
}

void OnBridgeAfterResize(uint32_t width, uint32_t height) {
    if (!g_shuttingDown.load(std::memory_order_relaxed) && Overlay::IsInitialized()) {
        if (width > 0 && height > 0) {
            g_lastDisplayW = width;
            g_lastDisplayH = height;
        }
        Overlay::OnAfterResize();
    }
}

void NotifyBridgeDestroyed(void* fakeSwapChain) {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain == fakeSwapChain) {
        g_activeFakeSwapChain = nullptr;
        g_bridgeActiveAtomic.store(false, std::memory_order_release);
        Log::Info("DX11Hooks: FakeSwapChain bridge destroyed.");
    }
}

std::string GetBridgeStatus() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetStatusSummary();
    }
    return Config::Get().enableDX12Bridge
        ? "Waiting (native DX11 SwapChain)"
        : "Disabled (ark_dlss.ini EnableDX12Bridge=0)";
}

bool IsBridgeActive() {
    return g_bridgeActiveAtomic.load(std::memory_order_acquire);
}

std::string GetFGStatusString() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetCompanion().GetSLBackend().GetFGStatusString();
    }
    return "Requires DX11->DX12 Bridge";
}

bool IsDLSSGSupported() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_activeFakeSwapChain && g_activeFakeSwapChain->GetCompanion().GetSLBackend().IsDLSSGSupported();
}

bool IsFGActive() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_activeFakeSwapChain && g_activeFakeSwapChain->GetCompanion().GetSLBackend().IsFGActive();
}

int GetMaxFGMultiplier() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetCompanion().GetSLBackend().GetMaxFGMultiplier();
    }
    return 1;
}

float GetOutputFps() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetCompanion().GetSLBackend().GetOutputFps();
    }
    return 0.0f;
}

void RunPostTonemapDLAA() {
    if (g_shuttingDown.load(std::memory_order_relaxed) || !g_device || !g_context) {
        return;
    }

    ID3D11Texture2D* tonemapTex = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (g_tonemapOutputTex) {
            tonemapTex = g_tonemapOutputTex;
            tonemapTex->AddRef();
        }
    }
    if (!tonemapTex) return;

    D3D11_TEXTURE2D_DESC desc{};
    tonemapTex->GetDesc(&desc);
    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = ToTypedColorFormatLocal(desc.Format);
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;

    ID3D11RenderTargetView* rtv = nullptr;
    if (SUCCEEDED(g_device->CreateRenderTargetView(tonemapTex, &rtvDesc, &rtv)) && rtv) {
        ExecuteStage1Pipeline(g_context, tonemapTex, tonemapTex, rtv);
        rtv->Release();
    }
    tonemapTex->Release();
}

std::string GetBackendStatus() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetCompanion().GetSLBackend().GetStatusString();
    }
    return g_slBackend.GetStatusString();
}

uint32_t GetDLSSCallsPerSecond() {
    return g_dlssCallsPerSec.load(std::memory_order_relaxed);
}

bool IsDLSSReady() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_activeFakeSwapChain) {
        return g_activeFakeSwapChain->GetCompanion().GetSLBackend().IsDLSSSupported();
    }
    return g_slBackend.IsDLSSSupported();
}

bool HasCapturedDepth() {
    std::lock_guard<std::mutex> lock(g_rtMutex);
    return g_sceneDepthTex != nullptr;
}

bool HasCapturedVelocity() {
    std::lock_guard<std::mutex> lock(g_rtMutex);
    return g_sceneVelocityTex != nullptr;
}

bool Install() {
    if (g_installed.load()) return true;
    if (!AcquireD3D11VTableTargets()) return false;

    bool ok = true;
    if (g_targetCreateSwapChain) {
        ok &= CreateAndEnableHook(g_targetCreateSwapChain, &HookedCreateSwapChain, &g_origCreateSwapChain, "IDXGIFactory::CreateSwapChain");
    }
    if (g_targetCreateSwapChainForHwnd) {
        ok &= CreateAndEnableHook(g_targetCreateSwapChainForHwnd, &HookedCreateSwapChainForHwnd, &g_origCreateSwapChainForHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
    }
    ok &= CreateAndEnableHook(g_targetPresent, &HookedPresent, &g_origPresent, "IDXGISwapChain::Present");
    ok &= CreateAndEnableHook(g_targetResizeBuffers, &HookedResizeBuffers, &g_origResizeBuffers, "IDXGISwapChain::ResizeBuffers");
    ok &= CreateAndEnableHook(g_targetOMSetRenderTargets, &HookedOMSetRenderTargets, &g_origOMSetRenderTargets, "ID3D11DeviceContext::OMSetRenderTargets");
    ok &= CreateAndEnableHook(g_targetDraw, &HookedDraw, &g_origDraw, "ID3D11DeviceContext::Draw");
    ok &= CreateAndEnableHook(g_targetDrawIndexed, &HookedDrawIndexed, &g_origDrawIndexed, "ID3D11DeviceContext::DrawIndexed");
    ok &= CreateAndEnableHook(g_targetDispatch, &HookedDispatch, &g_origDispatch, "ID3D11DeviceContext::Dispatch");

    g_installed.store(ok);
    return ok;
}

void Shutdown() {
    g_shuttingDown.store(true);
    if (!g_installed.exchange(false)) return;

    if (g_targetCreateSwapChain) MH_DisableHook(g_targetCreateSwapChain);
    if (g_targetCreateSwapChainForHwnd) MH_DisableHook(g_targetCreateSwapChainForHwnd);
    if (g_targetPresent) MH_DisableHook(g_targetPresent);
    if (g_targetResizeBuffers) MH_DisableHook(g_targetResizeBuffers);
    if (g_targetOMSetRenderTargets) MH_DisableHook(g_targetOMSetRenderTargets);
    if (g_targetDraw) MH_DisableHook(g_targetDraw);
    if (g_targetDrawIndexed) MH_DisableHook(g_targetDrawIndexed);
    if (g_targetDispatch) MH_DisableHook(g_targetDispatch);

    ReleaseTrackedTextures();
    g_velocityCombine.Shutdown();
    g_slBackend.Shutdown();
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }

    Log::Info("DX11Hooks: All hooks & Streamline backend shut down.");
}

} // namespace ArkDLSS::DX11Hooks
