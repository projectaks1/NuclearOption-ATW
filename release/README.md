# Nuclear Option Async Timewarp (ATW) — v0.10.2

6-DoF cockpit Asynchronous Timewarp (ATW) for **Nuclear Option** on DirectX 12, delivering smooth, stutter-free high-refresh-rate cockpit camera rotation, Free Look, head tracking, and flight motion on **all DirectX 12 GPUs (NVIDIA, AMD, and Intel)** even when the simulation is CPU-bound.

---

## Why It Works

In heavy missions and full multiplayer servers, Nuclear Option is CPU-bound, which means FPS drops even when the GPU has headroom.

**Asynchronous Timewarp (ATW)** decouples what is shown on screen from the game's base render rate. A dedicated GPU compositor takes the latest rendered frame alongside its depth buffer and live aircraft/camera motion, then reprojects new frames at your monitor's refresh rate between simulation ticks.

### Features

- **Available on All DirectX 12 GPUs:** Works on NVIDIA (GTX 900+ and RTX), AMD Radeon, and Intel Arc GPUs using an owned HLSL 6-DoF warper — no NVIDIA Reflex 2, DLSS, or ReShade required.
- **Smooth, Stutter-Free High Refresh Rate:** Keeps cockpit Free Look and flight motion locked to your monitor's refresh rate even in heavy multiplayer servers where base FPS drops to 40–60, smoothing out uneven simulation frame times.
- **Lower Latency Than Frame Generation:** Traditional Frame Generation (DLSS FG / FSR FG) delays real frames to interpolate between them, adding input lag. ATW extrapolates forward using real-time raw mouse input and camera rotation before display, reducing perceived latency instead of adding to it.
- **In-Game Settings & Health Check (`F9`):** Adjust refresh-rate pacing, mouse look sensitivity, the live FPS status indicator, and diagnostic logs directly inside Nuclear Option.

### What's New in v0.10.2

