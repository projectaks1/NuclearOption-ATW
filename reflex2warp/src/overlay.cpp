#include "overlay.h"
#include <d3d11_4.h>
#include <dcomp.h>
#if __has_include(<presentation.h>)
#include <presentation.h>
#define R2W_COMPOSITION 1
#else
#define R2W_COMPOSITION 0
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace r2w {

namespace {

constexpr wchar_t kClassName[] = L"Reflex2WarpOverlay";
constexpr UINT kBuffers = 4;  // one shown, up to three queued
constexpr UINT kSwapFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCHITTEST: return HTTRANSPARENT;          // clicks go to the game
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;      // never takes the focus
        case WM_SETCURSOR: return FALSE;
        case WM_ERASEBKGND: return 1;
        default: return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool register_class() {
    static bool registered = false;
    if (registered) return true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = overlay_proc;
    wc.hInstance = self_module();
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    registered = true;
    return true;
}

FARPROC dcomp_proc(const char* name) {
    static HMODULE m = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? GetProcAddress(m, name) : nullptr;
}
template <typename T> T dcomp_function(const char* name) {
    return reinterpret_cast<T>(dcomp_proc(name));
}

// The presenter thread uses the DPI awareness of the game's window, so that window coordinates agree.
void match_dpi_awareness(HWND game) {
    using PfnGet = DPI_AWARENESS_CONTEXT(WINAPI*)(HWND);
    using PfnSet = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE user = GetModuleHandleW(L"user32.dll");
    const auto get = user ? reinterpret_cast<PfnGet>(GetProcAddress(user, "GetWindowDpiAwarenessContext")) : nullptr;
    const auto set = user ? reinterpret_cast<PfnSet>(GetProcAddress(user, "SetThreadDpiAwarenessContext")) : nullptr;
    if (get && set) {
        if (DPI_AWARENESS_CONTEXT c = get(game)) set(c);
    }
}

bool flip_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM ||
           f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// A DXGI factory of the system's dxgi.dll. Neither ReShade (when installed as dxgi.dll) nor Streamline's
// interposer wrap what it creates, so the overlay's swap chain stays private to the add-on. Never released
// (it may be needed until the process ends).
IDXGIFactory2* system_factory() {
    static IDXGIFactory2* factory = [] {
        IDXGIFactory2* f = nullptr;
        wchar_t path[MAX_PATH];
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n && n < MAX_PATH - 16 && wcscat_s(path, L"\\dxgi.dll") == 0) {
            if (HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                using Pfn = HRESULT(WINAPI*)(UINT, REFIID, void**);
                if (const auto fn = reinterpret_cast<Pfn>(GetProcAddress(m, "CreateDXGIFactory2")))
                    if (FAILED(fn(0, __uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f)))) f = nullptr;
            }
        }
        if (!f) logf(Log::error, "could not create a DXGI factory from the system's dxgi.dll");
        return f;
    }();
    return factory;
}

const char* space_name(DXGI_COLOR_SPACE_TYPE s) {
    switch (s) {
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "sRGB";
        case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "scRGB";
        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "HDR10";
        default: return "other";
    }
}

}  // namespace

// RTSS may draw its OSD into the second DXGI chain on the game's command queue. D3D12 rejects
// that write (debug message 907) and removes the device. The Windows composition swapchain API
// lets the presenter supply its own textures instead. The game keeps its normal DXGI presentation.
struct Overlay::Composition {
    UINT current = 0;
    Feedback feedback;
#if R2W_COMPOSITION
    using Clock = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
    Clock clock = nullptr;
    ComPtr<ID3D11Device5> dev;
    ComPtr<ID3D11DeviceContext4> context;
    ComPtr<ID3D11Fence> ready11;
    ComPtr<ID3D12Fence> ready12;
    UINT64 value = 0;
    ComPtr<IPresentationManager> manager;
    ComPtr<IPresentationSurface> surface;
    ComPtr<IPresentationBuffer> buffers[kBuffers];
    HANDLE available[kBuffers]{};
    HANDLE lost = nullptr;
    HANDLE statistics = nullptr;
    UINT64 last_used = 0;

