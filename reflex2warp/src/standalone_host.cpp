// Nuclear Option ATW v0.10.2 (Phase 3): Standalone BepInEx-loaded native D3D12 host (NoAtwNative.dll).
// Zero ReShade, zero dxgi.dll proxy, zero DLSS/Streamline/NGX dependencies.
// Loaded directly by NuclearOptionWarpBridge.dll via LoadLibraryW + NoAtwInit().
#include "common.h"
#include "hooks.h"
#include "input_client.h"
#include "no_bridge.h"
#include "settings.h"
#include "ue4_view.h"
#include "warp.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <share.h>
#include <string>

using Microsoft::WRL::ComPtr;

namespace r2w {

namespace {

HMODULE g_module = nullptr;
std::mutex g_log_mutex;
FILE* g_log_file = nullptr;

std::atomic<bool> g_initialized{false};
std::atomic<bool> g_hooks_installed{false};
std::atomic<bool> g_shutting_down{false};

// Re-entrancy guards so Present->Present1 or ResizeBuffers->ResizeBuffers1 forwarding runs our logic strictly once.
thread_local bool t_in_present_hook = false;
thread_local bool t_in_resize_hook = false;

std::atomic_flag g_presenting = ATOMIC_FLAG_INIT;
struct PresentGuard {
    const bool entered = !g_presenting.test_and_set(std::memory_order_acquire);
    ~PresentGuard() {
        if (entered) g_presenting.clear(std::memory_order_release);
    }
};

// Track the game's DIRECT ID3D12CommandQueue(s) from ExecuteCommandLists with a ~1 ns fast path.
struct QueueRecord {
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Device* device = nullptr;
    DWORD tid = 0;
    int64_t qpc = 0;
};
constexpr int kMaxTrackedQueues = 16;
std::mutex g_queue_mutex;
QueueRecord g_queues[kMaxTrackedQueues] = {};
std::atomic<ID3D12CommandQueue*> g_fast_queue{nullptr};
std::atomic<DWORD> g_fast_queue_tid{0};

// Track per-swapchain color space from SetColorSpace1.
struct ColorSpaceEntry {
    IDXGISwapChain* sc = nullptr;
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};
constexpr int kMaxSwapchains = 8;
std::mutex g_cs_mutex;
ColorSpaceEntry g_color_spaces[kMaxSwapchains] = {};

void open_log_file(const wchar_t* game_root_dir) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file) return;
    std::wstring dir;
    if (game_root_dir && game_root_dir[0]) {
        dir = game_root_dir;
        if (dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
    } else {
        dir = module_folder(nullptr);
    }
    const std::wstring path = dir + L"NoAtwNative.log";
    g_log_file = _wfsopen(path.c_str(), L"wb", _SH_DENYNO);
}

void close_log_file() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file) {
        std::fflush(g_log_file);
        std::fclose(g_log_file);
        g_log_file = nullptr;
    }
}

const char* level_tag(Log level) {
    switch (level) {
        case Log::error: return "ERROR";
        case Log::warning: return "WARN ";
        case Log::info: return "INFO ";
        case Log::debug: return "DEBUG";
        default: return "INFO ";
    }
}

void record_direct_queue(DWORD tid, ID3D12CommandQueue* queue) {
    if (!queue) return;
    D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;

    const int64_t now = qpc_now();
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        int slot = -1;
        int oldest = 0;
        for (int i = 0; i < kMaxTrackedQueues; ++i) {
            if (g_queues[i].queue == queue && g_queues[i].tid == tid) {
                slot = i;
                break;
            }
            if (!g_queues[i].queue && slot < 0) slot = i;
            if (g_queues[i].qpc < g_queues[oldest].qpc) oldest = i;
        }
        if (slot < 0) slot = oldest;
        g_queues[slot].queue = queue;
        g_queues[slot].device = dev.Get();
        g_queues[slot].tid = tid;
        g_queues[slot].qpc = now;
    }
    g_fast_queue.store(queue, std::memory_order_relaxed);
    g_fast_queue_tid.store(tid, std::memory_order_relaxed);
}

