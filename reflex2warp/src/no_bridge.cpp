#include "no_bridge.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace r2w::no_bridge {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;
constexpr double kRetryIntervalMs = 1000.0;
constexpr int kMaxSeqlockTries = 8;

std::mutex g_map_mutex;
HANDLE g_mapping = nullptr;
const void* g_view = nullptr;
int64_t g_last_open_attempt = 0;
HANDLE g_ring_mapping = nullptr;
const void* g_ring_view = nullptr;
int64_t g_last_ring_open_attempt = 0;
HANDLE g_status_mapping = nullptr;
void* g_status_view = nullptr;
uint32_t g_status_seq = 0;

std::atomic<bool> g_connected{false};
std::atomic<bool> g_active{false};
std::atomic<bool> g_cockpit{false};
std::atomic<bool> g_has_rb{false};
std::atomic<bool> g_head_moving{false};
std::atomic<bool> g_mouse_look{false};
std::atomic<bool> g_allow_overlay{false};
std::atomic<int32_t> g_camera_mode{-1};
std::atomic<uint32_t> g_origin_epoch{0};
std::atomic<int64_t> g_last_pkt_qpc{0};
std::atomic<float> g_omega_deg_s{0.0f};
std::atomic<float> g_speed_m_s{0.0f};
std::atomic<uint64_t> g_extrapolations{0};
std::atomic<uint64_t> g_hudless_ptr{0};
std::atomic<uint64_t> g_hudless_resolved_ptr{0};
std::atomic<uint32_t> g_hudless_frame{0};
std::atomic<uint32_t> g_frame_index{0};
std::atomic<uint64_t> g_hudless_alive_ptr{0};
std::atomic<uint32_t> g_hudless_state{0x04u};  // D3D12_RESOURCE_STATE_RENDER_TARGET
std::atomic<bool> g_hudless_seen_barrier{false};
std::atomic<int64_t> g_last_world_depth_qpc{0};
std::atomic<uint32_t> g_render_event_frame{0};
std::atomic<int64_t> g_render_event_qpc{0};

const void* ensure_mapped() {
    if (g_view) return g_view;
    std::lock_guard<std::mutex> lock(g_map_mutex);
    if (g_view) return g_view;
    if (g_last_open_attempt && ms_since(g_last_open_attempt) < kRetryIntervalMs) return nullptr;
    g_last_open_attempt = qpc_now();

    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, NO_WARP_SHM_NAME_W);
    if (!h) {
        g_connected.store(false, std::memory_order_relaxed);
        return nullptr;
    }
    const void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(NoWarpTelemetryV1));
    if (!view) {
        CloseHandle(h);
        g_connected.store(false, std::memory_order_relaxed);
        return nullptr;
    }
    g_mapping = h;
    g_view = view;
    g_connected.store(true, std::memory_order_relaxed);
    return g_view;
}

const void* ensure_ring_mapped() {
    if (g_ring_view) return g_ring_view;
    std::lock_guard<std::mutex> lock(g_map_mutex);
    if (g_ring_view) return g_ring_view;
    if (g_last_ring_open_attempt && ms_since(g_last_ring_open_attempt) < kRetryIntervalMs) return nullptr;
    g_last_ring_open_attempt = qpc_now();

    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, NO_WARP_RING_SHM_NAME_W);
    if (!h) return nullptr;
    const SIZE_T bytes = SIZE_T(NO_WARP_RING_SLOTS) * sizeof(NoWarpFrameSlotV1);
    const void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, bytes);
    if (!view) {
        CloseHandle(h);
        return nullptr;
    }
    g_ring_mapping = h;
    g_ring_view = view;
    return g_ring_view;
}

inline float dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline bool finite3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

inline bool finite4(const float v[4]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) && std::isfinite(v[3]);
}

inline bool valid_quat(const float q[4]) {
    if (!finite4(q)) return false;
    const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    return n2 > 0.5f && n2 < 1.5f;
}

inline bool valid_basis(const float r[3], const float u[3], const float f[3]) {
    if (!finite3(r) || !finite3(u) || !finite3(f)) return false;
    const float nr = dot3(r, r), nu = dot3(u, u), nf = dot3(f, f);
    return nr > 0.5f && nr < 1.5f && nu > 0.5f && nu < 1.5f && nf > 0.5f && nf < 1.5f;
}

inline double age_ms_of(int64_t stamp, int64_t pkt_freq) {
    if (stamp <= 0 || pkt_freq <= 0) return 1e12;
    const int64_t now = qpc_now();
    const int64_t local_freq = qpc_freq();
    if (pkt_freq == local_freq) return double(now - stamp) * 1000.0 / double(local_freq);
    return (double(now) / double(local_freq) - double(stamp) / double(pkt_freq)) * 1000.0;
}

void update_status_from_packet(const NoWarpTelemetryV1& pkt, const float w[3], const float v[3]) {
    g_connected.store(true, std::memory_order_relaxed);
    g_active.store((pkt.flags & NO_WARP_FLAG_ACTIVE) != 0, std::memory_order_relaxed);
    g_cockpit.store((pkt.flags & NO_WARP_FLAG_COCKPIT) != 0, std::memory_order_relaxed);
    g_has_rb.store((pkt.flags & NO_WARP_FLAG_HAS_RB) != 0, std::memory_order_relaxed);
    g_head_moving.store((pkt.flags & NO_WARP_FLAG_HEAD_MOVING) != 0, std::memory_order_relaxed);
    g_mouse_look.store((pkt.flags & NO_WARP_FLAG_MOUSE_LOOK) != 0, std::memory_order_relaxed);
    g_allow_overlay.store((pkt.flags & NO_WARP_FLAG_ALLOW_OVERLAY) != 0, std::memory_order_relaxed);
    g_camera_mode.store(pkt.cameraMode, std::memory_order_relaxed);
    g_origin_epoch.store(pkt.originEpoch, std::memory_order_relaxed);
    g_last_pkt_qpc.store(pkt.qpcTimestamp, std::memory_order_relaxed);
    const float w_mag = std::sqrt(dot3(w, w)) * float(kRadToDeg);
    const float v_mag = std::sqrt(dot3(v, v));
    g_omega_deg_s.store(std::isfinite(w_mag) ? w_mag : 0.0f, std::memory_order_relaxed);
    g_speed_m_s.store(std::isfinite(v_mag) ? v_mag : 0.0f, std::memory_order_relaxed);
    const uint64_t old_hud = g_hudless_ptr.exchange(pkt.hudlessTexPtr, std::memory_order_relaxed);
    if (old_hud != pkt.hudlessTexPtr && pkt.hudlessTexPtr == 0) {
        g_hudless_seen_barrier.store(false, std::memory_order_relaxed);
        g_hudless_alive_ptr.store(0, std::memory_order_relaxed);
        g_hudless_resolved_ptr.store(0, std::memory_order_relaxed);
        g_hudless_state.store(0x04u, std::memory_order_relaxed);
    }
    g_hudless_frame.store(pkt.hudlessFrame, std::memory_order_relaxed);
    g_frame_index.store(pkt.frameIndex, std::memory_order_relaxed);
}

}  // namespace

bool read(NoWarpTelemetryV1& out, double max_age_ms) {
    const void* view = ensure_mapped();
    if (!view) return false;

    const auto* src_bytes = static_cast<const volatile uint8_t*>(view);
    const auto* seq_ptr = reinterpret_cast<const volatile LONG*>(view);

    NoWarpTelemetryV1 tmp{};
    bool ok = false;
    for (int attempt = 0; attempt < kMaxSeqlockTries; ++attempt) {
        // Read-only aligned 32-bit atomic load (never use InterlockedCompareExchange on a FILE_MAP_READ page!).
        const uint32_t s1 = static_cast<uint32_t>(ReadAcquire(seq_ptr));
        if (s1 & 1u) continue;

        std::memcpy(&tmp, const_cast<const uint8_t*>(src_bytes), sizeof(NoWarpTelemetryV1));

        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = static_cast<uint32_t>(ReadNoFence(seq_ptr));
        if (s1 == s2 && s1 != 0) {
            ok = true;
            break;
        }
    }

    if (!ok) return false;
    if (tmp.magic != NO_WARP_MAGIC || tmp.version != NO_WARP_VERSION || tmp.qpcFrequency <= 0) return false;
    if (age_ms_of(tmp.qpcTimestamp, tmp.qpcFrequency) > max_age_ms) return false;

    out = tmp;
    return true;
}

