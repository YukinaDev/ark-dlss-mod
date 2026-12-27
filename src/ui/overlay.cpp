#include "ui/overlay.h"
#include "core/config.h"
#include "core/logger.h"
#include "hooks/dx11_hooks.h"
#include "hooks/ue4_hooks.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <string>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace ArkDLSS::Overlay {

namespace {

IDXGISwapChain* g_swapChain = nullptr;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_backBufferRTV = nullptr;
HWND g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;

std::atomic<bool> g_initialized{ false };
std::atomic<bool> g_visible{ true };
std::atomic<bool> g_rebindingKey{ false };
UINT g_displayWidth = 0;
UINT g_displayHeight = 0;
ULONGLONG g_savedToastUntilTick = 0;

constexpr size_t kFrameHistorySize = 120;
float g_frameTimes[kFrameHistorySize]{};
size_t g_frameTimeIndex = 0;
size_t g_frameTimeCount = 0;

bool IsCursorVisibleNow() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return GetCursorInfo(&ci) && ((ci.flags & CURSOR_SHOWING) != 0);
}

bool IsIgnoredBindKey(WPARAM vk) {
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LBUTTON:
    case VK_RBUTTON:
    case VK_MBUTTON:
    case VK_XBUTTON1:
    case VK_XBUTTON2:
        return true;
    default:
        return false;
    }
}

std::string GetVirtualKeyName(int vk) {
    if (vk >= VK_F1 && vk <= VK_F12) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    switch (vk) {
    case VK_INSERT: return "INSERT";
    case VK_DELETE: return "DELETE";
    case VK_HOME:   return "HOME";
    case VK_END:    return "END";
    case VK_PRIOR:  return "PGUP";
    case VK_NEXT:   return "PGDN";
    case VK_PAUSE:  return "PAUSE";
    case VK_TAB:    return "TAB";
    case VK_SPACE:  return "SPACE";
    default:        break;
    }

    const UINT scanCode = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    if (scanCode != 0) {
        LONG lParam = static_cast<LONG>(scanCode << 16);
        switch (vk) {
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_DIVIDE:
            lParam |= (1 << 24);
            break;
        default:
            break;
        }
        char buf[64]{};
        if (GetKeyNameTextA(lParam, buf, sizeof(buf)) > 0) {
            return std::string(buf);
        }
    }

    char fallback[16]{};
    std::snprintf(fallback, sizeof(fallback), "0x%02X", vk);
    return fallback;
}

void CreateBackBufferRTV() {
    if (!g_swapChain || !g_device) return;

    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(g_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))) && backBuffer) {
        D3D11_TEXTURE2D_DESC desc{};
        backBuffer->GetDesc(&desc);
        g_displayWidth = desc.Width;
        g_displayHeight = desc.Height;

        if (FAILED(g_device->CreateRenderTargetView(backBuffer, nullptr, &g_backBufferRTV))) {
            Log::Error("Overlay: CreateRenderTargetView failed.");
        }
        backBuffer->Release();
    }
}

void ReleaseBackBufferRTV() {
    if (g_backBufferRTV) {
        g_backBufferRTV->Release();
        g_backBufferRTV = nullptr;
    }
}

LRESULT CALLBACK HookedWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // 1. Live Menu Key rebind mode
    if (g_rebindingKey.load(std::memory_order_acquire)) {
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lParam & (1LL << 30))) {
            if (wParam == VK_ESCAPE) {
                g_rebindingKey.store(false, std::memory_order_release);
                return 0;
            }
            if (!IsIgnoredBindKey(wParam)) {
                Config::Get().toggleMenuKey = static_cast<int>(wParam);
                g_rebindingKey.store(false, std::memory_order_release);
                Log::Info("Overlay: Menu key rebound to %s (vk=0x%X).",
                    GetVirtualKeyName(Config::Get().toggleMenuKey).c_str(),
                    Config::Get().toggleMenuKey);
                return 0;
            }
        } else if (msg == WM_RBUTTONDOWN) {
            g_rebindingKey.store(false, std::memory_order_release);
            return 0;
        }
    }

    // 2. Toggle overlay visibility hotkey
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        wParam == static_cast<WPARAM>(Config::Get().toggleMenuKey) &&
        !(lParam & (1LL << 30))) {
        g_visible.store(!g_visible.load(std::memory_order_relaxed), std::memory_order_release);
        return 0;
    }

    // 3. Smart Cursor Click-Through:
    // When playing 3D (cursor hidden), pass ALL mouse/raw-input straight through to ARK
    // so rotating the camera never clicks or highlights the overlay.
    if (g_visible.load(std::memory_order_acquire)) {
        const bool cursorVisible = IsCursorVisibleNow();
        const bool isMouseMsg =
            (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
            msg == WM_SETCURSOR;
        const bool isRawInput = (msg == WM_INPUT);
        const bool isKeyMsg =
            (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
            msg == WM_CHAR;

        if (!cursorVisible) {
            if (isMouseMsg || isRawInput) {
                return CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam);
            }
        } else {
            if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
                return 1;
            }
            ImGuiIO& io = ImGui::GetIO();
            if ((isMouseMsg || isRawInput) && io.WantCaptureMouse) {
                return 1;
            }
            if (isKeyMsg && io.WantCaptureKeyboard) {
                return 1;
            }
        }
    }

    return CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam);
}