ID3D12CommandQueue* find_queue_for_present(ID3D12Device* dev, DWORD present_tid) {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    ID3D12CommandQueue* best_same_tid = nullptr;
    int64_t best_same_tid_qpc = 0;
    ID3D12CommandQueue* best_any = nullptr;
    int64_t best_any_qpc = 0;
    for (int i = 0; i < kMaxTrackedQueues; ++i) {
        const auto& r = g_queues[i];
        if (!r.queue || r.device != dev) continue;
        if (r.tid == present_tid && r.qpc >= best_same_tid_qpc) {
            best_same_tid = r.queue;
            best_same_tid_qpc = r.qpc;
        }
        if (r.qpc >= best_any_qpc) {
            best_any = r.queue;
            best_any_qpc = r.qpc;
        }
    }
    return best_same_tid ? best_same_tid : best_any;
}

void set_tracked_color_space(IDXGISwapChain* sc, DXGI_COLOR_SPACE_TYPE space) {
    if (!sc) return;
    std::lock_guard<std::mutex> lock(g_cs_mutex);
    int empty = -1;
    for (int i = 0; i < kMaxSwapchains; ++i) {
        if (g_color_spaces[i].sc == sc) {
            g_color_spaces[i].space = space;
            return;
        }
        if (!g_color_spaces[i].sc && empty < 0) empty = i;
    }
    const int idx = empty >= 0 ? empty : 0;
    g_color_spaces[idx].sc = sc;
    g_color_spaces[idx].space = space;
}

DXGI_COLOR_SPACE_TYPE get_tracked_color_space(IDXGISwapChain* sc, DXGI_FORMAT fmt) {
    {
        std::lock_guard<std::mutex> lock(g_cs_mutex);
        for (int i = 0; i < kMaxSwapchains; ++i) {
            if (g_color_spaces[i].sc == sc) return g_color_spaces[i].space;
        }
    }
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

// ----------------------------------------------------------------------------------------------------
// DXGI + D3D12 Hook Trampolines
// ----------------------------------------------------------------------------------------------------

using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using FnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using FnResizeBuffers1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using FnSetColorSpace1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
using FnExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

FnPresent g_orig_present = nullptr;
FnPresent1 g_orig_present1 = nullptr;
FnResizeBuffers g_orig_resize = nullptr;
FnResizeBuffers1 g_orig_resize1 = nullptr;
FnSetColorSpace1 g_orig_set_cs1 = nullptr;
FnExecuteCommandLists g_orig_exec_cmd_lists = nullptr;

void STDMETHODCALLTYPE hk_exec_cmd_lists(ID3D12CommandQueue* queue, UINT num_lists, ID3D12CommandList* const* lists) {
    if (!g_shutting_down.load(std::memory_order_relaxed) && !Warp::is_own_command_thread() && queue) {
        const DWORD tid = GetCurrentThreadId();
        if (queue != g_fast_queue.load(std::memory_order_relaxed) ||
            tid != g_fast_queue_tid.load(std::memory_order_relaxed)) {
            record_direct_queue(tid, queue);
        }
    }
    g_orig_exec_cmd_lists(queue, num_lists, lists);
}

void handle_game_present(IDXGISwapChain* sc) {
    if (!sc || g_shutting_down.load(std::memory_order_relaxed)) return;

    // Only intercept HWND swap chains (DirectComposition overlay swap chains have no HWND and fail GetHwnd).
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) || !sc1) return;
    HWND hwnd = nullptr;
    if (FAILED(sc1->GetHwnd(&hwnd)) || !hwnd) return;

    ComPtr<ID3D12Device> dev;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;

    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;

    ID3D12CommandQueue* queue = find_queue_for_present(dev.Get(), GetCurrentThreadId());
    if (!queue) {
        static int s_missing_q_logs = 0;
        if (++s_missing_q_logs == 1 || s_missing_q_logs == 60) {
            logf(Log::warning, "standalone host: waiting for D3D12 DIRECT command queue (frame %d)", s_missing_q_logs);
        }
        return;
    }

    const UINT bb_idx = sc3->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> bb;
    if (FAILED(sc3->GetBuffer(bb_idx, IID_PPV_ARGS(&bb))) || !bb) return;

    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    if (bbd.Width < 200 || bbd.Height < 200) return;

    static bool s_logged_first = false;
    if (!s_logged_first) {
        s_logged_first = true;
        logf(Log::info, "standalone D3D12 swapchain attached: %llux%u fmt=%d hwnd=0x%p dev=0x%p queue=0x%p",
             static_cast<unsigned long long>(bbd.Width), bbd.Height, int(bbd.Format),
             hwnd, dev.Get(), queue);
    }

    const PresentGuard guard;
    if (!guard.entered) return;

    g_input.poll();
    const DXGI_COLOR_SPACE_TYPE space = get_tracked_color_space(sc, bbd.Format);
    g_warp.on_present_native(dev.Get(), queue, bb.Get(), hwnd, space);
}

HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
    if (!Warp::is_own_command_thread() && !t_in_present_hook && !g_shutting_down.load(std::memory_order_relaxed)) {
        t_in_present_hook = true;
        handle_game_present(sc);
        t_in_present_hook = false;
    }
    return g_orig_present(sc, sync_interval, flags);
}

HRESULT STDMETHODCALLTYPE hk_present1(IDXGISwapChain1* sc1, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    if (!Warp::is_own_command_thread() && !t_in_present_hook && !g_shutting_down.load(std::memory_order_relaxed)) {
        t_in_present_hook = true;
        handle_game_present(sc1);
        t_in_present_hook = false;
    }
    return g_orig_present1(sc1, sync_interval, flags, params);
}

void handle_game_resize(IDXGISwapChain* sc) {
    if (!sc || g_shutting_down.load(std::memory_order_relaxed)) return;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) || !sc1) return;
    HWND hwnd = nullptr;
    if (FAILED(sc1->GetHwnd(&hwnd)) || !hwnd) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    logf(Log::info, "standalone D3D12 swapchain ResizeBuffers: flushing ATW before resize");
    g_warp.on_destroy_swapchain_native();
}

HRESULT STDMETHODCALLTYPE hk_resize_buffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (!Warp::is_own_command_thread() && !t_in_resize_hook) {
        t_in_resize_hook = true;
        handle_game_resize(sc);
        const HRESULT hr = g_orig_resize(sc, count, w, h, fmt, flags);
        t_in_resize_hook = false;
        return hr;
    }
    return g_orig_resize(sc, count, w, h, fmt, flags);
}

HRESULT STDMETHODCALLTYPE hk_resize_buffers1(IDXGISwapChain3* sc3, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                                             const UINT* node_mask, IUnknown* const* queues) {
    if (!Warp::is_own_command_thread() && !t_in_resize_hook) {
        t_in_resize_hook = true;
        handle_game_resize(sc3);
        const HRESULT hr = g_orig_resize1(sc3, count, w, h, fmt, flags, node_mask, queues);
        t_in_resize_hook = false;
        return hr;
    }
    return g_orig_resize1(sc3, count, w, h, fmt, flags, node_mask, queues);
}

HRESULT STDMETHODCALLTYPE hk_set_color_space1(IDXGISwapChain3* sc3, DXGI_COLOR_SPACE_TYPE space) {
    const HRESULT hr = g_orig_set_cs1(sc3, space);
    if (SUCCEEDED(hr) && sc3 && !Warp::is_own_command_thread()) {
        set_tracked_color_space(sc3, space);
    }
    return hr;
}

