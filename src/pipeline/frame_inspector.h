#pragma once

#include <d3d11.h>
#include <string>

namespace ArkDLSS::FrameInspector {

// Schedules a single-frame capture starting immediately after the next Present.
void RequestCapture(const std::wstring& outputPath);

// Fast lock-free check used inside hot DX11 context hooks.
bool IsCapturing();

// Lifecycle hooks called by dx11_hooks.cpp.
void OnPresent();
void OnOMSetRenderTargets(
    UINT numViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView
);
void OnDraw(UINT vertexCount);
void OnDrawIndexed(UINT indexCount);
void OnDispatch(UINT groupX, UINT groupY, UINT groupZ);

// Human-readable capture status string for the ImGui overlay.
std::string GetLastStatus();

} // namespace ArkDLSS::FrameInspector