bool find_frame(uint32_t frame_index, FrameRecord& out) {
    out = FrameRecord{};
    const void* view = ensure_ring_mapped();
    if (!view) return false;

    const uint32_t idx = frame_index & NO_WARP_RING_MASK;
    const auto* slot_bytes = static_cast<const volatile uint8_t*>(view) + (SIZE_T(idx) * sizeof(NoWarpFrameSlotV1));
    const auto* seq_ptr = reinterpret_cast<const volatile LONG*>(slot_bytes);

    NoWarpFrameSlotV1 tmp{};
    bool ok = false;
    for (int attempt = 0; attempt < kMaxSeqlockTries; ++attempt) {
        const uint32_t s1 = static_cast<uint32_t>(ReadAcquire(seq_ptr));
        if (s1 & 1u) continue;

        std::memcpy(&tmp, const_cast<const uint8_t*>(slot_bytes), sizeof(NoWarpFrameSlotV1));

        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = static_cast<uint32_t>(ReadNoFence(seq_ptr));
        if (s1 == s2 && s1 != 0) {
            ok = true;
            break;
        }
    }
    if (!ok || tmp.frameIndex != frame_index || tmp.inputQpc <= 0) return false;

    out.valid = true;
    out.frame_index = tmp.frameIndex;
    out.input_qpc = tmp.inputQpc;
    out.render_qpc = tmp.renderQpc;
    out.head_pan_deg = std::isfinite(tmp.headPanDeg) ? tmp.headPanDeg : 0.0f;
    out.head_tilt_deg = std::isfinite(tmp.headTiltDeg) ? std::clamp(tmp.headTiltDeg, -85.0f, 85.0f) : 0.0f;
    out.view_sensitivity = (std::isfinite(tmp.viewSens) && tmp.viewSens > 0.001f) ? tmp.viewSens : 0.0f;
    out.flags = tmp.flags;
    out.hudless_ptr = tmp.hudlessTexPtr;
    if (valid_quat(tmp.aircraftRot)) {
        std::memcpy(out.aircraft_rot, tmp.aircraftRot, sizeof(out.aircraft_rot));
        quat_normalize(out.aircraft_rot);
    }
    if (valid_quat(tmp.camRot)) {
        std::memcpy(out.cam_rot, tmp.camRot, sizeof(out.cam_rot));
        quat_normalize(out.cam_rot);
    }
    out.cockpit_mask_ptr = tmp.cockpitMaskTexPtr;
    out.origin_epoch = tmp.originEpoch;
    if (finite3(tmp.camPos)) {
        std::memcpy(out.cam_pos, tmp.camPos, sizeof(out.cam_pos));
        out.has_cam_pos = true;
    }
    if ((tmp.pad1 >> 16) == 0x484Cu) {
        const int16_t hx = static_cast<int16_t>(tmp.pad0 & 0xFFFFu);
        const int16_t hy = static_cast<int16_t>(tmp.pad0 >> 16);
        const int16_t hz = static_cast<int16_t>(tmp.pad1 & 0xFFFFu);
        out.head_local_pos[0] = float(hx) * 1e-4f;
        out.head_local_pos[1] = float(hy) * 1e-4f;
        out.head_local_pos[2] = float(hz) * 1e-4f;
        const float hmag = std::sqrt(dot3(out.head_local_pos, out.head_local_pos));
        if (std::isfinite(hmag) && hmag <= 0.8f) out.has_head_local = true;
    }
    out.pre_hud_ptr = tmp.preHudTexPtr;
    out.world_pre_cockpit_ptr = tmp.worldPreCockpitTexPtr;
    out.post_world_hud_ptr = tmp.postWorldHudTexPtr;
    out.world_depth_ptr = tmp.worldDepthTexPtr;
    if (out.world_depth_ptr != 0 && (tmp.flags & NO_WARP_FLAG_ACTIVE) && (tmp.flags & NO_WARP_FLAG_COCKPIT)) {
        g_last_world_depth_qpc.store(qpc_now(), std::memory_order_relaxed);
    } else if (out.world_depth_ptr == 0) {
        g_last_world_depth_qpc.store(0, std::memory_order_relaxed);
    }
    return true;
}

void note_render_event(uint32_t frame_index, int64_t qpc) {
    if (frame_index == 0) return;
    g_render_event_frame.store(frame_index, std::memory_order_release);
    g_render_event_qpc.store(qpc ? qpc : qpc_now(), std::memory_order_release);
}

bool latest_render_frame(uint32_t& out_frame_index, int64_t& out_qpc) {
    const int64_t q = g_render_event_qpc.load(std::memory_order_acquire);
    const uint32_t f = g_render_event_frame.load(std::memory_order_acquire);
    if (!q || !f) return false;
    out_frame_index = f;
    out_qpc = q;
    return true;
}

bool has_recent_render_event(double max_age_ms) {
    const int64_t q = g_render_event_qpc.load(std::memory_order_acquire);
    const uint32_t f = g_render_event_frame.load(std::memory_order_acquire);
    return q > 0 && f > 0 && ms_since(q) <= max_age_ms;
}

bool find_latest_frame(FrameRecord& out) {
    out = FrameRecord{};
    if (!g_settings.no_bridge_enable) return false;
    const void* view = ensure_ring_mapped();
    if (!view) return false;
    bool found = false;
    uint32_t best_frame = 0;
    int64_t best_qpc = 0;
    for (uint32_t i = 0; i < NO_WARP_RING_SLOTS; ++i) {
        const auto* slot_bytes = static_cast<const volatile uint8_t*>(view) + (SIZE_T(i) * sizeof(NoWarpFrameSlotV1));
        const auto* seq_ptr = reinterpret_cast<const volatile LONG*>(slot_bytes);
        NoWarpFrameSlotV1 tmp{};
        bool ok = false;
        for (int attempt = 0; attempt < kMaxSeqlockTries; ++attempt) {
            const uint32_t s1 = static_cast<uint32_t>(ReadAcquire(seq_ptr));
            if (s1 & 1u) continue;
            std::memcpy(&tmp, const_cast<const uint8_t*>(slot_bytes), sizeof(NoWarpFrameSlotV1));
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = static_cast<uint32_t>(ReadNoFence(seq_ptr));
            if (s1 == s2 && s1 != 0) {
                ok = true;
                break;
            }
        }
        if (!ok || tmp.frameIndex == 0 || tmp.renderQpc <= 0) continue;
        if (!found || int32_t(tmp.frameIndex - best_frame) > 0 ||
            (tmp.frameIndex == best_frame && tmp.renderQpc > best_qpc)) {
            best_frame = tmp.frameIndex;
            best_qpc = tmp.renderQpc;
            found = true;
        }
    }
    return found ? find_frame(best_frame, out) : false;
}

void quat_normalize(float q[4]) {
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 1e-7f && std::isfinite(n)) {
        const float inv = 1.0f / n;
        for (int i = 0; i < 4; ++i) q[i] *= inv;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }
}

void quat_mul(const float a[4], const float b[4], float out[4]) {
    const float r[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
    };
    std::memcpy(out, r, sizeof(r));
}

void quat_inv(const float q[4], float out[4]) {
    out[0] = -q[0];
    out[1] = -q[1];
    out[2] = -q[2];
    out[3] = q[3];
}

void quat_slerp(const float a[4], const float b_in[4], float t, float out[4]) {
    t = std::clamp(t, 0.0f, 1.0f);
    float b[4] = {b_in[0], b_in[1], b_in[2], b_in[3]};
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (dot < 0.0f) {
        dot = -dot;
        for (int i = 0; i < 4; ++i) b[i] = -b[i];
    }
    if (dot > 0.9995f) {
        for (int i = 0; i < 4; ++i) out[i] = a[i] + t * (b[i] - a[i]);
    } else {
        const float theta = std::acos(std::clamp(dot, -1.0f, 1.0f));
        const float sin_t = std::sin(theta);
        const float w0 = std::sin((1.0f - t) * theta) / sin_t;
        const float w1 = std::sin(t * theta) / sin_t;
        for (int i = 0; i < 4; ++i) out[i] = w0 * a[i] + w1 * b[i];
    }
    quat_normalize(out);
}

float quat_angle_rad(const float a[4], const float b[4]) {
    const float dot = std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    return 2.0f * std::acos(std::clamp(dot, 0.0f, 1.0f));
}

void quat_from_unity_euler(float tilt_deg, float pan_deg, float out[4]) {
    // Unity Quaternion.Euler(tilt_deg, pan_deg, 0) = q_y(pan) * q_x(tilt)
    const double hx = double(tilt_deg) * kDegToRad * 0.5;
    const double hy = double(pan_deg) * kDegToRad * 0.5;
    const double sx = std::sin(hx), cx = std::cos(hx);
    const double sy = std::sin(hy), cy = std::cos(hy);
    out[0] = float(cy * sx);
    out[1] = float(sy * cx);
    out[2] = float(-sy * sx);
    out[3] = float(cy * cx);
    quat_normalize(out);
}

void quat_to_rot_vec(const float dq_in[4], float out_rot_vec[3]) {
    float dq[4] = {dq_in[0], dq_in[1], dq_in[2], dq_in[3]};
    quat_normalize(dq);
    if (dq[3] < 0.0f) {
        for (int i = 0; i < 4; ++i) dq[i] = -dq[i];
    }
    const float vn = std::sqrt(dq[0] * dq[0] + dq[1] * dq[1] + dq[2] * dq[2]);
    if (vn < 1e-7f) {
        out_rot_vec[0] = out_rot_vec[1] = out_rot_vec[2] = 0.0f;
        return;
    }
    const float angle = 2.0f * std::atan2(vn, dq[3]);
    const float scale = angle / vn;
    out_rot_vec[0] = dq[0] * scale;
    out_rot_vec[1] = dq[1] * scale;
    out_rot_vec[2] = dq[2] * scale;
}

