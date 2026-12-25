#pragma once
// The game's camera, from the constants it hands to Streamline every frame (slSetConstants) or, for frameworks
// that call NGX directly, from the WorldToView/ViewToClip matrices DLSS Ray Reconstruction receives:
//  * each frame's projection (field of view, how its depth buffer maps to distance) and orientation,
//    looked up by Streamline frame index when the frame is captured;
//  * whether the camera turns with the mouse at all (it does not in menus that draw their own cursor);
//  * how far in front of the camera it turns around (a third-person camera orbits the character).
#include "common.h"
#include <cstdint>

namespace r2w::camera {

struct FrameCam {
    bool valid = false;
    bool has_index = false;
    bool ngx = false;      // timed at a DLSS evaluation rather than a Streamline input
    bool ue4 = false;      // UE4 view uniforms paired to this evaluation
    bool reset = false;    // the game invalidated temporal history
    uint32_t index = 0;    // Streamline frame index (frame token)
    uint64_t tag_batch = 0;  // adjacent unnumbered tags of this view, if any (never a replacement for a frame token)
    uint64_t present = 0;  // the add-on's present count when the constants arrived
    int64_t qpc = 0;
    int64_t shot = 0;  // first evaluation of this continuous direct camera
    float pos[3] = {}, fwd[3] = {}, up[3] = {}, right[3] = {};
    bool orientation_ok = false;  // fwd/up/right are unit vectors
    bool position_ok = false;
    float vfov = 0.0f, aspect = 0.0f;  // radians; width / height (0: unknown)
    float pitch = 0.0f;                // radians above the world's horizontal plane
    int up_axis = 1;                   // the world's up axis (1: y, 2: z)
    int64_t input_qpc = 0;             // when the frame read its input (its Reflex marker), else when its constants arrived
    int64_t input_x = 0, input_y = 0;  // same snapshot as input_qpc, never from a later repeat of the marker
    bool input_marker = false;
    // View distance of a depth buffer value d: w = |lin_b / (d - lin_a)|.
    bool depth_ok = false;
    float lin_a = 0.0f, lin_b = 0.0f;
    float near_dist = 0.0f;  // view distance of the near plane
    int inverted = -1;       // the game's depth is reversed (-1 unknown)
    // Compare the game's motion vectors to static scenery projected into the previous frame.
    bool motion_ok = false, clip_ok = false;
    float clip_to_prev[16] = {}, mv_scale[2] = {};
    uint32_t batch_size = 0;  // generated pictures plus the original, if this camera was uniquely matched
};

// Hook side (a game thread).
void on_constants(const FrameCam& c);
// Discard a retired view source without disturbing a native camera that
// has taken over since the last UE4 evaluation.
void release_ue4();

// Use a frame-generation evaluation only when its transform identifies one
// recent Streamline camera. The present marker must still name that camera.
bool note_batch(const float clip_to_prev[16], uint32_t picture, uint32_t generated, int64_t now, uint32_t* index = nullptr);
uint32_t batch_size(uint32_t index, int64_t now);
void clear_batches();

// The matching Streamline camera (2), else the newest recent camera (1), or none (0).
// Never borrow a direct DLSS camera from a later local present.
int find(bool by_index, uint32_t index, FrameCam& out, uint64_t present = ~0ull);

// How far in front of the camera it turns around, estimated from how its position moved while it turned
// with the mouse (about 0 for a first-person camera). `samples`: how many turns the estimate is based on.
float pivot_estimate(int* samples = nullptr);

// 1: the camera turns with the mouse (or turns while the mouse rests: a gamepad); 0: the mouse moves but the
// camera does not (a menu with the game's own cursor, a cutscene); -1: unknown (no camera data recently).
int follows_mouse();
const char* follow_reason();
// Marks player input (used by tests; the add-on polls the mouse, XInput and movement keys itself).
void note_input_activity();

// How far the game's camera turns per raw mouse count, measured from its orientation in consecutive frames
// against the mouse position each frame read (Reflex markers): the median of recent short stretches of
// turning. Degrees per count, signed: yaw > 0 turns right for mouse movement to the right, pitch < 0 looks
// down for mouse movement down (the usual; > 0: inverted).
struct Sensitivity {
    bool yaw_ok = false, pitch_ok = false;
    float yaw = 0.0f, pitch = 0.0f;
    int yaw_samples = 0, pitch_samples = 0;
};
Sensitivity measured();

// What the warp uses (degrees per count, signed as above): the measured sensitivity when automatic (until
// it is measured: the one saved last time), else the configured one. `source` (optional): a description.
void sensitivity(float& yaw, float& pitch, const char** source = nullptr);

// The measured sensitivity changed enough to be saved (cleared by the call).
bool take_sensitivity_update();

// A frame's camera, to warp its picture to where the game's camera was at another moment.
struct Pose {
    bool ok = false;
    bool ngx = false;
    bool has_index = false;
    uint32_t index = 0;  // game frame at the end of this FG group
    uint32_t present_step = 1;  // direct evaluations are one game frame (one FG group) apart
    int axis = 1;          // the world's up axis
    float up_side = 1.0f;  // +1: up is that axis' positive direction
    float fwd[3] = {}, right[3] = {};
    float pitch = 0.0f;  // radians above the horizon
    bool pos_ok = false;
    float pos[3] = {};
    float scale = 0.0f;  // its near-plane distance in game units (0: unknown; the camera's movement is then left out)
    int64_t t = 0;       // the frame's input time (FrameCam::input_qpc)
};
Pose pose_of(const FrameCam& c);

// At 15 pictures/s with 2x FG, adjacent real camera samples can be 133 ms apart.
// Only extend the normal gap limit for verified neighbours. This never extends the prediction horizon.
inline int64_t sample_gap_limit(bool adjacent_fg_frames) {
    return qpc_freq() / (adjacent_fg_frames ? 6 : 10);
}

// Whether two consecutive game cameras can describe the same continuous motion.
bool continuous(const Pose& a, const Pose& b, float orbit = 0.0f);

// A pose part of the way (`t`, 0..1) from `a` to `b`: the camera of a picture DLSS Frame Generation made between two
// of the game's frames. `b` itself across a cut (a turn of about 23 degrees or more) or when `a` is unusable.
Pose lerp_pose(const Pose& a, const Pose& b, float t, float orbit = 0.0f);

// From an interpolated FG picture to the real frame at the end of its group.
// Use the same horizontal axes and handedness as motion_at().
void turn_between(const Pose& from, const Pose& to, float& yaw, float& pitch);

// The game's camera at some moment, relative to a frame's camera.
struct Motion {
    float yaw = 0.0f, pitch = 0.0f;  // radians: to the right, up
    float predicted_yaw = 0, predicted_pitch = 0;  // only the part beyond the newest camera
    float local_orbit = 0;           // radius fitted to this interval while the median warms up
    float move[3] = {};              // how far the eye moved: along the frame camera's right, the world's up, its forward
    int64_t known = 0;               // up to this moment it comes from the game's cameras (after it: continued)
    float phase = 1.0f;              // fraction of the source interval, frozen at the prediction limit (before the
                                     // frame's camera: the fraction of the interval back to the previous camera)
    bool sampled = false;            // exact sample or interpolation within one continuous shot
    bool steady = false;             // two consecutive angular velocities agree
    float travel_phase = 0.0f;       // independent, verified part of this interval's translation
};

// The game's camera at time `qpc` (on the frames' input-time scale) relative to `base`: interpolated between the
// cameras of the frames around that moment (the game usually has computed a few frames past the one on screen).
// Extrapolation stops after one frame or 50 ms (16 ms for uncertain direct turns). When orbit > 0 the
// returned translation follows the pivot, leaving the caller to add the curved orbit once.
struct MotionOptions {
    bool in_game = false;
    float orbit = 0.0f;
    bool fit_local = false;
    bool depth_pivot = false;
    bool smooth_picture = false;
    bool smooth_travel = false;      // paired UE4 depth and protected subject, own presentation only
    // A target on one continuous timeline (UE4 own presentation) can come before a direct frame's camera:
    // between the previous camera of the same shot and this one, never further back.
    bool before_picture = false;
    bool grouped = false;  // adjacent tokened cameras may straddle a slow FG group
};
bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, MotionOptions options = {});

// Mouse history: raw counts with the time they were read (the late-latch thread records them), so the
// presenter can aim at where the mouse was a moment ago.
void clear_mouse_history();
void record_mouse(int64_t qpc, int64_t x, int64_t y);
// A time past the newest sample still returns its counts, with *sampled false.
bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled = nullptr);

// Absolute travel since the picture, including reversals. Use live counts at
// the end or replace them with the historical sample for a spaced target.
struct MouseTravel {
    double x = 0, y = 0;
    bool has_start = false;
};
bool mouse_window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel);

}  // namespace r2w::camera