void DrawStatusBadge(const char* label, bool on, const char* onText = "ON") {
    ImGui::TextUnformatted(label);
    ImGui::SameLine(0.0f, 4.0f);
    if (on) {
        ImGui::TextColored(ImVec4(0.29f, 0.87f, 0.50f, 1.0f), "[%s]", onText);
    } else {
        ImGui::TextDisabled("[OFF]");
    }
}

void BeginLabelCell(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

void DrawInspectorWindow(bool cursorVisible) {
    ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f, 0.0f), ImVec2(540.0f, 860.0f));
    ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize;
    if (!cursorVisible) {
        flags |= ImGuiWindowFlags_NoMouseInputs;
    }

    bool open = g_visible.load(std::memory_order_acquire);
    if (!ImGui::Begin("ARK Upscaler & Frame Generation", &open, flags)) {
        ImGui::End();
        g_visible.store(open, std::memory_order_release);
        return;
    }
    g_visible.store(open, std::memory_order_release);

    ImGuiIO& io = ImGui::GetIO();
    ModConfig& cfg = Config::Get();
    const UE4FrameContext frame = UE4Hooks::GetLatestFrameContext();

    // ---------------------------------------------------------
    // 1. Status / Telemetry
    // ---------------------------------------------------------
    ImGui::SeparatorText("Status");

    float avgMs = 0.0f;
    float low1Fps = 0.0f;
    float worstAvgMs = 0.0f;
    float plotOrdered[kFrameHistorySize]{};
    if (g_frameTimeCount > 0) {
        float sum = 0.0f;
        float sorted[kFrameHistorySize]{};
        const size_t n = g_frameTimeCount;
        const size_t start = (n == kFrameHistorySize) ? g_frameTimeIndex : 0;
        for (size_t i = 0; i < n; ++i) {
            const float v = g_frameTimes[(start + i) % kFrameHistorySize];
            plotOrdered[i] = v;
            sorted[i] = v;
            sum += v;
        }
        avgMs = sum / static_cast<float>(n);
        std::sort(sorted, sorted + n);
        const size_t worstCount = (n >= 2) ? 2 : 1;
        for (size_t i = 0; i < worstCount; ++i) {
            worstAvgMs += sorted[n - 1 - i];
        }
        worstAvgMs /= static_cast<float>(worstCount);
        if (worstAvgMs > 0.01f) {
            low1Fps = 1000.0f / worstAvgMs;
        }
    }

    const float displayFps = (avgMs > 0.01f) ? (1000.0f / avgMs) : io.Framerate;
    const float displayMs = (avgMs > 0.01f) ? avgMs : (io.Framerate > 0.0f ? (1000.0f / io.Framerate) : 0.0f);

    ImGui::Text("Base FPS: %.1f (%.1f ms) | 1%% Low: %.1f", displayFps, displayMs, low1Fps);
    if (DX11Hooks::IsFGActive()) {
        const float outFps = DX11Hooks::GetOutputFps();
        ImGui::SameLine();
        ImGui::TextColored(
            ImVec4(0.29f, 0.87f, 0.50f, 1.0f),
            "| Output (FG %dx): %.1f FPS",
            cfg.fgMultiplier,
            outFps > 0.1f ? outFps : (displayFps * static_cast<float>(cfg.fgMultiplier))
        );
    }

    char plotOverlay[64]{};
    std::snprintf(plotOverlay, sizeof(plotOverlay), "avg %.1f ms | 1%% low %.1f ms", displayMs, worstAvgMs);
    ImGui::PlotLines("##frametime", plotOrdered, static_cast<int>(g_frameTimeCount), 0, plotOverlay, 0.0f, 33.3f, ImVec2(-1.0f, 32.0f));

    if (frame.valid) {
        const char* aaLabel = (frame.aaMethod == 2) ? "TAA" : ((frame.aaMethod == 1) ? "FXAA" : "Off");
        ImGui::Text("Resolution: %ux%u -> %ux%u (%.0f%%) | AA: %s",
            frame.renderWidth, frame.renderHeight,
            frame.displayWidth, frame.displayHeight,
            UE4Hooks::GetCurrentScreenPercentage(),
            aaLabel);
    } else {
        ImGui::Text("Resolution: Waiting for GameView (%ux%u)", g_displayWidth, g_displayHeight);
    }

    const bool dlssOn = cfg.enableDLSS && (DX11Hooks::GetDLSSCallsPerSecond() > 0);
    const bool fgOn = DX11Hooks::IsFGActive();
    const bool bridgeOn = DX11Hooks::IsBridgeActive();

    ImGui::TextDisabled("Active:");
    ImGui::SameLine(0.0f, 6.0f);
    DrawStatusBadge("DLSS", dlssOn);
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::TextDisabled("|");
    ImGui::SameLine(0.0f, 6.0f);
    char fgBadge[16]{};
    std::snprintf(fgBadge, sizeof(fgBadge), "ON %dx", cfg.fgMultiplier);
    DrawStatusBadge("FG", fgOn, fgBadge);
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::TextDisabled("|");
    ImGui::SameLine(0.0f, 6.0f);
    DrawStatusBadge("DX12 Bridge", bridgeOn);

    ImGui::Spacing();

    // ---------------------------------------------------------
    // 2. DLSS Super Resolution (Label Left | Control Right)
    // ---------------------------------------------------------
    ImGui::SeparatorText("DLSS Super Resolution");
    ImGui::Checkbox("Enable DLSS", &cfg.enableDLSS);

    if (ImGui::BeginTable("##dlss_tbl", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("ctrl", ImGuiTableColumnFlags_WidthStretch);

        const char* modeNames[] = {
            "DLAA (100%)",
            "Quality (67%)",
            "Balanced (58%)",
            "Performance (50%)",
            "Ultra Performance (33%)"
        };
        BeginLabelCell("Upscaler Mode");
        ImGui::Combo("##mode", &cfg.upscalerMode, modeNames, IM_ARRAYSIZE(modeNames));

        const char* presetNames[] = {
            "Default (Auto)",
            "Preset M (DLSS 4.5)",
            "Preset L (DLSS 4.5)",
            "Preset K (DLSS 4)"
        };
        BeginLabelCell("DLSS Preset");
        ImGui::Combo("##preset", &cfg.dlssPreset, presetNames, IM_ARRAYSIZE(presetNames));

        const char* reflexNames[] = { "Off", "On (Low Latency)", "On + Boost" };
        BeginLabelCell("NVIDIA Reflex");
        if (ImGui::Combo("##reflex", &cfg.reflexMode, reflexNames, IM_ARRAYSIZE(reflexNames))) {
            cfg.enableReflex = (cfg.reflexMode > 0);
        }

        BeginLabelCell("Reflex FPS Cap");
        ImGui::SliderInt("##fpscap", &cfg.reflexFpsCap, 0, 240, cfg.reflexFpsCap == 0 ? "Off" : "%d FPS");

        ImGui::EndTable();
    }

    ImGui::Spacing();

    // ---------------------------------------------------------
    // 3. Frame Generation (Above Debug Visualizer, RTX 40 & 50)
    // ---------------------------------------------------------
    ImGui::SeparatorText("Frame Generation");
    ImGui::Checkbox("Enable DX12 Bridge (restart required)", &cfg.enableDX12Bridge);

    if (ImGui::BeginTable("##fg_tbl", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("ctrl", ImGuiTableColumnFlags_WidthStretch);

        const bool fgAvailable = DX11Hooks::IsBridgeActive() && DX11Hooks::IsDLSSGSupported();
        const int maxMult = std::clamp(DX11Hooks::GetMaxFGMultiplier(), 2, 6);
        const char* fgNamesAll[] = {
            "Off",
            "2x (FG)",
            "3x (Multi-FG)",
            "4x (Multi-FG)",
            "5x (Multi-FG)",
            "6x (Multi-FG)"
        };
        int fgIndex = cfg.enableFG ? (cfg.fgMultiplier - 1) : 0;
        fgIndex = std::clamp(fgIndex, 0, maxMult - 1);

        BeginLabelCell("Frame Gen Mode");
        if (!fgAvailable) ImGui::BeginDisabled();
        if (ImGui::Combo("##fgmode", &fgIndex, fgNamesAll, maxMult)) {
            cfg.enableFG = (fgIndex > 0);
            cfg.fgMultiplier = (fgIndex > 0) ? (fgIndex + 1) : 2;
        }
        if (!fgAvailable) ImGui::EndDisabled();

        ImGui::EndTable();
    }
    ImGui::TextDisabled("Status: %s", DX11Hooks::GetFGStatusString().c_str());

    ImGui::Spacing();

    // ---------------------------------------------------------
    // 4. Debug Visualizer & Calibration (Collapsed by default)
    // ---------------------------------------------------------
    if (ImGui::CollapsingHeader("Debug Visualizer & Calibration")) {
        if (ImGui::BeginTable("##dbg_tbl", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, 130.0f);
            ImGui::TableSetupColumn("ctrl", ImGuiTableColumnFlags_WidthStretch);

            const char* dbgNames[] = {
                "Off (Normal Render)",
                "Depth (Reversed-Z)",
                "Dynamic Velocity",
                "Full Motion Vectors"
            };
            BeginLabelCell("Debug View");
            if (ImGui::Combo("##dbgview", &cfg.debugVisualizer, dbgNames, IM_ARRAYSIZE(dbgNames))) {
                cfg.debugShowVisualizer = (cfg.debugVisualizer != 0);
            }
            ImGui::EndTable();
        }

        ImGui::Checkbox("Bypass UE4 TAA", &cfg.bypassUE4TAA);
        ImGui::Checkbox("Invert MV X", &cfg.invertMVX);
        ImGui::SameLine();
        ImGui::Checkbox("Invert MV Y", &cfg.invertMVY);
        ImGui::SameLine();
        ImGui::Checkbox("Invert Jitter X", &cfg.invertJitterX);
        ImGui::SameLine();
        ImGui::Checkbox("Invert Jitter Y", &cfg.invertJitterY);

        if (frame.valid) {
            ImGui::TextDisabled("Jitter: (%.3f, %.3f) | Depth:%s | Vel:%s",
                frame.jitterX, frame.jitterY,
                DX11Hooks::HasCapturedDepth() ? "OK" : "NO",
                DX11Hooks::HasCapturedVelocity() ? "OK" : "NO");
        }
        ImGui::TextDisabled("Bridge: %s", DX11Hooks::GetBridgeStatus().c_str());
    }

    // ---------------------------------------------------------
    // 5. Footer: Save Config + Menu Key Rebind
    // ---------------------------------------------------------
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Button("Save Config")) {
        Config::Save(Config::GetIniPath());
        g_savedToastUntilTick = GetTickCount64() + 2000;
    }
    if (GetTickCount64() < g_savedToastUntilTick) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.29f, 0.87f, 0.50f, 1.0f), "Saved!");
    }

    const bool rebinding = g_rebindingKey.load(std::memory_order_acquire);
    const std::string keyLabel = rebinding ? "Press key..." : GetVirtualKeyName(cfg.toggleMenuKey);
    const float btnWidth = (std::max)(64.0f, ImGui::CalcTextSize(keyLabel.c_str()).x + 20.0f);
    const float labelWidth = ImGui::CalcTextSize("Menu Key:").x + 8.0f;
    const float rightX = ImGui::GetWindowContentRegionMax().x - btnWidth - labelWidth;
    if (rightX > ImGui::GetCursorPosX()) {
        ImGui::SameLine(rightX);
    } else {
        ImGui::SameLine();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Menu Key:");
    ImGui::SameLine(0.0f, 6.0f);
    if (ImGui::Button(keyLabel.c_str(), ImVec2(btnWidth, 0.0f))) {
        g_rebindingKey.store(!rebinding, std::memory_order_release);
    }

    ImGui::End();
}

} // namespace

