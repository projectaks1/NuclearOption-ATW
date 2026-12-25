# reflex2warp

**NVIDIA Reflex 2 Frame Warp for DLSS games, as a ReShade add-on.**

English | [简体中文](README.zh-CN.md)

Reflex2Warp brings Frame Warp (NVIDIA's Latewarp runtime, the technology behind Reflex 2) to D3D12 games that use DLSS but never shipped with it. The add-on captures each game frame and can update the camera at your display's refresh rate. This can smooth out turning and movement even with the game capped at 30 fps, whether you play with a mouse, a gamepad or the keyboard. When the HUD can be told apart from the 3D image, the HUD stays in place while the world turns. It also works with DLSS Frame Generation, including Multi Frame Generation.

> [!IMPORTANT]
> **Experimental.** Testing so far covers **Monster Hunter Wilds: Ascendance Beta test**, **Onimusha: Way of the Sword**, **Vodka**, **Stellar Blade** and **Warhammer 40,000: Darktide**. The regular release of Monster Hunter Wilds remains untested. Please [report results from other games](https://github.com/JeanueOW/reflex2warp/issues).

> [!WARNING]
> **Single-player and offline games only.** The add-on hooks the game's NVIDIA libraries (NGX, Streamline, NvAPI). In online games with anti-cheat this can get your account banned.

## Features

- **Own presentation.** A click-through overlay updates the view independently of the game. By default it follows the display. You can also choose how often to submit a warp.
- **Works with DLSS Frame Generation.** Each generated picture gets a camera interpolated between the two game frames. The add-on uses the game's UI mask or HUD-less picture to keep the HUD in place. Tested with multipliers from 2x to 6x.
- **Mouse, gamepad and keyboard.** Between game frames the view follows the game's own camera, both rotation and position ("warp for movement"), so stick turns, walking and running are smoothed too.
- **Latency reduction slider.** Adjust how far the camera advances when Frame Generation is off.
- **HUD protection.** Reflex2Warp uses the game's HUD-less image when available, or copies the frame just before the HUD is drawn. It can pause the warp for large menus.
- **Automatic calibration.** When the game supplies camera matrices, the add-on can measure mouse sensitivity and read the field of view. It can also estimate the third-person pivot from scene depth.

## Requirements

- Windows 10 or 11 with an NVIDIA GeForce RTX GPU and a recent driver.
- [ReShade](https://reshade.me) 6.x **with full add-on support**, latest version (Reflex2Warp uses ReShade API 20).
- A D3D12 game with **DLSS Super Resolution on**, running in **borderless** or windowed mode. DLSS Frame Generation can stay on.
- `nvngx_latewarp.dll`, NVIDIA's Frame Warp runtime. **It is not included.** It ships with games that support Reflex 2 Frame Warp, such as THE FINALS; [Warp Lab's README](https://github.com/chasmlol/reflex2-warp-lab#1-get-the-reflex-2-files-from-the-finals) shows how to download just NVIDIA's files from your own Steam account. Tested with version 310.7.0.

The add-on prefers camera and projection matrices from Streamline or DLSS. In compatible Unreal Engine 4 games it can also read the rendered view from the game's shaders. If no camera is available, set the field of view and calibrate the mouse with F9. With Frame Generation off, DLSS depth can still help protect the character, and own presentation can estimate turns from background motion.

## Installation

**Upgrading from v0.7.1 or earlier?** Close the game and replace both `reflex2warp.addon64` and `reflex2warp_input.exe`. The mouse helper changed in v0.7.2. Keep your `Reflex2Warp.ini`.

1. Install ReShade **with full add-on support** for the game's executable and choose DirectX 12.
2. Download the latest `reflex2warp-v*.zip` from [Releases](https://github.com/JeanueOW/reflex2warp/releases) and extract `reflex2warp.addon64` and `reflex2warp_input.exe` next to the game's executable (where ReShade's `dxgi.dll` is).
3. Copy `nvngx_latewarp.dll` into the folder that holds the game's `nvngx_dlss.dll`, then **restart the game**. NGX looks for feature DLLs only when the game starts.
   - Not sure which folder? Start the game once with DLSS on and open the ReShade menu → **Add-ons** → **Reflex2Warp**: the *DLSS folder* line shows it.
   - Unreal Engine games usually keep it somewhere like `Engine\Plugins\...\DLSS\Binaries\ThirdParty\Win64`.
4. In the game, turn DLSS on and use borderless window mode. Frame Generation can stay on.

## Usage

| Key | Action |
|---|---|
| **F8** | Turn Frame Warp on or off |
| **F9** | Calibrate the sensitivity: press, turn exactly 360 degrees, press again (switches the sensitivity to manual) |
| **F10** | Write what the game does to screen-sized textures over the next two frames (draws, compute, barriers, copies, clears) to `ReShade.log`, to see how its HUD is drawn |
| **Home** | ReShade menu → **Add-ons** → **Reflex2Warp**: settings and status |

- **Turn the camera with the mouse a few times** after you enter the game. With camera data, Reflex2Warp measures the sensitivity, saves it and reuses it on the next launch. Check *Sensitivity* under *Status*. If it says *fallback value*, calibrate with F9.
- **Playing in third person?** Leave **Reduce character ghosting** on to protect the character during camera turns. To smooth walking, running and strafing as well, enable **Smooth background motion as you move** under **Third-person games**. These switches work independently.
- **Using DLSS Frame Generation?** We recommend **In the game's frames** for lower input latency. It felt more responsive in testing with **Monster Hunter Wilds: Ascendance Beta test**. The hint below **Presentation** turns from yellow to green when you select it. The add-on never switches modes automatically.
- **With Frame Generation**, both modes use automatic timing and hide **Latency reduction**. Leave **Use Reflex markers** on for mouse turns. The add-on limits large corrections to reduce mirrored edges. A quick turn can still outrun the visible scene, particularly at a low game frame rate.
- **Latency reduction** (without Frame Generation):
  - **Own presentation**: 0 % fills in motion between game frames. Higher values aim closer to the latest input and can stretch the edges and HUD area at low frame rates. Stick turns and movement follow the game's camera.
  - **In the game's frames**: 0 % turns each frame towards newer input by one game frame at most (up to 16.7 ms) and keeps the exposed edge within about 7 % of the screen's width. Games with several frames of latency would otherwise turn a fast pan by many degrees per frame, fill a wide strip at the edge with mirrored scenery and show near objects twice. Higher values follow the input further; 100 % follows it all the way, limited only by *Largest correction*.
- **Menus.** While a mouse cursor is visible, Reflex2Warp pauses and hides the overlay. For other menus, it checks *Largest HUD share of the screen* (default 40%). With Frame Generation off, a previously reliable HUD source can trigger a pause above this limit. With Frame Generation on, the game's own UI alpha mask must exceed the limit for three consecutive game frames to trigger a menu pause. Smaller menus and the image behind translucent panels can stay fixed together.
- **Frame Generation.** *Status* shows the game's frame rate and the rate including generated pictures. **Own presentation** also shows Warp submissions per second. The multiplier can come from a DLSS-G report matched to the game camera or from an estimate based on observed presents. With a fixed multiplier, aim for a game frame rate × multiplier that matches the refresh rate, for example 40 fps × 6 at 240 Hz (see [Limitations](#limitations)).
- While the ReShade menu is open its cursor is visible, so Reflex2Warp pauses and hides the overlay. **Advanced → Debug → Test turn** adds a fixed turn to every frame, even with the menu open, to check the warp and the HUD handling.
- The main panel includes presentation, latency, third-person settings and status. Settings are saved in `Reflex2Warp.ini` next to the add-on.

### Settings

| Setting | What it does |
|---|---|
| **Presentation** | **Own presentation** (default) updates the view at the display's refresh rate or a manual submission rate. **In the game's frames** warps each picture in place at most once, at the rate the game and Frame Generation supply pictures. |
| **Latency reduction** | Applies when Frame Generation is off. In the game's frames, 0% follows newer input for up to one game frame and 100% aims at the newest input. |
| **Third-person games → Reduce character ghosting** | On by default. Uses game depth and a third-person pivot to keep the character steady during turns and movement. A manual first-person weapon mask takes precedence. |
| **Third-person games → Smooth background motion as you move** | Off by default. Enable this to smooth the scenery while walking, running or strafing in third person. With it off, Frame Warp only follows camera turns in third person. |
| Advanced → Presentation → Warp submissions per second | 0 follows the display (default). Set 1–500 to request a manual rate in own presentation. On a 240 Hz display you can try 360 or 480. Higher rates use more GPU time. |
| … Tell the NVIDIA driver the presenter runs outside the game's frames | Marks the presenter queue as out of band so Reflex can distinguish its work from the game's frames. |
| … NVIDIA low-latency queue for the presenter | On by default. Calls NVIDIA's low-latency queue hint (`NvAPI_D3D12_SetCreateCommandQueueLowLatencyHint`, a reserved driver call made for DLSS Frame Generation queues) before the presenter's queue is created, so its GPU work gets in sooner when the game keeps the GPU busy. Changing it re-creates the queue. |
| … Frames queued ahead | Default 2 (1–3). 1 minimizes queueing. 2 or 3 gives a busy GPU more time. Each additional frame advances the target camera time by one submission interval. |
| Advanced → Camera → Measure the sensitivity from the game's camera | On by default. Turn it off to type the sensitivity in, or calibrate it with F9 (which turns this off). |
| … Use UE4 view matrices when the game supplies no camera | Experimental, on by default in standard packaged Unreal game folders. Turn it off to compare with the mouse and motion fallback. |
| … Between frames, follow the game's camera | On by default in both modes. Uses the game's camera for gamepad turns and movement. Turn this off to follow only mouse turns around the estimated orbit pivot. |
| … and its movement (warp for movement) | On by default. Enables movement in first person. In third person, also enable **Smooth background motion as you move** on the main panel. Turning this off disables movement in both views. |
| … Field of view from the game | Uses the game's projection from Streamline, DLSS or a matched UE4 view. Otherwise the manual value applies (default 90° horizontal). |
| … Largest correction | Maximum angle per picture. With Frame Generation, field of view and available depth can lower this limit. |
| … Use the game's depth / Third-person pivot | **Auto (camera or scene depth)** estimates the orbit distance for character protection. Without camera matrices, the distance is relative and can change with the projection. |
| … Use Reflex markers for the frame's mouse position | Estimates the input used by the game from Reflex markers. With Frame Generation and a matching Streamline camera, a missing marker falls back to the mouse sample taken with that camera. |
| Advanced → HUD and weapon → Keep the HUD in place | Enables HUD separation. Leave both *HUD-less picture from Streamline or DLSS-G* and *Copy the picture before the HUD is drawn* on to detect UI draws before frame interpolation. |
| … HUD colour difference / HUD border / Largest HUD share of the screen | Adjust the colour threshold, border width in pixels and maximum HUD area. Without Frame Generation, a large difference can pause warp for a menu if the source worked before. Otherwise the whole picture can move. With Frame Generation, the GPU checks each difference mask before use. |
| … Keep the first-person weapon in place | Marks near pixels (weapon, hands) as not warped, using the DLSS depth. Off by default; needs *Weapon depth* tuned per game. |
| … Pause while … | When Frame Warp pauses by itself: while a mouse cursor is visible, in frames without DLSS. |
| Advanced → Frame generation and artefacts → Warp with DLSS Frame Generation on | On by default. Interpolates the camera for generated pictures. Turn this off to pause Frame Warp while Frame Generation runs. |
| … Clean warp (experimental) | **Auto** (default) tries to reduce dotted edges on small turns when the target view is already in the input history. **Prefer for small turns** also allows live or predicted views, which can increase input latency. **Off** keeps updating the view until the GPU runs the warp. |
| … Edge blur | Default 1.0 (0 off, up to 2). Fills exposed borders from a narrow strip of nearby scenery, avoiding detected HUD and protected foreground pixels. Large turns can still stretch detail. |
| … First-person near exclusion | Default 0.75 game units (usually metres; 0 off). First-person cameras only: what is nearer, such as hands and weapon, is not warped. |
| Advanced → Debug → Show | Shows HUD coverage in magenta or the character or weapon mask in green. Close the ReShade menu to see the overlay. |

`Reflex2Warp.ini` also has `PresentMode` (1 own presentation, 0 in the game's frames), `PresentFpsCap` (0 follows the display, 1–500 in the panel), `PresentLowLatencyQueue`, `PresentQueuedFrames` (1–3), `LatencyReduction` (0–1), `FollowGameCamera`, `WarpMovement` (1/0), `WarpMovementThirdPerson` (1/0), `ProtectCharacter` (1/0, default 1), `FrameGenerationSupport` (1/0), `EdgeBlur` (0–2), `NearExclusion`, `SensitivityAuto` and `TraceKey` (default 121 = F10).

### Reading Warp and camera status

**Warp** counts successful submissions per second. If opening ReShade pauses the overlay, **Last active Warp** keeps the last reading. **Distinct pictures used** counts new source pictures. **Refresh** shows the display rate. The GPU and Windows compositor can limit throughput or skip updates before scanout. Submitting 480 times per second to a 240 Hz display does not change the display rate or generate new animation frames.

**UE4 view matrices** means the add-on found a matching camera in the game's D3D12 view constants. It checks the projection, render size and temporal jitter when available, then pairs the pose with DLSS depth in either presentation mode. Streamline may still show *no current camera constants*. Check **UE4 view** under **Status** for the count of matched DLSS frames and reasons for misses. A custom shader layout, GPU-only constants or competing views can prevent a match. The detector targets UE4 perspective views with reversed depth.

With Frame Generation off, in **Own presentation** at 0% **Latency reduction**, every refresh of a UE4 picture aims along one timeline. DLSS timestamps can vary by a few milliseconds, so at 30 fps on a 240 Hz display a picture stays for 7, 8 or 9 refreshes. A picture's first refresh can therefore show a view slightly before its own camera. This avoids a repeated or doubled step when the next picture appears. Timestamps more than 4 ms (or a quarter of a frame) off a steady pace are used as measured.

**DLSS relative depth (no camera matrices)** means that the add-on found matching depth from DLSS Super Resolution without a camera pose. With Frame Generation off, use automatic pivot detection and **Reduce character ghosting** in either mode. **Last character mask  depth only** confirms a mask was used. A cut or a brief loss of depth can leave a picture unwarped.

In **Own presentation**, keep **Between frames, follow the game's camera** on and start with **Latency reduction** at **0%**. Under **DLSS background in the last active second**, compare the pictures sampled with those used for turn estimates. The add-on checks whether distant objects on both sides agree. Moving scenery and abrupt turns can still cause errors. This estimates rotation only. If the estimate is unavailable, or in **In the game's frames**, this fallback uses the mouse. Camera matrices take priority when available.

**Direct DLSS** appears when the add-on receives camera matrices directly from DLSS. It pairs the camera and depth from the same evaluation. Missing cameras and changes of shot can interrupt correction. Without depth, the add-on limits rotation and skips translation.

With **Reduce character ghosting** and automatic pivot estimation enabled, the add-on can estimate the orbit distance from a central foreground silhouette over several frames when the camera position alone is inconclusive. **Status** shows **from scene depth** while this estimate is in use. If a few samples miss the subject, the add-on keeps the confirmed distance and rebuilds the mask from each new picture's depth. If the matching depth is missing altogether during this time, the picture stays unwarped to avoid pulling the subject along with the background. A camera cut resets the estimate.

Check the green mask under **Advanced → Debug → Show** to see which pixels are protected. Occlusion or a background at a similar depth can hide the subject, and nearby objects can be included. The `automatic foreground` entry in the ReShade log counts pictures with a mask, a held distance or missing depth, and reports interruptions in protection. A mask can still miss part of the subject.

With Frame Generation off and **Latency reduction** at **0%** in **Own presentation**, a third-person mask allows more horizontal correction during a measured or steady pan. Fast turns may show more mirrored scenery at the sides of the screen.

With Frame Generation off, in **Own presentation** at **0%**, the first submission shows the original view. **Turn changes** counts extra submissions where the estimated rotation at the centre of a distant image changed by at least 0.25 pixels. In **In the game's frames**, the count measures corrections of that size at submission. A late update may still refine them. **Peak turn** estimates the largest rotation in the last active second. These numbers measure camera motion only.

### Checking Clean warp

`CleanWarp` in `Reflex2Warp.ini` accepts 0 (Off), 1 (Auto) or 2 (Prefer for small turns). The default applies to existing settings files too.

Under **Status**, **Clean warp** shows how often the add-on used fixed cameras during the last active second. Hover over the reason below it for the full breakdown. **0% is normal** with **In the game's frames** and Frame Generation off in Auto. That combination keeps updating the view until the GPU runs the warp, within the frame's limit (see **Latency reduction**). In **Own presentation**, Auto also keeps updating the view when the next refresh is due or recent GPU waits exceed the time left.

Large turns, visible parallax or missing character protection during an orbit can also keep late updates active. Auto keeps the same matrix buffer path for direct DLSS cameras with depth to avoid a jump when the rendering path changes. If the runtime rejects fixed cameras, subsequent frames use the matrix buffer until the feature is recreated.

## How it works

In short:

1. Reflex2Warp hooks the game's NGX (`_nvngx.dll`) and creates Latewarp (NGX feature 15) inside the game's own NGX context, on the same D3D12 device. It never initialises NGX itself, which is why `nvngx_latewarp.dll` has to sit next to `nvngx_dlss.dll`.
2. At every game `Present` it captures the finished or HUD-less image, the HUD layer, the optional character or weapon mask, the depth and the camera from Streamline or DLSS. With DLSS Frame Generation, the pictures between two Reflex present markers form one group. Each generated picture gets a camera part of the way between the previous game frame and the current one.
3. A presenter thread with its own high-priority D3D12 queue runs Latewarp at the selected submission rate. It picks the newest finished frame or, with Frame Generation, each picture in turn. A transparent, click-through DirectComposition window displays the result over the game.
4. Without Frame Generation the presenter interpolates between game cameras when available. *Latency reduction* moves it towards the newest mouse input, which `reflex2warp_input.exe` reads with Raw Input. The add-on starts the helper through KernelBase's `CreateProcessW`, past the hooks that overlays such as Steam's use to load themselves into the game's child processes.

With Frame Generation, the add-on estimates the camera of each generated picture between two real frames. When following a matching Streamline camera, it uses the real frame at the end of the group as the reference for mouse movement. It saves the counts and timestamp together, estimates how far the camera has already turned, then applies newer input. Reflex markers approximate when the game read the mouse. If a marker is missing, the add-on takes a sample when the camera arrives. Without a reliable pair, it can follow the game's measured turn. Mouse-only mode interpolates the reference counts.

**In the game's frames** compensates for pictures submitted closer together than their estimated display intervals. It samples input again just before the GPU runs an eligible mouse warp. If that update is unavailable, the submitted view remains valid. **Own presentation** samples just before submitting each refresh. In either mode, the warp and the edge fill use the same view.

The add-on limits correction by field of view, depth and *Largest correction*. Small mouse turns stay within that budget. On fast reversals, the net turn sets the direction and the distance travelled in both directions limits the correction. Fast pans can still lag behind the mouse when a larger turn would expose too much of the screen edge.

In `ReShade.log`, `FG mouse` counts updates at GPU arrival, how many changed the submitted angle, fallbacks to the submitted view and mouse refreshes in Own presentation. These counts cannot measure input-to-display latency.

To tell a mouse turn from a menu, Reflex2Warp compares the horizontal and vertical input histories separately with the camera's turns. It allows a short delay between the input and the response. Turning left and back to the starting point still counts as motion. On the Streamline path, automatic sensitivity uses matching samples and skips stretches with large reversals.

With Dynamic Multi Frame Generation, the number of pictures can change from one game frame to the next. When DLSS-G provides a generated picture index, count and camera transform, Reflex2Warp uses the count only if the transform identifies a unique recent Streamline camera and the present marker identifies the same frame. It keeps that count fixed for the group. Missing or ambiguous reports leave the marker-based estimate in use.

When the game tags no depth for Streamline, Reflex2Warp matches DLSS Super Resolution depth to each group using the game's present markers. If the GPU is still writing this group's depth, generated pictures can briefly reuse the previous group's depth and character mask. This requires consecutive frames, continuous camera motion and data no older than 100 ms. The original game picture never borrows that pair.

When a game provides depth, motion vectors or a HUD-less image only while tagging them in Streamline, the add-on saves available copies by frame number for the group. It skips correction when the game cameras are discontinuous or the depth needed for character protection has gone stale.

Some games send depth and HUD-less images without frame numbers. If those tags remain valid until presentation and immediately precede a numbered camera on the same thread and viewport, Reflex2Warp can match them to that camera. It reads them on the first picture of the matching group and uses its own copies for the rest. Explicit frame numbers take priority.

With Frame Generation, both presentation modes prefer the game's UI alpha mask. If Streamline supplies no HUD-less tag, the add-on can capture a full-size HUD-less scene and UI alpha directly from DLSS-G. **Status** shows *DLSS-G UI alpha* when this works. A short gap in this source can leave a picture unwarped to keep the HUD still.

In SDR, both presentation modes use the opacity of each DLSS-G UI pixel. The add-on measures the UI colour from the pictures with and without the HUD in the same DLSS-G call. This lets the scene move behind translucent panels without relying on the colour of a separate UI texture. Nearly opaque letters stay fixed, and **HUD border** does not expand this layer. If the picture with the HUD is unavailable or incompatible, the add-on estimates the colour from the current picture and the HUD-less scene. Fast motion can make this estimate less accurate. HDR and difference masks keep their existing coverage rules.

In `ReShade.log`, `FG UI inputs:` counts SDR pictures that had a matching colour reference (`paired with backbuffer`) or used the opacity fallback (`alpha only`). If presentation stalls, look for `Latewarp NGX EvaluateFeature:` to identify calls that took at least 20 ms and the presentation mode in use. This measures CPU time spent in the call, including any wait for other add-ons.

When a game briefly tags a HUD-less scene and then draws the UI over a copy, the add-on compares the two pictures before interpolation. **Status** shows *paired before interpolation* when it identifies this sequence. Otherwise it can estimate the original picture from the timing of the group. Generated pictures share the mask and keep their own UI colours.

If the difference covers too much of the screen, a recent valid mask can bridge a missed update. New or moving UI may briefly lag behind. In **Own presentation**, if both masks fail or a normally available HUD source briefly drops out, the presenter shows the current picture without moving it on repeat refreshes. Background motion can briefly look less smooth. Games that supply no HUD-less scene can still warp the whole picture.

**In the game's frames** updates the back buffer directly. Without Frame Generation, the Streamline path follows mouse input or the game's camera for stick turns, by one game frame (up to 16.7 ms) past the frame's own input at 0 % **Latency reduction**, and further at higher values. Direct DLSS camera timestamps come from rendering. The add-on follows the measured turn for up to 16 ms from the picture's timestamp and uses matching mouse input to refine the prediction. A generated picture stays as drawn when the game cameras around it are uncertain.

Both modes can supply a matrix buffer to Latewarp. **Clean warp** instead supplies both cameras when recording a small correction. It requires a turn below 1.9° and low estimated parallax, including eye movement around a third-person character. These are add-on heuristics based on synthetic tests with Latewarp 310.7.0. The runtime chooses how to render each warp. Other versions may behave differently.

The details are in the commented source: [src/warp.cpp](src/warp.cpp) (capture, presenter and camera targets), [src/hud_capture.cpp](src/hud_capture.cpp) (how the HUD-less image is found), [src/hooks.cpp](src/hooks.cpp) (NGX, Streamline and Reflex hooks) and [src/overlay.cpp](src/overlay.cpp) (the presentation window).

## Limitations

- Both modes correct the **camera**. Objects and animations still update at the rate the game and Frame Generation supply pictures. The edges of near objects can show filled-in gaps while you move.
- A third-person character moves with the camera. Applying the camera's translation to the character as static scenery can cause sliding and ghosting, especially when running sideways. **Reduce character ghosting** estimates the silhouette from the orbit distance, depth and matching motion vectors when available. Turn the camera a few times for the automatic pivot estimate. Depth alone can also hold nearby objects in place, and fine or obscured details may be missed. Protection does not generate new animation frames.
- Gamepad turns and movement depend on the camera poses the game supplies. The add-on can extrapolate by at most one game frame (up to 50 ms). It does not read the sticks directly.
- At the default submission rate with DLSS Frame Generation, the overlay shows each of its pictures for whole refreshes. When the game's frame rate × the multiplier is below the refresh rate, pictures stay on screen for one or two refreshes in turn (30 fps × 6 = 180 pictures a second at 240 Hz), so animation, such as a third-person character, looks less even than with Frame Generation alone on a variable-refresh display. Cap the game so that the product matches the refresh rate (40 fps × 6 at 240 Hz), or set the display to that refresh rate.
- D3D12 only, and DLSS must be on.
- Own presentation draws in a window on top of the game, so it may not work in exclusive fullscreen. Use borderless window mode.
- When the game is uncapped and keeps the GPU fully busy, the presenter competes with it for the GPU and can miss its target. The *late frames* percentage rises and motion can stutter. Reflex2Warp asks for the highest queue priority it can get, uses NVIDIA's low-latency queue hint and queues frames ahead, but the Windows GPU scheduler does not guarantee that the presenter gets in at once. If it still falls behind, set *Frames queued ahead* to 3 or run the game as administrator ("global realtime" GPU priority). The most reliable fix is to leave the GPU some headroom, for example with a frame-rate cap. The presenter runs Latewarp once per submission, which costs GPU time and lowers an uncapped game's frame rate a little (roughly *takes* on the *presenter GPU work* line × submissions per second).
- HUD detection is not perfect: in some games the HUD turns with the image, or the image behind translucent panels does not. Check with **Advanced → Debug → Show**, or press F10 and read the log.
- The weapon mask is a simple depth threshold that needs tuning per game.

## Tested games

| Game | Notes |
|---|---|
| Monster Hunter Wilds: Ascendance Beta test | RE Engine. The HUD-less picture is copied just before the game draws its HUD. Borderless window, `nvngx_latewarp.dll` 310.7.0. Tested with DLSS Frame Generation off and on (2x up to 6x). Not tested in the regular release of Monster Hunter Wilds. |
| Onimusha: Way of the Sword | RE Engine, with REFramework installed: REFramework lists the game's DLLs in its `_storage_` copies, and since v0.4.1 Reflex2Warp finds its mouse helper and settings next to its real file. The HUD-less picture is copied just before the game draws its HUD. HDR output (RenoDX) works, `nvngx_latewarp.dll` 310.7.0. |
| Vodka | Tested both presentation modes with DLSS Frame Generation off and on, including 6x Multi Frame Generation. |
| Stellar Blade | The UE4 camera was detected even when Streamline supplied no camera constants. Check **Status** for **UE4 view matrices**. With the DLSS 5 add-on and Frame Generation both active, watch for HUD colour shifts during turns and stutter in **Own presentation**. |
| Warhammer 40,000: Darktide | With DLSS Frame Generation off, Frame Warp smoothed gamepad turns. Keep **Advanced → Camera → Between frames, follow the game's camera** enabled. The v0.7.3 fix for skipped warps with Frame Generation on still needs in-game confirmation. |

Tried it in another game? Please [open an issue](https://github.com/JeanueOW/reflex2warp/issues) with the results, even if it did not work.

## Troubleshooting

| The panel shows | Meaning |
|---|---|
| `creating Frame Warp failed: 0xBAD00004 feature not found` | NGX cannot find `nvngx_latewarp.dll`. Put it in the folder shown on the *DLSS folder* line and restart the game. |
| `waiting for the game's first DLSS frame` | DLSS has not run yet. Make sure DLSS is on; *NGX hooked* should say yes. |
| `DLSS Frame Generation is on: Frame Warp pauses` | *Warp with DLSS Frame Generation on* is off under **Advanced → Frame generation and artefacts**. Turn it on, or turn Frame Generation off. |
| `DLSS Frame Generation: waiting for stable frame markers` | Frame Generation is on, but its presents cannot be grouped by the game's Reflex markers yet. This usually settles within a few seconds; if it stays, please open an issue with the `frame generation:` lines from `ReShade.log`. |
| `Last second` and `Last active second` | In the game's frames, the panel reports the share of pictures warped and the share with HUD separation. **Status** shows how many groups matched the camera. Check `FG timing:` and `FG UI inputs:` in `ReShade.log` for skipped pictures and missing UI data. |
| `Frames warped` | Both modes count each picture submitted with a valid warp view once, including generated pictures. Repeated refreshes do not add to the total. The count survives pauses and mode switches. If the panel pauses capture, close it, turn the camera, then reopen it to compare. With Frame Generation, check `FG depth:` and `FG timing:` in `ReShade.log` if the count stays flat. |
| `HUD: waiting for a mask` | **Own presentation** is keeping the current picture still while HUD data is missing. If this persists, check that both HUD sources are enabled under **Advanced → HUD and weapon** and look for `FG HUD:` in `ReShade.log`. |
| `mouse helper ... is not running` | **Mouse helper** under **Status** shows the launch error or exit code; search `ReShade.log` for `mouse helper` to see which folders were searched. Keep `reflex2warp_input.exe` next to the add-on, and check that security software did not block it. With REFramework (RE Engine games), Windows lists the game's DLLs in its `_storage_` copies; Reflex2Warp looks next to the add-on's real file, so keep both files in the game's folder. Once the status says `running (Raw Input)`, *Motion events* should rise as you move the mouse. If it says `exited (code 0x…)`, please open an issue with the `mouse helper` lines from `ReShade.log`. |
| `finding the native command list behind ReShade's proxy failed` | Wrong ReShade version. Install the latest ReShade with full add-on support. |
| `RTSS: Windows composition` | **Own presentation** detected RivaTuner Statistics Server (RTSS) and is using the Windows 11 compositor to avoid a conflict between the two presentation queues. The warped picture can cover the RTSS on-screen display. Choose **In the game's frames** if you need to see it. |
| `RTSS detected. Windows composition is unavailable.` | The system or driver could not present this way. Reflex2Warp temporarily uses **In the game's frames** and keeps your saved preference. Select **In the game's frames** and then **Own presentation** to retry. Look for `RTSS compatibility` in `ReShade.log` for the reason. |
| `Own presentation: not shown (...)` | The reason is in the parentheses. Messages like `the overlay cannot present the ... colour space` mean the overlay could not be created; switch *Presentation* to *In the game's frames* meanwhile. |
| *Distinct pictures used* is yellow | The overlay picks up fewer pictures than expected. Compare it with the lower of the source picture rate (including Frame Generation) and the Warp submission rate. If it stays far below that, please include *Status* and the `own presentation:` lines from `ReShade.log` in an issue. |
| `last warp followed the mouse` while using a gamepad | Check that **Between frames, follow the game's camera** is enabled and that the mouse is still. Check `camera:` in the `capture:` lines of the log for a matching Streamline camera. |

More is in `ReShade.log` in the game folder: search for `Reflex2Warp:`. Overlay creation, the Streamline tags the game sends, the HUD source and the F10 traces are all logged there.

When you report a problem, please include the game, your GPU, driver and ReShade versions, the panel's *Status* section and the `Reflex2Warp:` lines from `ReShade.log`.

## Building from source

You need Visual Studio 2022 or its Build Tools with **Desktop development with C++** and **C++ CMake tools for Windows**, plus Git.

```bat
git clone https://github.com/JeanueOW/reflex2warp.git
cd reflex2warp
build.bat
```

The first build fetches MinHook and the NGX SDK headers (from NVIDIA's public Streamline repository) into `deps\`. The add-on and the mouse helper land in `bin\`; `build.bat <folder>` puts them in another folder, such as the game's. `build.bat --check` also builds and runs the developer checks in `tools\` (they need a D3D12 GPU).

| Folder | Contents |
|---|---|
| `src/` | The add-on |
| `input_helper/` | `reflex2warp_input.exe`, the Raw Input mouse helper |
| `third_party/` | ReShade add-on API and Dear ImGui headers |
| `tools/` | Developer checks: `check_shaders.cpp` compiles the add-on's shaders and creates its root signatures and pipeline states on the local GPU; `check_frame_generation.cpp` checks how Frame Generation's presents are grouped and the order the presenter shows them in; `check_composite.cpp` runs the capture and composition passes on synthetic D3D12 textures |

## Credits

- [MFG Unlock 1.13.0](https://github.com/mavismmg/MFGAdaUnlock-RenoDx/releases/tag/1.13.0) by mavismmg for the ideas of checking mouse response per axis at different delays and matching DLSS-G picture counts to Streamline camera transforms.
- [tomk134](https://github.com/tomk134) for the public Reflex 2 Frame Warp notes on fixed camera matrices, mirrored borders and third-person orbit artefacts.
- [Warp Lab](https://github.com/chasmlol/reflex2-warp-lab) by chasmlol: the Latewarp integration and the findings on how the runtime works.
- [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade) by chasmlol inspired the real-frame mouse reference, timing for grouped pictures, GPU-synchronised input update, HUD composition, first-person near mask and edge fill. Reflex2Warp uses a separate Raw Input helper and does not modify the game's rendering camera.
- [Reshade-Asynchronous-Reprojection](https://github.com/xPoiler/Reshade-Asynchronous-Reprojection) by xPoiler: the ideas for capturing a HUD-less image and presenting from an overlay (ideas only, no code).
- [ReShade](https://github.com/crosire/reshade) by crosire, [Dear ImGui](https://github.com/ocornut/imgui) and [MinHook](https://github.com/TsudaKageyu/minhook).

## License

[MIT](LICENSE). Third-party code keeps its own licence; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). No NVIDIA runtime files are included in this repository or its releases.

Reflex2Warp is not affiliated with or endorsed by NVIDIA or Capcom. NVIDIA, GeForce RTX, DLSS and Reflex are trademarks of NVIDIA Corporation.
