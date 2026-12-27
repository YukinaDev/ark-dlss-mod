#include "hooks/ue4_hooks.h"
#include "core/config.h"
#include "core/logger.h"
#include "hooks/dx11_hooks.h"

#include <Windows.h>
#include <MinHook.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace ArkDLSS::UE4Hooks {

namespace {

// Verified RVAs from ShooterGame.pdb (ark_dlss_pdb_symbols.log)
constexpr uintptr_t kRvaPostProcessingProcess    = 0x039A9B20;
constexpr uintptr_t kRvaApplyTemporalAA          = 0x038B6310;
constexpr uintptr_t kRvaUpscaleProcess           = 0x039DE870;
constexpr uintptr_t kRvaTonemapProcess           = 0x039DCF50;
constexpr uintptr_t kRvaRenderVelocities             = 0x03967650;
constexpr uintptr_t kRvaEndFinalPostprocessSettings  = 0x02C5F390;
constexpr uintptr_t kRvaCVarScreenPercentage         = 0x04B9FD48;
constexpr uintptr_t kRvaCVarPostProcessAAQuality     = 0x04B9FC58;
constexpr uintptr_t kRvaCVarTemporalAASamples        = 0x04BCECB8;

// Verified struct offsets from ShooterGame.pdb (ark_dlss_pdb_types.log)
namespace Offsets {
    // FSceneView / FViewInfo
    constexpr uintptr_t ViewRect                  = 0x0030; // int32[4]
    constexpr uintptr_t UnscaledViewRect          = 0x0040; // int32[4]
    constexpr uintptr_t ViewMatrices              = 0x0070; // FViewMatrices
    constexpr uintptr_t InvViewMatrix             = 0x05E0; // FMatrix
    constexpr uintptr_t TemporalJitterPixelsX     = 0x0660; // float
    constexpr uintptr_t TemporalJitterPixelsY     = 0x0664; // float
    constexpr uintptr_t NearClippingDistance      = 0x07B0; // float
    constexpr uintptr_t bCameraCut                = 0x07D8; // uint8
    constexpr uintptr_t bIsGameView               = 0x07E4; // uint8
    constexpr uintptr_t bIsSceneCapture           = 0x07E7; // uint8
    constexpr uintptr_t bIsReflectionCapture      = 0x0808; // uint8
    // Verified in ApplyTemporalAA disassembly: cmp byte ptr [rdx+0B40h], 2
    constexpr uintptr_t AntiAliasingMethod        = 0x0B40; // uint8 (2 = AAM_TemporalAA)
    constexpr uintptr_t PrevViewMatrices          = 0x18F0; // FViewMatrices

    // FViewMatrices
    constexpr uintptr_t VM_ProjMatrix             = 0x0000; // FMatrix
    constexpr uintptr_t VM_ViewMatrix             = 0x0040; // FMatrix
    constexpr uintptr_t VM_TranslatedViewProj     = 0x0080; // FMatrix
    constexpr uintptr_t VM_InvTranslatedViewProj  = 0x00C0; // FMatrix
    constexpr uintptr_t VM_PreViewTranslation     = 0x0114; // FVector (3 floats)
    constexpr uintptr_t VM_ViewOrigin             = 0x0120; // FVector (3 floats)

    // FRenderingCompositePassContext
    constexpr uintptr_t Ctx_View                  = 0x0000; // const FViewInfo*

