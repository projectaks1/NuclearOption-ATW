#pragma once
// Frame Warp: frames are re-projected with NVIDIA's Latewarp (Reflex 2 Frame Warp, NGX feature 15) to the
// camera rotation the mouse has reached by the time the GPU runs the warp. The camera matrix buffer is
// rewritten every half millisecond until then. For small corrections the add-on can also supply the
// two cameras at recording time (see WarpRoute).
//
// Two ways to show the result:
//  * own presentation (default): every game frame is captured at present time (finished picture, HUD-less
//    picture, HUD layer) and handed to a presenter thread, which warps the newest one again at display
//    refresh or a manual rate and submits it to a click-through overlay over the game. Camera turns then
//    move at the display's refresh rate, not at the game's frame rate.
//  * in the game's frames: each game frame is warped once, in place, before the game presents it.
//
// D3D objects are created on the device the game's NGX calls see (ReShade's device proxy when ReShade
// wraps the game's device) and recorded through a command list of that device, so that NGX and ReShade
// both see what they expect. The finished lists are executed on native queues.
#include "common.h"
#include <atomic>
#include <cstdint>
#include <dxgi1_4.h>

struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
#ifndef NO_ATW_STANDALONE
namespace reshade::api {
struct command_queue;
struct command_list;
struct swapchain;
struct device;
struct effect_runtime;
}  // namespace reshade::api
#endif

namespace r2w {

// Where this frame's HUD-less picture came from; higher values win when several are seen in a frame.
enum class HudSource : int { none = 0, pattern_backbuffer = 1, pattern_final = 2, streamline = 3, dlssg = 4 };
const char* hud_source_name(HudSource s);

// Where the warp's depth came from.
enum class DepthSource : int { none = 0, streamline = 1, dlss = 2 };

// Optional inputs of one DLSS evaluation. The resource is borrowed only while
// recording the existing depth-copy dispatch on the game's command list.
struct DlssMotion {
    ID3D12Resource* texture = nullptr;
    uint32_t x = 0, y = 0, width = 0, height = 0;
    float scale_x = 1.0f, scale_y = 1.0f; // raw vectors to pixels
    bool reset = false;
};

// A resource the game tagged for Streamline (slSetTag / slSetTagForFrame).
struct SlTag {
    uint32_t type = 0;                          // sl::BufferType: 0 depth, 1 motion, 2 HUD-less, 23 UI colour/alpha, 69 UI alpha
    ID3D12GraphicsCommandList* list = nullptr;  // the command list handed over with the tag, if any
    ID3D12Resource* resource = nullptr;
    uint32_t state = 0;                         // D3D12_RESOURCE_STATES the resource is in when it is used
    bool until_present = false;                 // eValidUntilPresent: still valid when the frame is presented
    uint32_t extent[4] = {};                    // top, left, width, height (all 0: the whole texture)
    bool has_index = false;                     // tagged for a frame token (slSetTagForFrame)
    uint32_t index = 0;                         // that frame's index
    uint64_t tag_batch = 0;                     // legacy slSetTag calls immediately preceding a camera on this thread
};

// True while the add-on records its own commands into a command list (the HUD tracker ignores them).
extern thread_local bool t_own_commands;

// A transient scene tag can precede a separate command list which copies the picture
// into a presentation texture and draws the UI over it. Track just this short sequence
// on the tagging thread. An FG worker's Present is not a boundary for these draws.
struct HudDraw {
    int64_t tagged = 0;
    uint32_t index = 0;
    const void* list = nullptr;
    uint64_t target = 0;
    bool rendering = false, blended = false;

