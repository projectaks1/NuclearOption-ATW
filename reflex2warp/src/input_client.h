#pragma once
// The add-on's side of the mouse helper (see input_shared.h).
#include "common.h"
#include "input_shared.h"
#include <atomic>

namespace r2w {

// The file name of the module a function's first instructions jump into, following an inline hook through its
// relay ("allocated memory" when it ends outside any module). Empty when the function does not start with a jump
// or the jump stays within its own module.
std::string hook_owner(const void* function);

// Starts exe with the given command line and folder, past hooks on kernel32's CreateProcessW (see
// input_client.cpp). The new process's DLL search prefers System32. Returns ERROR_SUCCESS or the Windows error.
DWORD launch_process(const std::wstring& exe, std::wstring cmdline, const std::wstring& folder, PROCESS_INFORMATION& pi);

class InputClient {
public:
    // Starts the Raw Input reader, reflex2warp_input.exe next to the add-on.
    bool start();
    void stop();
    // Only the present thread checks the process. The overlay reads the published result.
    void poll();
    bool alive() const { return status_.load() == kRunning; }
    // Running sums of raw mouse counts (right/down positive).
    void read(int64_t& x, int64_t& y) const {
        if (!shared_) { x = y = 0; return; }
        x = shared_->acc_x;
        y = shared_->acc_y;
    }
    int64_t events() const { return shared_ ? shared_->events : 0; }
    int64_t last_event_qpc() const { return shared_ ? shared_->last_qpc : 0; }
    int64_t last_moved_qpc() const { return shared_ ? shared_->last_moved_qpc : 0; }
    bool has_history() const { return shared_ && shared_->version == kInputVersion && shared_->ring_count > 0; }
    bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled = nullptr, double* out_tx = nullptr, double* out_ty = nullptr,
                  int64_t* out_sample_qpc = nullptr, bool interpolate = true) const;
    const char* status() const { return status_.load(); }

private:
    HANDLE mapping_ = nullptr;
    InputShared* shared_ = nullptr;
    HANDLE process_ = nullptr;
    int64_t last_beat_ = -1, last_beat_qpc_ = 0;
    static constexpr char kRunning[] = "running (Raw Input)";
    char exit_status_[48]{};
    std::atomic<const char*> status_{"not started"};
};

extern InputClient g_input;

}  // namespace r2w