void quat_rotate_vec(const float q[4], const float v[3], float out[3]) {
    const float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    const float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    const float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

bool sample_ring_pose(int64_t target_qpc, uint32_t expected_epoch, InterpolatedRingPose& out) {
    out = InterpolatedRingPose{};
    const void* view = ensure_ring_mapped();
    if (!view || target_qpc <= 0) return false;

    FrameRecord recs[NO_WARP_RING_SLOTS];
    int n = 0;
    for (uint32_t idx = 0; idx < NO_WARP_RING_SLOTS; ++idx) {
        const auto* slot_bytes = static_cast<const volatile uint8_t*>(view) + (SIZE_T(idx) * sizeof(NoWarpFrameSlotV1));
        const auto* seq_ptr = reinterpret_cast<const volatile LONG*>(slot_bytes);
        NoWarpFrameSlotV1 tmp{};
        bool ok = false;
        for (int attempt = 0; attempt < kMaxSeqlockTries; ++attempt) {
            const uint32_t s1 = static_cast<uint32_t>(ReadAcquire(seq_ptr));
            if (s1 & 1u) continue;
            std::memcpy(&tmp, const_cast<const uint8_t*>(slot_bytes), sizeof(NoWarpFrameSlotV1));
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = static_cast<uint32_t>(ReadNoFence(seq_ptr));
            if (s1 == s2 && s1 != 0) {
                ok = true;
                break;
            }
        }
        if (!ok || tmp.renderQpc <= 0) continue;
        if (!(tmp.flags & NO_WARP_FLAG_ACTIVE) || !(tmp.flags & NO_WARP_FLAG_COCKPIT)) continue;
        if (!valid_quat(tmp.aircraftRot) || !valid_quat(tmp.camRot)) continue;

        FrameRecord r;
        r.valid = true;
        r.frame_index = tmp.frameIndex;
        r.render_qpc = tmp.renderQpc;
        r.origin_epoch = tmp.originEpoch;
        r.head_pan_deg = std::isfinite(tmp.headPanDeg) ? tmp.headPanDeg : 0.0f;
        r.head_tilt_deg = std::isfinite(tmp.headTiltDeg) ? std::clamp(tmp.headTiltDeg, -85.0f, 85.0f) : 0.0f;
        std::memcpy(r.aircraft_rot, tmp.aircraftRot, sizeof(r.aircraft_rot));
        std::memcpy(r.cam_rot, tmp.camRot, sizeof(r.cam_rot));
        quat_normalize(r.aircraft_rot);
        quat_normalize(r.cam_rot);
        if (finite3(tmp.camPos)) {
            std::memcpy(r.cam_pos, tmp.camPos, sizeof(r.cam_pos));
            r.has_cam_pos = true;
        }
        recs[n++] = r;
    }
    if (n == 0) return false;

    // Insertion sort by render_qpc ascending (n <= 16).
    for (int i = 1; i < n; ++i) {
        FrameRecord key = recs[i];
        int j = i - 1;
        while (j >= 0 && recs[j].render_qpc > key.render_qpc) {
            recs[j + 1] = recs[j];
            --j;
        }
        recs[j + 1] = key;
    }

    auto fill_exact = [&](const FrameRecord& r, bool clamped_newest) {
        out.valid = true;
        out.clamped_newest = clamped_newest;
        std::memcpy(out.aircraft_rot, r.aircraft_rot, sizeof(out.aircraft_rot));
        std::memcpy(out.cam_rot, r.cam_rot, sizeof(out.cam_rot));
        out.has_cam_pos = r.has_cam_pos && (r.origin_epoch == expected_epoch);
        if (out.has_cam_pos) std::memcpy(out.cam_pos, r.cam_pos, sizeof(out.cam_pos));
        out.head_pan_deg = r.head_pan_deg;
        out.head_tilt_deg = r.head_tilt_deg;
    };

    if (target_qpc >= recs[n - 1].render_qpc) {
        fill_exact(recs[n - 1], true);
        return true;
    }
    if (target_qpc <= recs[0].render_qpc) {
        fill_exact(recs[0], false);
        return true;
    }

    for (int i = 0; i + 1 < n; ++i) {
        const FrameRecord& a = recs[i];
        const FrameRecord& b = recs[i + 1];
        if (target_qpc >= a.render_qpc && target_qpc <= b.render_qpc) {
            const int64_t span = b.render_qpc - a.render_qpc;
            const double span_ms = double(span) * 1000.0 / double(std::max<int64_t>(1, qpc_freq()));
            // Do not interpolate across large pauses (> 250 ms) or sudden camera cuts (> 25 deg).
            if (span <= 0 || span_ms > 250.0 || quat_angle_rad(a.aircraft_rot, b.aircraft_rot) > float(25.0 * kDegToRad)) {
                fill_exact(b, false);
                return true;
            }
            const float u = float(std::clamp(double(target_qpc - a.render_qpc) / double(span), 0.0, 1.0));
            out.valid = true;
            out.clamped_newest = false;
            quat_slerp(a.aircraft_rot, b.aircraft_rot, u, out.aircraft_rot);
            quat_slerp(a.cam_rot, b.cam_rot, u, out.cam_rot);
            if (a.has_cam_pos && b.has_cam_pos &&
                a.origin_epoch == expected_epoch && b.origin_epoch == expected_epoch) {
                const float dp[3] = {b.cam_pos[0] - a.cam_pos[0], b.cam_pos[1] - a.cam_pos[1], b.cam_pos[2] - a.cam_pos[2]};
                const float step_m = std::sqrt(dot3(dp, dp));
                if (std::isfinite(step_m) && step_m < 60.0f) {
                    for (int k = 0; k < 3; ++k) out.cam_pos[k] = a.cam_pos[k] + dp[k] * u;
                    out.has_cam_pos = true;
                }
            }
            out.head_pan_deg = a.head_pan_deg + (b.head_pan_deg - a.head_pan_deg) * u;
            out.head_tilt_deg = a.head_tilt_deg + (b.head_tilt_deg - a.head_tilt_deg) * u;
            return true;
        }
    }
    fill_exact(recs[n - 1], true);
    return true;
}

void V7Controller::reset() {
    init_ = false;
    last_frame_idx_ = 0;
    last_epoch_ = 0;
    last_render_qpc_ = 0;
    last_at_qpc_ = 0;
    last_play_qpc_ = 0;
    last_mouse_move_qpc_ = 0;
    ema_dt_ms_ = 33.3;
    ema_pipe_ms_ = 16.0;
    d_interp_ms_ = 45.0;
    mouse_init_ = false;
    was_mouse_look_ = false;
    eye_blend_ = 1.0;
    hist_next_ = 0;
    hist_n_ = 0;
}

int64_t V7Controller::estimate_play_qpc(int64_t at_qpc, int64_t freq) const {
    if (!init_ || freq <= 0) return 0;
    int64_t p = at_qpc - int64_t(d_interp_ms_ * double(freq) / 1000.0);
    if (last_play_qpc_ > 0 && p < last_play_qpc_) p = last_play_qpc_;
    return p;
}

void V7Controller::record_target(int64_t qpc, float pan_deg, float tilt_deg) {
    if (hist_n_ > 0 && qpc <= hist_[(hist_next_ + kHist - 1) % kHist].qpc) return;
    hist_[hist_next_] = HistEntry{qpc, pan_deg, tilt_deg};
    hist_next_ = (hist_next_ + 1) % kHist;
    hist_n_ = std::min(hist_n_ + 1, kHist);
}

bool V7Controller::lookup_target(int64_t qpc, float& out_pan, float& out_tilt) const {
    if (hist_n_ == 0 || qpc <= 0) return false;
    const int oldest = (hist_next_ + kHist - hist_n_) % kHist;
    const HistEntry& first = hist_[oldest];
    const HistEntry& last = hist_[(hist_next_ + kHist - 1) % kHist];
    if (qpc < first.qpc) return false;
    if (qpc >= last.qpc) {
        out_pan = last.pan_deg;
        out_tilt = last.tilt_deg;
        return true;
    }
    int lo = 0, hi = hist_n_ - 1;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (hist_[(oldest + mid) % kHist].qpc <= qpc)
            lo = mid;
        else
            hi = mid;
    }
    const HistEntry& a = hist_[(oldest + lo) % kHist];
    const HistEntry& b = hist_[(oldest + hi) % kHist];
    const double t = b.qpc > a.qpc ? double(qpc - a.qpc) / double(b.qpc - a.qpc) : 0.0;
    out_pan = float(a.pan_deg + (b.pan_deg - a.pan_deg) * t);
    out_tilt = float(a.tilt_deg + (b.tilt_deg - a.tilt_deg) * t);
    return true;
}