- **No External Dependencies:** Removed dependencies on NVIDIA Reflex 2 / Latewarp (`nvngx_latewarp.dll`), `NuclearOptionDLSS`, and ReShade. Only BepInEx 5 is required.
- **All GPU Vendors Supported:** Replaced NVIDIA Latewarp with a vendor-agnostic O(1) HLSL 6-DoF depth warper that runs on NVIDIA, AMD, and Intel DirectX 12 GPUs.
- **Single-Folder Install (1-Click NOMM Compatible):** All files now live inside `BepInEx\plugins\NuclearOptionWarpBridge\` with nothing placed in the game root.
- **Faster & Cleaner Reprojection:** Lower GPU warp frametime cost than Latewarp, cleaner disocclusion inpainting without white edge borders, and higher base FPS without DLSS/Streamline overhead.

<details>
<summary><strong>Under the Hood: How It Handles Nuclear Option's Cockpit</strong></summary>

- **4-Layer Cockpit Compositor:** Separates and reprojects the outside world (6-DoF + depth), your own aircraft cockpit and nose HUD (3-DoF head-relative), world-locked flight HUD and target markers (3-DoF world-relative), and static visor/corner UI (0-DoF locked) — preventing HUD shear over canopy bars and airframe ghosting.
- **3D Depth-Reprojected Cockpit Cache:** Reprojects cached cockpit snapshots from each frame's head-lean offset so fast Free Look pans fill uncovered cockpit borders cleanly.
- **Cockpit-Only Activation (Fail-Closed):** Activates only inside live aircraft cockpits and hands presentation back to the game in menus, hangars, spectator views, and external cameras.
- **Resolution & Refresh-Rate Agnostic:** Adapts automatically to 1080p, 1440p, 16:10, 4K, ultrawide, and your display's native refresh rate.

</details>

---

## Requirements

| Requirement | Details |
| :--- | :--- |
| **OS** | Windows 10 or Windows 11 (64-bit) |
| **GPU** | Any **DirectX 12 (Feature Level 12_0)** GPU — **NVIDIA** (GTX 900+ / RTX), **AMD Radeon** (RX 400+ / RDNA), or **Intel** (Arc / Iris Xe) |
| **VRAM** | 8 GB or more recommended (~400–600 MB overhead for 4-layer capture buffers) |
| **Graphics API** | **DirectX 12** (`Play Nuclear Option (DirectX 12)` in Steam, or `-force-d3d12`) |
| **Window Mode** | **Borderless Windowed** (exclusive fullscreen disables DirectComposition presentation) |
| **Mod Loader** | **BepInEx 5** (installed automatically by NOMM) |
| **Game Version** | Tested on Nuclear Option `0.35.4` (Unity `6000.3.28f1` URP) |

---

## Tested On

| Component | Test System |
| :--- | :--- |
| **OS** | Windows 11 (64-bit) |
| **CPU** | AMD Ryzen AI 9 HX 370 |
| **GPU** | NVIDIA GeForce RTX 4070 Mobile (90W TGP) |
| **RAM** | 32 GB LPDDR5X @ 7500 MT/s |
| **Game Version** | Nuclear Option `0.35.4` (DX12, Borderless Windowed) |

---

## Installation

### Option 1: NOMM (Nuclear Option Mod Manager)

1. Install this mod through **[NOMM](https://github.com/Combat787/NOMM)** — no extra downloads or file moves required.
2. In Steam, right-click **Nuclear Option → Properties → General** and select **Play Nuclear Option (DirectX 12)** (or add `-force-d3d12`).
3. In-game, set **Settings → Graphics → Display Mode** to **Borderless Windowed**.

### Option 2: Manual Install

1. Install **BepInEx 5** (x64) into your Nuclear Option game folder if not already installed.
2. Extract the release archive into your Nuclear Option game folder so the files sit in:
   ```text
   <Nuclear Option>\BepInEx\plugins\NuclearOptionWarpBridge\
   ├── NuclearOptionWarpBridge.dll
   ├── NoAtwNative.dll
   └── reflex2warp_input.exe
   ```
3. Set Steam Launch Options to **Play Nuclear Option (DirectX 12)** (or `-force-d3d12`) and set **Display Mode** to **Borderless Windowed** in-game.

---

## Hotkeys & Configuration

| Hotkey | Action |
| :--- | :--- |
| **F9** | Open / close the ATW settings and status menu |
| **F7** | Toggle Asynchronous Timewarp on / off |

### Configuration Options

Settings can be adjusted in the `F9` menu or directly in their config files:

- **Target Reprojection Rate (`Reflex2Warp.ini` → `PresentFpsCap`):** Default `0` (matches monitor refresh rate). On 240 Hz monitors, setting `120` uses half the overlay GPU cost with an even 1/2 refresh cadence.
- **Base Game FPS Cap (`BepInEx\config\com.nuclearoption.warpbridge.cfg` → `TargetBaseFps`):** Default `0` (uncapped). If your GPU stays at 99% and ATW stutters, cap base FPS slightly below your average (e.g., `60`) to leave GPU headroom.
- **Mouse Sensitivity Scaling (`ViewSensitivityScale`):** Default `1.0`. Useful for high-DPI mice that need finer Free Look scaling synced to ATW.
- **Logs (`ATW_Logs`):** Use **Open Logs Folder** in the `F9` menu to collect `BepInEx_LogOutput.log`, `NoAtwNative.log`, `Reflex2Warp.ini`, `NuclearOptionWarpBridge.cfg`, and `ATW_Diagnostic_Summary.txt`.

---

## Known Limitations

- **Not tested with other mods:** Compatibility with other Nuclear Option mods is untested.
- **Distant terrain & clouds:** Volumetric clouds and distant terrain/horizon geometry can stutter or shimmer during rapid camera or aircraft motion.
- **Controller not currently supported:** Free Look reprojection has only been tested with mouse input and does not currently work on controller.
- **Game updates:** Because `NuclearOptionWarpBridge` hooks internal Unity URP and Nuclear Option fields, game updates may break the mod until updated.
- **Overlays (RTSS / MSI Afterburner):** Overlays that intercept DirectComposition can force fallback to in-band warping. Disable RTSS for `NuclearOption.exe`.
- **Unsigned binaries:** `NoAtwNative.dll`, `reflex2warp_input.exe`, and `NuclearOptionWarpBridge.dll` are unsigned and may trigger Windows Defender SmartScreen warnings. Verify hashes against `SHA256SUMS.txt`.

---

## Contributors, Credits & Licensing

Licensed under the **MIT License** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full license texts and notices.

### Contributors
- **projectaks1** — Project author, architecture direction, testing, and tuning
- **Google Gemini** — Co-development, Unity URP / D3D12 HLSL implementation, debugging, and documentation

### Upstream Credits & Special Thanks
- **JeanueOW** for [Reflex2Warp](https://github.com/JeanueOW/reflex2warp)
- **chasmlol** for [Warp Lab](https://github.com/chasmlol/reflex2-warp-lab) and [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)
- **Tsuda Kageyu** ([MinHook](https://github.com/TsudaKageyu/minhook)), **xPoiler** ([Reshade-Asynchronous-Reprojection](https://github.com/xPoiler/Reshade-Asynchronous-Reprojection)), and the **BepInEx / HarmonyX** teams.
