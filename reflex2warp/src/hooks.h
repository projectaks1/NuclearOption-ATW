#pragma once
// Hooks into the game's own NVIDIA libraries (installed with MinHook once each library is loaded):
//
//  * _nvngx.dll (the driver's NGX core): NVSDK_NGX_D3D12_CreateFeature / EvaluateFeature. Every DLSS
//    evaluation hands over the frame's depth buffer (copied for the warp), and DLSS Frame Generation
//    evaluations tell that frame generation is on (every picture it shows is then warped, see warp.cpp).
//    DLSS Ray Reconstruction also hands over its WorldToView and ViewToClip matrices; when there are no
//    Streamline constants (frameworks that call NGX directly), the camera is built from them.
//    The add-on's own Latewarp feature is created on the game's NGX context with the same exports.
//  * sl.interposer.dll (Streamline, when the game uses it): slSetTag / slSetTagForFrame for the depth
//    and HUD-less picture a game hands over for frame generation, slSetConstants for its camera
//    (see camera.h). Frame tokens tell which frame a tag or camera belongs to.
//  * nvapi64.dll: NvAPI_D3D_SetLatencyMarker, the NVIDIA Reflex markers. SIMULATION_START /
//    INPUT_SAMPLE say when the game read the mouse for a frame, PRESENT_START which frame is presented.
#include "common.h"
#include <atomic>
#include <mutex>

struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace r2w::camera { struct FrameCam; }

namespace r2w::hooks {

bool init();      // MinHook
void shutdown();  // disables every hook
void poll();      // installs hooks for libraries loaded since the last call (present thread)

// Decode one direct DLSS evaluation without publishing its pose or changing input history.
bool decode_camera(const float world_to_view[16], const float view_to_clip[16], int inverted, camera::FrameCam& out);

// The game's slSetConstants (the hook passes it on; the developer checks call it directly): its camera for camera.h.
// The first viewport with constants is the main view until it sends none for half a second; then the next one
// that does takes over (another level or menu can bring another viewport).
void on_sl_constants(const void* values, const void* frame, const void* viewport);

// The same legacy slSetTag decoder used by the hook, for the developer checks.
void on_sl_tags(const void* viewport, const void* tags, uint32_t count, void* cmd);

// The screen scales of a perspective projection (1 / tan of half the field of view across and up) in either storage
// order, whichever view axis it looks along (Direct3D: z with y up; Stingray: y with z up).
// forward_axis: 0 x, 1 y, 2 z. False when it is not a perspective projection.
bool projection_scales(const float view_to_clip[16], float& sx, float& sy, int* forward_axis = nullptr);

// Hooks a function the way the hooks above are installed: with MinHook, or with a far hook when MinHook finds
// no free memory within 1 GB of it (see hooks.cpp). For the developer checks; shutdown() removes it.
bool hook_function(void* target, void* detour, void** original, const char* what);

// Enter NGX through the same exports as the game. When a callback is installed
// it takes the NGX lock inside the chain. Only a missing callback needs a guard here.
struct NgxApi {
    int (*allocate_parameters)(NVSDK_NGX_Parameter** out) = nullptr;
    int (*destroy_parameters)(NVSDK_NGX_Parameter* params) = nullptr;
    int (*create_feature)(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) = nullptr;
    int (*evaluate_feature)(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params,
                            void* progress_callback) = nullptr;
    int (*release_feature)(NVSDK_NGX_Handle* handle) = nullptr;
    bool create_hooked = false, evaluate_hooked = false;
    int create(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) const;
    int evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) const;
};
const NgxApi* ngx();
// Held around every NGX create / evaluate call, the game's and the add-on's, so that the add-on's
// calls on the present thread never run inside NGX at the same time as a game render thread's.
std::recursive_mutex& ngx_mutex();
// The add-on's own Latewarp handle: its evaluations pass through the hook untouched.
void set_own_handle(const NVSDK_NGX_Handle* handle);

struct Info {
    std::atomic<bool> ngx_hooked{false}, sl_hooked{false}, marker_hooked{false};
    std::atomic<int64_t> dlss_qpc{0};        // last DLSS (super resolution / ray reconstruction) evaluation
    std::atomic<int64_t> fg_qpc{0};          // last DLSS frame generation evaluation with interpolation on
    std::atomic<int64_t> marker_qpc{0};      // last Reflex marker
    std::atomic<int64_t> constants_qpc{0};   // last Streamline constants with a camera
    std::atomic<int64_t> ngx_camera_qpc{0};  // last DLSS Ray Reconstruction camera matrices
    std::atomic<uint64_t> ngx_camera_calls{0};  // camera matrices received from DLSS Ray Reconstruction
    std::atomic<int64_t> sl_hudless_qpc{0};  // last Streamline HUD-less tag
    std::atomic<uint64_t> dlss_calls{0}, fg_calls{0}, marker_calls{0}, sl_tag_calls{0}, sl_constants_calls{0};
    std::atomic<uint64_t> sl_other_viewport_constants{0};  // constants of other viewports than the main view (ignored)
    std::atomic<uint64_t> fg_reports{0}, fg_matches{0};  // optional indexed evaluations and unique camera matches
    std::atomic<uint64_t> fg_hud_checks{0}, fg_hud_pairs{0};
    // From the game's Streamline constants.
    std::atomic<float> sl_vfov{0.0f};     // vertical field of view, radians
    std::atomic<float> sl_aspect{0.0f};
    std::atomic<float> sl_pitch{0.0f};    // camera pitch, radians (up positive)
    std::atomic<int> sl_depth_inverted{-1};
    std::atomic<int> sl_up_axis{-1};      // 1 = Y up, 2 = Z up
    std::atomic<bool> sl_has_markers{false};
    std::atomic<bool> sl_frame_tokens{false};  // tags and constants come with frame tokens
    // Reflex markers that are not the game's: PRESENT_START of no frame it started (another swap chain's
    // presents), and any set on the add-on's own threads (its overlay's presents). Ignored.
    std::atomic<uint64_t> foreign_present_markers{0}, own_thread_markers{0};
};
extern Info g_info;

// The add-on's own threads (the presenter): Reflex markers set on them are not the game's (a component that hooks
// every swap chain's Present may send markers for the overlay's presents) and are ignored.
void ignore_markers_on_this_thread();

// The mouse counts (and when they were read) at the input marker of the frame with this index (the
// Streamline frame token), if it is among the recent ones.
bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc);

// The index of the frame being presented (its PRESENT_START marker, the same number as its Streamline
// frame token). Frame generation can distribute presents across several worker threads.
bool present_frame(uint32_t& index, bool frame_generation);

// Where nvngx_dlss.dll was loaded from (the folder nvngx_latewarp.dll has to go to), or empty.
const wchar_t* dlss_folder();

}  // namespace r2w::hooks
