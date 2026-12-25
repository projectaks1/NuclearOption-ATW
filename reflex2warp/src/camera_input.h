#pragma once

#include <cmath>
#include <cstdint>

namespace r2w::camera::input {

struct Step {
    int64_t qpc = 0;
    double dx = 0.0, dy = 0.0;    // raw counts, right and down
    double yaw = 0.0, pitch = 0.0; // camera degrees, right and up
    double degrees = 0.0;
};

inline bool stick_active(int lx, int ly, int rx, int ry) {
    return std::abs(lx) > 7849 || std::abs(ly) > 7849 || std::abs(rx) > 8689 || std::abs(ry) > 8689;
}

// A vertical limit, recoil or auto-centring can affect one axis while the other
// still tracks perfectly. Test the two axes separately at the same candidate lag.
struct AxisFit {
    double dot = 0, mouse2 = 0, camera2 = 0;
    double mouse_sum = 0, camera_sum = 0;
    int agree = 0, count = 0;

    void add(double mouse, double camera) {
        dot += mouse * camera;
        mouse2 += mouse * mouse;
        camera2 += camera * camera;
        mouse_sum += mouse;
        camera_sum += camera;
        ++count;
        if (mouse * camera > 0.00001) ++agree;
    }

    double score(bool direct, bool tracking) const {
        if (dot <= 0 || !agree || mouse2 < 0.000025 || camera2 < 0.000025) return 0;
        // A short flick may have only a single non-zero sample. Require a
        // particularly close match for those. Direct cameras have no input marker.
        if (direct && (agree < 3 || mouse2 <= 0.04 || camera2 <= 0.04)) return 0;
        const double threshold = agree < 3 || camera2 < 0.0025 ? 0.90 : 0.65;
        // A fresh installation may be far from the game's sensitivity. Let
        // several tightly correlated samples bootstrap automatic calibration.
        const bool strong = agree >= 5 && dot * dot >= 0.95 * mouse2 * camera2;
        const double limit = direct ? 25.0 : strong ? 1024.0 : 64.0;
        if (camera2 * limit <= mouse2 || camera2 >= limit * mouse2 || dot * dot < threshold * mouse2 * camera2) return 0;
        // A script can pan at constant speed as the mouse accelerates and
        // slows down. Don't restart for that coincidence. A camera that was
        // already following can hit its speed limit without losing the turn.
        if (!direct && !tracking && count >= 5 && camera_sum * camera_sum > 0.999 * count * camera2 &&
            mouse_sum * mouse_sum < 0.999 * count * mouse2 && dot * dot < 0.999 * mouse2 * camera2) return 0;
        return dot * dot / (mouse2 * camera2);
    }
};

struct Match {
    double score = 0, counts = 0;
    int lag = -1;  // half frames
    void consider(double fit, double input, int offset, int previous) {
        // Keep the previous offset when several delays explain the turn
        // almost equally well. A steady pan does not disambiguate them.
        const auto ranked = [previous](double s, int i) { return s > 0 && i == previous ? s + 0.015 : s; };
        if (ranked(fit, offset) <= ranked(score, lag)) return;
        score = fit;
        counts = input;
        lag = offset;
    }
};

struct Response {
    Match x, y;
    bool follows() const { return x.score > 0 || y.score > 0; }
};

// Compare steps, including those on both sides of reversals. A left-right
// sweep can have zero net displacement even when the camera follows exactly.
template <int N>
Response match_sweep(const Step (&steps)[N], int next, int64_t now, int64_t frequency, double yaw, double pitch,
                     bool direct, bool tracking = false, int lag_x = -1, int lag_y = -1) {
    Response best;
    // Four frames are only 17 ms at 240 Hz. Allow the same response time at high
    // rates as at low ones. Direct DLSS keeps its existing four-frame bound.
    const int64_t max_delay = direct ? frequency * 14 / 100 : frequency / 10;
    for (int half_frames = 0; half_frames <= 2 * (N - 1) && (!direct || half_frames <= 8); ++half_frames) {
        const int lag = half_frames / 2, blend = half_frames % 2;
        const auto& oldest = steps[(next + N - 1 - lag - blend) % N];
        if (!oldest.qpc || now - oldest.qpc > max_delay) break;
        AxisFit horizontal, vertical;
        for (int i = 0; i + lag + blend < N; ++i) {
            const auto& c = steps[(next + N - 1 - i) % N];
            const auto& m = steps[(next + N - 1 - i - lag) % N];
            // Reports on opposite sides of a frame boundary may drive one camera step.
            const auto& prev = steps[(next + N - 1 - i - lag - blend) % N];
            if (!prev.qpc || prev.qpc > m.qpc || m.qpc > c.qpc || c.qpc > now || now - prev.qpc > frequency * 45 / 100) break;
            if (c.qpc - prev.qpc > max_delay) continue;
            horizontal.add(yaw * (m.dx + prev.dx) * 0.5, c.yaw);
            vertical.add(pitch * (m.dy + prev.dy) * 0.5, c.pitch);
        }
        const auto& newer = steps[(next + N - 1 - lag) % N];
        best.x.consider(horizontal.score(direct, tracking), (newer.dx + oldest.dx) * 0.5, half_frames, lag_x);
        best.y.consider(vertical.score(direct, tracking), (newer.dy + oldest.dy) * 0.5, half_frames, lag_y);
        if (direct && best.follows()) break;
        // A nearly exact fit on each moving axis leaves no useful work at
        // higher offsets. Always try the previous candidates before stopping.
        if (half_frames >= lag_x && half_frames >= lag_y && best.follows() &&
            (best.x.score >= 0.99999 || horizontal.mouse2 == 0 || horizontal.camera2 == 0) &&
            (best.y.score >= 0.99999 || vertical.mouse2 == 0 || vertical.camera2 == 0)) break;
    }
    return best;
}

template <int N>
bool follows_sweep(const Step (&steps)[N], int next, int64_t now, int64_t frequency, double yaw, double pitch) {
    return match_sweep(steps, next, now, frequency, yaw, pitch, false).follows();
}

// Classify camera response once per game camera, independently of how many
// interpolated pictures were presented between samples.
struct FollowState {
    static constexpr int capacity = 128;  // 450 ms even at 240 game frames/s
    Step steps[capacity] = {};
    int next = 0, value = -1;
    int64_t mismatch_since = 0;
    Response match;
    const char* reason = "waiting for input";

