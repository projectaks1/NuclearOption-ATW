#include "../src/frame_generation.h"
#include "../src/camera_input.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

// The presenter at 240 Hz with five sets, fed `rate` pictures a second that each finish up to `jitter` ms early or
// late: how many pictures it leaves out in 10 s.
static unsigned simulate_presenter(double rate, double jitter, bool in_order, int behind) {
    uint64_t seq[5] = {};
    bool finished[5] = {true, true, true, true, true};
    uint64_t shown = 0, next = 1;
    int on_screen = -1;
    unsigned skipped = 0;
    const auto arrival = [&](uint64_t k) {
        uint64_t z = k + 0x9E3779B97F4A7C15ull;  // splitmix64
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        return double(k) / rate + (double(z % 2001) - 1000.0) / 1000.0 * jitter / 1000.0;
    };
    for (int refresh = 1; refresh <= 2400; ++refresh) {
        for (const double t = refresh / 240.0; arrival(next) <= t; ++next) {
            int w = -1;  // the capture side rewrites the oldest set that is not on screen
            for (int i = 0; i < 5; ++i)
                if (i != on_screen && (w < 0 || seq[i] < seq[w])) w = i;
            seq[w] = next;
        }
        const int pick = r2w::fg::next_picture(seq, finished, 5, shown, in_order, behind);
        if (pick < 0) continue;
        if (seq[pick] > shown + 1) skipped += unsigned(seq[pick] - shown - 1);
        shown = seq[pick];
        on_screen = pick;
    }
    return skipped;
}

static void check(bool result, int line) {
    if (result) return;
    std::fprintf(stderr, "Frame generation test failed at line %d\n", line);
    std::exit(1);
}
#define CHECK(condition) check((condition), __LINE__)

static void check_camera_response() {
    using namespace r2w::camera::input;
    constexpr double sensitivity = 0.112064;
    constexpr int64_t freq = 1000000;
    unsigned cases = 0;
    for (int hz : {24, 30, 40, 60, 80, 120, 165, 240}) {
        for (int period : {300, 450, 750, 1000, 1500}) {
            for (int mode = 0; mode < 7; ++mode) {
                FollowState state;
                double eased = 0;
                const int lag = mode == 0 ? 0 : (hz * 40 + 500) / 1000;
                const auto input = [&](int i) {
                    if (i <= 0) return 0.0;
                    const double phase = 6.28318530718 * 1000.0 * i / (hz * period);
                    const double speed = 1200.0 / hz;
                    if (mode == 4) return std::cos(phase) > 0 ? speed : -speed;
                    if (mode == 5) return std::fabs(std::cos(phase)) > 0.93 ? std::copysign(speed * 3, std::cos(phase)) : 0.0;
                    return std::round(speed * std::cos(phase));
                };
                for (int i = 1; i <= 4 * hz; ++i) {
                    const double counts = input(i);
                    const double camera = input(i - lag) * sensitivity;
                    eased += (camera - eased) * (18.0 / hz);
                    const double turn = mode == 2 ? eased : mode == 3 ? camera * 0.4 : camera;
                    const bool vertical = mode == 6;
                    Step s{freq + i * freq / hz, vertical ? 0 : counts, vertical ? -counts : mode == 1 ? 2 * counts : 0,
                           vertical ? 0 : turn, vertical ? turn : 0, std::fabs(turn)};
                    const int result = state.observe(s, freq, sensitivity, -sensitivity, false, false, false);
                    CHECK(result != 0);
                    if (i > hz) CHECK(result == 1);
                }
                ++cases;
            }
        }
    }
    FollowState follow;
    int64_t time = freq;
    const auto sample = [&](double dx, double yaw, double tilt = 0, bool stick = false) {
        time += freq / 30;
        const Step s{time, dx, 0, yaw, tilt, std::hypot(yaw, tilt)};
        return follow.observe(s, freq, sensitivity, -sensitivity, false, stick, stick);
    };
    for (int i = 0; i < 30; ++i) sample(10, 10 * sensitivity);
    CHECK(follow.value == 1);
    for (int i = 0; i < 25; ++i) CHECK(sample(0, 0) == 1);  // stopping is not a menu
    for (int i = 0; i < 5; ++i) CHECK(sample(12, 0) == 1);  // still waiting for a response
    for (int i = 0; i < 15; ++i) sample(12, 0);
    CHECK(follow.value == 0);
    for (int i = 0; i < 20; ++i) CHECK(sample(0, 0) == 0);  // a menu remains paused
    for (int i = 0; i < 5; ++i) sample(-15, -15 * sensitivity);
    CHECK(follow.value == 1);
    for (int i = 0; i < 30; ++i) sample(10, -1);
    CHECK(follow.value == 0);
    for (int i = 0; i < 30; ++i) sample(10, 0, 1);
    CHECK(follow.value == 0);
    for (int i = 0; i < 30; ++i) sample(0, 1, 0, true);
    CHECK(follow.value == 1);
    for (int i = 0; i < 30; ++i) sample(0, 1);
    CHECK(follow.value == 0);
    // Reversals in an unrelated, constant-speed scripted pan must not wake
    // the overlay. A true one-frame-delayed turn must wake it, even at low gain.
    for (int i = 0; i < 180; ++i)
        CHECK(sample(std::round(40 * std::cos(i * 0.104719755)), 1) == 0);
    follow = {};
    for (int i = 0; i < 60; ++i) {
        time += freq / 30;
        const Step s{time, 1, 0, i ? 0.008 : 0.0, 0, i ? 0.008 : 0.0};
        CHECK(follow.observe(s, freq, 0.008, -0.008, false, false, false) != 0);
    }
    CHECK(follow.value == 1);
    std::printf("Camera follow OK: %u turns at 24-240 fps, reversals, easing, pitch limit, idle, menus, scripts and gamepad\n", cases);
}

