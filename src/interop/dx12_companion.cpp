#include "interop/dx12_companion.h"
#include "core/logger.h"
#include "hooks/dx11_hooks.h"

namespace ArkDLSS::Interop {

bool DX12Companion::AcquireBackBuffers() {
    if (!m_swapChain) return false;
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        const HRESULT hr = m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i]));
        if (FAILED(hr) || !m_backBuffers[i]) {
            Log::Error("DX12Companion: SwapChain->GetBuffer(%u) failed (hr=0x%08lX).", i, hr);
            ReleaseBackBuffers();
            return false;
        }
    }
    return true;
}

void DX12Companion::ReleaseBackBuffers() {
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        if (m_backBuffers[i]) {
            m_backBuffers[i]->Release();
            m_backBuffers[i] = nullptr;
        }
    }
}

bool DX12Companion::Initialize(IDXGIAdapter* adapter, HWND hwnd, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (m_initialized) return true;
    if (!hwnd || width == 0 || height == 0) {
        return false;
    }

    HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&m_device));
    if (FAILED(hr) || !m_device) {
        hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device));
    }
    if (FAILED(hr) || !m_device) {
        Log::Error("DX12Companion: D3D12CreateDevice failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = m_device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&m_commandQueue));
    if (FAILED(hr) || !m_commandQueue) {
        Log::Error("DX12Companion: CreateCommandQueue failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }

    hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&m_factory));
    if (FAILED(hr) || !m_factory) {
        Log::Error("DX12Companion: CreateDXGIFactory2 failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }

    // Check tearing BEFORE Streamline wraps m_factory
    IDXGIFactory5* factory5 = nullptr;
    if (SUCCEEDED(m_factory->QueryInterface(IID_PPV_ARGS(&factory5))) && factory5) {
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
            m_tearingSupported = (allowTearing == TRUE);
        }
        factory5->Release();
    }

    // Initialize unified Streamline DX12 backend and upgrade factory/queue BEFORE CreateSwapChainForHwnd
    m_slBackend.InitializePreSwapChain(adapter, m_device, m_factory, m_commandQueue);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = width;
    scDesc.Height = height;
    scDesc.Format = format;
    scDesc.SampleDesc.Count = 1;
    scDesc.SampleDesc.Quality = 0;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = kBufferCount;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags = m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    IDXGISwapChain1* sc1 = nullptr;
    {
        DX11Hooks::ScopedInternalCreateSwapChain guard;
        hr = m_factory->CreateSwapChainForHwnd(m_commandQueue, hwnd, &scDesc, nullptr, nullptr, &sc1);
    }
    if (FAILED(hr) || !sc1) {
        Log::Error("DX12Companion: CreateSwapChainForHwnd(%ux%u fmt=%u) failed (hr=0x%08lX).",
            width, height, static_cast<unsigned>(format), hr);
        Shutdown();
        return false;
    }

    hr = sc1->QueryInterface(IID_PPV_ARGS(&m_swapChain));
    sc1->Release();
    if (FAILED(hr) || !m_swapChain) {
        Log::Error("DX12Companion: QueryInterface(IDXGISwapChain3) failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }

    m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    if (!AcquireBackBuffers()) {
        Shutdown();
        return false;
    }

    for (uint32_t i = 0; i < kBufferCount; ++i) {
        hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocators[i]));
        if (FAILED(hr) || !m_allocators[i]) {
            Log::Error("DX12Companion: CreateCommandAllocator(%u) failed (hr=0x%08lX).", i, hr);
            Shutdown();
            return false;
        }
        m_slotFenceValues[i] = 0;
    }

    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0], nullptr, IID_PPV_ARGS(&m_cmdList));
    if (FAILED(hr) || !m_cmdList) {
        Log::Error("DX12Companion: CreateCommandList failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }
    m_cmdList->Close();

    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_srAllocator));
    if (FAILED(hr) || !m_srAllocator) {
        Log::Error("DX12Companion: CreateCommandAllocator(SR) failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }
    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_srAllocator, nullptr, IID_PPV_ARGS(&m_srCmdList));
    if (FAILED(hr) || !m_srCmdList) {
        Log::Error("DX12Companion: CreateCommandList(SR) failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }
    m_srCmdList->Close();

    hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_internalFence));
    if (FAILED(hr) || !m_internalFence) {
        Log::Error("DX12Companion: CreateFence(internal) failed (hr=0x%08lX).", hr);
        Shutdown();
        return false;
    }
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) {
        Log::Error("DX12Companion: CreateEventW failed.");
        Shutdown();
        return false;
    }

    m_width = width;
    m_height = height;
    m_format = format;
    m_internalFenceVal = 0;
    m_srFenceVal = 0;
    m_initialized = true;

    Log::Info("DX12Companion: Initialized %ux%u fmt=%u buffers=%u Flip-Discard Tearing=%d (SL12=%d FG=%d).",
        width, height, static_cast<unsigned>(format), kBufferCount,
        m_tearingSupported ? 1 : 0,
        m_slBackend.IsInitialized() ? 1 : 0,
        m_slBackend.IsDLSSGSupported() ? 1 : 0);
    return true;
}