bool Initialize(IDXGISwapChain* swapChain, ID3D11Device* device, ID3D11DeviceContext* context, HWND hwnd) {
    if (g_initialized.load()) return true;

    g_swapChain = swapChain;
    g_device = device;
    g_context = context;
    g_hwnd = hwnd;

    CreateBackBufferRTV();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();

    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(HookedWndProc)));

    g_initialized.store(true);
    Log::Info("Overlay: ImGui initialized (%ux%u).", g_displayWidth, g_displayHeight);
    return true;
}

void Shutdown() {
    if (!g_initialized.exchange(false)) return;

    if (g_hwnd && g_origWndProc) {
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        g_origWndProc = nullptr;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    ReleaseBackBufferRTV();
    g_swapChain = nullptr;
    g_device = nullptr;
    g_context = nullptr;
    g_hwnd = nullptr;
}

bool IsInitialized() {
    return g_initialized.load(std::memory_order_acquire);
}

void OnBeforeResize() {
    ReleaseBackBufferRTV();
}

void OnAfterResize() {
    CreateBackBufferRTV();
}

void RecordFrameTime(float ms) {
    g_frameTimes[g_frameTimeIndex] = ms;
    g_frameTimeIndex = (g_frameTimeIndex + 1) % kFrameHistorySize;
    if (g_frameTimeCount < kFrameHistorySize) {
        ++g_frameTimeCount;
    }
}

void Render() {
    if (!g_initialized.load() || !g_visible.load() || !g_backBufferRTV) return;

    const bool cursorVisible = IsCursorVisibleNow();

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    if (!cursorVisible) {
        // Clear hover state while playing 3D with hidden cursor
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
    ImGui::NewFrame();

    DrawInspectorWindow(cursorVisible);

    ImGui::Render();
    g_context->OMSetRenderTargets(1, &g_backBufferRTV, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

} // namespace ArkDLSS::Overlay
