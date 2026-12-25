#pragma once
// Memory shared between the add-on (inside the game) and reflex2warp_input.exe.
//
// Raw-input registration is per process: if the add-on registered a raw-input mouse window inside the
// game, the game's own registration would be replaced and the game would stop seeing the mouse. So a
// tiny helper process registers instead (RIDEV_INPUTSINK, never in the foreground) and adds every
// relative mouse motion to two counters here, at the moment Windows delivers it.
#include <cstdint>

namespace r2w {

constexpr uint32_t kInputMagic = 0x49573252u;  // "R2WI"
constexpr uint32_t kInputVersion = 1;

struct alignas(64) InputShared {
    uint32_t magic;
    uint32_t version;
    volatile int64_t acc_x;      // running sum of relative raw mouse counts (right = +)
    volatile int64_t acc_y;      // (down = +)
    volatile int64_t last_qpc;   // QueryPerformanceCounter of the last mouse event
    volatile int64_t events;     // number of mouse events seen
    volatile int64_t heartbeat;  // incremented by the helper every 100 ms
    volatile int32_t helper_pid;
    volatile int32_t quit;       // set to 1 by the add-on to stop the helper
};

// Name of the file mapping; %lu is the game's process id.
constexpr const wchar_t* kInputMappingFormat = L"Local\\Reflex2Warp.Input.%lu";

}  // namespace r2w
