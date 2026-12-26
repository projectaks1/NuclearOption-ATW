// reflex2warp_input.exe - reads raw mouse motion for the Reflex2Warp add-on running inside a game.
//
// Started by the add-on with the game's process id on the command line. It registers for raw mouse
// input with RIDEV_INPUTSINK (input arrives although this process is never in the foreground), adds
// every relative motion to the counters in the shared memory block the add-on created, and exits
// with the game (or when the add-on sets `quit`). It does not read the keyboard and sends nothing anywhere.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdlib>
#include <cwchar>
#include "../src/input_shared.h"

namespace {

r2w::InputShared* g_shared = nullptr;
HANDLE g_parent = nullptr;
int64_t g_local_x = 0;
int64_t g_local_y = 0;
double g_travel_x = 0.0;
double g_travel_y = 0.0;
int64_t g_anchor_x = 0;
int64_t g_anchor_y = 0;
uint32_t g_seq_gen = 0;

void push_ring_sample(int64_t qpc, int64_t x, int64_t y, double tx, double ty) {
    const int64_t idx = g_shared->ring_count;
    r2w::InputRingSample& slot = g_shared->ring[static_cast<uint32_t>(idx) & r2w::kInputRingMask];
    g_seq_gen += 2;
    if (g_seq_gen == 0) g_seq_gen = 2;
    const uint32_t odd = g_seq_gen - 1;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&slot.seq), static_cast<LONG>(odd));
    slot.qpc = qpc;
    slot.x = x;
    slot.y = y;
    slot.travel_x = tx;
    slot.travel_y = ty;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&slot.seq), static_cast<LONG>(g_seq_gen));
    InterlockedExchange64(&g_shared->ring_count, idx + 1);
}

void on_input(HRAWINPUT handle) {
    alignas(8) BYTE buffer[sizeof(RAWINPUT) + 64];
    UINT size = sizeof(buffer);
    const UINT bytes = GetRawInputData(handle, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER));
    if (bytes == UINT(-1) || bytes < sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) return;
    const RAWINPUT* ri = reinterpret_cast<const RAWINPUT*>(buffer);
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;  // pen tablets, remote desktop: not relative counts
    if (!m.lLastX && !m.lLastY) return;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    g_local_x += m.lLastX;
    g_local_y += m.lLastY;
    g_travel_x += (m.lLastX >= 0 ? double(m.lLastX) : -double(m.lLastX));
    g_travel_y += (m.lLastY >= 0 ? double(m.lLastY) : -double(m.lLastY));
    InterlockedExchange64(&g_shared->acc_x, g_local_x);
    InterlockedExchange64(&g_shared->acc_y, g_local_y);
    InterlockedExchange64(&g_shared->last_qpc, t.QuadPart);
    const int64_t moved = (g_local_x > g_anchor_x ? g_local_x - g_anchor_x : g_anchor_x - g_local_x) +
                          (g_local_y > g_anchor_y ? g_local_y - g_anchor_y : g_anchor_y - g_local_y);
    if (moved >= 3) {
        g_anchor_x = g_local_x;
        g_anchor_y = g_local_y;
        InterlockedExchange64(&g_shared->last_moved_qpc, t.QuadPart);
    }
    push_ring_sample(t.QuadPart, g_local_x, g_local_y, g_travel_x, g_travel_y);
    InterlockedIncrement64(&g_shared->events);
}

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INPUT:
        on_input(reinterpret_cast<HRAWINPUT>(lp));
        break;  // DefWindowProc still has to run for WM_INPUT
    case WM_TIMER:
        InterlockedIncrement64(&g_shared->heartbeat);
        if (g_shared->quit || WaitForSingleObject(g_parent, 0) != WAIT_TIMEOUT) DestroyWindow(hwnd);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR cmdline, int) {
    // This standalone reader has no private DLL dependencies. Limit subsequent
    // DLL searches to Windows without changing anything in the parent process.
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) return 8;
    const DWORD parent = static_cast<DWORD>(wcstoul(cmdline, nullptr, 10));
    if (!parent) return 1;
    g_parent = OpenProcess(SYNCHRONIZE, FALSE, parent);
    if (!g_parent) return 2;

    wchar_t name[64];
    swprintf(name, 64, r2w::kInputMappingFormat, static_cast<unsigned long>(parent));
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!mapping) return 3;
    g_shared = static_cast<r2w::InputShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(r2w::InputShared)));
    if (!g_shared || g_shared->magic != r2w::kInputMagic || g_shared->version != r2w::kInputVersion) return 4;

    // Mouse events are handled the moment they arrive; this keeps them from waiting behind other work.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = instance;
    wc.lpszClassName = L"Reflex2WarpInput";
    if (!RegisterClassW(&wc)) return 5;
    // A hidden top-level window that is never shown: RIDEV_INPUTSINK needs a target window.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Reflex2Warp input", WS_POPUP, 0, 0, 0, 0,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 6;
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;  // generic desktop
    device.usUsage = 0x02;      // mouse
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = hwnd;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) return 7;

    // Seed baseline ring sample at helper startup so historical lookups before the first mouse move succeed.
    g_local_x = g_shared->acc_x;
    g_local_y = g_shared->acc_y;
    g_anchor_x = g_local_x;
    g_anchor_y = g_local_y;
    if (g_shared->ring_count <= 0) {
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        push_ring_sample(t0.QuadPart, g_local_x, g_local_y, 0.0, 0.0);
    }

    // The heartbeat timer also watches the parent. No additional thread can
    // still be waiting on the process handle when this window shuts down.
    if (!SetTimer(hwnd, 1, 100, nullptr)) return 9;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->helper_pid), static_cast<LONG>(GetCurrentProcessId()));
    InterlockedIncrement64(&g_shared->heartbeat);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);

    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->helper_pid), 0);
    UnmapViewOfFile(g_shared);
    CloseHandle(mapping);
    CloseHandle(g_parent);
    return 0;
}