    // TAutoConsoleVariable<float>
    constexpr uintptr_t CVar_DataRef              = 0x0010; // TConsoleVariableData<float>*
}

// ?Process@FPostProcessing@@QEAAXAEAVFRHICommandListImmediate@@AEAVFViewInfo@@AEAV?$TRefCountPtr@UIPooledRenderTarget@@@@@Z
using PostProcessingProcessFn = void(__fastcall*)(void* thisPtr, void* rhiCmdList, void* viewInfo, void* velocityRT);
using ApplyTemporalAAFn       = void(__fastcall*)(void* rhiCmdList, void* viewInfo, const wchar_t* name, void* srcRT, void* histRT, void* dstRT);
using PassProcessFn           = void(__fastcall*)(void* passThis, void* context);
using RenderVelocitiesFn              = void(__fastcall*)(void* rendererThis, void* rhiCmdList, void* velocityRT);
using EndFinalPostprocessSettingsFn   = void(__fastcall*)(void* viewThis, const void* initOptions);

PostProcessingProcessFn       g_origPostProcessingProcess       = nullptr;
ApplyTemporalAAFn             g_origApplyTemporalAA             = nullptr;
PassProcessFn                 g_origUpscaleProcess              = nullptr;
PassProcessFn                 g_origTonemapProcess              = nullptr;
RenderVelocitiesFn            g_origRenderVelocities            = nullptr;
EndFinalPostprocessSettingsFn g_origEndFinalPostprocessSettings = nullptr;

void* g_targetPostProcessingProcess       = nullptr;
void* g_targetApplyTemporalAA             = nullptr;
void* g_targetUpscaleProcess              = nullptr;
void* g_targetTonemapProcess              = nullptr;
void* g_targetRenderVelocities            = nullptr;
void* g_targetEndFinalPostprocessSettings = nullptr;

uintptr_t g_exeBase = 0;
std::atomic<bool> g_installed{ false };
std::atomic<bool> g_inVelocityPass{ false };
std::atomic<bool> g_inUpscalePass{ false };
std::atomic<bool> g_inTonemapPass{ false };
std::atomic<uint64_t> g_frameSeq{ 0 };
std::atomic<uint64_t> g_upscalePassCount{ 0 };
std::atomic<uint64_t> g_velocityPassCount{ 0 };

std::mutex g_frameMutex;
UE4FrameContext g_latestFrame{};

bool g_savedOriginalSP = false;
float g_originalSP = 100.0f;
bool g_savedOriginalAA = false;
int g_originalAAQuality = 2;
bool g_savedOriginalTAASamples = false;
int g_originalTAASamples = 8;
bool g_loggedCVarOnce = false;
bool g_loggedFirstView = false;
bool g_loggedFirstUpscalePass = false;
bool g_loggedFirstVelocityPass = false;
bool g_loggedAAOverrideOnce = false;
bool g_loggedForcedTAAInViewOnce = false;

struct ScopedAtomicFlag {
    std::atomic<bool>& flag;
    bool active;
    ScopedAtomicFlag(std::atomic<bool>& f, bool shouldActivate) : flag(f), active(shouldActivate) {
        if (active) {
            flag.store(true, std::memory_order_release);
        }
    }
    ~ScopedAtomicFlag() {
        if (active) {
            flag.store(false, std::memory_order_release);
        }
    }
};

// High-precision 4x4 row-major matrix helpers (row-vector convention: p' = p * M)
void MulMat4x4D(const double a[16], const double b[16], double out[16]) {
    double tmp[16]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) {
                s += a[r * 4 + k] * b[k * 4 + c];
            }
            tmp[r * 4 + c] = s;
        }
    }
    std::memcpy(out, tmp, sizeof(tmp));
}

bool InvertMat4x4D(const double m[16], double invOut[16]) {
    double inv[16]{};
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
             m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
             m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
             m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
              m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
             m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
             m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
             m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
              m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
             m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
             m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
              m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
              m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
             m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
             m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
              m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
              m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (std::fabs(det) < 1e-18) {
        return false;
    }

    const double invDet = 1.0 / det;
    for (int i = 0; i < 16; ++i) {
        invOut[i] = inv[i] * invDet;
    }
    return true;
}

void FloatToDouble16(const float in[16], double out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<double>(in[i]);
}

void DoubleToFloat16(const double in[16], float out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(in[i]);
}

bool IsValidGameView(const uint8_t* viewPtr) {
    if (!viewPtr) return false;
    const bool isGameView = viewPtr[Offsets::bIsGameView] != 0;
    const bool isSceneCapture = viewPtr[Offsets::bIsSceneCapture] != 0;
    const bool isReflectionCapture = viewPtr[Offsets::bIsReflectionCapture] != 0;
    return isGameView && !isSceneCapture && !isReflectionCapture;
}

