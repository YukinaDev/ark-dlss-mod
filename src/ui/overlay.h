#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

namespace ArkDLSS::Overlay {

bool Initialize(IDXGISwapChain* swapChain, ID3D11Device* device, ID3D11DeviceContext* context, HWND hwnd);
void Shutdown();
bool IsInitialized();

void OnBeforeResize();
void OnAfterResize();
void RecordFrameTime(float ms);
void Render();

} // namespace ArkDLSS::Overlay
