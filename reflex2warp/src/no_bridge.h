#pragma once
// Nuclear Option 6-DoF aircraft pose-extrapolation bridge.
// Reads lock-free seqlock telemetry published by NuclearOptionWarpBridge (BepInEx 5 plugin)
// from Local\NuclearOptionWarpBridge_v1 and converts aircraft/camera velocities into
// camera-local axis-angle rotation (including roll) and eye translation for Latewarp.
#include "NoWarpTelemetry.h"
#include "camera.h"
#include "common.h"
#include <cstdint>

namespace r2w::no_bridge {

struct Snapshot {
    bool valid = false;
    bool cockpit = false;
    bool has_rb = false;
    bool has_vel = false;
    bool head_moving = false;
    bool mouse_look = false;
    bool allow_overlay = false;
    bool trackir = false;
    bool has_ring_pose = false;
    float view_sensitivity = 1.0f;
    float view_smoothing = 0.0f;
    float head_pan_deg = 0.0f;   // cockpit-local horizontal look angle (Unity +Y = looking right)
    float head_tilt_deg = 0.0f;  // cockpit-local vertical look angle (Unity +X = looking down)
    float aircraft_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // world-space aircraft/cockpit base quat (x,y,z,w)
    float cam_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};      // world-space mainCamera quat (x,y,z,w)
    float cam_pos[3] = {0.0f, 0.0f, 0.0f};            // world-space mainCamera position (meters, same origin_epoch)
    bool has_cam_pos = false;
    float head_local_pos[3] = {0.0f, 0.0f, 0.0f};     // V9.3: aircraft-local eye offset from cameraPivot (meters)
    bool has_head_local = false;
    float cockpit_near = 0.01f;
    float cockpit_far = 60.0f;
    int64_t input_qpc = 0;
    int64_t render_qpc = 0;
    uint32_t frame_index = 0;
    uint32_t origin_epoch = 0;
    int32_t camera_mode = -1;
    int64_t qpc = 0;
    int64_t qpc_freq = 0;
    float vfov = 0.0f;           // vertical FOV, radians
    float aspect = 0.0f;
    float near_clip = 0.1f;
    float far_clip = 1000.0f;
    // Camera-local left-handed orthonormal basis (+X right, +Y up, +Z forward)
    float omega_local[3] = {};   // rad/s
    float vel_local[3] = {};     // m/s
};

struct Status {
    bool connected = false;
    bool active = false;
    bool cockpit = false;
    bool has_rb = false;
    bool head_moving = false;
    bool mouse_look = false;
    bool allow_overlay = false;
    int32_t camera_mode = -1;
    uint32_t origin_epoch = 0;
    float age_ms = -1.0f;
    float omega_deg_s = 0.0f;
    float speed_m_s = 0.0f;
    uint64_t extrapolations = 0;
    uint64_t hudless_ptr = 0;
    bool hudless_ready = false;
    uint32_t hudless_state = 0;
};

struct FrameRecord {
    bool valid = false;
    uint32_t frame_index = 0;
    int64_t input_qpc = 0;
    int64_t render_qpc = 0;
    float head_pan_deg = 0.0f;
    float head_tilt_deg = 0.0f;
    float view_sensitivity = 0.0f;
    uint32_t flags = 0;
    uint64_t hudless_ptr = 0;
    float aircraft_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float cam_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    uint64_t cockpit_mask_ptr = 0;
    uint32_t origin_epoch = 0;
    float cam_pos[3] = {0.0f, 0.0f, 0.0f};
    bool has_cam_pos = false;
    float head_local_pos[3] = {0.0f, 0.0f, 0.0f};
    bool has_head_local = false;
    uint64_t pre_hud_ptr = 0;
    uint64_t world_pre_cockpit_ptr = 0;
    uint64_t post_world_hud_ptr = 0;
    uint64_t world_depth_ptr = 0;
};

struct InterpolatedRingPose {
    bool valid = false;
    bool clamped_newest = false;
    bool has_cam_pos = false;
    float aircraft_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float cam_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float cam_pos[3] = {0.0f, 0.0f, 0.0f};
    float head_pan_deg = 0.0f;
    float head_tilt_deg = 0.0f;
};

// V7 quaternion math helpers (Unity left-handed x,y,z,w convention).
void quat_normalize(float q[4]);
void quat_mul(const float a[4], const float b[4], float out[4]);
void quat_inv(const float q[4], float out[4]);
void quat_slerp(const float a[4], const float b[4], float t, float out[4]);
float quat_angle_rad(const float a[4], const float b[4]);
void quat_from_unity_euler(float tilt_deg, float pan_deg, float out[4]);
void quat_to_rot_vec(const float dq[4], float out_rot_vec[3]);
void quat_rotate_vec(const float q[4], const float v[3], float out[3]);

// V7: Time-based SLERP over the 16-slot ring buffer at target_qpc for frames matching expected_epoch.
bool sample_ring_pose(int64_t target_qpc, uint32_t expected_epoch, InterpolatedRingPose& out);