void ExtractFrameContextFromView(const uint8_t* viewPtr) {
    const int32_t* viewRect = reinterpret_cast<const int32_t*>(viewPtr + Offsets::ViewRect);
    const int32_t* unscaledRect = reinterpret_cast<const int32_t*>(viewPtr + Offsets::UnscaledViewRect);

    const int32_t rW = viewRect[2] - viewRect[0];
    const int32_t rH = viewRect[3] - viewRect[1];
    const int32_t dW = unscaledRect[2] - unscaledRect[0];
    const int32_t dH = unscaledRect[3] - unscaledRect[1];
    if (rW < 320 || rH < 180 || dW < 320 || dH < 180) {
        return;
    }

    UE4FrameContext ctx{};
    ctx.valid = true;
    ctx.renderWidth = static_cast<uint32_t>(rW);
    ctx.renderHeight = static_cast<uint32_t>(rH);
    ctx.displayWidth = static_cast<uint32_t>(dW);
    ctx.displayHeight = static_cast<uint32_t>(dH);

    const uint8_t* vm = viewPtr + Offsets::ViewMatrices;
    const uint8_t* pvm = viewPtr + Offsets::PrevViewMatrices;

    std::memcpy(ctx.projMatrix, vm + Offsets::VM_ProjMatrix, 64);
    std::memcpy(ctx.viewMatrix, vm + Offsets::VM_ViewMatrix, 64);
    std::memcpy(ctx.translatedViewProj, vm + Offsets::VM_TranslatedViewProj, 64);
    std::memcpy(ctx.invTranslatedViewProj, vm + Offsets::VM_InvTranslatedViewProj, 64);
    std::memcpy(ctx.prevTranslatedViewProj, pvm + Offsets::VM_TranslatedViewProj, 64);

    // Unjittered projection matrix: UE4 stores sub-pixel jitter in ProjMatrix row 2, cols 0 & 1
    std::memcpy(ctx.cameraViewToClip, ctx.projMatrix, 64);
    ctx.cameraViewToClip[8] = 0.0f;
    ctx.cameraViewToClip[9] = 0.0f;

    double dUnjitProj[16]{};
    double dInvUnjitProj[16]{};
    FloatToDouble16(ctx.cameraViewToClip, dUnjitProj);
    if (InvertMat4x4D(dUnjitProj, dInvUnjitProj)) {
        DoubleToFloat16(dInvUnjitProj, ctx.clipToCameraView);
    }

    // Compute high-precision ClipToPrevClip in UE4 row-vector space:
    // clip -> currTranslatedWorld -> prevTranslatedWorld -> prevClip
    const float* currPreTrans = reinterpret_cast<const float*>(vm + Offsets::VM_PreViewTranslation);
    const float* prevPreTrans = reinterpret_cast<const float*>(pvm + Offsets::VM_PreViewTranslation);
    const double dx = static_cast<double>(prevPreTrans[0]) - static_cast<double>(currPreTrans[0]);
    const double dy = static_cast<double>(prevPreTrans[1]) - static_cast<double>(currPreTrans[1]);
    const double dz = static_cast<double>(prevPreTrans[2]) - static_cast<double>(currPreTrans[2]);

    double dInvTVP[16]{}, dPrevTVP[16]{}, dStep1[16]{}, dClipToPrev[16]{}, dPrevToCurr[16]{};
    double dTrans[16] = {
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        dx,  dy,  dz,  1.0
    };
    FloatToDouble16(ctx.invTranslatedViewProj, dInvTVP);
    FloatToDouble16(ctx.prevTranslatedViewProj, dPrevTVP);
    MulMat4x4D(dInvTVP, dTrans, dStep1);
    MulMat4x4D(dStep1, dPrevTVP, dClipToPrev);
    DoubleToFloat16(dClipToPrev, ctx.clipToPrevClip);

    if (InvertMat4x4D(dClipToPrev, dPrevToCurr)) {
        DoubleToFloat16(dPrevToCurr, ctx.prevClipToClip);
    }

    // World-space camera origin & basis from InvViewMatrix
    const float* viewOrigin = reinterpret_cast<const float*>(vm + Offsets::VM_ViewOrigin);
    ctx.cameraPos[0] = viewOrigin[0];
    ctx.cameraPos[1] = viewOrigin[1];
    ctx.cameraPos[2] = viewOrigin[2];

    const float* invView = reinterpret_cast<const float*>(viewPtr + Offsets::InvViewMatrix);
    ctx.cameraRight[0] = invView[0]; ctx.cameraRight[1] = invView[1]; ctx.cameraRight[2] = invView[2];
    ctx.cameraUp[0]    = invView[4]; ctx.cameraUp[1]    = invView[5]; ctx.cameraUp[2]    = invView[6];
    ctx.cameraFwd[0]   = invView[8]; ctx.cameraFwd[1]   = invView[9]; ctx.cameraFwd[2]   = invView[10];

    ctx.jitterX = *reinterpret_cast<const float*>(viewPtr + Offsets::TemporalJitterPixelsX);
    ctx.jitterY = *reinterpret_cast<const float*>(viewPtr + Offsets::TemporalJitterPixelsY);
    ctx.nearPlane = *reinterpret_cast<const float*>(viewPtr + Offsets::NearClippingDistance);
    ctx.cameraCut = (viewPtr[Offsets::bCameraCut] != 0);
    ctx.aaMethod = viewPtr[Offsets::AntiAliasingMethod];

    const float p00 = std::fabs(ctx.cameraViewToClip[0]);
    const float p11 = std::fabs(ctx.cameraViewToClip[5]);
    if (p00 > 1e-5f && p11 > 1e-5f) {
        ctx.fovY = 2.0f * std::atan(1.0f / p11);
        ctx.aspect = p11 / p00;
    }

    ctx.frameSequence = g_frameSeq.fetch_add(1, std::memory_order_relaxed) + 1;

    if (!g_loggedFirstView) {
        g_loggedFirstView = true;
        Log::Info(
            "UE4Hooks: First GameView captured! render=%ux%u display=%ux%u jitter=(%.3f, %.3f) near=%.2f fovY=%.3f AA=%u",
            ctx.renderWidth, ctx.renderHeight, ctx.displayWidth, ctx.displayHeight,
            ctx.jitterX, ctx.jitterY, ctx.nearPlane, ctx.fovY,
            static_cast<unsigned>(viewPtr[Offsets::AntiAliasingMethod])
        );
    }

    std::lock_guard<std::mutex> lock(g_frameMutex);
    g_latestFrame = ctx;
}