V7WarpResult V7Controller::compute(int64_t at_qpc, int64_t freq, const Snapshot& frame,
                                   int64_t live_mx, int64_t live_my,
                                   float deg_per_cnt_pan, float deg_per_cnt_tilt,
                                   float max_angle_rad, float reach,
                                   bool allow_translate,
                                   bool four_layer) {
    V7WarpResult res;
    if (!frame.valid || !frame.cockpit || freq <= 0 || !valid_quat(frame.cam_rot) || !valid_quat(frame.aircraft_rot)) {
        reset();
        return res;
    }

    const double qpc_to_ms = 1000.0 / double(freq);
    const double tick_dt_s = (init_ && at_qpc > last_at_qpc_)
                                 ? std::clamp(double(at_qpc - last_at_qpc_) / double(freq), 0.001, 0.1)
                                 : 0.008333;
    // FloatingOrigin.ShiftRoots is a pure world-space translation (zero change to rotation), so never reset
    // the interpolation clock on origin_epoch increments — only reset on init or >250ms pause!
    const bool reset_clock = !init_ || (at_qpc - last_at_qpc_) > freq / 4;
    const bool new_frame = !init_ || frame.frame_index != last_frame_idx_;

    if (reset_clock) {
        ema_dt_ms_ = 33.3;
        ema_pipe_ms_ = (frame.render_qpc > 0 && at_qpc > frame.render_qpc)
                           ? std::clamp(double(at_qpc - frame.render_qpc) * qpc_to_ms, 4.0, 45.0)
                           : 16.0;
        d_interp_ms_ = std::clamp(ema_pipe_ms_ + 1.2 * ema_dt_ms_, 28.0, 85.0);
        last_play_qpc_ = 0;
        hist_next_ = hist_n_ = 0;
    } else if (new_frame && frame.render_qpc > 0) {
        if (last_render_qpc_ > 0 && frame.render_qpc > last_render_qpc_) {
            const double raw_dt = std::clamp(double(frame.render_qpc - last_render_qpc_) * qpc_to_ms, 8.0, 70.0);
            ema_dt_ms_ += (raw_dt - ema_dt_ms_) * 0.08;
        }
        if (at_qpc > frame.render_qpc) {
            const double raw_pipe = std::clamp(double(at_qpc - frame.render_qpc) * qpc_to_ms, 4.0, 50.0);
            ema_pipe_ms_ += (raw_pipe - ema_pipe_ms_) * 0.08;
        }
    }

    // Gently adapt d_interp_ms (at most 0.15 ms per distinct display tick so t_play remains strictly monotonic).
    // Keep t_play <= 55 ms behind render_qpc so backward aircraft warp stays <= ~3.5 deg even at 20 fps.
    if (!init_ || at_qpc > last_at_qpc_) {
        const double wanted_delay = std::clamp(ema_pipe_ms_ + std::min(55.0, 1.20 * ema_dt_ms_), 26.0, 95.0);
        const double max_step = 0.15;
        d_interp_ms_ += std::clamp(wanted_delay - d_interp_ms_, -max_step, max_step);
    }

    int64_t play_qpc = at_qpc - int64_t(d_interp_ms_ * double(freq) / 1000.0);
    if (!reset_clock && last_play_qpc_ > 0 && play_qpc < last_play_qpc_) {
        play_qpc = last_play_qpc_;
    }

    // 1. Always-on aircraft quaternion interpolation from the 16-slot ring buffer.
    InterpolatedRingPose ring_pose;
    float q_ac_target[4];
    if (sample_ring_pose(play_qpc, frame.origin_epoch, ring_pose) && ring_pose.valid) {
        std::memcpy(q_ac_target, ring_pose.aircraft_rot, sizeof(q_ac_target));
    } else {
        std::memcpy(q_ac_target, frame.aircraft_rot, sizeof(q_ac_target));
    }

    // 2. Head target orientation:
    //    - TrackIR active: smoothly interpolate head pose from the ring buffer alongside aircraft pose.
    //    - Mouse Free Look active: exact closed-form live mouse integrator clamped to [-165,165] / [-65,65],
    //      drift-locked to frame N's exact headPanDeg/headTiltDeg (zero timestamp-jitter snaps, 0 ms extra latency).
    //    - Free Look OFF: hold frame's exact head orientation (0 deg head delta) and lock cockpit via depth mask.
    const bool trackir = frame.trackir;
    const bool mouse_look = frame.mouse_look && !trackir;
    float q_head_target[4];

    // Exact rendered head orientation relative to aircraft cockpit: q_head_N = inv(q_ac_N) * q_cam_N.
    float inv_ac_n[4], q_head_n[4];
    quat_inv(frame.aircraft_rot, inv_ac_n);
    quat_mul(inv_ac_n, frame.cam_rot, q_head_n);
    quat_normalize(q_head_n);

    if (trackir) {
        mouse_init_ = false;
        was_mouse_look_ = false;
        if (ring_pose.valid) {
            // ring_pose.cam_rot already contains exact aircraft * TrackIR head rotation!
            float inv_cam_n[4], dq[4];
            quat_inv(frame.cam_rot, inv_cam_n);
            quat_mul(inv_cam_n, ring_pose.cam_rot, dq);
            quat_to_rot_vec(dq, res.rot_vec);
            const float ang = std::sqrt(dot3(res.rot_vec, res.rot_vec));
            if (ang > max_angle_rad && ang > 1e-7f) {
                const float k = max_angle_rad / ang;
                for (int i = 0; i < 3; ++i) res.rot_vec[i] *= k;
            }
            // V8: Layer 2 Cockpit head-only delta rotation for TrackIR = inv(q_head_N) * (inv(q_ac_interp) * q_cam_interp).
            float inv_ac_t[4], q_head_t[4], inv_head_n[4], dq_head[4];
            quat_inv(ring_pose.aircraft_rot, inv_ac_t);
            quat_mul(inv_ac_t, ring_pose.cam_rot, q_head_t);
            quat_inv(q_head_n, inv_head_n);
            quat_mul(inv_head_n, q_head_t, dq_head);
            quat_to_rot_vec(dq_head, res.head_rot_vec);
            const float hang = std::sqrt(dot3(res.head_rot_vec, res.head_rot_vec));
            if (hang > max_angle_rad && hang > 1e-7f) {
                const float k = max_angle_rad / hang;
                for (int i = 0; i < 3; ++i) res.head_rot_vec[i] *= k;
            }
            res.valid = finite3(res.rot_vec) && finite3(res.head_rot_vec);
            res.use_cockpit_mask = false;
            res.play_qpc = play_qpc;
            std::memcpy(res.target_cam_rot, ring_pose.cam_rot, sizeof(res.target_cam_rot));
            // V8: In 4-layer mode, Layer 1 has no cockpit so full 6-DoF ground translation stays active during TrackIR too!
            const bool have_pos_tir = (ring_pose.has_cam_pos && frame.has_cam_pos) || (frame.has_vel && frame.render_qpc > 0);
            const double want_eye_tir = (allow_translate && four_layer && have_pos_tir) ? 1.0 : 0.0;
            if (!init_ || at_qpc > last_at_qpc_) {
                const double step = std::clamp(tick_dt_s / 0.030, 0.02, 1.0);
                eye_blend_ += std::clamp(want_eye_tir - eye_blend_, -step, step);
            }
            res.eye_blend = float(eye_blend_);
            if (allow_translate && four_layer && eye_blend_ > 1e-4 && have_pos_tir) {
                float local_eye[3] = {0.0f, 0.0f, 0.0f};
                bool ok_eye = false;
                if (ring_pose.has_cam_pos && frame.has_cam_pos) {
                    const float dw[3] = {ring_pose.cam_pos[0] - frame.cam_pos[0], ring_pose.cam_pos[1] - frame.cam_pos[1], ring_pose.cam_pos[2] - frame.cam_pos[2]};
                    const float d = std::sqrt(dot3(dw, dw));
                    if (std::isfinite(d) && d < 60.0f) {
                        quat_rotate_vec(inv_cam_n, dw, local_eye);
                        ok_eye = true;
                    }
                } else if (frame.has_vel && frame.render_qpc > 0) {
                    const float dt_s = float(std::clamp(double(play_qpc - frame.render_qpc) / double(freq), -0.10, 0.05));
                    for (int k = 0; k < 3; ++k) local_eye[k] = frame.vel_local[k] * dt_s;
                    ok_eye = finite3(local_eye);
                }
                if (ok_eye) {
                    const float dist = std::sqrt(dot3(local_eye, local_eye));
                    const float max_shift = std::clamp(g_settings.no_bridge_max_shift_m, 0.0f, 25.0f);
                    if (std::isfinite(dist) && dist < 60.0f && max_shift > 0.0f) {
                        const float sc = float(eye_blend_) * (dist > max_shift && dist > 1e-6f ? (max_shift / dist) : 1.0f);
                        for (int k = 0; k < 3; ++k) res.eye[k] = local_eye[k] * sc;
                        if (!finite3(res.eye)) res.eye[0] = res.eye[1] = res.eye[2] = 0.0f;
                    }
                }
            }
            // V8.3: Derive exact world-space target pose from the actual clamped rot_vec & eye so Frame prev matches Frame N bit-for-bit.
            {
                const float r_ang = std::sqrt(dot3(res.rot_vec, res.rot_vec));
                if (r_ang > 1e-7f) {
                    const float h = 0.5f * r_ang;
                    const float s = std::sin(h) / r_ang;
                    const float q_step[4] = {res.rot_vec[0] * s, res.rot_vec[1] * s, res.rot_vec[2] * s, std::cos(h)};
                    quat_mul(frame.cam_rot, q_step, res.target_cam_rot);
                    quat_normalize(res.target_cam_rot);
                } else {
                    std::memcpy(res.target_cam_rot, frame.cam_rot, sizeof(res.target_cam_rot));
                }
                if (frame.has_cam_pos) {
                    float wdw[3];
                    quat_rotate_vec(frame.cam_rot, res.eye, wdw);
                    for (int k = 0; k < 3; ++k) res.target_cam_pos[k] = frame.cam_pos[k] + wdw[k];
                    res.has_target_pos = finite3(res.target_cam_pos);
                }
            }
            res.target_pan_deg = ring_pose.head_pan_deg;
            res.target_tilt_deg = ring_pose.head_tilt_deg;
            res.interp_delay_ms = d_interp_ms_;
            init_ = true;
            last_frame_idx_ = frame.frame_index;
            last_epoch_ = frame.origin_epoch;
            if (frame.render_qpc > 0) last_render_qpc_ = frame.render_qpc;
            last_at_qpc_ = at_qpc;
            last_play_qpc_ = play_qpc;
            return res;
        }
        quat_from_unity_euler(frame.head_tilt_deg, frame.head_pan_deg, q_head_target);
        res.target_pan_deg = frame.head_pan_deg;
        res.target_tilt_deg = frame.head_tilt_deg;
    } else if (mouse_look) {
        if (!mouse_init_ || !was_mouse_look_) {
            last_mx_ = live_mx;
            last_my_ = live_my;
            smooth_mx_ = double(live_mx);
            smooth_my_ = double(live_my);
            // Seed live target angle from frame N's exact head angle plus any mouse counts received
            // since frame N's input poll so Free Look starts at true 0 ms live latency (not 1-frame delayed).
            int64_t ref_mx = live_mx, ref_my = live_my;
            bool ref_ok = false;
            if (frame.input_qpc > 0 && camera::mouse_at(frame.input_qpc, ref_mx, ref_my, &ref_ok) && ref_ok) {
                const double r = double(std::clamp(reach, 0.0f, 1.0f));
                target_pan_deg_ = std::clamp(double(frame.head_pan_deg) + double(live_mx - ref_mx) * double(deg_per_cnt_pan) * r, -165.0, 165.0);
                target_tilt_deg_ = std::clamp(double(frame.head_tilt_deg) + double(live_my - ref_my) * double(deg_per_cnt_tilt) * r, -65.0, 65.0);
            } else {
                target_pan_deg_ = double(std::clamp(frame.head_pan_deg, -165.0f, 165.0f));
                target_tilt_deg_ = double(std::clamp(frame.head_tilt_deg, -65.0f, 65.0f));
            }
            last_frame_pan_deg_ = frame.head_pan_deg;
            last_frame_tilt_deg_ = frame.head_tilt_deg;
            last_mouse_move_qpc_ = at_qpc;
            mouse_init_ = true;
            hist_next_ = hist_n_ = 0;
        } else {
            const int64_t raw_dx = live_mx - last_mx_;
            const int64_t raw_dy = live_my - last_my_;
            if (raw_dx != 0 || raw_dy != 0) last_mouse_move_qpc_ = at_qpc;

            const double prev_sx = smooth_mx_;
            const double prev_sy = smooth_my_;
            const double step_cnt = std::hypot(double(raw_dx), double(raw_dy));
            if (step_cnt > 2.0) {
                smooth_mx_ = double(live_mx);
                smooth_my_ = double(live_my);
            } else {
                constexpr double kSlowTauS = 0.0045;
                const double alpha = 1.0 - std::exp(-tick_dt_s / kSlowTauS);
                smooth_mx_ += (double(live_mx) - smooth_mx_) * alpha;
                smooth_my_ += (double(live_my) - smooth_my_) * alpha;
            }
            const double dsx = smooth_mx_ - prev_sx;
            const double dsy = smooth_my_ - prev_sy;
            last_mx_ = live_mx;
            last_my_ = live_my;

            const double r = double(std::clamp(reach, 0.0f, 1.0f));
            target_pan_deg_ = std::clamp(target_pan_deg_ + dsx * double(deg_per_cnt_pan) * r, -165.0, 165.0);
            target_tilt_deg_ = std::clamp(target_tilt_deg_ + dsy * double(deg_per_cnt_tilt) * r, -65.0, 65.0);

            // Drift-lock against frame N's exact rendered headPanDeg / headTiltDeg once per new Unity frame.
            if (new_frame) {
                const bool mouse_quiet = (at_qpc - last_mouse_move_qpc_) > (freq * 25) / 1000;
                const bool frame_quiet = std::fabs(frame.head_pan_deg - last_frame_pan_deg_) < 0.03f &&
                                         std::fabs(frame.head_tilt_deg - last_frame_tilt_deg_) < 0.03f;
                if (mouse_quiet && frame_quiet) {
                    // Mouse & Unity both settled: exact lock eliminates any residual offset with 0 overshoot.
                    const double ep = double(frame.head_pan_deg) - target_pan_deg_;
                    const double et = double(frame.head_tilt_deg) - target_tilt_deg_;
                    if (std::fabs(ep) < 0.35 || std::fabs(ep) > 10.0) target_pan_deg_ = double(frame.head_pan_deg);
                    else target_pan_deg_ += std::clamp(ep * 0.35, -0.5, 0.5);
                    if (std::fabs(et) < 0.35 || std::fabs(et) > 10.0) target_tilt_deg_ = double(frame.head_tilt_deg);
                    else target_tilt_deg_ += std::clamp(et * 0.35, -0.5, 0.5);
                } else {
                    // While moving: compare frame N's exact pan/tilt against what we aimed at frame.input_qpc.
                    // Tiny bounded bleed (<= 0.10 deg/frame) prevents long-term drift while staying 100% immune
                    // to Rewired polling jitter; sudden > 15 deg Center/padlock jumps resync immediately.
                    float hp = 0.0f, ht = 0.0f;
                    const int64_t ref_t = frame.input_qpc > 0 ? frame.input_qpc
                                                              : (frame.render_qpc > 0 ? frame.render_qpc - (freq * 25) / 1000 : 0);
                    if (ref_t > 0 && lookup_target(ref_t, hp, ht)) {
                        if (std::fabs(frame.head_pan_deg) < 162.0f) {
                            const double ep = double(frame.head_pan_deg - hp);
                            if (std::fabs(ep) > 15.0) target_pan_deg_ = std::clamp(target_pan_deg_ + ep, -165.0, 165.0);
                            else target_pan_deg_ = std::clamp(target_pan_deg_ + std::clamp(ep * 0.05, -0.10, 0.10), -165.0, 165.0);
                        }
                        if (std::fabs(frame.head_tilt_deg) < 62.0f) {
                            const double et = double(frame.head_tilt_deg - ht);
                            if (std::fabs(et) > 15.0) target_tilt_deg_ = std::clamp(target_tilt_deg_ + et, -65.0, 65.0);
                            else target_tilt_deg_ = std::clamp(target_tilt_deg_ + std::clamp(et * 0.05, -0.10, 0.10), -65.0, 65.0);
                        }
                    }
                }
                last_frame_pan_deg_ = frame.head_pan_deg;
                last_frame_tilt_deg_ = frame.head_tilt_deg;
            }
        }
        record_target(at_qpc, float(target_pan_deg_), float(target_tilt_deg_));
        quat_from_unity_euler(float(target_tilt_deg_), float(target_pan_deg_), q_head_target);
        res.target_pan_deg = float(target_pan_deg_);
        res.target_tilt_deg = float(target_tilt_deg_);
    } else {
        mouse_init_ = false;
        target_pan_deg_ = double(frame.head_pan_deg);
        target_tilt_deg_ = double(frame.head_tilt_deg);
        quat_from_unity_euler(frame.head_tilt_deg, frame.head_pan_deg, q_head_target);
        res.target_pan_deg = frame.head_pan_deg;
        res.target_tilt_deg = frame.head_tilt_deg;
    }

    was_mouse_look_ = mouse_look;

    // 3. Compose world-space target camera = q_aircraft_interp * q_head_target, then compute
    //    exact camera-local delta rotation dq = inv(q_cam_N) * q_cam_target.
    float q_cam_target[4], inv_cam_n[4], dq[4];
    quat_mul(q_ac_target, q_head_target, q_cam_target);
    quat_inv(frame.cam_rot, inv_cam_n);
    quat_mul(inv_cam_n, q_cam_target, dq);
    quat_to_rot_vec(dq, res.rot_vec);

    const float ang = std::sqrt(dot3(res.rot_vec, res.rot_vec));
    if (ang > max_angle_rad && ang > 1e-7f) {
        const float k = max_angle_rad / ang;
        for (int i = 0; i < 3; ++i) res.rot_vec[i] *= k;
    }

    // V8: Layer 2 (Cockpit RGBA) pure head-only delta rotation: dq_head = inv(q_head_N) * q_head_target.
    // Exactly (0, 0, 0) when not Free Looking (bolted at 0.00 px during banking!), and smooth 120 Hz head pan/tilt
    // during Free Look independent of aircraft roll/pitch and 6-DoF ground translation!
    if (mouse_look) {
        float inv_head_n[4], dq_head[4];
        quat_inv(q_head_n, inv_head_n);
        quat_mul(inv_head_n, q_head_target, dq_head);
        quat_to_rot_vec(dq_head, res.head_rot_vec);
        const float hang = std::sqrt(dot3(res.head_rot_vec, res.head_rot_vec));
        if (hang > max_angle_rad && hang > 1e-7f) {
            const float k = max_angle_rad / hang;
            for (int i = 0; i < 3; ++i) res.head_rot_vec[i] *= k;
        }
    } else {
        res.head_rot_vec[0] = res.head_rot_vec[1] = res.head_rot_vec[2] = 0.0f;
    }

    res.valid = finite3(res.rot_vec) && finite3(res.head_rot_vec);
    // Lock cockpit interior at 0 px whenever the pilot's head is not turning (outside world rotates smoothly at 120 Hz).
    res.use_cockpit_mask = !mouse_look && !trackir && !frame.head_moving;
    res.play_qpc = play_qpc;
    std::memcpy(res.target_cam_rot, q_cam_target, sizeof(res.target_cam_rot));

    // 4. V8: 6-DoF interpolated world-space camera translation for smooth low-altitude ground motion!
    //    - In V8 four_layer mode: Layer 1 is 100% unoccluded outside world (no cockpit in it!), so full 6-DoF
    //      ground translation stays active AT ALL TIMES — including Free Look & looking 90 deg sideways!
    //    - In legacy single-layer mode: ramped to 0 during Free Look so unmasked cockpit never distorts.
    const bool have_pos_delta = ring_pose.valid && ((ring_pose.has_cam_pos && frame.has_cam_pos) || (frame.has_vel && frame.render_qpc > 0));
    const double want_eye = (allow_translate && (four_layer || res.use_cockpit_mask) && have_pos_delta) ? 1.0 : 0.0;
    if (!init_ || at_qpc > last_at_qpc_) {
        const double step = std::clamp(tick_dt_s / 0.030, 0.02, 1.0);
        eye_blend_ += std::clamp(want_eye - eye_blend_, -step, step);
    }
    res.eye_blend = float(eye_blend_);
    if (allow_translate && eye_blend_ > 1e-4 && have_pos_delta) {
        float local_eye[3] = {0.0f, 0.0f, 0.0f};
        bool ok_eye = false;
        if (ring_pose.has_cam_pos && frame.has_cam_pos) {
            const float dw[3] = {
                ring_pose.cam_pos[0] - frame.cam_pos[0],
                ring_pose.cam_pos[1] - frame.cam_pos[1],
                ring_pose.cam_pos[2] - frame.cam_pos[2],
            };
            const float dist = std::sqrt(dot3(dw, dw));
            if (std::isfinite(dist) && dist < 60.0f) {
                quat_rotate_vec(inv_cam_n, dw, local_eye);
                ok_eye = true;
            }
        } else if (frame.has_vel && frame.render_qpc > 0) {
            const float dt_s = float(std::clamp(double(play_qpc - frame.render_qpc) / double(freq), -0.10, 0.05));
            for (int k = 0; k < 3; ++k) local_eye[k] = frame.vel_local[k] * dt_s;
            ok_eye = finite3(local_eye);
        }
        if (ok_eye) {
            const float dist = std::sqrt(dot3(local_eye, local_eye));
            const float max_shift = std::clamp(g_settings.no_bridge_max_shift_m, 0.0f, 25.0f);
            if (std::isfinite(dist) && dist < 60.0f && max_shift > 0.0f) {
                const float scale = float(eye_blend_) * (dist > max_shift && dist > 1e-6f ? (max_shift / dist) : 1.0f);
                for (int k = 0; k < 3; ++k) res.eye[k] = local_eye[k] * scale;
                if (!finite3(res.eye)) res.eye[0] = res.eye[1] = res.eye[2] = 0.0f;
            }
        }
    }
    // V8.3: Derive exact world-space target pose from the actual clamped rot_vec & eye so Frame prev matches Frame N bit-for-bit.
    {
        const float r_ang = std::sqrt(dot3(res.rot_vec, res.rot_vec));
        if (r_ang > 1e-7f) {
            const float h = 0.5f * r_ang;
            const float s = std::sin(h) / r_ang;
            const float q_step[4] = {res.rot_vec[0] * s, res.rot_vec[1] * s, res.rot_vec[2] * s, std::cos(h)};
            quat_mul(frame.cam_rot, q_step, res.target_cam_rot);
            quat_normalize(res.target_cam_rot);
        } else {
            std::memcpy(res.target_cam_rot, frame.cam_rot, sizeof(res.target_cam_rot));
        }
        if (frame.has_cam_pos) {
            float wdw[3];
            quat_rotate_vec(frame.cam_rot, res.eye, wdw);
            for (int k = 0; k < 3; ++k) res.target_cam_pos[k] = frame.cam_pos[k] + wdw[k];
            res.has_target_pos = finite3(res.target_cam_pos);
        }
    }
    res.interp_delay_ms = d_interp_ms_;

    init_ = true;
    last_frame_idx_ = frame.frame_index;
    last_epoch_ = frame.origin_epoch;
    if (frame.render_qpc > 0) last_render_qpc_ = frame.render_qpc;
    last_at_qpc_ = at_qpc;
    last_play_qpc_ = play_qpc;
    return res;
}