    void poll_feedback() {
        // A compositor frame may include the same present again. Only count a
        // new ID when there is an actual display instance or independent flip.
        for (int i = 0; statistics && i < 32 && WaitForSingleObject(statistics, 0) == WAIT_OBJECT_0; ++i) {
            ComPtr<IPresentStatistics> item;
            if (FAILED(manager->GetNextPresentStatistics(&item)) || !item) break;
            const UINT64 id = item->GetPresentId();
            switch (item->GetKind()) {
                case PresentStatisticsKind_PresentStatus: {
                    ComPtr<IPresentStatusPresentStatistics> status;
                    if (SUCCEEDED(item.As(&status)) && status->GetPresentStatus() != PresentStatus_Queued) ++feedback.skipped;
                    continue;
                }
                case PresentStatisticsKind_CompositionFrame: {
                    ComPtr<ICompositionFramePresentStatistics> frame;
                    if (FAILED(item.As(&frame))) continue;
                    UINT count = 0;
                    const CompositionFrameDisplayInstance* outputs = nullptr;
                    frame->GetDisplayInstanceArray(&count, &outputs);
                    if (!count) continue;
                    break;
                }
                case PresentStatisticsKind_IndependentFlipFrame: break;
                default: continue;
            }
            if (id > last_used) {
                last_used = id;
                ++feedback.used;
            }
        }
    }

    void release_buffers() {
        for (UINT i = 0; i < kBuffers; ++i) {
            if (available[i]) CloseHandle(available[i]);
            available[i] = nullptr;
            buffers[i].Reset();
        }
        current = 0;
    }

    ~Composition() {
        release_buffers();
        if (statistics) CloseHandle(statistics);
        if (lost) CloseHandle(lost);
    }