int main() {
    using namespace r2w::fg;
    check_camera_response();
    Cadence c;
    const auto group = [&](uint32_t id, unsigned count) {
        for (unsigned i = 0; i < count; ++i) c.next(id);
    };
    group(0, 3);  // joined a 6x group halfway through
    group(1, 6);
    group(2, 6);
    unsigned made = 0, originals = 0;
    for (unsigned frame = 3; frame < 303; ++frame) {
        for (unsigned i = 0; i < 6; ++i) {
            CHECK(c.next(frame) == (i ? 0u : 6u));
            CHECK(c.size == 6 && c.fraction() == float(i + 1) / 6);
            made += c.generated();
            originals += c.original();
        }
    }
    CHECK(made == 1500 && originals == 300);
    group(303, 5);
    group(304, 6);
    CHECK(c.size == 6);
    group(305, 2);
    group(306, 2);
    group(307, 2);
    CHECK(c.size == 2 && c.original());
    group(309, 2);
    CHECK(!c.size && !c.generated() && !c.original());
    group(310, 1);
    group(311, 1);
    group(312, 1);
    CHECK(c.size == 1 && c.original());
    c = {};
    group(0xfffffffd, 4);
    group(0xfffffffe, 4);
    group(0xffffffff, 4);
    group(0, 1);
    CHECK(c.size == 4 && c.generated() && c.fraction() == 0.25f);
    std::puts("Cadence OK: 1500 generated + 300 originals, dropped present, 6x/2x/1x, gap, wrap");

    // One bad group must not change the marker estimate. Matched reports take
    // effect at the start of a group, never halfway through a repeated picture.
    c = {};
    for (uint32_t frame = 10; frame < 14; ++frame) group(frame, 4);
    CHECK(c.size == 4 && !c.reported);
    c.next(14, 6);
    CHECK(c.size == 6 && c.reported);
    c.next(14, 2);
    CHECK(c.size == 6 && c.place == 1 && c.reported);
    group(14, 4);
    c.next(15);
    CHECK(c.size == 4 && !c.reported);
    c.next(17, 99);
    CHECK(!c.size && !c.reported);
    for (uint32_t frame = 18; frame < 618; ++frame) {
        const unsigned size = 2 + frame % 5;
        for (unsigned i = 0; i < size; ++i) {
            c.next(frame, i ? 0 : size);
            CHECK(c.reported && c.size == size && c.place == i);
            CHECK(c.fraction() == float(i + 1) / size);
            CHECK(c.original() == (i + 1 == size));
        }
    }
    std::puts("FG timing OK: 600 changing 2x-6x groups, partial reports, marker fallback and gap");

    Menu menu;
    for (unsigned i = 0; i < 600; ++i) {
        for (unsigned picture = 0; picture < 6; ++picture) menu.observe(i, i % 2 == 0);
        CHECK(!menu.paused);
    }
    menu.observe(600, true);
    menu.observe(601, true);
    CHECK(!menu.paused);
    menu.observe(602, true);
    CHECK(menu.paused);
    menu.observe(603, false);
    CHECK(menu.paused);
    menu.observe(604, false);
    CHECK(!menu.paused);
    menu.observe(605, true);
    menu.observe(606, true);
    menu.observe(609, true);
    CHECK(!menu.paused);
    std::puts("Menu OK: alternating masks, duplicate presents, sustained menu, recovery, gap");

    {
        const uint64_t seq[5] = {5, 7, 6, 0, 3};
        bool done[5] = {true, true, true, true, true};
        CHECK(next_picture(seq, done, 5, 7, false) == -1 && next_picture(seq, done, 5, 7, true) == -1);
        CHECK(next_picture(seq, done, 5, 4, false) == 1);  // the newest
        CHECK(next_picture(seq, done, 5, 4, true) == 2);   // three waiting: the oldest left out, the newest kept for later
        CHECK(next_picture(seq, done, 5, 5, true) == 2);   // two waiting: the older
        CHECK(next_picture(seq, done, 5, 6, true) == 1);
        CHECK(next_picture(seq, done, 5, 0, true, 3) == 4);
        done[1] = false;                                   // 7 not finished
        CHECK(next_picture(seq, done, 5, 5, true) == 2 && next_picture(seq, done, 5, 5, false) == 2);
        CHECK(next_picture(seq, done, 5, 0, true) == 0);   // 3, 5, 6 waiting: 5
    }
    const unsigned newest = simulate_presenter(220.0, 0.6, false, 1), in_order = simulate_presenter(220.0, 0.6, true, 1);
    const unsigned steady = simulate_presenter(180.0, 0.6, true, 1), matched = simulate_presenter(239.0, 0.6, true, 1);
    std::printf("Presenter: 220 pictures/s with 0.6 ms jitter at 240 Hz leave out %u in 10 s (newest), %u (in order); 180/s: %u; "
                "239/s: %u\n", newest, in_order, steady, matched);
    CHECK(newest > 20 && in_order * 10 <= newest && steady == 0);
    std::puts("Next picture OK");
}