Snapshot capture_snapshot() {
    Snapshot snap;
    if (!g_settings.no_bridge_enable) return snap;

    NoWarpTelemetryV1 pkt{};
    // V6: Allow up to 1000 ms packet age (matching wanted_until) so brief MP CPU/GC/network stalls
    // hold the last valid frame smoothly instead of tearing down the overlay at 250 ms.
    if (!read(pkt, 1000.0)) {
        g_active.store(false, std::memory_order_relaxed);
        return snap;
    }

    const bool active = (pkt.flags & NO_WARP_FLAG_ACTIVE) != 0;
    const bool cockpit = (pkt.flags & NO_WARP_FLAG_COCKPIT) != 0;
    const bool has_rb = (pkt.flags & NO_WARP_FLAG_HAS_RB) != 0;
    const bool has_vel = (pkt.flags & NO_WARP_FLAG_HAS_VEL) != 0;
    const bool shifted = (pkt.flags & NO_WARP_FLAG_ORIGIN_SHIFTED) != 0;
    const bool head_moving = (pkt.flags & NO_WARP_FLAG_HEAD_MOVING) != 0;
    const bool mouse_look = (pkt.flags & NO_WARP_FLAG_MOUSE_LOOK) != 0;

    // Select world-space angular velocity source (rad/s).
    const float* w_src = pkt.camAngularVel;
    if (g_settings.no_bridge_omega_source == 2) {
        w_src = has_rb ? pkt.rbAngularVel : pkt.camAngularVel;
    } else if (g_settings.no_bridge_omega_source == 1) {
        w_src = pkt.camAngularVel;
    } else {
        // Auto: prefer authoritative rigidbody angular velocity inside the cockpit unless free-cam/head is moving.
        w_src = (cockpit && has_rb && !head_moving) ? pkt.rbAngularVel : pkt.camAngularVel;
    }

    const float v_zero[3] = {};
    const float* v_src = has_vel ? pkt.linearVel : v_zero;
    update_status_from_packet(pkt, w_src, v_src);

    // Skip inactive states, selection (5) and encyclopedia (7) cameras.
    // V6: On FloatingOrigin.ShiftRoots, still suppress velocity extrapolation when mouse_look is OFF,
    // but keep snap.valid true during active mouse_look (with zeroed velocities) so Free Look never snaps to 0 deg mid-pan.
    if (!active || (shifted && !mouse_look) || pkt.cameraMode == 5 || pkt.cameraMode == 7) return snap;
    if (!valid_basis(pkt.camRight, pkt.camUp, pkt.camForward)) return snap;
    if (!finite3(w_src) || !finite3(v_src)) return snap;

    snap.valid = true;
    snap.cockpit = cockpit;
    snap.has_rb = has_rb;
    snap.has_vel = has_vel;
    snap.head_moving = head_moving;
    snap.mouse_look = mouse_look;
    snap.allow_overlay = (pkt.flags & NO_WARP_FLAG_ALLOW_OVERLAY) != 0;
    snap.trackir = (pkt.flags & NO_WARP_FLAG_TRACKIR) != 0;
    if (valid_quat(pkt.camRot)) {
        std::memcpy(snap.cam_rot, pkt.camRot, sizeof(snap.cam_rot));
        quat_normalize(snap.cam_rot);
        std::memcpy(snap.aircraft_rot, snap.cam_rot, sizeof(snap.aircraft_rot));
    }
    snap.render_qpc = pkt.qpcTimestamp;
    snap.view_sensitivity = (std::isfinite(pkt.reserved[0]) && pkt.reserved[0] > 0.001f) ? pkt.reserved[0] : 0.0f;
    snap.view_smoothing = (std::isfinite(pkt.reserved[1]) && pkt.reserved[1] >= 0.0f) ? pkt.reserved[1] : 0.0f;
    snap.head_pan_deg = std::isfinite(pkt.headPanDeg) ? pkt.headPanDeg : 0.0f;
    snap.head_tilt_deg = std::isfinite(pkt.headTiltDeg) ? std::clamp(pkt.headTiltDeg, -85.0f, 85.0f) : 0.0f;
    int64_t in_qpc = 0;
    std::memcpy(&in_qpc, &pkt.reserved[2], sizeof(in_qpc));
    snap.input_qpc = in_qpc;
    snap.frame_index = pkt.frameIndex;
    snap.origin_epoch = pkt.originEpoch;
    snap.camera_mode = pkt.cameraMode;
    snap.qpc = pkt.qpcTimestamp;
    snap.qpc_freq = pkt.qpcFrequency;
    snap.vfov = (std::isfinite(pkt.fovDeg) && pkt.fovDeg > 5.0f && pkt.fovDeg < 170.0f)
                    ? float(double(pkt.fovDeg) * kDegToRad)
                    : 0.0f;
    snap.aspect = (std::isfinite(pkt.aspect) && pkt.aspect > 0.2f && pkt.aspect < 10.0f) ? pkt.aspect : 0.0f;
    snap.near_clip = (std::isfinite(pkt.nearClip) && pkt.nearClip > 1e-5f) ? pkt.nearClip : 0.1f;
    snap.far_clip = (std::isfinite(pkt.farClip) && pkt.farClip > snap.near_clip * 2.0f) ? pkt.farClip : 1000.0f;
    if (finite3(&pkt.reserved[4])) {
        const float hmag = std::sqrt(dot3(&pkt.reserved[4], &pkt.reserved[4]));
        if (std::isfinite(hmag) && hmag <= 0.8f) {
            snap.head_local_pos[0] = pkt.reserved[4];
            snap.head_local_pos[1] = pkt.reserved[5];
            snap.head_local_pos[2] = pkt.reserved[6];
            snap.has_head_local = true;
        }
    }
    if (std::isfinite(pkt.reserved[7]) && pkt.reserved[7] > 1e-4f && pkt.reserved[7] < 5.0f &&
        std::isfinite(pkt.reserved[8]) && pkt.reserved[8] > pkt.reserved[7] * 2.0f && pkt.reserved[8] < 5000.0f) {
        snap.cockpit_near = pkt.reserved[7];
        snap.cockpit_far = pkt.reserved[8];
    }

    // Project world-space angular and linear velocities into camera-local LH basis (+X right, +Y up, +Z fwd).
    // Zero velocities across an origin-shift frame so only pure rotational mouse look remains active.
    if (!shifted) {
        snap.omega_local[0] = dot3(w_src, pkt.camRight);
        snap.omega_local[1] = dot3(w_src, pkt.camUp);
        snap.omega_local[2] = dot3(w_src, pkt.camForward);

        snap.vel_local[0] = dot3(v_src, pkt.camRight);
        snap.vel_local[1] = dot3(v_src, pkt.camUp);
        snap.vel_local[2] = dot3(v_src, pkt.camForward);
    }

    return snap;
}

