#include "pipeline/frame_inspector.h"
#include "core/logger.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ArkDLSS::FrameInspector {

namespace {

enum class CaptureState : int {
    Idle = 0,
    Armed = 1,
    Capturing = 2
};

struct TextureInfo {
    uint32_t id = 0;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT bindFlags = 0;
    UINT sampleCount = 1;
};

struct PassRecord {
    std::vector<uint32_t> rtvTextureIds;
    uint32_t dsvTextureId = 0;
    uint32_t drawCalls = 0;
    uint32_t drawIndexedCalls = 0;
    uint32_t dispatchCalls = 0;
    uint64_t totalVerticesOrIndices = 0;
    uint32_t lastDispatchX = 0;
    uint32_t lastDispatchY = 0;
    uint32_t lastDispatchZ = 0;
};

std::atomic<CaptureState> g_state{ CaptureState::Idle };
std::mutex g_mutex;

std::wstring g_outputPath;
std::string g_lastStatus = "Idle — click button to capture 1 full DX11 frame.";
std::unordered_map<uintptr_t, uint32_t> g_texturePtrToId;
std::vector<TextureInfo> g_textures;
std::vector<PassRecord> g_passes;
uint32_t g_nextTexId = 1;

const char* DxgiFormatToString(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
    case DXGI_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R16_FLOAT: return "R16_FLOAT";
    case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
    case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
    case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
    default: return "OTHER_FMT";
    }
}

uint32_t RegisterResourceLocked(ID3D11View* view) {
    if (!view) {
        return 0;
    }

    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res) {
        return 0;
    }

    uint32_t texId = 0;
    ID3D11Texture2D* tex2D = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2D))) && tex2D) {
        const auto key = reinterpret_cast<uintptr_t>(tex2D);
        auto it = g_texturePtrToId.find(key);
        if (it != g_texturePtrToId.end()) {
            texId = it->second;
        } else {
            D3D11_TEXTURE2D_DESC desc{};
            tex2D->GetDesc(&desc);
            TextureInfo info{};
            info.id = g_nextTexId++;
            info.width = desc.Width;
            info.height = desc.Height;
            info.format = desc.Format;
            info.bindFlags = desc.BindFlags;
            info.sampleCount = desc.SampleDesc.Count;
            texId = info.id;
            g_texturePtrToId[key] = texId;
            g_textures.push_back(info);
        }
        tex2D->Release();
    }

    res->Release();
    return texId;
}

void WriteReportLocked() {
    std::ofstream out(g_outputPath, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!out.is_open()) {
        g_lastStatus = "ERROR: Failed to open output log file.";
        Log::Error("FrameInspector: failed to open report file.");
        return;
    }

    out << "# ARK: Survival Evolved DX11 Single-Frame Pipeline Report\n";
    out << "# Unique Textures Seen: " << g_textures.size() << "\n";
    out << "# OMSetRenderTargets Passes: " << g_passes.size() << "\n\n";

    out << "=== [1] UNIQUE TEXTURES (RTV / DSV) ===\n";
    out << "ID  | Resolution  | Format                    | BindFlags  | Samples\n";
    out << "----+-------------+---------------------------+------------+--------\n";

    char buf[256]{};
    for (const auto& t : g_textures) {
        std::snprintf(
            buf,
            sizeof(buf),
            "T%-2u | %4ux%-4u | %-25s | 0x%08X | %u\n",
            t.id,
            t.width,
            t.height,
            DxgiFormatToString(t.format),
            t.bindFlags,
            t.sampleCount
        );
        out << buf;
    }

    out << "\n=== [2] ORDERED PASS TIMELINE ===\n";
    for (size_t i = 0; i < g_passes.size(); ++i) {
        const auto& p = g_passes[i];
        out << "Pass #" << i << " | RTV=[";
        for (size_t r = 0; r < p.rtvTextureIds.size(); ++r) {
            if (r > 0) out << ",";
            out << "T" << p.rtvTextureIds[r];
        }
        out << "] | DSV=";
        if (p.dsvTextureId != 0) {
            out << "T" << p.dsvTextureId;
        } else {
            out << "None";
        }
        out << " | Draw=" << p.drawCalls
            << " | DrawIdx=" << p.drawIndexedCalls
            << " | Dispatch=" << p.dispatchCalls;
        if (p.dispatchCalls > 0) {
            out << " (last " << p.lastDispatchX << "x" << p.lastDispatchY << "x" << p.lastDispatchZ << ")";
        }
        out << " | Verts/Idx=" << p.totalVerticesOrIndices << "\n";
    }

    out.flush();
    out.close();

    std::snprintf(
        buf,
        sizeof(buf),
        "Captured %zu textures across %zu passes -> ark_dlss_inspect.log",
        g_textures.size(),
        g_passes.size()
    );
    g_lastStatus = buf;
    Log::Info("FrameInspector: %s", g_lastStatus.c_str());
}

} // namespace

void RequestCapture(const std::wstring& outputPath) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_outputPath = outputPath;
    g_texturePtrToId.clear();
    g_textures.clear();
    g_passes.clear();
    g_nextTexId = 1;
    g_lastStatus = "Armed — capturing next frame...";
    g_state.store(CaptureState::Armed, std::memory_order_release);
    Log::Info("FrameInspector: Capture armed.");
}

bool IsCapturing() {
    return g_state.load(std::memory_order_relaxed) == CaptureState::Capturing;
}

void OnPresent() {
    const CaptureState state = g_state.load(std::memory_order_acquire);
    if (state == CaptureState::Armed) {
        g_state.store(CaptureState::Capturing, std::memory_order_release);
        return;
    }

    if (state == CaptureState::Capturing) {
        g_state.store(CaptureState::Idle, std::memory_order_release);
        std::lock_guard<std::mutex> lock(g_mutex);
        WriteReportLocked();
    }
}

void OnOMSetRenderTargets(
    UINT numViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView
) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.load(std::memory_order_relaxed) != CaptureState::Capturing) {
        return;
    }

    PassRecord rec{};
    if (ppRenderTargetViews && numViews > 0) {
        const UINT clamped = (numViews > 8) ? 8 : numViews;
        rec.rtvTextureIds.reserve(clamped);
        for (UINT i = 0; i < clamped; ++i) {
            rec.rtvTextureIds.push_back(RegisterResourceLocked(ppRenderTargetViews[i]));
        }
    }
    rec.dsvTextureId = RegisterResourceLocked(pDepthStencilView);
    g_passes.push_back(std::move(rec));
}

void OnDraw(UINT vertexCount) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_passes.empty()) {
        return;
    }
    auto& p = g_passes.back();
    p.drawCalls++;
    p.totalVerticesOrIndices += vertexCount;
}

void OnDrawIndexed(UINT indexCount) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_passes.empty()) {
        return;
    }
    auto& p = g_passes.back();
    p.drawIndexedCalls++;
    p.totalVerticesOrIndices += indexCount;
}

void OnDispatch(UINT groupX, UINT groupY, UINT groupZ) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_passes.empty()) {
        return;
    }
    auto& p = g_passes.back();
    p.dispatchCalls++;
    p.lastDispatchX = groupX;
    p.lastDispatchY = groupY;
    p.lastDispatchZ = groupZ;
}

std::string GetLastStatus() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_lastStatus;
}

} // namespace ArkDLSS::FrameInspector
