#pragma once

#include <cstdint>
#include <string>

struct IDXGISwapChain;

namespace ArkDLSS::DX11Hooks {

bool Install();
void Shutdown();

// Recursion guards used by DX12Companion so DXGI vtable hooks pass internal DX12 calls straight through.
struct ScopedInternalCreateSwapChain {
    ScopedInternalCreateSwapChain();
    ~ScopedInternalCreateSwapChain();
};
struct ScopedInternalPresent {
    ScopedInternalPresent();
    ~ScopedInternalPresent();
};
struct ScopedInternalResize {
    ScopedInternalResize();
    ~ScopedInternalResize();
};

// Bridge lifecycle notifications invoked by FakeSwapChain (Stage 2).
void OnBridgePrePresent(IDXGISwapChain* fakeSwapChain);
void OnBridgePostPresent();
void OnBridgeBeforeResize(uint32_t width, uint32_t height);
void OnBridgeAfterResize(uint32_t width, uint32_t height);
void NotifyBridgeDestroyed(void* fakeSwapChain);

// Invoked by UE4Hooks immediately after FRCPassPostProcessTonemap::Process when running in 100% DLAA mode.
void RunPostTonemapDLAA();

// Telemetry helpers for the ImGui overlay
std::string GetBackendStatus();
std::string GetBridgeStatus();
std::string GetFGStatusString();
bool IsBridgeActive();
bool IsDLSSGSupported();
bool IsFGActive();
int GetMaxFGMultiplier();
float GetOutputFps();
uint32_t GetDLSSCallsPerSecond();
bool IsDLSSReady();
bool HasCapturedDepth();
bool HasCapturedVelocity();

} // namespace ArkDLSS::DX11Hooks