    HRESULT init(Overlay& o, ID3D12Device* device) {
        // Load on demand. Older Windows versions must still be able to load the add-on.
        const auto make_factory = dcomp_function<decltype(&CreatePresentationFactory)>("CreatePresentationFactory");
        const auto make_surface = dcomp_function<decltype(&DCompositionCreateSurfaceHandle)>("DCompositionCreateSurfaceHandle");
        clock = dcomp_function<Clock>("DCompositionWaitForCompositorClock");
        if (!make_factory || !make_surface || !clock) return DXGI_ERROR_UNSUPPORTED;
        static HMODULE dll = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto create11 = dll ? reinterpret_cast<decltype(&D3D11CreateDevice)>(GetProcAddress(dll, "D3D11CreateDevice")) : nullptr;
        if (!create11) return E_NOINTERFACE;

        // Bind to the game's physical GPU, including on hybrid laptops. D3D11 only hands
        // buffers to the presentation manager. All drawing stays on the presenter's D3D12 queue.
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<ID3D11Device> base;
        ComPtr<ID3D11DeviceContext> ctx;
        HRESULT hr;
        constexpr UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED |
                               D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
        if (FAILED(hr = o.factory_->QueryInterface(IID_PPV_ARGS(&factory))) ||
            FAILED(hr = factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
            FAILED(hr = create11(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &base, nullptr, &ctx)) ||
            FAILED(hr = base.As(&dev)) || FAILED(hr = ctx.As(&context))) return hr;
        ComPtr<IPresentationFactory> pf;
        if (FAILED(hr = make_factory(dev.Get(), IID_PPV_ARGS(&pf)))) return hr;
        if (!pf->IsPresentationSupported()) return DXGI_ERROR_UNSUPPORTED;
        if (FAILED(hr = pf->CreatePresentationManager(&manager)) || FAILED(hr = manager->GetLostEvent(&lost))) return hr;
        // Statistics are optional. Never fail a presentation over telemetry.
        if (SUCCEEDED(manager->GetPresentStatisticsAvailableEvent(&statistics)) && statistics &&
            SUCCEEDED(manager->EnablePresentStatisticsKind(PresentStatisticsKind_CompositionFrame, TRUE))) {
            feedback.available = true;
            manager->EnablePresentStatisticsKind(PresentStatisticsKind_IndependentFlipFrame, TRUE);
            manager->EnablePresentStatisticsKind(PresentStatisticsKind_PresentStatus, TRUE);
        }

        HANDLE h = nullptr;
        ComPtr<IUnknown> content;
        if (FAILED(hr = make_surface(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &h))) return hr;
        hr = manager->CreatePresentationSurface(h, &surface);
        if (SUCCEEDED(hr)) hr = o.dcomp_->CreateSurfaceFromHandle(h, &content);
        CloseHandle(h);
        if (FAILED(hr) || FAILED(hr = surface->SetAlphaMode(DXGI_ALPHA_MODE_IGNORE))) return hr;

        if (FAILED(hr = dev->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready11))) ||
            FAILED(hr = ready11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h))) return hr;
        hr = device->OpenSharedHandle(h, IID_PPV_ARGS(&ready12));
        CloseHandle(h);
        if (FAILED(hr) || FAILED(hr = o.visual_->SetContent(content.Get()))) return hr;
        return o.dcomp_->Commit();
    }

    HRESULT resize(Overlay& o, const Config& c, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE space) {
        ComPtr<ID3D12Device> device;
        HRESULT hr = c.queue->GetDevice(IID_PPV_ARGS(&device));
        if (FAILED(hr)) return hr;
        if (!manager && FAILED(hr = init(o, device.Get()))) return hr;
        // DWM keeps previously submitted buffers alive while displaying them.
        release_buffers();
        RECT rect{0, 0, LONG(c.width), LONG(c.height)};
        if (FAILED(hr = surface->SetColorSpace(space)) || FAILED(hr = surface->SetSourceRect(&rect))) return hr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = c.width;
        desc.Height = c.height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (UINT i = 0; i < kBuffers; ++i) {
            ComPtr<ID3D11Texture2D> tex;
            ComPtr<IDXGIResource1> resource;
            HANDLE h = nullptr;
            if (FAILED(hr = dev->CreateTexture2D(&desc, nullptr, &tex)) ||
                FAILED(hr = manager->AddBufferFromResource(tex.Get(), &buffers[i])) ||
                FAILED(hr = buffers[i]->GetAvailableEvent(&available[i])) || FAILED(hr = tex.As(&resource)) ||
                FAILED(hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h))) return hr;
            hr = device->OpenSharedHandle(h, IID_PPV_ARGS(&o.buffers_[i]));
            CloseHandle(h);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    HRESULT wait(bool sync_to_refresh) {
        if (WaitForSingleObject(lost, 0) != WAIT_TIMEOUT) return DXGI_ERROR_ACCESS_LOST;
        poll_feedback();
        if (sync_to_refresh) {
            const DWORD tick = clock(0, nullptr, 100);
            constexpr DWORD screen_off = 0xC01E0006;  // STATUS_GRAPHICS_PRESENT_OCCLUDED
            if (tick == screen_off || tick == WAIT_TIMEOUT) return DXGI_STATUS_OCCLUDED;
            if (tick != 0) return HRESULT_FROM_NT(tick);
        }
        // Never reuse a texture that is displayed or still queued. With skipped frames the
        // next free texture need not be the next one in the ring.
        const DWORD r = WaitForMultipleObjects(kBuffers, available, FALSE, 100);
        if (r == WAIT_TIMEOUT) return DXGI_STATUS_OCCLUDED;
        if (r >= WAIT_OBJECT_0 + kBuffers) return E_FAIL;
        current = r - WAIT_OBJECT_0;
        return S_OK;
    }

    HRESULT submit(ID3D12CommandQueue* queue, int64_t due) {
        // GPU-side hand-off only. The blit has already transitioned the texture to COMMON.
        HRESULT hr = queue->Signal(ready12.Get(), ++value);
        if (FAILED(hr) || FAILED(hr = context->Wait(ready11.Get(), value))) return hr;
        context->Flush();
        SystemInterruptTime target{};
        const int64_t remaining = due - qpc_now();
        if (remaining > 0) {
            QueryInterruptTimePrecise(&target.value);
            target.value += UINT64(remaining * 10000000 / qpc_freq());
        }
        if (FAILED(hr = surface->SetBuffer(buffers[current].Get())) || FAILED(hr = manager->SetTargetTime(target))) return hr;
        return manager->Present();
    }
#else
    HRESULT resize(Overlay&, const Config&, DXGI_FORMAT, DXGI_COLOR_SPACE_TYPE) { return DXGI_ERROR_UNSUPPORTED; }
    HRESULT wait(bool) { return DXGI_ERROR_UNSUPPORTED; }
    HRESULT submit(ID3D12CommandQueue*, int64_t) { return DXGI_ERROR_UNSUPPORTED; }
#endif
};