// ---------- Hook Functions ----------

void __fastcall HookedPostProcessingProcess(
    void* thisPtr,
    void* rhiCmdList,
    void* viewInfo,
    void* velocityRT
) {
    if (viewInfo) {
        const auto* viewPtr = static_cast<const uint8_t*>(viewInfo);
        if (IsValidGameView(viewPtr)) {
            ExtractFrameContextFromView(viewPtr);
        }
    }
    g_origPostProcessingProcess(thisPtr, rhiCmdList, viewInfo, velocityRT);
}

void __fastcall HookedApplyTemporalAA(
    void* rhiCmdList,
    void* viewInfo,
    const wchar_t* name,
    void* srcRT,
    void* histRT,
    void* dstRT
) {
    auto* viewPtr = static_cast<uint8_t*>(viewInfo);
    const bool bypass = Config::Get().enableDLSS && Config::Get().bypassUE4TAA && IsValidGameView(viewPtr);
    if (bypass) {
        const uint8_t savedAA = viewPtr[Offsets::AntiAliasingMethod];
        viewPtr[Offsets::AntiAliasingMethod] = 0; // UE4 clean pass-through copy
        g_origApplyTemporalAA(rhiCmdList, viewInfo, name, srcRT, histRT, dstRT);
        viewPtr[Offsets::AntiAliasingMethod] = savedAA;
        return;
    }
    g_origApplyTemporalAA(rhiCmdList, viewInfo, name, srcRT, histRT, dstRT);
}

void __fastcall HookedUpscaleProcess(void* passThis, void* context) {
    bool isGame = false;
    if (context) {
        const auto* viewPtr = *reinterpret_cast<const uint8_t* const*>(
            static_cast<const uint8_t*>(context) + Offsets::Ctx_View);
        isGame = IsValidGameView(viewPtr);
    }
    if (isGame) {
        g_upscalePassCount.fetch_add(1, std::memory_order_relaxed);
        if (!g_loggedFirstUpscalePass) {
            g_loggedFirstUpscalePass = true;
            Log::Info("UE4Hooks: First FRCPassPostProcessUpscale::Process hit!");
        }
    }
    ScopedAtomicFlag guard(g_inUpscalePass, isGame);
    g_origUpscaleProcess(passThis, context);
}

void __fastcall HookedTonemapProcess(void* passThis, void* context) {
    bool isGame = false;
    if (context) {
        const auto* viewPtr = *reinterpret_cast<const uint8_t* const*>(
            static_cast<const uint8_t*>(context) + Offsets::Ctx_View);
        isGame = IsValidGameView(viewPtr);
    }

    ScopedAtomicFlag guard(g_inTonemapPass, isGame);
    g_origTonemapProcess(passThis, context);
}

void __fastcall HookedEndFinalPostprocessSettings(void* viewThis, const void* initOptions) {
    g_origEndFinalPostprocessSettings(viewThis, initOptions);
    if (viewThis && Config::Get().enableDLSS) {
        auto* viewPtr = static_cast<uint8_t*>(viewThis);
        if (IsValidGameView(viewPtr)) {
            if (viewPtr[Offsets::AntiAliasingMethod] != 2) {
                viewPtr[Offsets::AntiAliasingMethod] = 2; // AAM_TemporalAA -> enables real Halton jitter!
                if (!g_loggedForcedTAAInViewOnce) {
                    g_loggedForcedTAAInViewOnce = true;
                    Log::Info("UE4Hooks: Forced AAM_TemporalAA (2) in EndFinalPostprocessSettings.");
                }
            }
        }
    }
}