    int observe(Step step, int64_t frequency, double yaw, double pitch, bool direct, bool active, bool recent) {
        steps[next] = step;
        next = (next + 1) % capacity;
        const int64_t now = step.qpc;
        double travel = 0, settled = 0, degrees = 0, recent_degrees = 0;
        int intervals = 0;
        for (int k = 0; k < capacity; ++k) {
            const Step& s = steps[(next + capacity - 1 - k) % capacity];
            const int64_t age = now - s.qpc;
            if (!s.qpc || age < 0 || age > frequency * 450 / 1000) break;
            ++intervals;
            const double counts = std::fabs(s.dx) + std::fabs(s.dy);
            travel += counts;
            degrees += s.degrees;
            if (age <= frequency / 5) recent_degrees += s.degrees;
            if (age >= frequency * 80 / 1000) settled += counts;
        }

        // Use travel, not net displacement, to recognise an active mouse. A
        // reversal can return to the starting point with substantial input.
        match = travel >= 5 && degrees >= (direct ? 0.25 : 0.05)
                    ? match_sweep(steps, next, now, frequency, yaw, pitch, direct, value == 1, match.x.lag, match.y.lag)
                    : Response{};
        const bool controller = (active && (recent_degrees >= 0.5 || travel < 2)) ||
                                (recent && travel < 2 && (recent_degrees >= 0.5 || value <= 0));
        if (match.follows() || controller) {
            mismatch_since = 0;
            value = 1;
            reason = match.follows() ? "matched mouse turn" : "controller or movement input";
        } else {
            // Only negative evidence excludes the newest 80 ms of input. Wait
            // for persistent disagreement before hiding the presenter.
            const bool ignored = intervals >= 3 && settled >= 8;
            const bool scripted = travel < 2 && !recent && recent_degrees >= 0.5;
            if (!ignored && !scripted) mismatch_since = 0;
            else if (!mismatch_since) mismatch_since = now;
            else if (now - mismatch_since >= frequency * 150 / 1000) {
                value = 0;
                if (scripted) reason = "camera moving without input";
                else if (degrees < 0.25) reason = "camera still during mouse motion";
                else reason = "camera and mouse motion disagree";
            }
        }
        return value;
    }
};

}  // namespace r2w::camera::input