// V7: Presenter-thread-only unified controller combining:
//  1) Always-on time-based aircraft quaternion SLERP (zero overshoot, zero mode switching)
//  2) Exact closed-form live mouse head-angle integrator (clamped to [-165,165] / [-65,65], drift-locked
//     to frame N's exact headPanDeg/headTiltDeg with zero timestamp-jitter snaps and 0 ms added latency)
//  3) TrackIR smooth quaternion interpolation when TrackIR is active
struct V7WarpResult {
    bool valid = false;
    bool use_cockpit_mask = false;
    float rot_vec[3] = {};
    float head_rot_vec[3] = {}; // V8: pure 3-DoF head-relative delta rotation for Layer 2 (Cockpit RGBA)
    float eye[3] = {};
    float target_pan_deg = 0.0f;
    float target_tilt_deg = 0.0f;
    double interp_delay_ms = 0.0;
    // V8.3: Exact world-space target pose & play_qpc for two-frame reprojection from Frame prev.
    int64_t play_qpc = 0;
    float target_cam_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float target_cam_pos[3] = {};
    bool has_target_pos = false;
    float eye_blend = 0.0f;
};

class V7Controller {
public:
    void reset();
    int64_t estimate_play_qpc(int64_t at_qpc, int64_t freq) const;
    V7WarpResult compute(int64_t at_qpc, int64_t freq, const Snapshot& frame,
                         int64_t live_mx, int64_t live_my,
                         float deg_per_cnt_pan, float deg_per_cnt_tilt,
                         float max_angle_rad, float reach,
                         bool allow_translate = false,
                         bool four_layer = false);

private:
    static constexpr int kHist = 64;
    struct HistEntry {
        int64_t qpc = 0;
        float pan_deg = 0.0f;
        float tilt_deg = 0.0f;
    };

    bool init_ = false;
    uint32_t last_frame_idx_ = 0;
    uint32_t last_epoch_ = 0;
    int64_t last_render_qpc_ = 0;
    int64_t last_at_qpc_ = 0;
    int64_t last_play_qpc_ = 0;
    int64_t last_mouse_move_qpc_ = 0;
    double ema_dt_ms_ = 33.3;
    double ema_pipe_ms_ = 16.0;
    double d_interp_ms_ = 45.0;

    bool mouse_init_ = false;
    bool was_mouse_look_ = false;
    int64_t last_mx_ = 0;
    int64_t last_my_ = 0;
    double smooth_mx_ = 0.0;
    double smooth_my_ = 0.0;
    double target_pan_deg_ = 0.0;
    double target_tilt_deg_ = 0.0;
    float last_frame_pan_deg_ = 0.0f;
    float last_frame_tilt_deg_ = 0.0f;
    double eye_blend_ = 1.0;

    HistEntry hist_[kHist] = {};
    int hist_next_ = 0;
    int hist_n_ = 0;

    void record_target(int64_t qpc, float pan_deg, float tilt_deg);
    bool lookup_target(int64_t qpc, float& out_pan, float& out_tilt) const;
};

// Reads the latest consistent telemetry snapshot using the lock-free seqlock.
// Returns false if unmapped, inconsistent, magic/version mismatch, or older than max_age_ms.
bool read(NoWarpTelemetryV1& out, double max_age_ms = 1000.0);

// V6.2: Lock-free O(1) lookup of a specific Unity Time.frameCount in the 16-slot ring buffer.
bool find_frame(uint32_t frame_index, FrameRecord& out);

// v0.10.0 Phase 2: Deterministic render-thread frame-ID handshake (invoked by Unity CommandBuffer.IssuePluginEventAndData)
// + ring-buffer newest-frame fallback so ATW pairs exact frames with ZERO Streamline / DLSS / Reflex markers.
void note_render_event(uint32_t frame_index, int64_t qpc);
bool latest_render_frame(uint32_t& out_frame_index, int64_t& out_qpc);
bool has_recent_render_event(double max_age_ms = 500.0);
bool find_latest_frame(FrameRecord& out);

// Captures a ready-to-extrapolate Snapshot in the rendered camera's local basis.
Snapshot capture_snapshot();

// Extrapolates camera-local 3D axis-angle rotation (pitch/yaw/roll) and eye translation
// to target_qpc from ref_qpc (usually first_shown, or snap.qpc when ref_qpc <= 0), adding
// optional latency_lead fraction of (ref_qpc - snap.qpc), clamped to configured bounds.
bool extrapolate(const Snapshot& snap, int64_t target_qpc, int64_t ref_qpc, float latency_lead,
                 float max_angle_rad, bool allow_translate, float out_rot_vec[3], float out_eye[3]);

// Builds a camera::FrameCam from the latest valid telemetry (optionally bound to a specific Unity Time.frameCount).
bool evaluate_frame_cam(uint64_t present, camera::FrameCam& out, uint32_t frame_index = 0, bool from_ngx = true);

// Tracks the URP AfterRendering HUD-less ID3D12Resource* published by NuclearOptionWarpBridge.
uint64_t hudless_ptr();
uint64_t hudless_resolved_ptr();
void set_hudless_resolved(uint64_t resolved_ptr);
void note_hudless_barrier(uint64_t res, uint32_t d3d12_state);
void invalidate_hudless(uint64_t res);
bool hudless_resource(void*& out_res, uint32_t& out_state);
bool has_recent_world_depth();
void publish_status(const NoWarpStatusV1& st);

Status status();
void shutdown();

}  // namespace r2w::no_bridge