Overlay::Overlay() = default;
Overlay::~Overlay() { destroy(); }

bool Overlay::create_window(HWND game, char* why, size_t why_size) {
    if (hwnd_ && game_ == game && IsWindow(hwnd_) && visual_) return true;
    destroy();
    game_ = game;
    if (!register_class()) {
        std::snprintf(why, why_size, "RegisterClassEx failed (%lu)", GetLastError());
        return false;
    }
    match_dpi_awareness(game);
    RECT rc{};
    GetClientRect(game, &rc);
    POINT origin{0, 0};
    ClientToScreen(game, &origin);
    // Not owned by the game's window: a window owned across threads would attach the two threads' input
    // queues, and the game's input would then wait for this thread. Topmost instead (hidden whenever the
    // game is not the foreground window).
    hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                                WS_EX_TOPMOST,
                            kClassName, L"Reflex2Warp", WS_POPUP, origin.x, origin.y, std::max<LONG>(1, rc.right),
                            std::max<LONG>(1, rc.bottom), nullptr, nullptr, self_module(), nullptr);
    if (!hwnd_) {
        std::snprintf(why, why_size, "could not create the overlay window (%lu)", GetLastError());
        return false;
    }
    SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
    placed_ = RECT{origin.x, origin.y, origin.x + rc.right, origin.y + rc.bottom};
    shown_ = false;

    const auto create = dcomp_function<decltype(&DCompositionCreateDevice)>("DCompositionCreateDevice");
    HRESULT hr = create ? create(nullptr, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(dcomp_.ReleaseAndGetAddressOf())) : E_NOINTERFACE;
    if (FAILED(hr)) {
        std::snprintf(why, why_size, "DirectComposition is not available (0x%08X)", unsigned(hr));
        destroy();
        return false;
    }
    if (FAILED(hr = dcomp_->CreateTargetForHwnd(hwnd_, TRUE, target_.ReleaseAndGetAddressOf())) ||
        FAILED(hr = dcomp_->CreateVisual(visual_.ReleaseAndGetAddressOf())) || FAILED(hr = target_->SetRoot(visual_.Get()))) {
        std::snprintf(why, why_size, "DirectComposition setup failed (0x%08X)", unsigned(hr));
        destroy();
        return false;
    }
    return true;
}

void Overlay::release_swapchain() {
    for (auto& b : buffers_) b.Reset();
    buffer_count_ = 0;
    if (waitable_) CloseHandle(waitable_);
    waitable_ = nullptr;
    latency_ = 0;
    if (visual_) visual_->SetContent(nullptr);
    composition_.reset();
    swapchain_.Reset();
    width_ = height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
}

void Overlay::get_buffers() {
    for (auto& b : buffers_) b.Reset();
    DXGI_SWAP_CHAIN_DESC1 d{};
    swapchain_->GetDesc1(&d);
    buffer_count_ = std::min<UINT>(d.BufferCount, 4);
    for (UINT i = 0; i < buffer_count_; ++i) swapchain_->GetBuffer(i, IID_PPV_ARGS(&buffers_[i]));
}