void __fastcall HookedRenderVelocities(void* rendererThis, void* rhiCmdList, void* velocityRT) {
    g_velocityPassCount.fetch_add(1, std::memory_order_relaxed);
    if (!g_loggedFirstVelocityPass) {
        g_loggedFirstVelocityPass = true;
        Log::Info("UE4Hooks: First RenderVelocities hit!");
    }
    ScopedAtomicFlag guard(g_inVelocityPass, true);
    g_origRenderVelocities(rendererThis, rhiCmdList, velocityRT);
}

template <typename Fn>
bool HookRva(uintptr_t rva, void* detour, Fn* original, void** outTarget, const char* name) {
    void* target = reinterpret_cast<void*>(g_exeBase + rva);
    *outTarget = target;
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK) {
        Log::Error("UE4Hooks: MH_CreateHook failed for %s (RVA=0x%llX)", name, static_cast<unsigned long long>(rva));
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        Log::Error("UE4Hooks: MH_EnableHook failed for %s (RVA=0x%llX)", name, static_cast<unsigned long long>(rva));
        return false;
    }
    Log::Info("UE4Hooks: Hooked %s (0x%p)", name, target);
    return true;
}

float* GetScreenPercentageDataPtr() {
    if (!g_exeBase) return nullptr;
    auto* cvarBase = reinterpret_cast<uint8_t*>(g_exeBase + kRvaCVarScreenPercentage);
    auto* dataPtr = *reinterpret_cast<float**>(cvarBase + Offsets::CVar_DataRef);
    return dataPtr;
}

int* GetIntCVarDataPtr(uintptr_t rva) {
    if (!g_exeBase) return nullptr;
    auto* cvarBase = reinterpret_cast<uint8_t*>(g_exeBase + rva);
    return *reinterpret_cast<int**>(cvarBase + Offsets::CVar_DataRef);
}

} // namespace

bool Install() {
    if (g_installed.load()) return true;

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!g_exeBase) {
        Log::Error("UE4Hooks: GetModuleHandleW(nullptr) failed.");
        return false;
    }
    Log::Info("UE4Hooks: ShooterGame.exe base = 0x%p", reinterpret_cast<void*>(g_exeBase));

    bool ok = true;
    ok &= HookRva(kRvaPostProcessingProcess, &HookedPostProcessingProcess, &g_origPostProcessingProcess, &g_targetPostProcessingProcess, "FPostProcessing::Process");
    ok &= HookRva(kRvaApplyTemporalAA, &HookedApplyTemporalAA, &g_origApplyTemporalAA, &g_targetApplyTemporalAA, "ApplyTemporalAA");
    ok &= HookRva(kRvaUpscaleProcess, &HookedUpscaleProcess, &g_origUpscaleProcess, &g_targetUpscaleProcess, "FRCPassPostProcessUpscale::Process");
    ok &= HookRva(kRvaTonemapProcess, &HookedTonemapProcess, &g_origTonemapProcess, &g_targetTonemapProcess, "FRCPassPostProcessTonemap::Process");
    ok &= HookRva(kRvaRenderVelocities, &HookedRenderVelocities, &g_origRenderVelocities, &g_targetRenderVelocities, "FDeferredShadingSceneRenderer::RenderVelocities");
    ok &= HookRva(kRvaEndFinalPostprocessSettings, &HookedEndFinalPostprocessSettings, &g_origEndFinalPostprocessSettings, &g_targetEndFinalPostprocessSettings, "FSceneView::EndFinalPostprocessSettings");

    g_installed.store(ok);
    return ok;
}

void Shutdown() {
    if (!g_installed.exchange(false)) return;

    if (g_savedOriginalSP) {
        ApplyScreenPercentage(g_originalSP);
    }
    RestoreTAAOnShutdown();

    if (g_targetPostProcessingProcess) MH_DisableHook(g_targetPostProcessingProcess);
    if (g_targetApplyTemporalAA)       MH_DisableHook(g_targetApplyTemporalAA);
    if (g_targetUpscaleProcess)        MH_DisableHook(g_targetUpscaleProcess);
    if (g_targetTonemapProcess)        MH_DisableHook(g_targetTonemapProcess);
    if (g_targetRenderVelocities)            MH_DisableHook(g_targetRenderVelocities);
    if (g_targetEndFinalPostprocessSettings) MH_DisableHook(g_targetEndFinalPostprocessSettings);
    Log::Info("UE4Hooks: All UE 4.5 hooks disabled.");
}