    void copy(const void* cmd, uint64_t dst) {
        if (!tagged) return;
        list = cmd;
        target = dst;
        rendering = blended = false;
    }
    void begin(const void* cmd, uint64_t dst) {
        if (target && dst == target && cmd == list) rendering = true;
    }
    void draw(const void* cmd, uint64_t dst, bool alpha) {
        if (rendering && dst == target && cmd == list) {
            if (alpha) blended = true;
            else copy(nullptr, 0);
        }
    }
    bool finished(const void* cmd, uint64_t dst) const {
        return blended && dst == target && cmd == list;
    }
};
extern thread_local HudDraw t_hud_draw;

// How each submitted warp supplied its camera, or why it kept late updates.
enum class WarpRoute : int { clean, off, turn, moving, live, no_mask, invalid, unsupported, stable_depth, count };
constexpr int kRoutes = int(WarpRoute::count);

struct TurnStats {
    int count = 0, extra = 0, changed = 0, active = 0, missing = 0;
    int moved = 0;
    float peak_move = 0.0f;  // independent travel as a fraction of the orbit radius
    int relative_pictures = 0, sampled_pictures = 0, estimated_pictures = 0;
    float peak = 0, peak_px = 0;
};

struct FgStats {
    uint32_t pictures = 0, corrected = 0, hud = 0, bridged = 0, groups = 0, matched = 0;
};

struct WarpStatus {
    char state[256] = "starting";   // what the warp does this frame, or why it does not
    char latewarp[256] = "not created";
    bool warping = false;
    bool latewarp_dll_loaded = false;
    bool proxy_device = false;      // objects created through ReShade's device proxy
    HudSource hud_source = HudSource::none;
    float hud_coverage = -1.0f;     // share of the screen counted as HUD (last measurement)
    bool hud_trusted = true;
    bool big_ui = false;            // the HUD covers more than the limit with a picture that has worked: a menu (paused)
    bool reference_from_markers = false;
    float vfov_deg = 0, pitch_deg = 0, aspect = 0;
    uint32_t width = 0, height = 0;
    double record_ms = 0;
    uint64_t frames_warped = 0, presents = 0;
    bool calibrating = false;
    int64_t calibration_counts = 0;
    char calibration_result[128] = "";
    bool depth_seen = false;        // a DLSS depth copy is available (weapon mask)
    DepthSource depth_source = DepthSource::none;  // the depth this frame's warp used (none: rotation only)
    bool character_mask = false, character_motion = false;
    bool depth_pivot = false;
    int hud_match = 0, depth_match = 0, camera_match = 0;  // 2: the presented frame's own, 1: the newest, 0: none
    bool direct_camera = false, direct_matched = false;  // a direct DLSS evaluation, paired by local present or FG group
    bool ue4_camera = false;
    bool relative_depth = false, background_motion = false; // no camera matrices, last active picture
    bool hud_stale = false;         // the Streamline HUD-less tag used was not tagged for this frame
    float pivot = 0.0f;             // the camera turns around a point this far in front of it (0: around itself)
    float sens_yaw = 0.0f, sens_pitch = 0.0f;  // degrees per count the warp used (signed, see camera.h)
    char sens_source[96] = "";
    // Own presentation.
    bool overlay_mode = false;
    bool rtss_fallback = false;  // using game frames without changing the saved presentation setting
    bool overlay_shown = false;
    char overlay[256] = "";         // the presenter's state
    char queue[256] = "";           // the presenter's GPU queue (priority, NVIDIA hints)
    float game_fps = 0.0f, picture_fps = 0.0f, presented_fps = 0.0f;
    float refresh_hz = 0.0f;        // estimated compositor clock, independent of the manual submission rate
    float composed_fps = -1.0f, skipped_fps = 0.0f;
    float shown_fps = 0.0f;         // distinct pictures the presenter moved on to per second
    TurnStats turns;  // last active second of measured turns
    int turn_source = 0;            // last warp: 1 mouse, 2 game camera, 3 both, 4 DLSS background motion
    bool movement_warped = false;   // ...and moves it with the camera's position (else it turns around the pivot)
    float route_share[kRoutes] = {-1.0f};  // last active second by WarpRoute, -1 until measured
    float late_share = 0.0f;        // share of gaps exceeding 1.5 target intervals (last second)
    float show_delay_ms = 0.0f;     // input of a game frame to the presenter showing it (smoothed)
    float aim_delay_ms = 0.0f;      // how far back the presenter aims (the rest of the delay is taken back)
    uint64_t presented = 0;         // successful submissions, including ones superseded before scanout
    // The presenter's GPU work over the last second: from submission until the GPU starts it (median, 90th
    // percentile) and how long it runs (median), in ms; frames queued ahead of the display.
    float gpu_wait_ms = 0.0f, gpu_wait_hi_ms = 0.0f, gpu_work_ms = 0.0f;
    int queued_frames = 1;
    bool fg_on = false, fg_steady = false, fg_native_ui = false, fg_active = false;
    FgStats fg_stats;  // last completed active interval, excluding pauses
    bool fg_paired_ui = false, fg_reused_ui = false, hud_guarded = false;
    uint32_t fg_size = 1;
};

class Warp {
public:
#ifndef NO_ATW_STANDALONE
    // ReShade events.
    void on_init_swapchain(reshade::api::swapchain* swapchain);
    void on_destroy_swapchain(reshade::api::swapchain* swapchain);
    void on_destroy_device(reshade::api::device* device);
    void on_init_command_list(reshade::api::command_list* cmd_list);
    void on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain);
    // After ReShade drew its effects and overlay into the back buffer (own presentation captures here).
    void on_reshade_present(reshade::api::effect_runtime* runtime);
#endif
    // v0.10.2 Phase 3: Standalone native D3D12 host events (zero ReShade).
    void on_destroy_swapchain_native();
    void on_destroy_device_native(ID3D12Device* device);
    void on_present_native(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* bb,
                           HWND hwnd, DXGI_COLOR_SPACE_TYPE space);
    void shutdown_native();
    static bool is_own_command_thread();

    // From the NGX hook, right after a successful DLSS evaluation on a game render thread.
    void on_dlss_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h,
                       bool inverted, int64_t camera_qpc = 0, const DlssMotion& motion = {});
    // Borrowed inputs, valid only on the evaluating list. The index is the
    // matched camera token or, for ambiguous views, the last present marker.
    void on_fg_hud(ID3D12GraphicsCommandList* list, ID3D12Resource* scene, ID3D12Resource* ui, bool alpha_only,
                   uint32_t index, bool matched, ID3D12Resource* finished);
    // From the Streamline hook: the game's depth and HUD-less colour.
    void on_sl_tag(const SlTag& tag);

    // HUD-less captures (game render threads). `state` is the source's D3D12_RESOURCE_STATES at that point of the list.
    bool wants_capture(HudSource source) const;
    // `extent` (top, left, width, height; optional): the part of the texture that holds the picture.
    bool capture_hudless(ID3D12GraphicsCommandList* list, ID3D12Resource* source_texture, uint32_t state, HudSource source,
                         const uint32_t* extent = nullptr);
    bool capture_hud_draw(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state);
    void invalidate_capture(HudSource source);

    uint64_t present_count() const;

    // F9 calibration: turn exactly 360 degrees in the game between start and finish.
    void toggle_calibration();

    WarpStatus status() const;
};

extern Warp g_warp;

}  // namespace r2w