void DX12Companion::WaitForGpuIdle() {
    if (!m_commandQueue || !m_internalFence || !m_fenceEvent) return;

    const uint64_t val = ++m_internalFenceVal;
    if (SUCCEEDED(m_commandQueue->Signal(m_internalFence, val))) {
        if (m_internalFence->GetCompletedValue() < val) {
            if (SUCCEEDED(m_internalFence->SetEventOnCompletion(val, m_fenceEvent))) {
                WaitForSingleObject(m_fenceEvent, 2000);
            }
        }
    }
}

bool DX12Companion::Resize(uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (!m_initialized || !m_swapChain || width == 0 || height == 0) {
        return false;
    }

    m_slBackend.OnBeforeResize();
    WaitForGpuIdle();
    ReleaseBackBuffers();

    const UINT flags = m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    HRESULT hr = S_OK;
    {
        DX11Hooks::ScopedInternalResize guard;
        hr = m_swapChain->ResizeBuffers(kBufferCount, width, height, format, flags);
    }
    if (FAILED(hr)) {
        Log::Error("DX12Companion: ResizeBuffers(%ux%u fmt=%u) failed (hr=0x%08lX).",
            width, height, static_cast<unsigned>(format), hr);
        return false;
    }

    if (!AcquireBackBuffers()) {
        return false;
    }

    for (uint32_t i = 0; i < kBufferCount; ++i) {
        m_slotFenceValues[i] = 0;
    }
    m_srFenceVal = 0;
    m_width = width;
    m_height = height;
    m_format = format;

    Log::Info("DX12Companion: Resized SwapChain3 to %ux%u fmt=%u.", width, height, static_cast<unsigned>(format));
    return true;
}

