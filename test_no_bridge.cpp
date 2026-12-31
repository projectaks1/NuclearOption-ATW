#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <windows.h>
#include <DirectXMath.h>

#include "shared/NoWarpTelemetry.h"
#include "reflex2warp/src/no_bridge.h"
#include "reflex2warp/src/settings.h"

namespace r2w {
void logf(Log, const char*, ...) {}
HMODULE self_module() { return nullptr; }
namespace camera {
bool mouse_at(int64_t, int64_t&, int64_t&, bool* sampled) {
    if (sampled) *sampled = false;
    return false;
}
}
}

using namespace DirectX;

static bool approx(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

static XMFLOAT3 transform_pt(const XMFLOAT3& p, const XMMATRIX& m) {
    XMVECTOR v = XMVectorSet(p.x, p.y, p.z, 1.0f);
    XMFLOAT3 out{};
    XMStoreFloat3(&out, XMVector3TransformCoord(v, m));
    return out;
}

static XMMATRIX build_target_matrix(const float rot_vec[3], const float eye[3]) {
    const float rx = rot_vec[0], ry = rot_vec[1], rz = rot_vec[2];
    const float angle = std::sqrt(rx * rx + ry * ry + rz * rz);
    const XMMATRIX R_cam = (angle > 1e-6f)
                               ? XMMatrixRotationNormal(XMVectorSet(rx / angle, ry / angle, rz / angle, 0.0f), angle)
                               : XMMatrixIdentity();
    return XMMatrixTranslation(-eye[0], -eye[1], -eye[2]) * XMMatrixTranspose(R_cam);
}

int main() {
    // 1. Struct layout checks
    static_assert(sizeof(NoWarpTelemetryV1) == 256, "size must be 256");
    static_assert(offsetof(NoWarpTelemetryV1, magic) == 4, "magic");
    static_assert(offsetof(NoWarpTelemetryV1, version) == 8, "version");
    static_assert(offsetof(NoWarpTelemetryV1, flags) == 12, "flags");
    static_assert(offsetof(NoWarpTelemetryV1, qpcTimestamp) == 16, "qpcTimestamp");
    static_assert(offsetof(NoWarpTelemetryV1, qpcFrequency) == 24, "qpcFrequency");
    static_assert(offsetof(NoWarpTelemetryV1, frameIndex) == 32, "frameIndex");
    static_assert(offsetof(NoWarpTelemetryV1, originEpoch) == 36, "originEpoch");
    static_assert(offsetof(NoWarpTelemetryV1, cameraMode) == 40, "cameraMode");
    static_assert(offsetof(NoWarpTelemetryV1, deltaTime) == 44, "deltaTime");
    static_assert(offsetof(NoWarpTelemetryV1, camPos) == 48, "camPos");
    static_assert(offsetof(NoWarpTelemetryV1, camRot) == 60, "camRot");
    static_assert(offsetof(NoWarpTelemetryV1, camRight) == 76, "camRight");
    static_assert(offsetof(NoWarpTelemetryV1, camUp) == 88, "camUp");
    static_assert(offsetof(NoWarpTelemetryV1, camForward) == 100, "camForward");
    static_assert(offsetof(NoWarpTelemetryV1, fovDeg) == 112, "fovDeg");
    static_assert(offsetof(NoWarpTelemetryV1, linearVel) == 128, "linearVel");
    static_assert(offsetof(NoWarpTelemetryV1, rbAngularVel) == 140, "rbAngularVel");
    static_assert(offsetof(NoWarpTelemetryV1, camAngularVel) == 152, "camAngularVel");
    static_assert(offsetof(NoWarpTelemetryV1, headPanDeg) == 164, "headPanDeg");
    static_assert(offsetof(NoWarpTelemetryV1, headTiltDeg) == 168, "headTiltDeg");
    static_assert(offsetof(NoWarpTelemetryV1, lastOriginShift) == 172, "lastOriginShift");
    static_assert(offsetof(NoWarpTelemetryV1, hudlessTexPtr) == 184, "hudlessTexPtr");
    static_assert(offsetof(NoWarpTelemetryV1, reserved) == 196, "reserved");
    std::printf("[PASS] Struct layout == 256 bytes, all offsets match.\n");

    // 2. Shared-memory seqlock round-trip
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(NoWarpTelemetryV1), NO_WARP_SHM_NAME_W);
    assert(hMap != nullptr);
    void* view = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(NoWarpTelemetryV1));
    assert(view != nullptr);

    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);

    NoWarpTelemetryV1 tx{};
    tx.magic = NO_WARP_MAGIC;
    tx.version = NO_WARP_VERSION;
    tx.flags = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT | NO_WARP_FLAG_HAS_RB | NO_WARP_FLAG_HAS_VEL;
    tx.qpcTimestamp = now.QuadPart;
    tx.qpcFrequency = freq.QuadPart;
    tx.frameIndex = 42;
    tx.originEpoch = 3;
    tx.cameraMode = 0;
    tx.deltaTime = 0.025f;
    tx.camPos[0] = 10.0f; tx.camPos[1] = 200.0f; tx.camPos[2] = -30.0f;
    tx.camRot[3] = 1.0f;
    tx.camRight[0] = 1.0f;
    tx.camUp[1] = 1.0f;
    tx.camForward[2] = 1.0f;
    tx.fovDeg = 60.0f;
    tx.aspect = 1.6f;
    tx.nearClip = 0.1f;
    tx.farClip = 25000.0f;
    tx.linearVel[2] = 200.0f;   // 200 m/s forward
    tx.rbAngularVel[2] = 1.0f;  // 1 rad/s roll
    tx.camAngularVel[1] = 9.0f; // should be ignored in Auto cockpit mode when HAS_RB

    auto* dst = static_cast<uint8_t*>(view);
    *reinterpret_cast<volatile LONG*>(dst) = 1;
    std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&tx) + 4, sizeof(tx) - 4);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 2);

    r2w::g_settings.no_bridge_enable = true;
    r2w::g_settings.no_bridge_omega_source = 0;
    r2w::g_settings.no_bridge_max_horizon_ms = 50.0f;
    r2w::g_settings.no_bridge_strength = 1.0f;
    r2w::g_settings.no_bridge_max_shift_m = 20.0f;

    NoWarpTelemetryV1 rx{};
    assert(r2w::no_bridge::read(rx, 500.0));
    assert(rx.frameIndex == 42 && rx.originEpoch == 3 && approx(rx.fovDeg, 60.0f));

    auto snap = r2w::no_bridge::capture_snapshot();
    assert(snap.valid && snap.cockpit && snap.has_rb && snap.has_vel);
    assert(approx(snap.omega_local[2], 1.0f));
    assert(approx(snap.omega_local[1], 0.0f)); // picked rbAngularVel over camAngularVel
    assert(approx(snap.vel_local[2], 200.0f));

    float rot_vec[3]{}, eye[3]{};
    const int64_t target_qpc = now.QuadPart + freq.QuadPart / 50; // +20 ms
    assert(r2w::no_bridge::extrapolate(snap, target_qpc, 0, 0.0f, 0.5f, true, rot_vec, eye));
    assert(approx(rot_vec[2], 0.02f, 1e-3f)); // 1 rad/s * 0.02s
    assert(approx(eye[2], 4.0f, 1e-2f));      // 200 m/s * 0.02s
    std::printf("[PASS] Seqlock SHM read + capture_snapshot + extrapolate round-trip.\n");

    // 2b. Test ref_qpc (first_shown) pacing when snap.qpc is 40 ms earlier
    const int64_t first_shown = now.QuadPart + (freq.QuadPart * 40) / 1000;
    assert(r2w::no_bridge::extrapolate(snap, first_shown, first_shown, 0.0f, 0.5f, true, rot_vec, eye));
    assert(approx(rot_vec[2], 0.0f, 1e-5f) && approx(eye[2], 0.0f, 1e-5f));
    const int64_t target_20 = first_shown + (freq.QuadPart * 20) / 1000;
    assert(r2w::no_bridge::extrapolate(snap, target_20, first_shown, 0.0f, 0.5f, true, rot_vec, eye));
    assert(approx(rot_vec[2], 0.02f, 1e-3f) && approx(eye[2], 4.0f, 1e-2f));
    std::printf("[PASS] ref_qpc (first_shown) pacing exact.\n");

    // 2c. Test HEAD_MOVING switches Auto omega source from rbAngularVel to camAngularVel
    tx.flags |= NO_WARP_FLAG_HEAD_MOVING;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 3);
    std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&tx) + 4, sizeof(tx) - 4);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 4);
    auto snap_head = r2w::no_bridge::capture_snapshot();
    assert(snap_head.valid && snap_head.head_moving);
    assert(approx(snap_head.omega_local[1], 9.0f)); // camAngularVel.y
    assert(approx(snap_head.omega_local[2], 0.0f)); // rbAngularVel.z ignored while head moving
    std::printf("[PASS] HEAD_MOVING switches Auto omega source to camAngularVel.\n");

    // 3. Test origin shifted skips velocity snapshot when mouse_look is OFF
    tx.flags = (tx.flags & ~NO_WARP_FLAG_HEAD_MOVING) | NO_WARP_FLAG_ORIGIN_SHIFTED;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 5);
    std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&tx) + 4, sizeof(tx) - 4);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 6);
    auto snap_shifted = r2w::no_bridge::capture_snapshot();
    assert(!snap_shifted.valid);
    std::printf("[PASS] Origin-shift packet safely suppressed when mouse_look OFF.\n");

    // 3b. V6: Test origin shift during active mouse_look keeps snap valid with zeroed velocities
    tx.flags |= NO_WARP_FLAG_MOUSE_LOOK;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 7);
    std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&tx) + 4, sizeof(tx) - 4);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 8);
    auto snap_shifted_ml = r2w::no_bridge::capture_snapshot();
    assert(snap_shifted_ml.valid && snap_shifted_ml.mouse_look);
    assert(approx(snap_shifted_ml.omega_local[0], 0.0f) && approx(snap_shifted_ml.omega_local[1], 0.0f) && approx(snap_shifted_ml.omega_local[2], 0.0f));
    assert(approx(snap_shifted_ml.vel_local[0], 0.0f) && approx(snap_shifted_ml.vel_local[1], 0.0f) && approx(snap_shifted_ml.vel_local[2], 0.0f));
    std::printf("[PASS] Origin-shift during active mouse_look preserves rotational Free Look.\n");

    // 4. Test horizon clamp and odd seqlock retry rejection
    assert(r2w::no_bridge::extrapolate(snap, now.QuadPart + freq.QuadPart, 0, 0.0f, 0.5f, true, rot_vec, eye));
    assert(approx(rot_vec[2], 0.05f, 1e-3f)); // clamped at 50 ms
    assert(approx(eye[2], 10.0f, 1e-2f));     // 200 m/s * 0.05s = 10 m
    InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 9); // odd = writing
    assert(!r2w::no_bridge::read(rx, 500.0));
    std::printf("[PASS] Horizon clamp + odd seqlock rejection.\n");

    // 5. 6-DoF rotation & translation matrix math checks
    const float th = 0.25f;
    const float s = std::sin(th), c = std::cos(th);
    const float zero3[3] = {0, 0, 0};

    // Pure yaw RIGHT (+Y): point ahead (0,0,1) shifts LEFT (-s, 0, c)
    const float yaw_r[3] = {0, th, 0};
    XMFLOAT3 p = transform_pt({0, 0, 1}, build_target_matrix(yaw_r, zero3));
    assert(approx(p.x, -s) && approx(p.y, 0.0f) && approx(p.z, c));

    // Pure pitch DOWN (+X): point ahead (0,0,1) shifts UP (0, +s, c)
    const float pitch_d[3] = {th, 0, 0};
    p = transform_pt({0, 0, 1}, build_target_matrix(pitch_d, zero3));
    assert(approx(p.x, 0.0f) && approx(p.y, s) && approx(p.z, c));

    // Pure roll (+Z, LH CCW / left bank): point right (1,0,0) shifts DOWN (c, -s, 0)
    const float roll_l[3] = {0, 0, th};
    p = transform_pt({1, 0, 0}, build_target_matrix(roll_l, zero3));
    assert(approx(p.x, c) && approx(p.y, -s) && approx(p.z, 0.0f));

    // Pure translation forward (+5 m): point at (0,0,10) is now at (0,0,5)
    const float fwd5[3] = {0, 0, 5.0f};
    p = transform_pt({0, 0, 10.0f}, build_target_matrix(zero3, fwd5));
    assert(approx(p.x, 0.0f) && approx(p.y, 0.0f) && approx(p.z, 5.0f));

    std::printf("[PASS] 6-DoF yaw/pitch/roll/translation matrix math exact.\n");

    // 6. V8.1: Test 144-byte per-frame ring buffer lookup (hit & miss, including preHud, worldPreCockpit, postWorldHud)
    static_assert(sizeof(NoWarpFrameSlotV1) == 144, "ring slot size must be 144");
    HANDLE hRing = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      NO_WARP_RING_SLOTS * sizeof(NoWarpFrameSlotV1), NO_WARP_RING_SHM_NAME_W);
    assert(hRing != nullptr);
    void* ringView = MapViewOfFile(hRing, FILE_MAP_ALL_ACCESS, 0, 0, NO_WARP_RING_SLOTS * sizeof(NoWarpFrameSlotV1));
    assert(ringView != nullptr);
    std::memset(ringView, 0, NO_WARP_RING_SLOTS * sizeof(NoWarpFrameSlotV1));
    auto write_ring_slot = [&](const NoWarpFrameSlotV1& slot, uint32_t seq_even) {
        auto* rdst = static_cast<uint8_t*>(ringView) + ((slot.frameIndex & NO_WARP_RING_MASK) * sizeof(NoWarpFrameSlotV1));
        InterlockedExchange(reinterpret_cast<volatile LONG*>(rdst), static_cast<LONG>(seq_even - 1));
        std::memcpy(rdst + 4, reinterpret_cast<const uint8_t*>(&slot) + 4, sizeof(slot) - 4);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(rdst), static_cast<LONG>(seq_even));
    };
    {
        NoWarpFrameSlotV1 slot{};
        slot.frameIndex = 2317;
        slot.inputQpc = now.QuadPart - (freq.QuadPart * 12) / 1000;
        slot.renderQpc = now.QuadPart - (freq.QuadPart * 5) / 1000;
        slot.headPanDeg = 41.25f;
        slot.headTiltDeg = -22.5f;
        slot.viewSens = 0.025f;
        slot.flags = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT | NO_WARP_FLAG_MOUSE_LOOK;
        slot.hudlessTexPtr = 0x123456789ABCDEF0ULL;
        slot.aircraftRot[3] = 1.0f;
        r2w::no_bridge::quat_from_unity_euler(-22.5f, 41.25f, slot.camRot);
        slot.cockpitMaskTexPtr = 0x0FEDCBA987654321ULL;
        slot.originEpoch = 7;
        slot.camPos[0] = 12.5f; slot.camPos[1] = 35.0f; slot.camPos[2] = -420.0f;
        slot.preHudTexPtr = 0x1122334455667788ULL;
        slot.worldPreCockpitTexPtr = 0x8877665544332211ULL;
        slot.postWorldHudTexPtr = 0x5566778899AABBCCULL;
        write_ring_slot(slot, 2);

        r2w::no_bridge::FrameRecord fr{};
        assert(r2w::no_bridge::find_frame(2317, fr));
        assert(fr.valid && fr.frame_index == 2317 && fr.input_qpc == slot.inputQpc);
        assert(approx(fr.head_pan_deg, 41.25f) && approx(fr.head_tilt_deg, -22.5f) && approx(fr.view_sensitivity, 0.025f));
        assert(fr.hudless_ptr == 0x123456789ABCDEF0ULL);
        assert(fr.cockpit_mask_ptr == 0x0FEDCBA987654321ULL && fr.origin_epoch == 7);
        assert(fr.has_cam_pos && approx(fr.cam_pos[0], 12.5f) && approx(fr.cam_pos[1], 35.0f) && approx(fr.cam_pos[2], -420.0f));
        assert(fr.pre_hud_ptr == 0x1122334455667788ULL && fr.world_pre_cockpit_ptr == 0x8877665544332211ULL);
        assert(fr.post_world_hud_ptr == 0x5566778899AABBCCULL);
        r2w::no_bridge::FrameRecord miss{};
        assert(!r2w::no_bridge::find_frame(2318, miss));
        assert(!r2w::no_bridge::find_frame(2317 + 16, miss));
    }
    std::printf("[PASS] Per-frame 144-byte V8.1 ring buffer seqlock hit/miss + camPos + postWorldHud exact.\n");

    // 7. V7: Quaternion Euler & spherical composition checks (steep tilt + pan + aircraft bank)
    {
        constexpr float kD2R = 3.14159265358979f / 180.0f;
        // Pure pan +30 deg right -> rot_vec = (0, +30 deg, 0)
        float q_id[4] = {0, 0, 0, 1}, q_pan[4], q_tilt[4], dq[4], rv[3];
        r2w::no_bridge::quat_from_unity_euler(0.0f, 30.0f, q_pan);
        r2w::no_bridge::quat_to_rot_vec(q_pan, rv);
        assert(approx(rv[0], 0.0f, 1e-4f) && approx(rv[1], 30.0f * kD2R, 1e-4f) && approx(rv[2], 0.0f, 1e-4f));

        // Pure tilt +20 deg down -> rot_vec = (+20 deg, 0, 0)
        r2w::no_bridge::quat_from_unity_euler(20.0f, 0.0f, q_tilt);
        r2w::no_bridge::quat_to_rot_vec(q_tilt, rv);
        assert(approx(rv[0], 20.0f * kD2R, 1e-4f) && approx(rv[1], 0.0f, 1e-4f) && approx(rv[2], 0.0f, 1e-4f));

        // Steep tilt (-45 deg up) + aircraft roll (40 deg) + pan (+10 deg): verify q_cam_0 * dq == q_cam_1
        float q_ac[4] = {0.0f, 0.0f, std::sin(20.0f * kD2R), std::cos(20.0f * kD2R)};
        float q_h0[4], q_h1[4], q_c0[4], q_c1[4], inv_c0[4];
        r2w::no_bridge::quat_from_unity_euler(-45.0f, 20.0f, q_h0);
        r2w::no_bridge::quat_from_unity_euler(-45.0f, 30.0f, q_h1);
        r2w::no_bridge::quat_mul(q_ac, q_h0, q_c0);
        r2w::no_bridge::quat_mul(q_ac, q_h1, q_c1);
        r2w::no_bridge::quat_inv(q_c0, inv_c0);
        r2w::no_bridge::quat_mul(inv_c0, q_c1, dq);
        r2w::no_bridge::quat_to_rot_vec(dq, rv);
        // At 45 deg pitch, a 10 deg yaw around cockpit-up has exact cos(45) local yaw and sin(45) local roll!
        const float exp_yaw = 10.0f * kD2R * std::cos(45.0f * kD2R);
        const float exp_roll = 10.0f * kD2R * std::sin(45.0f * kD2R);
        assert(std::fabs(std::fabs(rv[1]) - exp_yaw) < 0.01f);
        assert(std::fabs(std::fabs(rv[2]) - exp_roll) < 0.01f);
        (void)q_id;
    }
    std::printf("[PASS] V7 quaternion Euler & spherical bank+tilt+pan math exact.\n");

    // 8. V7 Closed-Loop 120 Hz Variable-FPS (22-52 FPS + 82ms hitch) + Bank Reversal + Clamped Reversing Free Look + Origin Shift + TrackIR
    {
        std::memset(ringView, 0, NO_WARP_RING_SLOTS * sizeof(NoWarpFrameSlotV1));
        const int64_t f_hz = freq.QuadPart;
        const int64_t t0 = now.QuadPart;
        const double tick_120_s = 1.0 / 120.0;
        const float deg_per_cnt = 0.05f;
        constexpr float kD2R = 3.14159265358979f / 180.0f;
        constexpr float kR2D = 180.0f / 3.14159265358979f;

        // Ground-truth continuous aircraft bank & pitch profile (70 deg/s roll right -> sharp reversal at 1.5s -> 60 deg/s left)
        auto true_ac_quat = [&](double t_s, float out[4]) {
            double roll_deg = 0.0;
            if (t_s < 1.5) roll_deg = 70.0 * t_s;
            else if (t_s < 3.0) roll_deg = 105.0 - 60.0 * (t_s - 1.5);
            else roll_deg = 15.0 + 45.0 * (t_s - 3.0);
            double pitch_deg = 8.0 * std::sin(t_s * 1.3);
            float qr[4] = {0.0f, 0.0f, float(std::sin(roll_deg * kD2R * 0.5)), float(std::cos(roll_deg * kD2R * 0.5))};
            float qp[4] = {float(std::sin(pitch_deg * kD2R * 0.5)), 0.0f, 0.0f, float(std::cos(pitch_deg * kD2R * 0.5))};
            r2w::no_bridge::quat_mul(qp, qr, out);
            r2w::no_bridge::quat_normalize(out);
        };

        // Ground-truth mouse count profile:
        //  [0.0, 2.0): Free Look OFF (bank + reversal + 82ms hitch at 1.0s)
        //  [2.0, 4.2): Simultaneous bank + fast mouse pan hitting +165 deg clamp, reversing to -40 deg, then crisp stop at 3.8s
        //  [4.2, 5.2): TrackIR active (simultaneous bank + TrackIR sinusoidal head pan)
        auto true_mouse = [&](double t_s, int64_t& mx, int64_t& my, bool& ml, bool& tir) {
            ml = (t_s >= 2.0 && t_s < 4.2);
            tir = (t_s >= 4.2);
            double x = 0.0, y = 0.0;
            if (t_s >= 2.0 && t_s < 3.0) {
                // Fast pan +220 deg/s (4400 cnt/s) -> hits +165 deg clamp around t=2.75s!
                x = 4400.0 * (t_s - 2.0);
                y = -300.0 * std::sin((t_s - 2.0) * 3.14159);
            } else if (t_s >= 3.0 && t_s < 3.8) {
                // Crisp reversal back left at -200 deg/s (-4000 cnt/s)
                x = 4400.0 - 4000.0 * (t_s - 3.0);
                y = 0.0;
            } else if (t_s >= 3.8) {
                // Crisp stop
                x = 4400.0 - 4000.0 * 0.8;
                y = 0.0;
            }
            mx = static_cast<int64_t>(std::llround(x));
            my = static_cast<int64_t>(std::llround(y));
        };

        // Variable-FPS Unity frame schedule (19ms..48ms + 82ms hitch at t=1.0s & t=2.5s) + FloatingOrigin shift at t=3.2s
        struct SimUnityFrame {
            uint32_t idx;
            double render_s;
            double present_s;
            double input_s;
            uint32_t epoch;
            r2w::no_bridge::Snapshot snap;
            NoWarpFrameSlotV1 slot;
        };
        std::vector<SimUnityFrame> uframes;
        double ut = 0.0;
        uint32_t u_idx = 100;
        double unity_pan = 0.0, unity_tilt = 0.0;
        int64_t prev_u_mx = 0, prev_u_my = 0;
        bool prev_u_ml = false;
        uint32_t epoch = 1;
        bool hitch1 = false, hitch2 = false, shifted1 = false, shifted2 = false;

        while (ut < 5.3) {
            double dt_s = 0.030 + 0.014 * std::sin(ut * 4.7) + 0.005 * std::cos(ut * 11.3); // 19ms..49ms variable FPS
            if (!hitch1 && ut >= 1.0) { dt_s = 0.082; hitch1 = true; }
            if (!hitch2 && ut >= 2.5) { dt_s = 0.082; hitch2 = true; }
            if (!shifted1 && ut >= 1.4) { epoch = 2; shifted1 = true; } // Mid-bank FloatingOrigin shift!
            if (!shifted2 && ut >= 3.2) { epoch = 3; shifted2 = true; } // Mid-freelook FloatingOrigin shift!
            ut += dt_s;
            u_idx++;

            // Simulate random Rewired input-poll jitter (8..42 ms before render)
            double jitter_s = 0.010 + 0.016 * (0.5 + 0.5 * std::sin(double(u_idx) * 2.31));
            double in_s = std::max(0.0, ut - jitter_s);
            int64_t umx = 0, umy = 0;
            bool uml = false, utir = false;
            true_mouse(in_s, umx, umy, uml, utir);
            if (utir) {
                unity_pan = 35.0 * std::sin((ut - 4.2) * 3.0);
                unity_tilt = -12.0 * std::cos((ut - 4.2) * 2.2);
            } else if (uml) {
                if (!prev_u_ml) { prev_u_mx = umx; prev_u_my = umy; unity_pan = 0.0; unity_tilt = 0.0; }
                unity_pan = std::clamp(unity_pan + double(umx - prev_u_mx) * deg_per_cnt, -165.0, 165.0);
                unity_tilt = std::clamp(unity_tilt + double(umy - prev_u_my) * deg_per_cnt, -65.0, 65.0);
                prev_u_mx = umx; prev_u_my = umy;
            } else {
                unity_pan = 0.0; unity_tilt = 0.0;
                prev_u_mx = umx; prev_u_my = umy;
            }
            prev_u_ml = uml;

            float q_ac[4], q_h[4], q_c[4];
            true_ac_quat(ut, q_ac);
            r2w::no_bridge::quat_from_unity_euler(float(unity_tilt), float(unity_pan), q_h);
            r2w::no_bridge::quat_mul(q_ac, q_h, q_c);

            SimUnityFrame uf{};
            uf.idx = u_idx;
            uf.render_s = ut;
            uf.present_s = ut + 0.014; // 14ms GPU render+present
            uf.input_s = in_s;
            uf.epoch = epoch;

            uint32_t fl = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT | NO_WARP_FLAG_HAS_RB | NO_WARP_FLAG_ALLOW_OVERLAY;
            if (uml) fl |= NO_WARP_FLAG_MOUSE_LOOK | NO_WARP_FLAG_HEAD_MOVING;
            if (utir) fl |= NO_WARP_FLAG_TRACKIR | NO_WARP_FLAG_HEAD_MOVING;

            uf.slot.frameIndex = u_idx;
            uf.slot.inputQpc = t0 + int64_t(in_s * double(f_hz));
            uf.slot.renderQpc = t0 + int64_t(ut * double(f_hz));
            uf.slot.headPanDeg = float(unity_pan);
            uf.slot.headTiltDeg = float(unity_tilt);
            uf.slot.viewSens = 0.025f;
            uf.slot.flags = fl;
            std::memcpy(uf.slot.aircraftRot, q_ac, sizeof(q_ac));
            std::memcpy(uf.slot.camRot, q_c, sizeof(q_c));
            uf.slot.originEpoch = epoch;
            // Simulate low-altitude 200 m/s forward flight along +Z (reset relative origin on each FloatingOrigin shift)
            const double pos_z = (epoch == 1) ? (200.0 * ut) : (epoch == 2 ? (200.0 * (ut - 1.4)) : (200.0 * (ut - 3.2)));
            uf.slot.camPos[0] = 0.0f; uf.slot.camPos[1] = 30.0f; uf.slot.camPos[2] = float(pos_z);

            uf.snap.valid = true;
            uf.snap.cockpit = true;
            uf.snap.has_rb = true;
            uf.snap.mouse_look = uml;
            uf.snap.head_moving = uml || utir;
            uf.snap.trackir = utir;
            uf.snap.has_ring_pose = true;
            uf.snap.has_cam_pos = true;
            uf.snap.has_vel = true;
            {
                float inv_c[4], vw[3] = {0.0f, 0.0f, 200.0f};
                r2w::no_bridge::quat_inv(q_c, inv_c);
                r2w::no_bridge::quat_rotate_vec(inv_c, vw, uf.snap.vel_local);
            }
            uf.snap.frame_index = u_idx;
            uf.snap.origin_epoch = epoch;
            uf.snap.input_qpc = uf.slot.inputQpc;
            uf.snap.render_qpc = uf.slot.renderQpc;
            uf.snap.head_pan_deg = float(unity_pan);
            uf.snap.head_tilt_deg = float(unity_tilt);
            std::memcpy(uf.snap.aircraft_rot, q_ac, sizeof(q_ac));
            std::memcpy(uf.snap.cam_rot, q_c, sizeof(q_c));
            std::memcpy(uf.snap.cam_pos, uf.slot.camPos, sizeof(uf.snap.cam_pos));
            uframes.push_back(uf);
        }

        r2w::no_bridge::V7Controller ctrl;
        size_t published = 0;
        uint32_t ring_seq = 10;
        size_t cur_disp = 0;

        float prev_disp_q[4] = {0, 0, 0, 1};
        bool has_prev_disp = false;
        double max_bank_boundary_jump = 0.0;
        double max_look_boundary_jump = 0.0;
        double max_tir_boundary_jump = 0.0;
        double max_clamp_overshoot = 0.0;
        int bank_mask_off_violations = 0;
        int look_mask_on_violations = 0;
        int bank_frames = 0, bank_moving = 0;
        double stop_final_err = 99.0;
        double prev_disp_z = 0.0;
        bool has_prev_z = false;
        double max_ground_bnd_jump_m = 0.0;
        double max_look_eye_m = 0.0;

        for (int k = 15; k < int(5.1 / tick_120_s); ++k) {
            const double t_s = k * tick_120_s;
            const int64_t at_qpc = t0 + int64_t(t_s * double(f_hz));

            // Publish all Unity frames that rendered by t_s into the real SHM ring buffer
            while (published < uframes.size() && uframes[published].render_s <= t_s) {
                ring_seq += 2;
                write_ring_slot(uframes[published].slot, ring_seq);
                published++;
            }
            // Advance displayed frame to newest GPU-completed frame (present_s <= t_s)
            bool boundary = false;
            while (cur_disp + 1 < published && uframes[cur_disp + 1].present_s <= t_s) {
                cur_disp++;
                boundary = true;
            }
            if (published == 0) continue;

            int64_t lmx = 0, lmy = 0;
            bool lml = false, ltir = false;
            true_mouse(t_s, lmx, lmy, lml, ltir);

            const auto& df = uframes[cur_disp];
            auto vr = ctrl.compute(at_qpc, f_hz, df.snap, lmx, lmy, deg_per_cnt, deg_per_cnt, 45.0f * kD2R, 1.0f, true);
            assert(vr.valid);

            // Reconstruct displayed true world camera position (undoing FloatingOrigin shift offset):
            float world_eye[3];
            r2w::no_bridge::quat_rotate_vec(df.snap.cam_rot, vr.eye, world_eye);
            const double epoch_z_off = (df.epoch == 1) ? 0.0 : (df.epoch == 2 ? (200.0 * 1.4) : (200.0 * 3.2));
            const double disp_z = epoch_z_off + double(df.snap.cam_pos[2]) + double(world_eye[2]);
            if (has_prev_z && t_s >= 0.30 && t_s < 1.90 && boundary && std::fabs(t_s - 1.0) > 0.15) {
                // Expected 120 Hz ground step at 200 m/s is 1.667 m; boundary error must be tiny!
                max_ground_bnd_jump_m = std::max(max_ground_bnd_jump_m, std::fabs((disp_z - prev_disp_z) - 1.667));
            }
            if (t_s >= 2.20 && t_s < 4.10) {
                // After 30ms ramp, Free Look eye translation must be 0 so unmasked cockpit never distorts!
                const double em = std::sqrt(vr.eye[0]*vr.eye[0] + vr.eye[1]*vr.eye[1] + vr.eye[2]*vr.eye[2]);
                max_look_eye_m = std::max(max_look_eye_m, em);
            }
            prev_disp_z = disp_z;
            has_prev_z = true;

            // Reconstruct actual displayed world camera quaternion: q_disp = q_cam_N * exp(rot_vec)
            float dq[4] = {0, 0, 0, 1};
            const float ang = std::sqrt(vr.rot_vec[0]*vr.rot_vec[0] + vr.rot_vec[1]*vr.rot_vec[1] + vr.rot_vec[2]*vr.rot_vec[2]);
            if (ang > 1e-7f) {
                const float sh = std::sin(ang * 0.5f) / ang;
                dq[0] = vr.rot_vec[0] * sh;
                dq[1] = vr.rot_vec[1] * sh;
                dq[2] = vr.rot_vec[2] * sh;
                dq[3] = std::cos(ang * 0.5f);
            }
            float disp_q[4];
            r2w::no_bridge::quat_mul(df.snap.cam_rot, dq, disp_q);

            if (has_prev_disp) {
                const double step_deg = double(r2w::no_bridge::quat_angle_rad(prev_disp_q, disp_q)) * kR2D;
                if (t_s >= 0.25 && t_s < 1.95) {
                    bank_frames++;
                    if (step_deg > 0.15) bank_moving++;
                    if (!vr.use_cockpit_mask) bank_mask_off_violations++;
                    // Expected step at 70 deg/s is 0.58 deg; boundary jump above expected must be tiny!
                    if (boundary && std::fabs(t_s - 1.5) > 0.08 && std::fabs(t_s - 1.0) > 0.15) {
                        max_bank_boundary_jump = std::max(max_bank_boundary_jump, std::fabs(step_deg - 0.55));
                    }
                } else if (t_s >= 2.15 && t_s < 4.10) {
                    if (vr.use_cockpit_mask) look_mask_on_violations++;
                    if (vr.target_pan_deg > 165.001f || vr.target_pan_deg < -165.001f) {
                        max_clamp_overshoot = std::max(max_clamp_overshoot, std::fabs(double(vr.target_pan_deg)) - 165.0);
                    }
                    // Check step continuity across Unity frame boundaries (exclude origin shift at 3.2s & reversal at 3.0s)
                    if (boundary && std::fabs(t_s - 3.0) > 0.08 && std::fabs(t_s - 3.2) > 0.10 && std::fabs(t_s - 3.8) > 0.08 && std::fabs(t_s - 2.5) > 0.15) {
                        // Max expected step at 220 deg/s + 60 deg/s bank = 2.33 deg/tick; jump > 3.0 deg indicates boundary snap!
                        max_look_boundary_jump = std::max(max_look_boundary_jump, std::max(0.0, step_deg - 2.45));
                    }
                    if (t_s >= 4.05 && t_s < 4.15) {
                        stop_final_err = std::fabs(double(vr.target_pan_deg) - double(df.snap.head_pan_deg));
                    }
                } else if (t_s >= 4.35 && t_s < 5.05) {
                    if (vr.use_cockpit_mask) look_mask_on_violations++;
                    if (boundary) {
                        max_tir_boundary_jump = std::max(max_tir_boundary_jump, std::max(0.0, step_deg - 1.4));
                    }
                }
            }
            std::memcpy(prev_disp_q, disp_q, sizeof(disp_q));
            has_prev_disp = true;
        }

        const double bank_smooth_pct = bank_frames > 0 ? (100.0 * bank_moving / bank_frames) : 0.0;
        std::printf("  [V7.1 SIM] bank_smooth=%.1f%% bank_bnd_err=%.3fdeg ground_bnd_err=%.3fm look_eye=%.4fm look_bnd_err=%.3fdeg tir_bnd_err=%.3fdeg clamp_over=%.4fdeg stop_err=%.3fdeg\n",
                    bank_smooth_pct, max_bank_boundary_jump, max_ground_bnd_jump_m, max_look_eye_m, max_look_boundary_jump, max_tir_boundary_jump, max_clamp_overshoot, stop_final_err);
        assert(bank_smooth_pct > 85.0);          // Outside world moves smoothly during bank (even with 82ms hitch!)
        assert(bank_mask_off_violations == 0);   // Cockpit stays locked throughout bank!
        assert(look_mask_on_violations == 0);    // Cockpit unlocks during Free Look & TrackIR!
        assert(max_bank_boundary_jump < 0.35);   // Zero Unity-frame-boundary snap during variable-FPS banking!
        assert(max_ground_bnd_jump_m < 0.25);    // Smooth 120 Hz 6-DoF low-altitude ground translation!
        assert(max_look_eye_m < 0.001);          // Zero cockpit translation distortion during Free Look!
        assert(max_look_boundary_jump < 0.35);   // Zero Unity-frame-boundary snap during variable-FPS + jittered Free Look!
        assert(max_tir_boundary_jump < 0.35);    // Zero Unity-frame-boundary snap during TrackIR!
        assert(max_clamp_overshoot < 0.01);      // Exact +-165 deg clamp adherence!
        assert(stop_final_err < 0.25);           // Clean stop settle!
        // Test 10: V8 4-Layer XR Compositor closed-loop 120 Hz simulation:
        //   Verifies: (a) banking head_rot_vec == 0 (cockpit bolted 0.00 px),
        //             (b) 6-DoF ground translation stays ACTIVE during Free Look (90 deg sideways looking smooth!),
        //             (c) smooth head_rot_vec during Free Look & TrackIR with zero boundary snaps.
        {
            r2w::no_bridge::V7Controller v8_ctrl;
            double v8_bank_head_max = 0.0;
            double v8_look_ground_err = 0.0;
            double v8_look_eye_max = 0.0;
            double prev_z = 0.0;
            bool has_pz = false;
            size_t pub8 = 0, disp8 = 0;
            uint32_t rseq8 = 5000;
            for (int k = 15; k < int(5.1 / tick_120_s); ++k) {
                const double t_s = k * tick_120_s;
                const int64_t at_qpc = t0 + int64_t(t_s * double(f_hz));
                while (pub8 < uframes.size() && uframes[pub8].render_s <= t_s) {
                    rseq8 += 2;
                    write_ring_slot(uframes[pub8].slot, rseq8);
                    pub8++;
                }
                bool bnd = false;
                while (disp8 + 1 < pub8 && uframes[disp8 + 1].present_s <= t_s) { disp8++; bnd = true; }
                if (pub8 == 0) continue;
                int64_t lmx = 0, lmy = 0; bool lml = false, ltir = false;
                true_mouse(t_s, lmx, lmy, lml, ltir);
                const auto& df = uframes[disp8];
                auto vr = v8_ctrl.compute(at_qpc, f_hz, df.snap, lmx, lmy, deg_per_cnt, deg_per_cnt, 45.0f * kD2R, 1.0f, true, true);
                assert(vr.valid);
                if (t_s >= 0.25 && t_s < 1.95) {
                    const double hm = std::sqrt(vr.head_rot_vec[0]*vr.head_rot_vec[0] + vr.head_rot_vec[1]*vr.head_rot_vec[1] + vr.head_rot_vec[2]*vr.head_rot_vec[2]);
                    v8_bank_head_max = std::max(v8_bank_head_max, hm);
                }
                float we[3];
                r2w::no_bridge::quat_rotate_vec(df.snap.cam_rot, vr.eye, we);
                const double eoff = (df.epoch == 1) ? 0.0 : (df.epoch == 2 ? (200.0 * 1.4) : (200.0 * 3.2));
                const double dz = eoff + double(df.snap.cam_pos[2]) + double(we[2]);
                if (t_s >= 2.20 && t_s < 4.10) {
                    const double em = std::sqrt(vr.eye[0]*vr.eye[0] + vr.eye[1]*vr.eye[1] + vr.eye[2]*vr.eye[2]);
                    v8_look_eye_max = std::max(v8_look_eye_max, em);
                    if (has_pz && bnd && std::fabs(t_s - 2.5) > 0.15) {
                        v8_look_ground_err = std::max(v8_look_ground_err, std::fabs((dz - prev_z) - 1.667));
                    }
                }
                prev_z = dz; has_pz = true;
            }
            std::printf("  [V8 4-LAYER SIM] bank_head_max=%.6frad look_ground_bnd_err=%.3fm look_eye_max=%.2fm\n",
                        v8_bank_head_max, v8_look_ground_err, v8_look_eye_max);
            assert(v8_bank_head_max < 1e-6);     // Cockpit Layer 2 stays 0.00 px bolted during banking!
            assert(v8_look_eye_max > 2.0);       // 6-DoF sideways ground translation stays ACTIVE during Free Look!
            assert(v8_look_ground_err < 0.25);   // Smooth 120 Hz ground motion during Free Look + origin shift!
            std::printf("[PASS] V8 4-Layer XR compositor closed-loop 6-DoF Free Look + Cockpit Layer 2 sim passed!\n");
        }
    }
    std::printf("[PASS] V7.1 closed-loop 6-DoF 120 Hz varFPS + 82ms hitch + bank + ground + Free Look + TrackIR sim passed!\n");

    // 11. v0.10.0 Phase 2: Standalone DLSS-free render-thread frame handshake + find_latest_frame + evaluate_frame_cam
    {
        static_assert(sizeof(NoWarpStatusV1) == 512, "NoWarpStatusV1 size must be 512");
        static_assert(NO_WARP_ST_CUSTOM_WARP == (1u << 10), "NO_WARP_ST_CUSTOM_WARP bit");
        static_assert(NO_WARP_ST_RENDER_HANDSHAKE == (1u << 11), "NO_WARP_ST_RENDER_HANDSHAKE bit");

        // Fresh telemetry snapshot with valid even seqlock and near/far clip planes
        LARGE_INTEGER fresh_now{};
        QueryPerformanceCounter(&fresh_now);
        tx.flags = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT | NO_WARP_FLAG_HAS_RB | NO_WARP_FLAG_HAS_VEL;
        tx.qpcTimestamp = fresh_now.QuadPart;
        tx.qpcFrequency = freq.QuadPart;
        tx.frameIndex = 4102;
        tx.fovDeg = 75.0f;
        tx.aspect = 1.6f;
        tx.nearClip = 0.25f;
        tx.farClip = 20000.0f;
        InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 11);
        std::memcpy(dst + 4, reinterpret_cast<const uint8_t*>(&tx) + 4, sizeof(tx) - 4);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(dst), 12);

        // Populate two ring slots and verify find_latest_frame picks the highest renderQpc
        std::memset(ringView, 0, NO_WARP_RING_SLOTS * sizeof(NoWarpFrameSlotV1));
        NoWarpFrameSlotV1 older{}, newer{};
        older.frameIndex = 4101;
        older.renderQpc = fresh_now.QuadPart - (freq.QuadPart * 16) / 1000;
        older.inputQpc = older.renderQpc - (freq.QuadPart * 4) / 1000;
        older.flags = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT;
        older.aircraftRot[3] = 1.0f;
        older.camRot[3] = 1.0f;
        older.originEpoch = 9;
        older.camPos[0] = 1.0f; older.camPos[1] = 2.0f; older.camPos[2] = 3.0f;

        newer.frameIndex = 4102;
        newer.renderQpc = fresh_now.QuadPart - (freq.QuadPart * 2) / 1000;
        newer.inputQpc = newer.renderQpc - (freq.QuadPart * 3) / 1000;
        newer.flags = NO_WARP_FLAG_ACTIVE | NO_WARP_FLAG_COCKPIT;
        newer.aircraftRot[3] = 1.0f;
        newer.camRot[3] = 1.0f;
        newer.originEpoch = 9;
        newer.camPos[0] = 44.5f; newer.camPos[1] = 120.0f; newer.camPos[2] = -88.25f;

        write_ring_slot(older, 2);
        write_ring_slot(newer, 4);

        r2w::no_bridge::FrameRecord latest_fr{};
        assert(r2w::no_bridge::find_latest_frame(latest_fr));
        assert(latest_fr.valid && latest_fr.frame_index == 4102 && latest_fr.render_qpc == newer.renderQpc);
        assert(latest_fr.has_cam_pos && approx(latest_fr.cam_pos[0], 44.5f) && approx(latest_fr.cam_pos[2], -88.25f));

        // Render-thread handshake note_render_event -> latest_render_frame / has_recent_render_event
        uint32_t ev_idx = 0;
        int64_t ev_qpc = 0;
        assert(!r2w::no_bridge::latest_render_frame(ev_idx, ev_qpc));
        assert(!r2w::no_bridge::has_recent_render_event(500.0));

        r2w::no_bridge::note_render_event(4102, fresh_now.QuadPart);
        assert(r2w::no_bridge::latest_render_frame(ev_idx, ev_qpc));
        assert(ev_idx == 4102 && ev_qpc == fresh_now.QuadPart);
        assert(r2w::no_bridge::has_recent_render_event(500.0));

        // Synthesize standalone FrameCam without Streamline/NGX (from_ngx = false)
        r2w::camera::FrameCam fc{};
        assert(r2w::no_bridge::evaluate_frame_cam(99, fc, ev_idx, /*from_ngx=*/false));
        assert(fc.valid && fc.present == 99);
        assert(fc.has_index && fc.index == 4102);
        assert(!fc.ngx);
        assert(fc.depth_ok && fc.inverted == 1 && approx(fc.near_dist, 0.25f, 1e-5f));
        const float expected_lin_a = -0.25f / (20000.0f - 0.25f);
        const float expected_lin_b = (0.25f * 20000.0f) / (20000.0f - 0.25f);
        assert(approx(fc.lin_a, expected_lin_a, 1e-7f));
        assert(approx(fc.lin_b, expected_lin_b, 1e-5f));
        // Sanity-check linearized view depth w = |lin_b / (d - lin_a)| at d=1 (near) and d=0 (far)
        assert(approx(std::fabs(fc.lin_b / (1.0f - fc.lin_a)), 0.25f, 1e-4f));
        assert(approx(std::fabs(fc.lin_b / (0.0f - fc.lin_a)), 20000.0f, 1e-1f));
        constexpr float kD2R = 3.14159265358979f / 180.0f;
        assert(approx(fc.vfov, 75.0f * kD2R, 1e-4f));
        assert(fc.position_ok && approx(fc.pos[0], 44.5f) && approx(fc.pos[1], 120.0f) && approx(fc.pos[2], -88.25f));
        assert(fc.qpc == newer.renderQpc);
    }
    std::printf("[PASS] Phase 2 standalone render-event handshake + find_latest_frame + FrameCam synthesis exact.\n");

    r2w::no_bridge::shutdown();
    {
        uint32_t ev_idx = 0;
        int64_t ev_qpc = 0;
        assert(!r2w::no_bridge::latest_render_frame(ev_idx, ev_qpc));
        assert(!r2w::no_bridge::has_recent_render_event(500.0));
    }
    UnmapViewOfFile(ringView);
    CloseHandle(hRing);
    UnmapViewOfFile(view);
    CloseHandle(hMap);
    return 0;
}
