#pragma once
// User settings, stored in Reflex2Warp.ini next to the add-on (read from the game's ReShade.ini [Reflex2Warp]
// when that file does not exist yet, as earlier versions saved them there).

#include <cstdint>
#include <string>

namespace r2w {

struct Settings {
    bool enabled = true;
    int toggle_key = 0x76;     // VK_F7: Frame Warp on/off (avoids F8 command mode conflict)
    int calibrate_key = 0x7A;  // VK_F11: start / finish the 360 degree turn calibration
    int trace_key = 0x79;      // VK_F10: write one frame's drawing steps to ReShade.log (HUD diagnostics)

    // How warped frames are shown.
    int present_mode = 1;      // 1: own presentation in an overlay; 0: in the game's frames
    int present_fps_cap = 0;   // 0: display refresh; positive: manual submissions per second, even above refresh
    // Own presentation: 0 = the camera moves smoothly between the game's frames with the game's own delay (small
    // warps); 1 = aimed at the newest mouse position (Reflex 2 style lowest latency, larger warps at low frame rates).
    float latency_reduction = 0.0f;
    bool out_of_band_queue = true;  // tell NVIDIA's driver the presenter's queue runs outside the game's frames
    // Own presentation: create the presenter's queue after NVIDIA's low-latency queue hint (a driver call made for
    // DLSS Frame Generation's queues), so that its short frames get through while the game keeps the GPU busy.
    bool present_low_latency_queue = true;
    // Own presentation: frames handed to the GPU ahead of the display (1-3). More absorb the GPU getting to the
    // presenter late while the game keeps it busy. The prediction step follows the submission interval.
    int present_queued_frames = 2;
    // Both presentation modes: while the mouse rests, turns follow the game's own camera
    // (Streamline constants): a gamepad, keys, or the game turning the camera itself.
    bool follow_game_camera = true;
    bool ue4_camera = true; // UE4 view uniforms only when there is no native camera
    // ...its position too (warp for movement). Off: turning only, a third-person camera orbiting the estimated pivot.
    bool warp_movement = true;
    // ...a third-person camera's position as well. Off: a third-person camera only turns around its character between
    // the game's pictures. The character moves with the camera, and a warp for the camera's movement would treat it as
    // scenery: it would slide back between pictures and jump forward with each new one.
    bool warp_movement_third_person = false;
    // Protect the character during turns as well as movement, when a third-person pivot and depth are available.
    bool protect_character = true;

    // Camera model: how far the game's camera turns per raw mouse count.
    bool sens_auto = true;      // measured from the game's camera (Streamline constants); the values below are then
                                // the last measurement, kept for the next start
    float sens_yaw = 0.022f;    // degrees per count
    float sens_pitch = 0.022f;  // degrees per count
    bool invert_y = false;
    bool auto_fov = true;  // use the game's projection when it sends Streamline constants
    float fov = 90.0f;     // degrees
    bool fov_horizontal = true;
    float max_angle = 20.0f;  // degrees; larger predicted turns are clamped

    // Depth and third-person cameras (need the game's Streamline camera constants).
    bool use_depth = true;        // warp with the game's depth (parallax), not as if everything were far away
    int pivot_mode = 0;           // 0: estimated from the game's camera; 1: off (first person, turn around the camera); 2: manual
    float pivot_distance = 3.0f;  // manual: the camera turns around a point this far in front of it (game units)

    // Which mouse position the finished frame was rendered with.
    bool use_markers = true;  // NVIDIA Reflex latency markers (simulation start / input sample), when the game sends them
    int presents_ago = 1;     // without markers: the frame read its input this many presents ago

    // When not to warp.
    bool skip_when_cursor = true;   // a visible mouse cursor means a menu: the mouse does not turn the camera
    bool skip_when_no_dlss = false; // only warp frames in which DLSS ran

    // HUD handling.
    bool hud_enable = true;
    bool hud_streamline = true;  // the HUD-less picture the game hands to Streamline (frame generation integrations)
    bool hud_patterns = false;   // a copy of the picture taken right before the game draws its HUD (unused when NoBridgeEnable=1)
    float hud_threshold = 0.03f; // colour difference that counts as HUD
    int hud_dilate = 1;          // pixels added around the HUD
    float hud_max_coverage = 0.40f;  // a "HUD" covering more of the screen than this is not trusted

    // First-person weapon / hands: kept where they are (depth from DLSS).
    bool weapon_mask = false;
    float weapon_depth = 0.10f;  // raw depth threshold (reversed-Z: nearer than this = weapon)

    // DLSS Frame Generation: every picture it shows is warped, the ones it makes from cameras between the game's
    // frames (off: Frame Warp pauses while it runs).
    bool fg_support = true;

    // Artefacts.
    // Layer-1 warp backend: 0 = Custom HLSL v0.10.0 (no Latewarp DLL), 1 = NVIDIA Latewarp (legacy A/B).
    int warp_engine = 0;
    // Fix the camera at recording time for small turns with little parallax.
    // 0 off, 1 only when history covers the target, 2 also allow live or predicted views.
    int clean_warp = 1;
    float edge_blur = 1.0f;      // mirror and soften uncovered screen edges (0 off, up to 2)
    float near_exclude = 0.75f;  // first-person cameras: nearer than this (game units, usually metres) is not warped (0 off)

    // Nuclear Option 6-DoF aircraft pose-extrapolation bridge (shared memory from NuclearOptionWarpBridge).
    bool no_bridge_enable = true;
    bool no_bridge_block_raw_mouse = true; // never warp from raw mouse counts (virtual joystick / smoothed free-cam)
    int no_bridge_omega_source = 0;        // 0: Auto (RB in cockpit unless head moving, else camera), 1: Camera finite-diff, 2: Rigidbody
    bool no_bridge_translate = true;       // 6-DoF world translation alongside 4-layer cockpit isolation
    bool no_bridge_with_fg = false;        // pause bridge when DLSS FG is active (recommended: DLSS FG off with ATW)
    float no_bridge_max_horizon_ms = 34.0f;
    float no_bridge_strength = 1.0f;
    float no_bridge_max_shift_m = 15.0f;

    // Debugging.
    int debug_view = 0;      // 0 off, 1 HUD coverage, 2 no-warp mask
    float test_yaw = 0.0f;   // degrees added to every warp (to see the warp and the HUD handling work)
};

extern Settings g_settings;
void load_settings();
void save_settings();
bool reload_settings_if_changed();
std::string settings_ini_path_utf8();
uint32_t settings_generation();

// Third-person character protection is on (it needs the game's depth; the first-person weapon mask replaces it).
inline bool character_protection(const Settings& s) { return s.protect_character && s.use_depth && !s.weapon_mask; }

}  // namespace r2w