bool install_dxgi_d3d12_hooks() {
    HMODULE d3d12_mod = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12_mod) d3d12_mod = LoadLibraryW(L"d3d12.dll");
    HMODULE dxgi_mod = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi_mod) dxgi_mod = LoadLibraryW(L"dxgi.dll");
    if (!d3d12_mod || !dxgi_mod) {
        logf(Log::error, "standalone host: d3d12.dll (0x%p) or dxgi.dll (0x%p) not loaded", d3d12_mod, dxgi_mod);
        return false;
    }

    using FnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using FnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fn_create_dev = reinterpret_cast<FnD3D12CreateDevice>(GetProcAddress(d3d12_mod, "D3D12CreateDevice"));
    auto fn_create_fac = reinterpret_cast<FnCreateDXGIFactory1>(GetProcAddress(dxgi_mod, "CreateDXGIFactory1"));
    if (!fn_create_dev || !fn_create_fac) {
        logf(Log::error, "standalone host: missing D3D12CreateDevice or CreateDXGIFactory1 export");
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_module ? g_module : GetModuleHandleW(nullptr);
    wc.lpszClassName = L"NoAtwDummyBootstrapWnd";
    RegisterClassExW(&wc);
    HWND dummy_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                      0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummy_hwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        logf(Log::error, "standalone host: CreateWindowExW failed (%lu)", GetLastError());
        return false;
    }

    void* fn_present = nullptr;
    void* fn_present1 = nullptr;
    void* fn_resize = nullptr;
    void* fn_resize1 = nullptr;
    void* fn_set_cs1 = nullptr;
    void* fn_exec = nullptr;

    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<ID3D12Device> dev;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<IDXGISwapChain1> sc1;
        ComPtr<IDXGISwapChain3> sc3;

        HRESULT hr = fn_create_fac(IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) {
            ComPtr<IDXGIAdapter1> adapter;
            factory->EnumAdapters1(0, &adapter);
            hr = fn_create_dev(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        }
        if (SUCCEEDED(hr)) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        }
        if (SUCCEEDED(hr)) {
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width = 16;
            sd.Height = 16;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            hr = factory->CreateSwapChainForHwnd(queue.Get(), dummy_hwnd, &sd, nullptr, nullptr, &sc1);
        }
        if (SUCCEEDED(hr)) {
            hr = sc1.As(&sc3);
        }
        if (SUCCEEDED(hr) && sc3 && queue) {
            void** sc_vt = *reinterpret_cast<void***>(sc3.Get());
            void** q_vt = *reinterpret_cast<void***>(queue.Get());
            fn_present = sc_vt[8];
            fn_resize = sc_vt[13];
            fn_present1 = sc_vt[22];
            fn_set_cs1 = sc_vt[38];
            fn_resize1 = sc_vt[39];
            fn_exec = q_vt[10];
        } else {
            logf(Log::error, "standalone host: dummy D3D12 swapchain bootstrap failed (hr=0x%08X)", unsigned(hr));
        }
    }

    DestroyWindow(dummy_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (!fn_present || !fn_exec) return false;

    bool ok = true;
    ok &= hooks::hook_function(fn_exec, reinterpret_cast<void*>(&hk_exec_cmd_lists),
                               reinterpret_cast<void**>(&g_orig_exec_cmd_lists), "ID3D12CommandQueue::ExecuteCommandLists");
    ok &= hooks::hook_function(fn_present, reinterpret_cast<void*>(&hk_present),
                               reinterpret_cast<void**>(&g_orig_present), "IDXGISwapChain::Present");
    if (fn_present1 && fn_present1 != fn_present) {
        hooks::hook_function(fn_present1, reinterpret_cast<void*>(&hk_present1),
                             reinterpret_cast<void**>(&g_orig_present1), "IDXGISwapChain1::Present1");
    }
    if (fn_resize) {
        hooks::hook_function(fn_resize, reinterpret_cast<void*>(&hk_resize_buffers),
                             reinterpret_cast<void**>(&g_orig_resize), "IDXGISwapChain::ResizeBuffers");
    }
    if (fn_resize1 && fn_resize1 != fn_resize) {
        hooks::hook_function(fn_resize1, reinterpret_cast<void*>(&hk_resize_buffers1),
                             reinterpret_cast<void**>(&g_orig_resize1), "IDXGISwapChain3::ResizeBuffers1");
    }
    if (fn_set_cs1) {
        hooks::hook_function(fn_set_cs1, reinterpret_cast<void*>(&hk_set_color_space1),
                             reinterpret_cast<void**>(&g_orig_set_cs1), "IDXGISwapChain3::SetColorSpace1");
    }

    if (ok) {
        g_hooks_installed.store(true, std::memory_order_release);
        logf(Log::info, "standalone D3D12/DXGI hooks installed (Present=0x%p Present1=0x%p Resize=0x%p ExecCmdLists=0x%p)",
             fn_present, fn_present1, fn_resize, fn_exec);
    }
    return ok;
}

}  // namespace