bool extrapolate(const Snapshot& snap, int64_t target_qpc, int64_t ref_qpc, float latency_lead,
                 float max_angle_rad, bool allow_translate, float out_rot_vec[3], float out_eye[3]) {
    out_rot_vec[0] = out_rot_vec[1] = out_rot_vec[2] = 0.0f;
    out_eye[0] = out_eye[1] = out_eye[2] = 0.0f;
    if (!snap.valid || snap.qpc_freq <= 0 || !(max_angle_rad >= 0.0f)) return false;

    const double max_horizon_s = double(std::clamp(g_settings.no_bridge_max_horizon_ms, 0.0f, 80.0f)) * 1e-3;
    const int64_t origin_qpc = (ref_qpc > 0) ? ref_qpc : snap.qpc;
    const double base_dt = double(target_qpc - origin_qpc) / double(snap.qpc_freq);
    const double lead_s = (ref_qpc > snap.qpc && latency_lead > 0.0f)
                              ? (double(ref_qpc - snap.qpc) / double(snap.qpc_freq)) * std::clamp(double(latency_lead), 0.0, 1.0)
                              : 0.0;
    const double dt = std::clamp(base_dt + lead_s, 0.0, max_horizon_s);
    const float strength = std::clamp(g_settings.no_bridge_strength, 0.0f, 1.5f);
    const float eff_dt = float(dt) * strength;

    const float omega_mag = std::sqrt(dot3(snap.omega_local, snap.omega_local));
    if (!std::isfinite(omega_mag)) return false;
    if (omega_mag < 0.02618f) {  // 1.5 deg/s deadzone suppresses stationary/taxiing jitter
        out_rot_vec[0] = out_rot_vec[1] = out_rot_vec[2] = 0.0f;
    } else {
        for (int i = 0; i < 3; ++i) {
            out_rot_vec[i] = snap.omega_local[i] * eff_dt;
        }
        const float angle = std::sqrt(dot3(out_rot_vec, out_rot_vec));
        if (!std::isfinite(angle)) return false;
        if (angle > max_angle_rad && angle > 1e-7f) {
            const float k = max_angle_rad / angle;
            for (int i = 0; i < 3; ++i) out_rot_vec[i] *= k;
        }
    }

    if (allow_translate && snap.has_vel) {
        for (int i = 0; i < 3; ++i) out_eye[i] = snap.vel_local[i] * eff_dt;
        const float max_shift = std::max(0.0f, g_settings.no_bridge_max_shift_m);
        const float shift = std::sqrt(dot3(out_eye, out_eye));
        if (!std::isfinite(shift)) return false;
        if (shift > max_shift && shift > 1e-7f) {
            const float k = max_shift / shift;
            for (int i = 0; i < 3; ++i) out_eye[i] *= k;
        }
    }

    if (!finite3(out_rot_vec) || !finite3(out_eye)) return false;
    g_extrapolations.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool evaluate_frame_cam(uint64_t present, camera::FrameCam& out, uint32_t frame_index, bool from_ngx) {
    out = camera::FrameCam{};
    if (!g_settings.no_bridge_enable) return false;

    NoWarpTelemetryV1 pkt{};
    if (!read(pkt, 1000.0)) return false;
    if (!(pkt.flags & NO_WARP_FLAG_ACTIVE) || pkt.cameraMode == 5 || pkt.cameraMode == 7) return false;
    if (!valid_basis(pkt.camRight, pkt.camUp, pkt.camForward) || !finite3(pkt.camPos)) return false;

    out.valid = true;
    out.ngx = from_ngx;
    out.has_index = (frame_index != 0);
    out.index = frame_index;
    out.reset = (pkt.flags & NO_WARP_FLAG_ORIGIN_SHIFTED) != 0;
    out.present = present;
    out.qpc = pkt.qpcTimestamp;
    out.orientation_ok = true;
    out.position_ok = true;
    std::memcpy(out.pos, pkt.camPos, sizeof(out.pos));
    if (frame_index != 0) {
        FrameRecord fr;
        if (find_frame(frame_index, fr)) {
            if (fr.render_qpc > 0) out.qpc = fr.render_qpc;
            if (fr.has_cam_pos) std::memcpy(out.pos, fr.cam_pos, sizeof(out.pos));
            if (fr.flags & NO_WARP_FLAG_ORIGIN_SHIFTED) out.reset = true;
        }
    }
    std::memcpy(out.fwd, pkt.camForward, sizeof(out.fwd));
    std::memcpy(out.up, pkt.camUp, sizeof(out.up));
    std::memcpy(out.right, pkt.camRight, sizeof(out.right));
    out.up_axis = 1;
    out.pitch = std::asin(std::clamp(pkt.camForward[1], -1.0f, 1.0f));
    out.vfov = (std::isfinite(pkt.fovDeg) && pkt.fovDeg > 5.0f && pkt.fovDeg < 170.0f)
                   ? float(double(pkt.fovDeg) * kDegToRad)
                   : 0.0f;
    out.aspect = (std::isfinite(pkt.aspect) && pkt.aspect > 0.2f && pkt.aspect < 10.0f) ? pkt.aspect : 0.0f;
    out.inverted = 1;  // Unity uses reversed-Z depth

    const float near_d = (std::isfinite(pkt.nearClip) && pkt.nearClip > 1e-5f) ? pkt.nearClip : 0.1f;
    const float far_d = (std::isfinite(pkt.farClip) && pkt.farClip > near_d * 2.0f) ? pkt.farClip : 1000.0f;
    out.near_dist = near_d;
    out.depth_ok = true;
    out.lin_a = -near_d / (far_d - near_d);
    out.lin_b = (near_d * far_d) / (far_d - near_d);
    return true;
}

uint64_t hudless_ptr() {
    return g_hudless_ptr.load(std::memory_order_relaxed);
}

uint64_t hudless_resolved_ptr() {
    return g_hudless_resolved_ptr.load(std::memory_order_relaxed);
}

void set_hudless_resolved(uint64_t resolved_ptr) {
    g_hudless_resolved_ptr.store(resolved_ptr, std::memory_order_relaxed);
}

void note_hudless_barrier(uint64_t res, uint32_t d3d12_state) {
    if (!res) return;
    const uint64_t raw = g_hudless_ptr.load(std::memory_order_relaxed);
    const uint64_t resolved = g_hudless_resolved_ptr.load(std::memory_order_relaxed);
    if (res != raw && (!resolved || res != resolved)) return;
    g_hudless_state.store(d3d12_state, std::memory_order_relaxed);
    g_hudless_alive_ptr.store(res, std::memory_order_relaxed);
    g_hudless_seen_barrier.store(true, std::memory_order_release);
}

void invalidate_hudless(uint64_t res) {
    if (!res) return;
    const uint64_t raw = g_hudless_ptr.load(std::memory_order_relaxed);
    const uint64_t resolved = g_hudless_resolved_ptr.load(std::memory_order_relaxed);
    if (res == raw || (resolved && res == resolved) || g_hudless_alive_ptr.load(std::memory_order_relaxed) == res) {
        g_hudless_seen_barrier.store(false, std::memory_order_release);
        g_hudless_alive_ptr.store(0, std::memory_order_relaxed);
        g_hudless_resolved_ptr.store(0, std::memory_order_relaxed);
        g_hudless_ptr.store(0, std::memory_order_relaxed);
    }
}

bool hudless_resource(void*& out_res, uint32_t& out_state) {
    out_res = nullptr;
    out_state = 0;
    if (!g_settings.no_bridge_enable || !g_active.load(std::memory_order_relaxed)) return false;
    const uint64_t ptr = g_hudless_ptr.load(std::memory_order_relaxed);
    if (!ptr) return false;
    const int64_t last_qpc = g_last_pkt_qpc.load(std::memory_order_relaxed);
    if (!last_qpc || ms_since(last_qpc) > 1000.0) return false;
    const uint32_t fi = g_frame_index.load(std::memory_order_relaxed);
    const uint32_t hf = g_hudless_frame.load(std::memory_order_relaxed);
    if (static_cast<uint32_t>(fi - hf) > 2u) return false;
    out_res = reinterpret_cast<void*>(ptr);
    out_state = g_hudless_state.load(std::memory_order_relaxed);
    return true;
}

bool has_recent_world_depth() {
    if (!g_settings.no_bridge_enable || !g_active.load(std::memory_order_relaxed) || !g_cockpit.load(std::memory_order_relaxed))
        return false;
    const int64_t t = g_last_world_depth_qpc.load(std::memory_order_relaxed);
    return t > 0 && ms_since(t) < 250.0;
}

void publish_status(const NoWarpStatusV1& st) {
    if (!g_status_view) {
        std::lock_guard<std::mutex> lock(g_map_mutex);
        if (!g_status_view) {
            HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(NoWarpStatusV1),
                                          NO_WARP_STATUS_SHM_NAME_W);
            if (h) {
                void* v = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(NoWarpStatusV1));
                if (v) {
                    std::memset(v, 0, sizeof(NoWarpStatusV1));
                    g_status_mapping = h;
                    g_status_view = v;
                } else {
                    CloseHandle(h);
                }
            }
        }
    }
    if (!g_status_view) return;
    auto* dst = static_cast<uint8_t*>(g_status_view);
    auto* seq_ptr = reinterpret_cast<volatile LONG*>(dst);
    g_status_seq += 2;
    if (g_status_seq == 0) g_status_seq = 2;
    InterlockedExchange(seq_ptr, static_cast<LONG>(g_status_seq - 1));
    std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&st) + 4, sizeof(NoWarpStatusV1) - 4);
    InterlockedExchange(seq_ptr, static_cast<LONG>(g_status_seq));
}