bool Overlay::create_swapchain(const Config& c, DXGI_FORMAT format, bool fallback, char* why, size_t why_size) {
    if (!c.composition || !composition_) release_swapchain();
    // Prefer the game's colour space. The existing blit can also convert to scRGB.
    DXGI_COLOR_SPACE_TYPE space = c.color_space;
    conversion_ = kNone;
    if (fallback) {
        space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        conversion_ = c.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? kPqToScrgb
                      : c.color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709   ? kNone
                                                                                     : kSrgbToScrgb;
    }
    if (c.composition) {
        if (!composition_) composition_ = std::make_unique<Composition>();
        for (auto& b : buffers_) b.Reset();
        const HRESULT r = composition_->resize(*this, c, format, space);
        if (FAILED(r)) {
            std::snprintf(why, why_size, "RTSS: Windows composition (format %d) failed (0x%08X)", int(format), unsigned(r));
            release_swapchain();
            return false;
        }
        width_ = c.width;
        height_ = c.height;
        format_ = format;
        latency_ = c.latency;
        buffer_count_ = kBuffers;
        std::snprintf(description_, sizeof(description_), "%ux%u, format %d, %s (RTSS: Windows composition)",
                      width_, height_, int(format_), space_name(space));
        return true;
    }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = c.width;
    sd.Height = c.height;
    sd.Format = format;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kBuffers;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = kSwapFlags;
    ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = factory_->CreateSwapChainForComposition(c.queue, &sd, nullptr, &sc1);
    if (FAILED(hr) || FAILED(hr = sc1.As(&swapchain_))) {
        std::snprintf(why, why_size, "CreateSwapChainForComposition (format %d) failed (0x%08X)", int(format), unsigned(hr));
        swapchain_.Reset();
        return false;
    }
    // Another add-on may have changed the description on its way through ReShade: use what was made.
    DXGI_SWAP_CHAIN_DESC1 made{};
    swapchain_->GetDesc1(&made);
    format_ = made.Format;
    width_ = made.Width;
    height_ = made.Height;

    if (space != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 || fallback) {
        UINT support = 0;
        if (FAILED(swapchain_->CheckColorSpaceSupport(space, &support)) || !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ||
            FAILED(swapchain_->SetColorSpace1(space))) {
            std::snprintf(why, why_size, "the overlay cannot present the %s colour space", space_name(space));
            release_swapchain();
            return false;
        }
    }
    ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(swapchain_.As(&sc2))) {
        sc2->SetMaximumFrameLatency(std::clamp<UINT>(c.latency, 1, kBuffers - 1));
        waitable_ = sc2->GetFrameLatencyWaitableObject();
    }
    latency_ = c.latency;
    get_buffers();
    if (FAILED(hr = visual_->SetContent(swapchain_.Get())) || FAILED(hr = dcomp_->Commit())) {
        std::snprintf(why, why_size, "DirectComposition commit failed (0x%08X)", unsigned(hr));
        release_swapchain();
        return false;
    }
    std::snprintf(description_, sizeof(description_), "%ux%u, format %d, %s%s", width_, height_, int(format_), space_name(space),
                  conversion_ == kPqToScrgb ? " (converted from HDR10)" : conversion_ == kSrgbToScrgb ? " (converted from sRGB)" : "");
    return true;
}

bool Overlay::ensure(const Config& c, char* why, size_t why_size) {
    if (!c.game || !c.queue || !c.width || !c.height) {
        std::snprintf(why, why_size, "the game's swap chain is not known yet");
        return false;
    }
    IDXGIFactory2* const factory = c.factory ? c.factory : system_factory();
    if (!factory) {
        std::snprintf(why, why_size, "no DXGI factory");
        return false;
    }
    if (!IsWindow(c.game)) {
        std::snprintf(why, why_size, "the game's window is gone");
        return false;
    }
    if (!create_window(c.game, why, why_size)) return false;

    if (matches(c)) return true;
    if (composition_ && (queue_ != c.queue || factory_ != factory)) release_swapchain();
    if (!c.composition && swapchain_ && queue_ == c.queue && factory_ == factory && game_format_ == c.format &&
        game_space_ == c.color_space && latency_ == c.latency) {
        // Only the size changed.
        for (auto& b : buffers_) b.Reset();
        if (SUCCEEDED(swapchain_->ResizeBuffers(0, c.width, c.height, DXGI_FORMAT_UNKNOWN, kSwapFlags))) {
            width_ = c.width;
            height_ = c.height;
            get_buffers();
            std::snprintf(description_, sizeof(description_), "%ux%u, format %d", width_, height_, int(format_));
            placed_ = RECT{};  // re-place (the scale may change)
            return true;
        }
    }
    queue_ = c.queue;
    factory_ = factory;
    game_format_ = c.format;
    game_space_ = c.color_space;
    char first[160] = "";
    if (flip_format(c.format) && create_swapchain(c, c.format, false, first, sizeof(first))) {
        placed_ = RECT{};
        logf(Log::info, "overlay swap chain created: %s", description_);
        return true;
    }
    char second[160] = "";
    if (create_swapchain(c, DXGI_FORMAT_R16G16B16A16_FLOAT, true, second, sizeof(second))) {
        placed_ = RECT{};
        logf(Log::info, "overlay swap chain created: %s%s%s", description_, first[0] ? "; first try: " : "", first);
        return true;
    }
    std::snprintf(why, why_size, "%s%s%s", first, first[0] ? "; " : "", second);
    queue_ = nullptr;
    factory_ = nullptr;
    return false;
}