bool IsInVelocityPass() { return g_inVelocityPass.load(std::memory_order_acquire); }
bool IsInUpscalePass()  { return g_inUpscalePass.load(std::memory_order_acquire); }
bool IsInTonemapPass()  { return g_inTonemapPass.load(std::memory_order_acquire); }

UE4FrameContext GetLatestFrameContext() {
    std::lock_guard<std::mutex> lock(g_frameMutex);
    return g_latestFrame;
}

void ApplyScreenPercentage(float percent) {
    float* data = GetScreenPercentageDataPtr();
    if (!data) {
        if (!g_loggedCVarOnce) {
            g_loggedCVarOnce = true;
            Log::Warn("UE4Hooks: CVarScreenPercentage data pointer is null.");
        }
        return;
    }

    if (!g_loggedCVarOnce) {
        g_loggedCVarOnce = true;
        Log::Info("UE4Hooks: CVarScreenPercentage initial values = [%.2f, %.2f]", data[0], data[1]);
    }

    if (!g_savedOriginalSP) {
        g_originalSP = (data[0] >= 25.0f && data[0] <= 200.0f) ? data[0] : 100.0f;
        g_savedOriginalSP = true;
    }

    const float target = (percent < 25.0f) ? 25.0f : (percent > 100.0f ? 100.0f : percent);
    if (std::fabs(data[0] - target) > 0.05f || std::fabs(data[1] - target) > 0.05f) {
        data[0] = target;
        data[1] = target;
    }
}

float GetCurrentScreenPercentage() {
    float* data = GetScreenPercentageDataPtr();
    if (!data) return 100.0f;
    return data[0];
}

void EnsureTAAEnabledForDLSS(int upscalerMode) {
    int* aaData = GetIntCVarDataPtr(kRvaCVarPostProcessAAQuality);
    if (aaData) {
        if (!g_savedOriginalAA) {
            g_originalAAQuality = aaData[0];
            g_savedOriginalAA = true;
            Log::Info("UE4Hooks: CVarPostProcessAAQuality initial values = [%d, %d]", aaData[0], aaData[1]);
        }
        if (aaData[0] != 4 || aaData[1] != 4) {
            aaData[0] = 4;
            aaData[1] = 4;
            if (!g_loggedAAOverrideOnce) {
                g_loggedAAOverrideOnce = true;
                Log::Info("UE4Hooks: Forced CVarPostProcessAAQuality = 4 (enables UE4 TAA + jitter + velocity).");
            }
        }
    }

    int* taaSamplesData = GetIntCVarDataPtr(kRvaCVarTemporalAASamples);
    if (taaSamplesData) {
        if (!g_savedOriginalTAASamples) {
            g_originalTAASamples = taaSamplesData[0];
            g_savedOriginalTAASamples = true;
            Log::Info("UE4Hooks: CVarTemporalAASamples initial values = [%d, %d]", taaSamplesData[0], taaSamplesData[1]);
        }
        const int targetSamples = (upscalerMode >= 3) ? 32 : 16; // Performance/UltraPerf -> 32, others -> 16
        if (taaSamplesData[0] != targetSamples || taaSamplesData[1] != targetSamples) {
            taaSamplesData[0] = targetSamples;
            taaSamplesData[1] = targetSamples;
        }
    }
}

void RestoreTAAOnShutdown() {
    if (g_savedOriginalAA) {
        if (int* aaData = GetIntCVarDataPtr(kRvaCVarPostProcessAAQuality)) {
            aaData[0] = g_originalAAQuality;
            aaData[1] = g_originalAAQuality;
        }
    }
    if (g_savedOriginalTAASamples) {
        if (int* taaSamplesData = GetIntCVarDataPtr(kRvaCVarTemporalAASamples)) {
            taaSamplesData[0] = g_originalTAASamples;
            taaSamplesData[1] = g_originalTAASamples;
        }
    }
}

uint64_t GetUpscalePassCount() {
    return g_upscalePassCount.load(std::memory_order_relaxed);
}

uint64_t GetVelocityPassCount() {
    return g_velocityPassCount.load(std::memory_order_relaxed);
}

} // namespace ArkDLSS::UE4Hooks
