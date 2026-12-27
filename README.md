# ARK Upscaler & Frame Generation Mod

![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6?style=flat-square)
![Target](https://img.shields.io/badge/Game-ARK%3A%20Survival%20Evolved%20(DX11)-2E7D32?style=flat-square)
![Release](https://img.shields.io/badge/Release-v1.0.0-orange?style=flat-square)
![License](https://img.shields.io/badge/License-MIT-blue?style=flat-square)

A native C++20 rendering mod (`xinput1_3.dll` proxy, statically linked `/MT`) that brings **NVIDIA DLSS 4.5 Super Resolution / DLAA**, **NVIDIA Reflex + Reflex FPS Cap**, and **DLSS Frame Generation / Multi-Frame Generation (up to 6x on RTX 50 series)** to **ARK: Survival Evolved (Unreal Engine 4.5, DirectX 11)** via a custom **Zero-Copy DX11 → DX12 SwapChain Interop Bridge**.

> **Important Notice — Unofficial / Singleplayer Only**  
> This mod is strictly intended for **Singleplayer** or **Unofficial Servers with BattlEye disabled**. Always launch ARK with `-NoBattlEye`. **Do not** use on Official or BattlEye-protected servers.

---

## Features

- **DLSS 4.5 Super Resolution & DLAA** — Supports `DLAA (100%)`, `Quality (67%)`, `Balanced (58%)`, `Performance (50%)`, `Ultra Performance (33%)`, and model presets (`Preset M`, `Preset L`, `Preset K`, `Default`).
- **Zero-Copy DX11 → DX12 Bridge** — Uses `D3D12_HEAP_FLAG_SHARED` NT Shared Handles and `ID3D12Fence` ↔ `ID3D11Device5::OpenSharedFence` synchronization with a 3-buffer Flip-Discard DX12 `IDXGISwapChain3` (Independent Flip + Tearing, **no `D3D11on12`**).
- **DLSS Frame Generation & Multi-FG** — Runs unified NVIDIA Streamline DX12 with `kBufferTypeHUDLessColor` (captured before Slate UI draws) to keep HUD, inventory, and maps crisp without warping.
  - **RTX 50 Series:** Multi-Frame Generation up to **6x** (driver-reported).
  - **RTX 40 Series:** Frame Generation **2x**.
- **NVIDIA Reflex & Low-Latency FPS Cap** — Full PCL markers + `slReflexSleep` and a built-in driver-level **Reflex FPS Cap** (`0 = Off`) for flat frame pacing with G-Sync/FreeSync and Frame Generation.
- **Clean In-Game Overlay (`F9`)** — Minimalist Dear ImGui overlay with **Base FPS**, **Output FPS**, **1% Low**, live **frame-time graph**, real **VRAM usage estimate**, customizable **Menu Key** rebinding, and **Smart Cursor Click-Through** (automatically passes mouse input to the game while rotating the 3D camera with a hidden cursor).
- **Automatic UE4 TAA/Velocity Handling** — Internally ensures Unreal Engine 4.5 generates real Halton camera jitter and velocity vectors whenever DLSS is enabled, regardless of your in-game Anti-Aliasing setting.
- **Single-File Auto-Updating Installer** — `ArkDLSS_Installer.exe` bundles all runtime binaries offline and checks GitHub Releases automatically for newer updates whenever you click **Install / Update**.

---

## Compatibility & Requirements

| GPU Series | DLSS 4.5 SR / DLAA | NVIDIA Reflex | Frame Generation |
| :--- | :---: | :---: | :---: |
| **NVIDIA RTX 50 Series** | Supported | Supported | **2x – 6x Multi-FG** |
| **NVIDIA RTX 40 Series** | Supported | Supported | **2x FG** |
| **NVIDIA RTX 20 / 30 Series** | Supported | Supported | Not supported (hardware) |
| **AMD / Intel GPUs** | Not supported | Not supported | Not supported |

**System Requirements:**
- **OS:** Windows 10 (2004+) or Windows 11 (x64)
- **Game:** ARK: Survival Evolved (Steam, DX11, launched with `-NoBattlEye`)
- **Driver:** Latest NVIDIA Game Ready Driver recommended
- **Windows HAGS:** Hardware-Accelerated GPU Scheduling must be **Enabled** for Frame Generation

---

## Option 1: End-User Installation (Recommended — 1-Click Installer)

No technical setup, Visual C++ redistributables, or manual file copying required.

1. Download **`ArkDLSS_Installer.exe`** from the [**Latest Release**](https://github.com/YukinaDev/ark-dlss-mod/releases/latest).
2. Run **`ArkDLSS_Installer.exe`**.  
   *(If Windows SmartScreen shows a blue warning because the executable is unsigned, click **More info → Run anyway**.)*
3. The installer automatically detects your ARK Steam directory across all drives (or click **Browse...** to select it manually) and verifies your **GPU**, **Windows HAGS**, and whether **ARK** is closed.
4. Keep **"Check GitHub for newer release before installing"** checked if you want the installer to automatically fetch the newest update payload, then click **`Install / Update`**.
5. Launch **ARK: Survival Evolved** with **`-NoBattlEye`** *(Steam → Right-click ARK → Properties → Launch Options → `-NoBattlEye`)*.
6. Press **`F9`** in-game to toggle the overlay.
   - While playing 3D (cursor hidden), the overlay is **100% click-through** so camera movement is never interrupted.
   - Press **`ESC`** or open **`Inventory`** to show the cursor and adjust settings.
   - Click **`Save Config`** to persist settings and your custom **`Menu Key`**.

### Updating & Uninstalling
- **To update:** Open `ArkDLSS_Installer.exe` and click **`Install / Update`**. It automatically downloads any newer release payload from GitHub while keeping your saved `ark_dlss.ini` preferences intact.
- **To uninstall:** Open `ArkDLSS_Installer.exe` and click **`Uninstall`** to cleanly remove all mod files (`xinput1_3.dll`, `ark_dlss_sl\`, `ark_dlss.ini`, `ark_dlss.log`) and restore any backup.

---

## Option 2: Building & Modifying from Source (For Developers)

### Prerequisites
- **Visual Studio 2022** (or Build Tools) with the **Desktop development with C++** (`MSVC x64`) workload and **Windows 10/11 SDK**
- **CMake 3.20+**
- **Git** *(CMake automatically fetches `MinHook v1.3.3` and `Dear ImGui v1.91.8` via `FetchContent`)*
- *(Optional — required for runtime deployment and building the installer)*: Download the **NVIDIA Streamline SDK (`v2.14.16`)** release binaries from NVIDIA's repository and place the x64 runtime DLLs into `third_party/streamline/bin/x64/`:
  - `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.pcl.dll`, `sl.reflex.dll`, `nvngx_dlss.dll`, `nvngx_dlssg.dll`  
  *(MIT headers are already included in `third_party/streamline/include/`, so compiling `xinput1_3.dll` works out of the box even without the binary DLLs.)*

### Build, Deploy & Package Commands

```powershell
# 1. Clone the repository
git clone https://github.com/YukinaDev/ark-dlss-mod.git
cd ark-dlss-mod

# 2. Build (Release x64, static CRT /MT)
.\scripts\build.ps1

# 3. Deploy directly into your local ARK Win64 folder (requires Streamline DLLs)
.\scripts\deploy.ps1

# 4. Build & package single-file auto-updating installer + LZMS payload into dist\
.\scripts\package.ps1
```

Build outputs:
- `build\Release\xinput1_3.dll` — Proxy mod DLL
- `build\Release\ark_pdb_inspector.exe` — Standalone UE 4.5 PDB symbol & struct layout scanner
- `dist\ArkDLSS_Installer.exe` — Standalone single-file Win32 GUI installer (built when Streamline DLLs are present)
- `dist\ArkDLSS_Payload.lzms` — Compressed release payload downloaded by the installer's auto-updater

### Releasing a New Version
1. Bump `kBundledVersion` in `src/installer/installer_main.cpp` and `ARK_MOD_VERSION` in `CMakeLists.txt` (e.g., `v1.1.0`).
2. Run `.\scripts\package.ps1` to generate `dist\ArkDLSS_Installer.exe` and `dist\ArkDLSS_Payload.lzms`.
3. Upload **both** files to the new GitHub Release tagged `v1.1.0`. Existing `ArkDLSS_Installer.exe` users will automatically receive the update when clicking **Install / Update**.

### Project Structure

```text
ark-dlss-mod/
├── CMakeLists.txt
├── LICENSE
├── README.md
├── scripts/
│   ├── build.ps1          # Configure & build Release x64 via MSVC
│   ├── deploy.ps1         # Deploy xinput1_3.dll + Streamline DLLs to ARK
│   ├── package.ps1        # Build dist\ArkDLSS_Installer.exe + ArkDLSS_Payload.lzms
│   └── uninstall.ps1      # Remove mod files from ARK
├── third_party/
│   └── streamline/
│       └── include/       # Streamline SDK headers (MIT)
└── src/
    ├── core/              # xinput1_3 proxy (MASM + DEF), Logger, INI Config
    ├── hooks/             # DXGI / D3D11 VTable hooks, UE 4.5 RVA hooks, PDB scanner
    ├── pipeline/          # VelocityCombine CS, FrameInputs, JitterController
    ├── interop/           # Zero-copy SharedSurface, DX12Companion, FakeSwapChain
    ├── upscaler/          # Unified Streamline DX12 backend + DX11 fallback backend
    ├── ui/                # ImGui overlay with smart cursor click-through & keybind
    ├── installer/         # LZMS payload packer & native Win32 GUI auto-updater
    └── tools/             # ark_pdb_inspector.exe CLI
```

---

## Credits & Third-Party Libraries

- **[NVIDIA Streamline SDK](https://github.com/NVIDIAGameWorks/Streamline)** — Headers MIT License; runtime DLSS/NGX binaries © NVIDIA Corporation (redistributed solely via release packages, not committed to Git).
- **[MinHook](https://github.com/TsudaKageyu/minhook)** (`v1.3.3`) — Minimalistic x86/x64 API hooking library (BSD 2-Clause).
- **[Dear ImGui](https://github.com/ocornut/imgui)** (`v1.91.8`) — Bloat-free graphical user interface library (MIT).

## License

This project's source code is licensed under the [MIT License](LICENSE).