bool DX12Companion::ExecuteSR(
    const FrameInputs& inputs,
    ID3D12Resource* colorIn,
    ID3D12Resource* colorOut,
    ID3D12Resource* depth,
    ID3D12Resource* mvec,
    ID3D12Fence* sharedFence,
    uint64_t waitDx11Val,
    uint64_t signalDx12Val,
    UpscalerMode mode,
    DLSSPreset preset
) {
    if (!m_initialized || !m_slBackend.IsDLSSSupported() ||
        !colorIn || !colorOut || !depth || !mvec || !sharedFence ||
        !m_srAllocator || !m_srCmdList) {
        return false;
    }

    if (m_srFenceVal > 0 && m_internalFence->GetCompletedValue() < m_srFenceVal) {
        if (SUCCEEDED(m_internalFence->SetEventOnCompletion(m_srFenceVal, m_fenceEvent))) {
            WaitForSingleObject(m_fenceEvent, 2000);
        }
    }

    if (FAILED(m_srAllocator->Reset()) || FAILED(m_srCmdList->Reset(m_srAllocator, nullptr))) {
        return false;
    }

    constexpr D3D12_RESOURCE_STATES kSRV =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12_RESOURCE_BARRIER before[4]{};
    ID3D12Resource* resArr[4] = { colorIn, colorOut, depth, mvec };
    D3D12_RESOURCE_STATES stateArr[4] = { kSRV, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSRV, kSRV };
    for (int i = 0; i < 4; ++i) {
        before[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        before[i].Transition.pResource = resArr[i];
        before[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        before[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        before[i].Transition.StateAfter = stateArr[i];
    }
    m_srCmdList->ResourceBarrier(4, before);

    const bool ok = m_slBackend.EvaluateSRDX12(m_srCmdList, inputs, colorIn, colorOut, depth, mvec, mode, preset);

    D3D12_RESOURCE_BARRIER after[4]{};
    for (int i = 0; i < 4; ++i) {
        after[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        after[i].Transition.pResource = resArr[i];
        after[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        after[i].Transition.StateBefore = stateArr[i];
        after[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    }
    m_srCmdList->ResourceBarrier(4, after);

    if (FAILED(m_srCmdList->Close())) {
        return false;
    }

    m_commandQueue->Wait(sharedFence, waitDx11Val);
    ID3D12CommandList* lists[] = { m_srCmdList };
    m_commandQueue->ExecuteCommandLists(1, lists);
    m_commandQueue->Signal(sharedFence, signalDx12Val);

    const uint64_t srVal = ++m_internalFenceVal;
    m_commandQueue->Signal(m_internalFence, srVal);
    m_srFenceVal = srVal;
    return ok;
}

HRESULT DX12Companion::CopyAndPresent(
    ID3D12Resource* srcSharedTex,
    ID3D12Fence* sharedFence,
    uint64_t waitDx11Value,
    uint64_t signalDx12Value,
    UINT syncInterval,
    UINT flags,
    bool wantFG,
    int fgMultiplier,
    uint32_t renderW,
    uint32_t renderH,
    ID3D12Resource* hudlessTex,
    ID3D12Resource* depthTex,
    ID3D12Resource* mvecTex,
    bool hasGameFrame
) {
    if (!m_initialized || !m_swapChain) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }

    if (flags & DXGI_PRESENT_TEST) {
        DX11Hooks::ScopedInternalPresent guard;
        return m_swapChain->Present(0, DXGI_PRESENT_TEST);
    }

    if (!srcSharedTex || !sharedFence) {
        return E_INVALIDARG;
    }

    m_slBackend.PreparePresentFG(
        wantFG, fgMultiplier,
        m_width, m_height,
        renderW, renderH,
        m_format,
        hudlessTex, depthTex, mvecTex,
        hasGameFrame
    );

    const UINT bbIdx = m_swapChain->GetCurrentBackBufferIndex();
    const uint64_t waitSlotVal = m_slotFenceValues[bbIdx];
    if (waitSlotVal > 0 && m_internalFence->GetCompletedValue() < waitSlotVal) {
        if (SUCCEEDED(m_internalFence->SetEventOnCompletion(waitSlotVal, m_fenceEvent))) {
            WaitForSingleObject(m_fenceEvent, 2000);
        }
    }

    if (FAILED(m_allocators[bbIdx]->Reset()) || FAILED(m_cmdList->Reset(m_allocators[bbIdx], nullptr))) {
        return E_FAIL;
    }

    D3D12_RESOURCE_BARRIER barriersBefore[2]{};
    barriersBefore[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriersBefore[0].Transition.pResource = srcSharedTex;
    barriersBefore[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriersBefore[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriersBefore[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;

    barriersBefore[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriersBefore[1].Transition.pResource = m_backBuffers[bbIdx];
    barriersBefore[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriersBefore[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriersBefore[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    m_cmdList->ResourceBarrier(2, barriersBefore);

    m_cmdList->CopyResource(m_backBuffers[bbIdx], srcSharedTex);

    D3D12_RESOURCE_BARRIER barriersAfter[2]{};
    barriersAfter[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriersAfter[0].Transition.pResource = srcSharedTex;
    barriersAfter[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriersAfter[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriersAfter[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;

    barriersAfter[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriersAfter[1].Transition.pResource = m_backBuffers[bbIdx];
    barriersAfter[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriersAfter[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriersAfter[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    m_cmdList->ResourceBarrier(2, barriersAfter);

    if (FAILED(m_cmdList->Close())) {
        return E_FAIL;
    }

    m_commandQueue->Wait(sharedFence, waitDx11Value);
    ID3D12CommandList* lists[] = { m_cmdList };
    m_commandQueue->ExecuteCommandLists(1, lists);

    UINT effectiveSyncInterval = syncInterval;
    if (m_slBackend.IsFGActive() && !m_slBackend.IsFGVsyncSupported()) {
        effectiveSyncInterval = 0;
    }
    const UINT presentFlags = (m_tearingSupported && effectiveSyncInterval == 0) ? DXGI_PRESENT_ALLOW_TEARING : 0;

    HRESULT hr = S_OK;
    {
        DX11Hooks::ScopedInternalPresent guard;
        hr = m_swapChain->Present(effectiveSyncInterval, presentFlags);
    }

    // CRITICAL: Signal sharedFence AFTER Present() so DLSS-G finishes reading tagged HUDless/Depth/MV
    // before DX11 is allowed to overwrite them next frame.
    m_commandQueue->Signal(sharedFence, signalDx12Value);

    const uint64_t slotVal = ++m_internalFenceVal;
    m_commandQueue->Signal(m_internalFence, slotVal);
    m_slotFenceValues[bbIdx] = slotVal;

    m_slBackend.OnPostPresent();
    return hr;
}

void DX12Companion::Shutdown() {
    if (m_initialized) {
        m_slBackend.OnBeforeResize();
        WaitForGpuIdle();
    }

    ReleaseBackBuffers();
    if (m_fenceEvent) { CloseHandle(m_fenceEvent); m_fenceEvent = nullptr; }
    if (m_internalFence) { m_internalFence->Release(); m_internalFence = nullptr; }
    if (m_srCmdList) { m_srCmdList->Release(); m_srCmdList = nullptr; }
    if (m_srAllocator) { m_srAllocator->Release(); m_srAllocator = nullptr; }
    if (m_cmdList) { m_cmdList->Release(); m_cmdList = nullptr; }
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        if (m_allocators[i]) {
            m_allocators[i]->Release();
            m_allocators[i] = nullptr;
        }
        m_slotFenceValues[i] = 0;
    }
    if (m_swapChain) { m_swapChain->Release(); m_swapChain = nullptr; }
    if (m_factory) { m_factory->Release(); m_factory = nullptr; }
    if (m_commandQueue) { m_commandQueue->Release(); m_commandQueue = nullptr; }

    m_slBackend.Shutdown();

    if (m_device) { m_device->Release(); m_device = nullptr; }

    m_width = 0;
    m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
    m_tearingSupported = false;
    m_internalFenceVal = 0;
    m_srFenceVal = 0;
    m_initialized = false;
}

} // namespace ArkDLSS::Interop