Status status() {
    // V9.4: Always poll live SHM (lock-free 256-byte seqlock read) so skip_reason() and the 120 Hz presenter
    // detect menu/camera transitions within < 1 ms instead of reading stale atomics from the last captured frame!
    NoWarpTelemetryV1 pkt{};
    if (read(pkt, 500.0)) {
        g_connected.store(true, std::memory_order_relaxed);
        g_active.store((pkt.flags & NO_WARP_FLAG_ACTIVE) != 0, std::memory_order_relaxed);
        g_cockpit.store((pkt.flags & NO_WARP_FLAG_COCKPIT) != 0, std::memory_order_relaxed);
        g_has_rb.store((pkt.flags & NO_WARP_FLAG_HAS_RB) != 0, std::memory_order_relaxed);
        g_head_moving.store((pkt.flags & NO_WARP_FLAG_HEAD_MOVING) != 0, std::memory_order_relaxed);
        g_mouse_look.store((pkt.flags & NO_WARP_FLAG_MOUSE_LOOK) != 0, std::memory_order_relaxed);
        g_allow_overlay.store((pkt.flags & NO_WARP_FLAG_ALLOW_OVERLAY) != 0, std::memory_order_relaxed);
        g_camera_mode.store(pkt.cameraMode, std::memory_order_relaxed);
        g_origin_epoch.store(pkt.originEpoch, std::memory_order_relaxed);
        g_last_pkt_qpc.store(pkt.qpcTimestamp, std::memory_order_relaxed);
        g_frame_index.store(pkt.frameIndex, std::memory_order_relaxed);
        if (pkt.hudlessTexPtr != 0) {
            g_hudless_ptr.store(pkt.hudlessTexPtr, std::memory_order_relaxed);
            g_hudless_frame.store(pkt.hudlessFrame, std::memory_order_relaxed);
        }
    } else {
        // Stale (> 500 ms) or disconnected: fail-closed so the overlay never sticks on menus/loading screens.
        g_active.store(false, std::memory_order_relaxed);
        g_cockpit.store(false, std::memory_order_relaxed);
        g_allow_overlay.store(false, std::memory_order_relaxed);
        g_last_world_depth_qpc.store(0, std::memory_order_relaxed);
    }

    Status s;
    s.connected = g_connected.load(std::memory_order_relaxed);
    s.active = g_active.load(std::memory_order_relaxed);
    s.cockpit = g_cockpit.load(std::memory_order_relaxed);
    s.has_rb = g_has_rb.load(std::memory_order_relaxed);
    s.head_moving = g_head_moving.load(std::memory_order_relaxed);
    s.mouse_look = g_mouse_look.load(std::memory_order_relaxed);
    s.allow_overlay = g_allow_overlay.load(std::memory_order_relaxed);
    s.camera_mode = g_camera_mode.load(std::memory_order_relaxed);
    s.origin_epoch = g_origin_epoch.load(std::memory_order_relaxed);
    const int64_t last_qpc = g_last_pkt_qpc.load(std::memory_order_relaxed);
    s.age_ms = last_qpc ? float(std::min(ms_since(last_qpc), 99999.0)) : -1.0f;
    s.omega_deg_s = g_omega_deg_s.load(std::memory_order_relaxed);
    s.speed_m_s = g_speed_m_s.load(std::memory_order_relaxed);
    s.extrapolations = g_extrapolations.load(std::memory_order_relaxed);
    s.hudless_ptr = g_hudless_ptr.load(std::memory_order_relaxed);
    const uint32_t fi = g_frame_index.load(std::memory_order_relaxed);
    const uint32_t hf = g_hudless_frame.load(std::memory_order_relaxed);
    s.hudless_ready = s.hudless_ptr != 0 && static_cast<uint32_t>(fi - hf) <= 2u;
    s.hudless_state = g_hudless_state.load(std::memory_order_relaxed);
    return s;
}