HMODULE self_module() { return g_module; }

void logf(Log level, const char* fmt, ...) {
    char body[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD tid = GetCurrentThreadId();

    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file) {
        std::fprintf(g_log_file, "%02u:%02u:%02u.%03u [%05lu] | %s | NoAtwNative: %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, tid, level_tag(level), body);
        std::fflush(g_log_file);
    }
}

namespace ue4 {
bool available() { return false; }
void suspend() {}
bool evaluate(const Frame&, uint64_t, camera::FrameCam&) { return false; }
}  // namespace ue4

}  // namespace r2w

extern "C" __declspec(dllexport) int __stdcall NoAtwInit(const wchar_t* game_root_dir) {
    if (r2w::g_initialized.exchange(true)) return r2w::g_hooks_installed.load() ? 1 : 0;
    r2w::g_shutting_down.store(false, std::memory_order_release);
    r2w::open_log_file(game_root_dir);
    r2w::logf(r2w::Log::info, "Nuclear Option ATW v0.10.2 Standalone Native Runtime (NoAtwNative.dll) initializing (zero ReShade, zero DLSS/NGX)");

    r2w::load_settings();
    if (!r2w::hooks::init()) {
        r2w::logf(r2w::Log::error, "MinHook initialization failed");
        r2w::g_initialized.store(false);
        return 0;
    }
    if (!r2w::g_input.start()) {
        r2w::logf(r2w::Log::warning, "mouse helper: %s", r2w::g_input.status());
    }
    if (!r2w::install_dxgi_d3d12_hooks()) {
        r2w::logf(r2w::Log::error, "DXGI/D3D12 hook installation failed");
        return 0;
    }
    return 1;
}

extern "C" __declspec(dllexport) void __stdcall NoAtwShutdown() {
    if (!r2w::g_initialized.exchange(false)) return;
    r2w::g_shutting_down.store(true, std::memory_order_release);
    r2w::logf(r2w::Log::info, "NoAtwNative shutting down");
    r2w::g_warp.shutdown_native();
    r2w::hooks::shutdown();
    r2w::no_bridge::shutdown();
    r2w::g_input.stop();
    r2w::g_hooks_installed.store(false, std::memory_order_release);
    r2w::close_log_file();
}

extern "C" __declspec(dllexport) void __stdcall NoAtwRenderEvent(int eventId, void* /*data*/) {
    if (eventId > 0) {
        r2w::no_bridge::note_render_event(static_cast<uint32_t>(eventId), r2w::qpc_now());
    }
}

extern "C" __declspec(dllexport) int __stdcall NoAtwIsHooked() {
    return r2w::g_hooks_installed.load(std::memory_order_acquire) ? 1 : 0;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        r2w::g_module = module;
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH) {
        NoAtwShutdown();
    }
    return TRUE;
}
