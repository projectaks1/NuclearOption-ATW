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
    InterlockedExchangeAdd64(&g_shared->acc_x, m.lLastX);
    InterlockedExchangeAdd64(&g_shared->acc_y, m.lLastY);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    InterlockedExchange64(&g_shared->last_qpc, t.QuadPart);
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