void shutdown() {
    std::lock_guard<std::mutex> lock(g_map_mutex);
    if (g_ring_view) {
        UnmapViewOfFile(g_ring_view);
        g_ring_view = nullptr;
    }
    if (g_ring_mapping) {
        CloseHandle(g_ring_mapping);
        g_ring_mapping = nullptr;
    }
    if (g_view) {
        UnmapViewOfFile(g_view);
        g_view = nullptr;
    }
    if (g_mapping) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
    if (g_status_view) {
        UnmapViewOfFile(g_status_view);
        g_status_view = nullptr;
    }
    if (g_status_mapping) {
        CloseHandle(g_status_mapping);
        g_status_mapping = nullptr;
    }
    g_connected.store(false, std::memory_order_relaxed);
    g_active.store(false, std::memory_order_relaxed);
    g_hudless_ptr.store(0, std::memory_order_relaxed);
    g_hudless_resolved_ptr.store(0, std::memory_order_relaxed);
    g_hudless_alive_ptr.store(0, std::memory_order_relaxed);
    g_hudless_seen_barrier.store(false, std::memory_order_relaxed);
    g_last_world_depth_qpc.store(0, std::memory_order_relaxed);
    g_render_event_frame.store(0, std::memory_order_relaxed);
    g_render_event_qpc.store(0, std::memory_order_relaxed);
}

}  // namespace r2w::no_bridge
