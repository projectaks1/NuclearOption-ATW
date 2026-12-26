# Nuclear Option Async Timewarp (ATW) — v0.9.7

6-DoF cockpit Asynchronous Timewarp (ATW) for **Nuclear Option** on DirectX 12, delivering smooth high-refresh-rate cockpit camera rotation, Free Look, head tracking, and flight motion even when the simulation is CPU-bound.

Built on a custom fork of [Reflex2Warp](https://github.com/JeanueOW/reflex2warp) (using NVIDIA Reflex 2 Frame Warp / Latewarp) paired with `NuclearOptionWarpBridge`, a BepInEx 5 plugin that feeds live 6-DoF aircraft/camera telemetry and 4-layer Unity URP render separation into the reprojection compositor.

---

## Why It Works

In heavy missions and full multiplayer servers, Nuclear Option is CPU bound, which means that FPS drops even when the GPU has headroom.

**Asynchronous Timewarp (ATW)** decouples what's seen on the screen from the game's base render rate using NVIDIA Reflex 2 Frame Warp. A dedicated GPU compositor takes the latest frame alongside its depth and live aircraft/camera motion to reproject new frames at the monitor's refresh rate between simulation ticks.

### Features

- **High Refresh Rate in Full Multiplayer Servers:** Keeps free look and flight motion locked to the monitor's refresh rate, even in full multiplayer servers where base FPS can drop to 40–60.
- **Reduced Stutter:** Since the compositor presents separately from the game's main thread, uneven frame times are smoothed over instead of causing freezes.
- **Lower Latency:** Traditional Frame Generation (DLSS FG / FSR FG) has to delay real frames so that it can interpolate between the two frames, which adds input lag. ATW extrapolates forward using real-time raw mouse input and camera rotation before displaying, reducing perceived latency rather than increasing it.
- **Built-in In-Game Settings & Health Check (`F9`):** Configure refresh-rate pacing, mouse/HOTAS look feel, live status indicator, and diagnostics directly inside Nuclear Option — with automatic setup checks, one-click fixes (Borderless Windowed / disable DLSS FG), an explicit **Save & Apply** workflow, and a single `ATW_Logs` folder for troubleshooting.

### What's New in v0.9.7

- **Major Performance Clawbacks (~23% lower total ATW overhead vs v0.9.6):**
  - **Single-Cull 4-Layer HUD & Visor Split (`HudSplitRenderPass`):** Renders aircraft-locked nose HUD and visor-locked HMD symbology inside `HUDOverlayCamera`'s single URP RenderGraph cull (eliminating 2 auxiliary URP cameras per frame).
  - **Collider-Aware Persistent Airframe Isolation:** Keeps pure-visual own-aircraft meshes persistently isolated on Layer 29 while attached in cockpit (cutting per-frame native `GameObject.layer` mutations from ~228/frame to ~70/frame while keeping physics colliders 100% vanilla).
  - **Zero-Hook D3D12 Worker Path & Faster GPU Pipeline:** Eliminates ReShade per-draw DX12 worker lock contention, skips redundant DLSS depth copies when 4-layer world depth is active, and restricts non-reset `cockpit_env` updates to Frame N's spherical frustum.
  - **Event-Driven `WM_INPUT` QPC Ring Buffer:** Replaces 1 kHz presenter polling wakeups with exact hardware `WM_INPUT` timestamps in shared memory, cutting idle wakeups and eliminating `look_stop` overshoot (`18.1° → 0.0°`).
  - *Uncapped benchmark (RTX 4070 Mobile, 2560×1600 → 120 Hz):* `+4.39` Unity base FPS (`71.89 → 76.28 FPS`), `−0.80 ms` average frame time, and `−2.64 ms` p99 frame time vs `v0.9.6`.
- **Q-4D Hammerhead (UCAV) Nose-Sensor Isolation:** Matches `cockpitCamRender.nearClipPlane` to `mainCamera.nearClipPlane` so UCAV airframes isolate cleanly into Layer 2 without nose-cone clipping or maneuver stutter.
- **In-Game ATW Settings, Live Warping Indicator & Unified `ATW_Logs` (`F9`):**
  - DPI-scaled 2-tab **Settings** and **Live Status & Logs** panel with an explicit **Save & Apply** / **Discard** / **Reset Defaults** workflow and live `Reflex2Warp.ini` hot-reload.
  - Toggleable in-flight corner status badge (`ATW WARPING Base → ATW FPS`, `STANDBY`, `OFF`) plus preserved active status while the settings menu temporarily pauses the overlay.
  - Automatic **Preflight Health Check** with one-click *Switch to Borderless* and *Disable DLSS FG* fixes, cursor-lock safety when right-clicking Free Look, and an **Open Logs Folder (`ATW_Logs`)** button that collects all logs and configs into one folder.

<details>
<summary><strong>Under the Hood: How It Handles Nuclear Option's Cockpit</strong></summary>

- **4-Layer Cockpit Compositor:** Separates and reprojects the outside world (6-DoF + depth via NVIDIA Latewarp), your own aircraft cockpit & nose HUD (3-DoF head-relative), world-locked flight HUD & target markers (3-DoF world-relative), and static visor/corner UI (0-DoF locked) — preventing HUD shear over canopy bars and airframe ghosting.
- **3D Depth-Reprojected Cockpit Cache:** Reprojects cached cockpit snapshots from each frame's head-lean offset so fast Free Look pans fill uncovered cockpit borders cleanly.
- **Cockpit-Only Activation (Fail-Closed):** Automatically activates only inside live aircraft cockpits and hands presentation completely back to the game in menus, hangars, spectator views, and external cameras.
- **Single-Cull 4-Layer HUD & Visor Split (`v0.9.7`):** Renders aircraft-locked nose HUD and visor-locked HMD symbology inside `HUDOverlayCamera`'s single URP RenderGraph cull, eliminating auxiliary camera culls, ReShade per-draw DX12 worker lock contention, redundant DLSS depth copies, and 1 kHz polling wakeups.
- **Q-4D Hammerhead (UCAV) Nose-Sensor Isolation (`v0.9.7`):** Matches `cockpitCamRender`'s near clip plane to the exterior sensor clip plane so UCAV airframes isolate cleanly without obstructing the nose camera or stuttering during maneuvers.
- **Built-in `NuclearOptionDLSS 0.6.4` Non-Cockpit Fix:** Patches `NuclearDLSS.BuildScene` on DX12 so non-cockpit 3D cameras (hangar, external cam, menus) do not turn black or freeze on a stale cockpit frame.
- **Resolution & Refresh-Rate Agnostic:** Adapts automatically to 1080p, 1440p, 16:10, 4K, ultrawide, and your display's native refresh rate.

</details>

---

## Requirements

| Requirement | Details |
| :--- | :--- |
| **OS** | Windows 10 or Windows 11 (64-bit) |
| **GPU** | **NVIDIA GeForce RTX** (RTX 20 / 30 / 40 / 50 series) with a recent NVIDIA driver (tested on 591.xx+). **AMD Radeon and Intel Arc GPUs are not supported.** |
| **VRAM** | 8 GB or more recommended (~400–600 MB overhead for 4-layer capture buffers) |
| **Graphics API** | **DirectX 12** (`Play Nuclear Option (DirectX 12)` in Steam, or `-force-d3d12`) |
| **Window Mode** | **Borderless Windowed** (exclusive fullscreen disables DirectComposition own-presentation) |
| **Game Version** | Tested on Nuclear Option `0.35.4` (Unity `6000.3.28f1` URP) |

---

## Tested On

| Component | Test System |
| :--- | :--- |
| **OS** | Windows 11 (64-bit) |
| **CPU** | AMD Ryzen AI 9 HX 370 |
| **GPU** | NVIDIA GeForce RTX 4070 Mobile (90W TGP) |
| **RAM** | 32 GB LPDDR5X @ 7500 MT/s |
| **NVIDIA Driver** | Game Ready 591.74 |
| **Game Version** | Nuclear Option `0.35.4` (DX12, Borderless Windowed) |

---

## Prerequisites (Not Bundled)

Install these three prerequisites first:

1. **[Frame Generation for Nuclear Option (`NuclearOptionDLSS` v0.6.4)](https://github.com/Talon-One-Fighter-Squadron/nuclear-option-frame-generation/releases)**
   - Run its `Setup.cmd` and choose **`D`** (DLSS + FSR). This automatically installs **BepInEx 5** and NVIDIA's Streamline/DLSS runtime into `BepInEx\plugins\NuclearOptionDLSS\Runtime\`.
   - Required because `reflex2warp` hooks the DX12 NGX context initialized by `NuclearOptionDLSS`.
2. **[ReShade 6.9+ with Full Add-on Support](https://reshade.me/)**
   - Download the **"with full add-on support"** installer (the standard build cannot load `.addon64` add-ons).
   - Install for `NuclearOption.exe` and select **DirectX 12**.
3. **`nvngx_latewarp.dll` (NVIDIA Reflex 2 Frame Warp runtime)**
   - **Not included in this package** (proprietary NVIDIA software).
   - Obtain `nvngx_latewarp.dll` (tested with v310.7.0) from a Reflex 2-enabled title such as *THE FINALS* via your own Steam account — see [Warp Lab's guide](https://github.com/chasmlol/reflex2-warp-lab#1-get-the-reflex-2-files-from-the-finals).
   - Copy `nvngx_latewarp.dll` into:
     ```text
     <Nuclear Option>\BepInEx\plugins\NuclearOptionDLSS\Runtime\nvngx_latewarp.dll
     ```

---

## Installation

1. In Steam, right-click **Nuclear Option → Properties → General**, and set the Launch Option to **Play Nuclear Option (DirectX 12)** (or add `-force-d3d12`).
2. Extract the contents of this release archive directly into your Nuclear Option game folder (next to `NuclearOption.exe`):
   ```text
   <Nuclear Option>\
   ├── BepInEx\plugins\NuclearOptionWarpBridge\NuclearOptionWarpBridge.dll
   ├── reflex2warp.addon64
   ├── reflex2warp_input.exe
   └── Reflex2Warp.ini
   ```
3. Launch Nuclear Option and configure **Settings → Graphics**:
   - **Display Mode:** Borderless Windowed
   - **DLSS Super Resolution:** **Quality** or **DLAA** (required so NGX/DLSS initializes; you can also test DLSS Off with DLAA/Reflex active)
   - **DLSS Frame Generation:** **Off** (recommended — ATW replaces Frame Generation for lower-latency cockpit reprojection)
4. Press **`F9`** (or click the **ATW Settings [F9]** button at the top of the Main/Pause menu) to verify your **Preflight Health Check** is green and adjust any settings. Enter any aircraft cockpit and watch the live corner indicator confirm ATW is actively warping frames.

### Installing via NOMM (Nuclear Option Mod Manager)

If you install this mod through **[NOMM](https://github.com/Combat787/NOMM)**:

1. Install the three external [Prerequisites](#prerequisites-not-bundled) manually first (`NuclearOptionDLSS` v0.6.4, ReShade 6.9+ with full add-on support, and `nvngx_latewarp.dll`) — NOMM cannot install these automatically.
2. NOMM extracts mod archives into `<Nuclear Option>\BepInEx\plugins\NuclearOptionWarpBridge\`, so `NuclearOptionWarpBridge.dll` loads automatically, while `reflex2warp.addon64`, `reflex2warp_input.exe`, and `Reflex2Warp.ini` remain inside that plugin folder.
3. Because ReShade loads `.addon64` files from a single search directory (defaulting to `<Nuclear Option>\`), complete **one** of the following:
   - **Option A (keeps updates/toggles managed by NOMM — if you have no other ReShade add-ons in `<Nuclear Option>\`):** Set ReShade's **Add-on search path** in **Home → Add-ons** (or in `<Nuclear Option>\ReShade.ini`) to:
     ```ini
     [ADDON]
     AddonPath=.\BepInEx\plugins\NuclearOptionWarpBridge
     ```
     `reflex2warp.addon64` automatically locates `reflex2warp_input.exe` and `Reflex2Warp.ini` in its own directory.
   - **Option B (works alongside other ReShade add-ons):** Copy `reflex2warp.addon64`, `reflex2warp_input.exe`, and `Reflex2Warp.ini` from `<Nuclear Option>\BepInEx\plugins\NuclearOptionWarpBridge\` into `<Nuclear Option>\` (next to `NuclearOption.exe`). Remember to re-copy those files when updating via NOMM.

---

## Hotkeys & Tuning

Press **`F9`** anywhere in-game (or click the unobtrusive **ATW Settings [F9]** pill at the top of the Main Menu or Pause Menu) to open the built-in **ATW Settings** panel. It provides:

- **Live Warping Indicator & Status:** A toggleable corner indicator in flight showing when ATW is actively warping (`Base FPS → ATW FPS`), in Standby, or Off — and clear active status even while the settings menu temporarily pauses the overlay.
- **Preflight Health Check** with plain-English status and one-click fixes (e.g., *Switch to Borderless* and *Disable DLSS FG*).
- **Explicit Save & Apply Settings** for presenter refresh pacing, base FPS cap, mouse vs HOTAS look mode, sensitivity scaling, and reprojection tuning.
- **Unified Logs Folder (`ATW_Logs`):** Click **Open Logs Folder** to collect `BepInEx_LogOutput.log`, `ReShade.log`, `Reflex2Warp.ini`, `NuclearOptionWarpBridge.cfg`, and a fresh `ATW_Diagnostic_Summary.txt` into one folder.

| Hotkey | Action |
| :--- | :--- |
| **F9** | Open / close the built-in **ATW Settings & Health Check** menu (customizable in UI) |
| **F7** | Toggle Asynchronous Timewarp on / off |
| **F10** | Dump one frame's render-pass trace to `ReShade.log` (diagnostics) |
| **F11** | Manual 360° sensitivity calibration (only needed if disabling the bridge) |
| **Home** | *(Optional / developer)* Open ReShade menu → **Add-ons → Reflex2Warp** |

### Common Configuration Options

- **Display refresh pacing (`Reflex2Warp.ini` → `PresentFpsCap`):**
  - Default is **`0`** (matches your monitor's native refresh rate).
  - On **240 Hz** monitors (especially laptops/8 GB GPUs), setting `PresentFpsCap=120` gives a clean 1/2 refresh cadence with half the overlay GPU cost.
- **High-DPI mouse users (`BepInEx\config\com.nuclearoption.warpbridge.cfg` → `ViewSensitivityScale`):**
  - Default is **`1.0`** (matches vanilla game sensitivity).
  - If you run a very high mouse DPI and want finer Free Look scaling synced to ATW, adjust this multiplier (e.g., `0.25` for 4× DPI).
- **Gamepad / HAT switch view panning (`FramerateIndependentMouseLook`):**
  - Enabled by default for stutter-free mouse Free Look at variable FPS. If you pan the cockpit primarily with a gamepad stick or HOTAS hat switch, you can disable `FramerateIndependentMouseLook` in `BepInEx\config\com.nuclearoption.warpbridge.cfg`.
- **Optional base FPS cap (`TargetBaseFps`):**
  - Default is **`0`** (uncapped). If your GPU is pinned at 99% and ATW presentation stutters, try capping base FPS slightly below your average (e.g., `60`) to leave GPU headroom for the high-Hz presenter.

---

## Known Limitations & Disclaimers

- **Clouds & distant terrain stutter:** Volumetric clouds and distant ground/horizon geometry can stutter or shimmer during rapid camera or aircraft motion.
- **Mod compatibility:** Not tested with any mods other than the prerequisites explicitly listed above (`NuclearOptionDLSS` v0.6.4 and ReShade 6.9+ with full add-on support).
- **Unsigned binaries:** `reflex2warp.addon64`, `reflex2warp_input.exe`, and `NuclearOptionWarpBridge.dll` are unsigned community binaries and may trigger Windows Defender SmartScreen warnings. Verify file hashes against `SHA256SUMS.txt`.
- **Overlays (RTSS / MSI Afterburner / Discord):** Third-party overlays that intercept DirectComposition can force `reflex2warp` to fall back from own-presentation to in-band warping. Disable RTSS for `NuclearOption.exe` for best results.
- **Multiplayer / Anti-Cheat:** `reflex2warp.addon64` hooks D3D12, DXGI, NGX, and NvAPI, and `reflex2warp_input.exe` reads raw mouse input. While Nuclear Option currently uses `ModLoaderDetector` rather than kernel anti-cheat, use in online sessions at your own discretion and **never** reuse these binaries in games with anti-cheat.
- **Game updates:** Because `NuclearOptionWarpBridge` hooks internal Unity URP and Nuclear Option fields, major game updates may require a bridge update.

---

## Contributors, Credits & Licensing

Licensed under the **MIT License** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full license texts and notices.

### Contributors
- **projectaks1** — Project author, architecture direction, testing, and tuning
- **Google Gemini** — Co-development, Unity URP / D3D12 HLSL implementation, debugging, and documentation

### Upstream Credits & Special Thanks
- **JeanueOW** for [Reflex2Warp](https://github.com/JeanueOW/reflex2warp)
- **chasmlol** for [Warp Lab](https://github.com/chasmlol/reflex2-warp-lab) and [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)
- **Talon-One-Fighter-Squadron** for [Frame Generation for Nuclear Option (`NuclearOptionDLSS`)](https://github.com/Talon-One-Fighter-Squadron/nuclear-option-frame-generation)
- **Patrick Mours** ([ReShade](https://reshade.me/)), **Omar Cornut** ([Dear ImGui](https://github.com/ocornut/imgui)), **Tsuda Kageyu** ([MinHook](https://github.com/TsudaKageyu/minhook)), **xPoiler** ([Reshade-Asynchronous-Reprojection](https://github.com/xPoiler/Reshade-Asynchronous-Reprojection)), and the **BepInEx / HarmonyX** teams.