bool Overlay::matches(const Config& c) const {
    IDXGIFactory2* const factory = c.factory ? c.factory : system_factory();
    const bool ready = c.composition ? composed() : swapchain_ != nullptr;
    return hwnd_ && game_ == c.game && IsWindow(hwnd_) && visual_ && ready && queue_ == c.queue && factory_ == factory &&
           game_format_ == c.format && game_space_ == c.color_space && width_ == c.width && height_ == c.height &&
           (c.composition || latency_ == c.latency);  // composition uses each frame's target time directly
}

HRESULT Overlay::wait_composition(bool sync_to_refresh) {
    return composition_ ? composition_->wait(sync_to_refresh) : DXGI_ERROR_INVALID_CALL;
}

bool Overlay::wait_compositor_clock(DWORD timeout_ms) {
    using Clock = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
    static const Clock fn = dcomp_function<Clock>("DCompositionWaitForCompositorClock");
    if (!fn) return false;
    return fn(0, nullptr, timeout_ms) == 0;
}

Overlay::Feedback Overlay::take_feedback() {
    if (!composition_) return {};
    const auto result = composition_->feedback;
    composition_->feedback.used = composition_->feedback.skipped = 0;
    return result;
}

HRESULT Overlay::present(int64_t due, uint32_t sync_interval) {
    if (composition_) return composition_->submit(queue_, due);
    if (!swapchain_) return DXGI_ERROR_INVALID_CALL;
    // A monitoring overlay can start after our DXGI swap chain, even during recording.
    if (rtss_loaded()) return S_FALSE;
    return swapchain_->Present(sync_interval <= 4u ? sync_interval : 4u, 0);
}

bool Overlay::track() {
    if (!hwnd_ || !game_ || !IsWindow(game_)) return false;
    const HWND root = GetAncestor(game_, GA_ROOT);
    if (IsIconic(root) || !IsWindowVisible(root)) return false;
    RECT rc{};
    if (!GetClientRect(game_, &rc) || rc.right <= 0 || rc.bottom <= 0) return false;
    POINT origin{0, 0};
    ClientToScreen(game_, &origin);
    const RECT want{origin.x, origin.y, origin.x + rc.right, origin.y + rc.bottom};
    if (std::memcmp(&want, &placed_, sizeof(RECT)) != 0) {
        SetWindowPos(hwnd_, nullptr, want.left, want.top, rc.right, rc.bottom, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        placed_ = want;
        // The swap chain has the game's back buffer size; DirectComposition shows it 1:1 unless scaled.
        const float sx = width_ ? float(rc.right) / float(width_) : 1.0f;
        const float sy = height_ ? float(rc.bottom) / float(height_) : 1.0f;
        if (visual_ && (sx != scale_x_ || sy != scale_y_)) {
            D2D_MATRIX_3X2_F m{};
            m._11 = sx;
            m._22 = sy;
            visual_->SetTransform(m);
            dcomp_->Commit();
            scale_x_ = sx;
            scale_y_ = sy;
        }
    }
    return true;
}

void Overlay::show(bool visible) {
    if (!hwnd_ || visible == shown_) return;
    if (visible)
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    else
        ShowWindow(hwnd_, SW_HIDE);
    shown_ = visible;
}

void Overlay::pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

ID3D12Resource* Overlay::current_back_buffer() const {
    if (composition_) return buffers_[composition_->current].Get();
    if (!swapchain_ || !buffer_count_) return nullptr;
    const UINT i = swapchain_->GetCurrentBackBufferIndex();
    return i < buffer_count_ ? buffers_[i].Get() : nullptr;
}

void Overlay::destroy() {
    show(false);
    release_swapchain();
    visual_.Reset();
    target_.Reset();
    if (dcomp_) dcomp_->Commit();
    dcomp_.Reset();
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    game_ = nullptr;
    queue_ = nullptr;
    factory_ = nullptr;
    game_format_ = DXGI_FORMAT_UNKNOWN;
    placed_ = RECT{};
    scale_x_ = scale_y_ = 1.0f;
    description_[0] = 0;
}

}  // namespace r2w
