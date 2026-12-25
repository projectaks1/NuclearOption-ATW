// Exercise the actual capture and composition passes on synthetic D3D12 textures.
// No game, ReShade runtime, hooks or NGX feature are started.
#include "../src/warp.cpp"
#include "../src/camera_input.h"
#include "../src/ue4_view.h"
#include <DirectXPackedVector.h>
#include <d3d12sdklayers.h>
#include <thread>

namespace r2w {
HMODULE self_module() { return GetModuleHandleW(nullptr); }
void logf(Log, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::puts("");
}
}  // namespace r2w

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "Composite test failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

// A game supplying DLSS SR inputs but no Streamline tags, view matrices or
// camera positions. Verify the real grid copy and character pixels on the GPU.
static int check_relative_depth(ID3D12CommandQueue* queue) {
    using namespace r2w;
    using namespace DirectX;
    constexpr UINT w = 256, h = 160, row = 4 * w, stride = h * row;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets() && ensure_inband_textures());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Picture");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Depth");
    auto mv = make_texture(2 * w, 2 * h, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_NONE, dest, L"Motion");
    auto upload = make_buffer(6 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Relative depth input");
    auto mask = make_buffer(w * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Mask");
    REQUIRE(back && depth && mv && upload && mask);
    g_settings = Settings{};
    g_settings.hud_enable = false;
    g_game_fps = 60;
    g_overlay_mode = true;
    g_fg = {};
    constexpr float pivot = 3.5f;
    float peak = 0;
    int repeats = 0;
    const auto yaw = [](int i) { return i == 4 ? -0.014f : i == 5 ? 0.0f : 0.014f; };
    const auto pitch = [](int i) { return i == 5 ? 0.0f : -0.003f; };
    for (int i = 0; i <= 12; ++i) {
        g_overlay_mode = i != 6;
        g_settings.present_mode = int(g_overlay_mode);
        g_presents = i;
        Prep p{};
        p.w = w;
        p.h = h;
        p.frame = i;
        p.bb = back.Get();
        WarpStatus st{};
        REQUIRE(begin_frame(p, st));
        auto* list = p.L;
        // Upload the next evaluation. Reverse direction, stop, try in-game
        // rendering, reset history, then use non-inverted depth.
        const int next = i + 1;
        const UINT scale = next >= 8 ? 2 : 1;
        const UINT mw = scale * w, mh = scale * h;
        void* ptr = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
        auto* data = static_cast<float*>(ptr);
        auto* vectors = reinterpret_cast<PackedVector::XMHALF2*>(data + 2 * w * h);
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
            const UINT k = y * w + x;
            const bool body = y >= 61 && y < 140 && (scale == 1 ? (x >= 107 && x < 148) : (x >= 91 && x < 104));
            const float z = body ? pivot : 25.0f;
            data[k] = 0;
            data[w * h + k] = next < 8 ? 0.1f / z : 1 - 0.1f / z;
        }
        for (UINT y = 0; y < mh; ++y) for (UINT x = 0; x < mw; ++x) {
            const UINT k = y * mw + x;
            const float z = data[w * h + (y / scale) * w + x / scale];
            const bool body = (next < 8 ? z : 1 - z) > 0.02f;
            const float a = (2.0f * x - mw) / mw, b = (mh - 2.0f * y) / mw, r = 1 - pivot / 25.0f;
            const float dx = (r + a * a) * yaw(next) + a * b * pitch(next);
            const float dy = a * b * yaw(next) + (r + b * b) * pitch(next);
            // Unrelated foreground motion and a moving object on the left.
            vectors[k] = body || x < 30 * scale ? PackedVector::XMHALF2(9.0f, 9.0f)
                                                 : PackedVector::XMHALF2(-0.25f * mw * dx, 0.25f * mw * dy);
        }
        upload->Unmap(0, nullptr);
        const auto fill = [&](ID3D12Resource* r, UINT offset, D3D12_RESOURCE_STATES state) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = offset;
            if (r == mv.Get()) from.PlacedFootprint.Footprint = {r->GetDesc().Format, mw, mh, 1, 4 * mw};
            else from.PlacedFootprint.Footprint = {r->GetDesc().Format, w, h, 1, row};
            to.pResource = r;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, r, dest, state);
        };
        fill(back.Get(), 0, D3D12_RESOURCE_STATE_PRESENT);
        Set& out = g_frame.sets[0];
        auto* subject = g_overlay_mode ? out.mask.Get() : g_frame.mask.Get();
        if (g_overlay_mode) record_common(p, out.ui.Get(), subject, out.depth.Get(), dest);
        else record_common(p, g_frame.ui.Get(), subject, g_frame.depth.Get(), dest);
        record_motion_samples(p, out);
        auto c = make_cam(p, st);
        REQUIRE(!c.direct && !c.base.ok && !st.camera_match);
        REQUIRE(c.relative_depth == (i > 0 && i != 11) && st.relative_depth == c.relative_depth);
        const bool locked = (i >= 3 && i <= 6) || i == 10 || i == 12;
        REQUIRE(p.character_mask == locked && c.depth_pivot == locked);
        if (locked) {
            REQUIRE(std::fabs(c.orbit - pivot) < 0.001f);
            barrier(list, subject, kAllSrv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = subject;
            to.pResource = mask.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {kMaskFormat, w, h, 1, w};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, subject, D3D12_RESOURCE_STATE_COPY_SOURCE, kAllSrv);
        }
        fill(depth.Get(), stride, kAllSrv);
        fill(mv.Get(), 2 * stride, kAllSrv);
        g_presents = next;
        DlssMotion input{mv.Get(), 0, 0, mw, mh, -2.0f, -2.0f, next == 7};
        if (next == 11) {
            // Do not guess the size of a partial or cropped input.
            g_warp.on_dlss_depth(list, depth.Get(), 1, 0, 0, 0, next < 8, 0, input);
            g_warp.on_dlss_depth(list, depth.Get(), 0, 0, w, 0, next < 8, 0, input);
        } else {
            const bool full_texture = next == 4;
            g_warp.on_dlss_depth(list, depth.Get(), 0, 0, full_texture ? 0 : w, full_texture ? 0 : h, next < 8, 0, input);
        }
        barrier(list, depth.Get(), kAllSrv, dest);
        barrier(list, mv.Get(), kAllSrv, dest);
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        if (i == 0) continue;
        c.first_shown = qpc_now();
        REQUIRE(c.hold_picture == (i == 1 || i == 7 || i == 8 || i == 11));
        REQUIRE(out.has_flow == (g_overlay_mode && !c.hold_picture));
        if (c.hold_picture) {
            REQUIRE(!presenter_view(c.first_shown + c.picture_period, c).yaw);
            REQUIRE(!game_view(c.first_shown, c, {}, 1000, 0).yaw);
        }
        if (!locked) continue;
        REQUIRE(SUCCEEDED(mask->Map(0, nullptr, &ptr)));
        const auto* pixels = static_cast<const uint8_t*>(ptr);
        REQUIRE(pixels[92 * w + (i >= 8 ? 97 : 123)] && !pixels[92 * w + 87] && !pixels[20 * w + 128]);
        mask->Unmap(0, nullptr);
        if (!g_overlay_mode) {
            c.yaw_per_count = 0.001f;
            const auto v = game_view(c.first_shown, c, {}, c.ref_x + 8, c.ref_y);
            REQUIRE(v.valid && v.yaw > 0 && v.eye[0] < 0);
            continue;
        }
        GroupRefresh repeat{};
        repeat.end = read_background(out.flow_readback.Get(), c);
        REQUIRE(repeat.end.valid && std::fabs(repeat.end.yaw - yaw(i)) < 0.0001f);
        REQUIRE(std::fabs(repeat.end.pitch - pitch(i)) < 0.0001f);
        for (const int n : {4, 6, 8}) for (int j = 0; j <= n + 1; ++j) {
            const auto v = presenter_view(c.first_shown + c.picture_period * j / n, c, &repeat);
            const float fraction = std::min(1.0f, float(j) / n);
            REQUIRE(v.valid && std::fabs(v.yaw - fraction * yaw(i)) < 0.0001f);
            REQUIRE(std::fabs(v.pitch - fraction * pitch(i)) < 0.0001f);
            const auto pair = view_cameras(c, v);
            const auto point = XMVectorScale(view_forward(c, 0, 0), pivot);
            const auto pos = XMVector3TransformCoord(point, pair.target * pair.proj);
            const float error = std::hypot(1280 * XMVectorGetX(pos), 800 * XMVectorGetY(pos));
            REQUIRE(std::isfinite(error) && error < 0.01f);
            peak = std::max(peak, error);
            ++repeats;
        }
    }
    CamParams fallback{};
    fallback.relative_depth = true;
    FlowSample grid[kFlowRows * kFlowCols]{};
    REQUIRE(!background_turn(fallback, grid, true).valid);
    for (UINT j = 0; j < kFlowRows; ++j) for (UINT i = 0; i < kFlowCols; ++i)
        grid[j * kFlowCols + i] = {0, i < kFlowCols / 2 ? 0.f : NAN, 0.01f};
    REQUIRE(!background_turn(fallback, grid, true).valid);
    for (UINT i = 0; i < kFlowRows * kFlowCols; ++i) grid[i] = {i % 2 ? 0.02f : -0.02f, 0, 0.01f};
    REQUIRE(!background_turn(fallback, grid, true).valid);
    Prep check{};
    check.frame = g_presents.load();
    check.w = w;
    check.h = h;
    REQUIRE(depth_copy_for(check) == g_depth_latest);
    auto& e = g_depth[g_depth_latest];
    const int64_t stamp = e.eval_qpc;
    e.eval_qpc = qpc_now() + qpc_freq();
    REQUIRE(depth_copy_for(check) < 0);
    e.eval_qpc = qpc_now() - qpc_freq();
    REQUIRE(depth_copy_for(check) < 0);
    e.eval_qpc = stamp;
    check.depth_tex = e.tex;
    check.cam_match = 2;
    prepare_relative_depth(check, g_frame, e);
    REQUIRE(!check.relative_depth);
    check.cam_match = 0;
    g_fg.on = true;
    prepare_relative_depth(check, g_frame, e);
    REQUIRE(!check.relative_depth);
    g_fg = {};
    ++check.frame;
    REQUIRE(depth_copy_for(check) < 0);
    prepare_relative_depth(check, g_frame, e);
    REQUIRE(!check.relative_depth);
    g_settings = Settings{};
    g_overlay_mode = false;
    g_game_fps = 0;
    g_presents = 0;
    g_turn_source = 0;
    for (auto& slot : g_dev.slots) slot.probe_qpc = 0;
    for (auto& entry : g_depth) entry = {};
    g_depth_latest = -1;
    std::printf("Relative DLSS OK: %d views at 240/360/480, peak pivot error %.5f px, GPU mask, shoulder, low/high-res motion, reversal, stop, gap, reset, both depth directions and modes\n", repeats, peak);
    return 0;
}

// Sideways camera motion, an off-centre foreground, a floor crossing the pivot distance, and a static post.
// A second piece moves with the camera against a wall at the same depth: only its vectors distinguish it.
static int check_character(ID3D12CommandQueue* queue) {
    using namespace r2w;
    constexpr UINT w = 256, h = 144, pitch = w * 4, stride = h * pitch;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Picture");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Depth");
    auto depth_stencil = make_texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                      dest, L"Transient depth and stencil");
    auto mv = make_texture(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Motion");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Foreground test input");
    auto readback = make_buffer(w * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Mask readback");
    REQUIRE(back && depth && depth_stencil && mv && upload && readback);
    const auto desc = depth_stencil->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT plane{};
    g_dev.dev->GetCopyableFootprints(&desc, 0, 1, 0, &plane, nullptr, nullptr, nullptr);
    REQUIRE(plane.Footprint.RowPitch == pitch && plane.Footprint.Height == h);
    void* ptr = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
    auto* data = static_cast<float*>(ptr);
    auto* flow = reinterpret_cast<DirectX::PackedVector::XMHALF2*>(data + 2 * w * h);
    const auto body = [](UINT x, UINT y) { return x >= 77 && x < 109 && y >= 42 && y < 117; };
    const auto detail = [](UINT x, UINT y) { return x >= 112 && x < 124 && y >= 20 && y < 33; };
    const auto post = [](UINT x, UINT y) { return x >= 172 && x < 181 && y >= 42 && y < 103; };
    const auto wide = [](UINT x, UINT y) { return x >= 48 && x < 208 && y >= 87 && y < 103; };
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const UINT k = y * w + x;
            const bool moving = body(x, y) || detail(x, y);
            const float z = moving || post(x, y) || y < 36 ? 3.5f : y >= 104 ? 8.0f - (y - 104) * 0.14f : 14.0f;
            data[k] = 0.0f;
            data[w * h + k] = 0.1f / z;
            flow[k] = DirectX::PackedVector::XMHALF2(moving ? 0.0f : 2.0f * data[w * h + k] * w, 0.0f);
        }
    upload->Unmap(0, nullptr);
    g_settings.hud_enable = false;
    g_settings.pivot_mode = 2;
    g_settings.pivot_distance = 3.5f;
    g_settings.warp_movement_third_person = true;
    g_overlay_mode = true;
    REQUIRE(ensure_inband_textures());
    enum Mode { vectors, zero_vectors, wrong_frame, reset, off, turns_only, no_depth, fg, cached, stale, first_person, in_game,
                volatile_fg, volatile_last = volatile_fg + 5, no_pivot,
                direct_depth, direct_mismatch, warm, locked = warm + 2, without_hud = locked + kSlots,
                shoulder, between_columns = shoulder + 2, reacquired = between_columns + 5, cut = reacquired + 2 };
    const auto narrow = [](int picture, UINT x, UINT y) {
        // Visible in depth at all times, briefly between two of the sparse probe columns.
        const UINT start = picture < between_columns ? 120 : picture < reacquired ? 124 : 132;
        return x >= start && x < start + 4 && y >= 74 && y < 102;
    };
    int64_t direct_start = 0;
    for (int mode = vectors; mode <= cut; ++mode) {
        const bool transient = mode >= volatile_fg && mode <= volatile_last;
        g_fg.on = mode == fg || mode == cached || mode == stale || transient;
        g_fg.by_index = true;
        g_fg.index = transient ? volatile_fg + 10 : mode == cached ? fg + 10 : mode == stale ? fg + 11 : mode + 10;
        g_fg.cadence.next(g_fg.index);
        g_overlay_mode = (mode != in_game && !g_fg.on) || (transient && mode >= volatile_fg + 3);
        g_settings.present_mode = g_overlay_mode ? 1 : 0;
        g_settings.protect_character = mode != off;
        g_settings.warp_movement_third_person = mode != turns_only;
        g_settings.use_depth = mode != no_depth;
        g_settings.pivot_mode = mode == first_person ? 1 : (mode == no_pivot || mode >= warm) ? 0 : 2;
        g_presents = mode;
        SlTag t{};
        t.has_index = t.until_present = true;
        t.index = g_fg.index;
        t.resource = depth.Get();
        t.state = kAllSrv;
        if (!transient && mode != cached && mode != stale && mode < direct_depth) {
            g_warp.on_sl_tag(t);
            t.type = 1;
            t.resource = mv.Get();
            if (mode == wrong_frame) ++t.index;
            g_warp.on_sl_tag(t);
        }
        Prep p{};
        p.frame = mode;
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st;
        REQUIRE(begin_frame(p, st));
        if (transient) {
            REQUIRE(p.depth_match == 2 && p.fg_depth_cached == (mode != volatile_fg));
            if (!p.fg_depth_cached) REQUIRE(p.sl_depth.snapshot && p.sl_depth.res.Get() != depth.Get());
        }
        if (mode >= direct_depth) {
            REQUIRE(p.cam_match == 1 && current_direct_camera(p));
            REQUIRE((p.depth_tex != nullptr) == (mode != direct_mismatch));
            if (mode >= warm) {
                REQUIRE(p.depth_pivot == (mode >= locked && mode < cut));
                if (p.depth_pivot) REQUIRE(std::fabs(p.orbit - 3.5f) < 0.001f);
                if (mode == reacquired) REQUIRE(g_frame.depth_pivot.last - g_frame.depth_pivot.confirmed >= 5 * (qpc_freq() / 32));
                if (mode == reacquired + 1) REQUIRE(g_frame.depth_pivot.last == g_frame.depth_pivot.confirmed);
                if (mode != without_hud) {
                    p.hudless = g_frame.hud[0].Get();
                    p.hud_source = HudSource::streamline;
                    p.hud_match = 2;
                }
            }
        } else {
            p.cam_match = 2;
            p.cam.has_index = p.cam.depth_ok = true;
            p.cam.index = g_fg.index;
            p.cam.motion_ok = mode != reset;
            p.cam.lin_b = 0.1f;
            p.cam.mv_scale[0] = 1.0f / w;
            p.cam.mv_scale[1] = 1.0f / h;
            for (int i = 0; i < 16; i += 5) p.cam.clip_to_prev[i] = 1.0f;
            p.cam.clip_to_prev[8] = 4.0f;
        }
        auto* list = p.L;
        if (mode == warm) {
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            data = static_cast<float*>(ptr);
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x)
                if (wide(x, y)) data[w*h + y*w + x] = 0.1f / 3.5f;
            upload->Unmap(0, nullptr);
        }
        if (mode >= without_hud && mode < cut) {
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            data = static_cast<float*>(ptr);
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x)
                data[w*h + y*w + x] = 0.1f / (narrow(mode + 1, x, y) ? 3.5f : 14.0f);
            upload->Unmap(0, nullptr);
        }
        const auto fill = [&](ID3D12Resource* r, UINT offset, UINT row, D3D12_RESOURCE_STATES state) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = offset;
            if (r == depth_stencil.Get()) from.PlacedFootprint.Footprint = plane.Footprint;
            else from.PlacedFootprint.Footprint = {r->GetDesc().Format, w, h, 1, row};
            to.pResource = r;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, r, dest, state);
        };
        fill(back.Get(), 0, pitch, D3D12_RESOURCE_STATE_PRESENT);
        if (mode >= warm && p.hudless) {
            barrier(list, p.hudless, kNpsr, dest);
            fill(p.hudless, 0, pitch, kNpsr);
        }
        fill(depth.Get(), transient ? 0 : stride, pitch, kAllSrv);
        fill(mv.Get(), mode == zero_vectors || transient ? 0 : 2 * stride, pitch, kAllSrv);
        if (mode == in_game) {
            // Next frame's volatile tags. Both originals are overwritten before
            // the first of six presents. Only the tagged copies have valid pixels.
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = volatile_fg + 10;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            fill(depth_stencil.Get(), stride, pitch, kNpsr);
            for (int duplicate = 0; duplicate <= kSlots; ++duplicate) g_warp.on_sl_tag(tag);
            int used = 0;
            for (const auto& e : g_tags_depth.e) if (e.snapshot) ++used;
            REQUIRE(used == 1);
            barrier(list, depth_stencil.Get(), kNpsr, dest);
            fill(depth_stencil.Get(), 0, pitch, kNpsr);
            tag.resource = mv.Get();
            tag.type = 1;
            tag.state = kAllSrv;
            g_warp.on_sl_tag(tag);
            hooks::g_info.fg_qpc = 0;
        }
        if (mode == volatile_fg) {
            // The current slot is already reserved by begin_frame. Neither a late
            // duplicate with overwritten pixels nor a full ring can replace it.
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = g_fg.index;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            // Deliver one later tag early. Only the first token is old enough
            // for reuse when the missing token arrives, and it is still in use.
            for (int i = 1; i < kSlots; ++i) {
                tag.index = g_fg.index + i + (i == kSlots - 1);
                REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            }
            tag.index = g_fg.index + kSlots - 1;
            REQUIRE(!snapshot_fg_tag(g_tags_depth, tag));
            REQUIRE(p.sl_depth.read_until == g_dev.fence_next + 1);
            hooks::g_info.fg_qpc = 0;
        }
        if (mode == volatile_fg + 1) {
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = g_fg.index + kSlots - 1;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            hooks::g_info.fg_qpc = 0;
        }
        Set& out = g_frame.sets[0];
        auto* mask = g_overlay_mode ? out.mask.Get() : g_frame.mask.Get();
        if (g_overlay_mode)
            record_common(p, out.ui.Get(), mask, out.depth.Get(), dest);
        else
            record_common(p, g_frame.ui.Get(), mask, g_frame.depth.Get(), dest);
        if (mode >= warm) {
            REQUIRE(p.slot->probe_qpc == p.cam.qpc);
            REQUIRE(p.slot->stats_pending == (mode != without_hud));
            if (mode == without_hud) REQUIRE(g_last_coverage == 0);
        }
        if (mode >= no_pivot && mode < cut) {
            // The next present has a direct RR camera and a stale Streamline depth tag.
            // A second DLSS evaluation must not replace the depth of the paired camera.
            camera::FrameCam f;
            f.ngx = f.orientation_ok = f.position_ok = f.depth_ok = true;
            f.fwd[1] = f.right[0] = f.up[2] = 1;
            f.up_axis = 2;
            f.near_dist = f.lin_b = 0.1f;
            // GPU setup and the preceding mask tests are outside this camera sequence.
            if (mode == no_pivot) direct_start = qpc_now();
            f.qpc = direct_start + (mode - no_pivot) * qpc_freq() / 32;
            f.vfov = mode == cut - 1 ? 0.45f : 0.9f;
            g_presents = f.present = mode + 1;
            camera::on_constants(f);
            if (mode != direct_depth) g_warp.on_dlss_depth(list, depth.Get(), 0, 0, w, h, true, f.qpc);
            g_warp.on_dlss_depth(list, depth.Get(), 0, 0, w / 2, h / 2, true, f.qpc + 1);
        }
        if (mode == direct_depth) REQUIRE(p.depth_source == DepthSource::dlss && p.depth_w == w && p.depth_h == h);
        if (mode == direct_mismatch) REQUIRE(p.depth_source == DepthSource::none);
        barrier(list, depth.Get(), kAllSrv, dest);
        barrier(list, mv.Get(), kAllSrv, dest);
        // A camera that only turns around the character keeps it out of the warp too.
        const bool active = mode <= reset || mode == turns_only || g_fg.on || mode == in_game || mode == direct_depth ||
                            (mode >= locked && mode < cut);
        const bool motion = mode == vectors || mode == turns_only || mode == fg || mode == cached || mode == in_game || transient;
        REQUIRE(p.character_mask == active && p.character_motion == (motion || mode == zero_vectors));
        REQUIRE(p.masked == (active || mode == first_person));
        REQUIRE((p.slot->held[5] != nullptr) ==
                (mode == vectors || mode == zero_vectors || mode == turns_only || mode == fg || mode == in_game || mode == volatile_fg));
        if (active) {
            barrier(list, mask, kAllSrv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = mask;
            to.pResource = readback.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {kMaskFormat, w, h, 1, w};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, mask, D3D12_RESOURCE_STATE_COPY_SOURCE, kAllSrv);
        }
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        if (active) {
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    const bool actual = static_cast<const uint8_t*>(ptr)[y * w + x] != 0;
                    bool expected = false;
                    for (int j = -1; j <= 1; ++j)
                        for (int i = -1; i <= 1; ++i)
                            expected |= mode >= shoulder ? narrow(mode, x + i, y + j) :
                                body(x + i, y + j) || (motion ? detail(x + i, y + j) : post(x + i, y + j)) ||
                                (mode >= locked && wide(x + i, y + j));
                    if (actual != expected) std::fprintf(stderr, "mask mode %d pixel %u,%u\n", mode, x, y);
                    REQUIRE(actual == expected);
                }
            readback->Unmap(0, nullptr);
        }
        if (mode == volatile_last) {
            REQUIRE(g_snapshot_depth_qpc.load() != 0);
            track_fg();
            REQUIRE(!g_fg.on && !g_snapshot_depth_qpc.load());
            for (const auto* ring : {&g_tags_depth, &g_tags_motion})
                for (const auto& e : ring->e) REQUIRE(!e.snapshot);
        }
    }
    g_settings = Settings{};
    g_overlay_mode = false;
    g_fg = {};
    g_tags_depth = g_tags_motion = {};
    std::puts("Character mask OK: no FG, motion, depth fallback, off, turns only, first person, FG, cached, stale and direct DLSS depth");
    std::puts("6x FG: transient R32G8X24 depth and RG16F motion survived overwrite, six masks match across both paths");
    std::puts("FG tag reuse OK: repeated token, in-flight read, full ring, completed read and FG off");
    std::puts("Depth pivot OK: automatic acquisition, mask pixels, concurrent HUD stats, HUD disabled, five sparse misses, recovery, projection cut");
    return 0;
}

// Feed the same camera history the game supplies without ever moving the mouse.
// Queue a real GPU read of the upload buffer. The CPU submits an unturned
// view; only the latch thread knows the mouse has since moved four counts.
static int check_fg_mouse_gate(ID3D12CommandQueue* queue) {
    using namespace r2w;
    REQUIRE(g_latch_thread && g_latch_wake);
    Slot& s = g_dev.slots[0];
    GameTarget t{};
    t.grouped = true;
    CamParams c{};
    c.grouped = true;
    c.yaw_per_count = 0.002f;
    c.ref_x = -4;
    REQUIRE(!arm_fg_mouse(queue, s, c, t, {}));  // no reference time
    ComPtr<ID3D12Fence> block;
    REQUIRE(SUCCEEDED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&block))));
    float still[32], turned[32];
    build_matrix(still, c, View{});
    build_matrix(turned, c, View{0.008f, 0});
    auto readback = make_buffer(sizeof(still), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_COPY_DEST, L"FG matrix readback");
    REQUIRE(readback);
    const auto late = g_fg_mouse_late.load(), fallback = g_fg_mouse_fallback.load();
    const auto changed = g_fg_mouse_changed.load();
    constexpr int runs = 19;
    for (int n = 1; n <= runs; ++n) {
        const bool backup = n == runs - 2, timeout = n == runs - 1, shutdown = n == runs;
        REQUIRE(SUCCEEDED(s.allocator->Reset()) && SUCCEEDED(s.list->Reset(s.allocator.Get(), nullptr)));
        s.list->CopyBufferRegion(readback.Get(), 0, s.matrix.Get(), 0, sizeof(still));
        REQUIRE(SUCCEEDED(s.list->Close()));
        c.ref_qpc = qpc_now() - qpc_freq() / 100;
        const bool same = n % 2 == 0 && n <= runs - 3;
        store_matrix(s.matrix_ptr, same ? turned : still);
        REQUIRE(SUCCEEDED(queue->Wait(block.Get(), n)));
        const bool armed = arm_fg_mouse(queue, s, c, t, same ? View{0.008f, 0} : View{});
        ID3D12CommandList* lists[] = {s.exec};
        queue->ExecuteCommandLists(1, lists);
        s.fence_value = ++g_dev.fence_next;
        const HRESULT signal = queue->Signal(g_dev.fence.Get(), s.fence_value);
        const bool early = !s.active || (armed && s.gate.go->GetCompletedValue() >= s.gate.value);
        if (backup) {
            // The GPU hasn't arrived, and the normal 100 ms timer hasn't
            // elapsed. Advance only the present thread's watchdog clock.
            const int64_t now = qpc_now();
            release_stale_fg_gates(now);
            REQUIRE(s.active);
            for (int i = 0; i < 16 && s.active; ++i) {
                release_stale_fg_gates(now + qpc_freq() / 10);
                if (s.active) Sleep(1);
            }
        }
        if (timeout) {
            // No Present callback follows. The independent timer must let the
            // GPU through even though it can't reach the arrival signal yet.
            wait_fence(s.gate.go.Get(), g_dev.fence_event, s.gate.value, 1000);
        }
        if (shutdown) stop_latch();
        const bool released = armed && s.gate.go->GetCompletedValue() >= s.gate.value;
        REQUIRE(SUCCEEDED(block->Signal(n)));
        REQUIRE(armed && !early && SUCCEEDED(signal) && released == (backup || timeout || shutdown));
        REQUIRE(wait_idle() && !s.active);
        void* ptr = nullptr;
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &ptr)));
        const bool correct = !std::memcmp(ptr, backup || timeout || shutdown ? still : turned, sizeof(still));
        readback->Unmap(0, nullptr);
        REQUIRE(correct);
        REQUIRE(!latch_slot(s, 0, qpc_now(), -999, 0));  // never rewrite after release
    }
    REQUIRE(g_fg_mouse_late.load() == late + runs - 3 && g_fg_mouse_fallback.load() == fallback + 3);
    REQUIRE(g_fg_mouse_changed.load() == changed + (runs - 3) / 2);
    REQUIRE(!arm_fg_mouse(queue, s, c, t, {}));  // stopped thread
    std::puts("FG mouse gate OK: GPU readback, 16 late updates, 8 changed angles, timeout, backup release and shutdown");
    return 0;
}

static int check_game_view() {
    using namespace r2w;
    g_settings = Settings{};
    g_settings.present_mode = 0;
    g_settings.warp_movement_third_person = true;
    g_settings.use_markers = false;
    g_fg = {};
    g_mouse_moved = 0;
    const int64_t dt = qpc_freq() * 30 / 1000;
    const int64_t start = qpc_now() - 6 * dt;
    g_cam_delay = g_show_delay = 3 * dt;  // left over from own presentation
    const auto pose = [&](int frame, float yaw, float x) {
        camera::FrameCam f;
        f.qpc = start + frame * dt;
        f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
        f.reset = frame == 0;  // new camera trace, independent of previous GPU tests
        f.index = 1000 + frame;
        f.fwd[0] = std::sin(yaw);
        f.fwd[2] = std::cos(yaw);
        f.right[0] = std::cos(yaw);
        f.right[2] = -std::sin(yaw);
        f.up[1] = 1.0f;
        f.pos[0] = x;
        f.near_dist = 0.1f;
        camera::note_input_activity();  // a gamepad is turning while the mouse rests
        camera::on_constants(f);
        camera::FrameCam saved;
        camera::find(true, f.index, saved);
        CamParams c;
        c.base = camera::pose_of(saved);
        c.ref_qpc = f.qpc;
        c.paired_input = true;
        c.yaw_per_count = 0.002f;
        c.vfov = 0.6981317f;
        return c;
    };
    Prep p{};
    p.by_index = true;
    p.depth_source = DepthSource::streamline;
    GameTarget target;
    const CamParams a = pose(0, 0, 0);
    g_settings.latency_reduction = 1;  // the newest input (no frame horizon)
    REQUIRE(a.base.ok && game_target(p, a, target) && target.follow && target.move && target.reach == 1);
    g_settings.latency_reduction = 0;
    REQUIRE(game_view(start, a, target, 0, 0).yaw == 0);
    const CamParams b = pose(1, 0.036f, 0.012f);
    const auto v = game_view(start + dt, a, target, 0, 0);
    REQUIRE(std::fabs(v.yaw - 0.036f) < 1e-5f && std::fabs(v.eye[0] - 0.012f) < 1e-5f);
    REQUIRE(g_turn_source.load() == 2);
    REQUIRE(std::fabs(game_view(start + dt, a, target, 5, 0).yaw - 0.01f) < 1e-6f);
    REQUIRE(game_view(start + dt + dt / 2, b, target, 0, 0).yaw > 0.01f);  // extrapolate a stick turn
    REQUIRE(!game_view(start + dt, a, target, 0, 0).sampled);  // live, no FG
    {
        // At 0% a picture without FG follows one game frame of newer input (16.7 ms at most), then the setting's share.
        g_game_fps = 0;
        GameTarget frame;
        REQUIRE(game_target(p, a, frame) && frame.horizon == qpc_freq() / 60 && frame.reach == 0);
        const float share = float(qpc_freq() / 60) / float(dt);
        REQUIRE(std::fabs(game_view(start + dt, a, frame, 0, 0).yaw - 0.036f * share) < 1e-5f);
        REQUIRE(std::fabs(game_view(start + dt / 4, a, frame, 0, 0).yaw - 0.009f) < 1e-5f);  // within the horizon: now
        REQUIRE(!game_view(start + dt, a, frame, 0, 0).sampled);
        g_settings.latency_reduction = 0.5f;
        REQUIRE(game_target(p, a, frame) && frame.reach == 0.5f);
        REQUIRE(std::fabs(game_view(start + dt, a, frame, 0, 0).yaw - 0.036f * (share + 0.5f * (1 - share))) < 1e-5f);
        g_settings.latency_reduction = 0;
        g_game_fps = 120;
        REQUIRE(game_target(p, a, frame) && std::abs(frame.horizon - qpc_freq() / 120) <= 1);
        g_game_fps = 0;
    }
    {
        // A Frame Generation target is never final: the aim moves on until the GPU runs the warp.
        GameTarget grouped = target;
        grouped.grouped = true;
        const auto fg = game_view(start + dt / 3, a, grouped, 0, 0);
        REQUIRE(!fg.sampled && std::fabs(fg.yaw - 0.012f) < 1e-5f && std::fabs(fg.eye[0] - 0.004f) < 1e-5f);
    }
    REQUIRE(presenter_view(start + 4 * dt, a).sampled);
    REQUIRE(!presenter_view(start + 5 * dt, a).sampled);
    REQUIRE(!presenter_view(start + 2 * dt, a).sampled);
    float matrix[128]{}, expected[32]{};
    Slot slot;
    slot.matrix_ptr = matrix;
    slot.cam = a;
    slot.target = target;
    slot.fence_value = 7;
    slot.active = true;
    REQUIRE(latch_slot(slot, 6, start + dt, 0, 0));
    build_matrix(expected, a, v);
    REQUIRE(std::memcmp(matrix, expected, sizeof(expected)) == 0);
    REQUIRE(!latch_slot(slot, 7, start + 2 * dt, 0, 0) && !slot.active);
    g_settings.follow_game_camera = false;
    REQUIRE(game_target(p, a, target) && !target.follow);
    REQUIRE(game_view(start + dt, a, target, 0, 0).yaw == 0);
    REQUIRE(std::fabs(game_view(start + dt, a, target, 5, 0).yaw - 0.01f) < 1e-6f);
    g_settings.follow_game_camera = true;
    p.depth_source = DepthSource::none;
    REQUIRE(game_target(p, a, target) && !target.move);
    REQUIRE(game_view(start + dt, a, target, 0, 0).eye[0] == 0);
    p.depth_source = DepthSource::streamline;
    const CamParams c = pose(2, 0.072f, 0.024f);
    const int64_t now = start + dt * 3;
    // This pan is intentionally larger than the safe edge. Even then the
    // gamepad must keep moving, and only a small strip may be exposed.
    const float tx = std::tan(a.vfov / 2) * a.aspect;
    const float cap = 0.05f * tx / (1 + tx * tx);
    for (const uint32_t n : {2u, 6u}) {
        g_fg = {};
        g_fg.on = g_fg.prev_ok = true;
        g_fg.prev = a;
        g_fg.cadence.size = n;
        float last = -1;
        for (unsigned i = 0; i < n; ++i) {
            g_fg.cadence.place = i;
            p.generated = g_fg.cadence.generated();
            p.fg_t = g_fg.cadence.fraction();
            CamParams pic = b;
            pic.ref_x = 18;
            fg_camera(p, pic);
            REQUIRE(pic.grouped && game_target(p, pic, target) && target.grouped && target.earlier == 0);
            const float own = std::atan2(pic.base.fwd[0], pic.base.fwd[2]);
            REQUIRE(own > last);  // the generated pictures lie between the game's frames
            last = own;
            REQUIRE(target.real.x == 18 && target.real.qpc == b.ref_qpc);
            const auto pad = game_view(now, pic, target, 18, 0);
            REQUIRE(pad.valid && !pad.sampled && pad.yaw > 0.95f * cap && pad.yaw < cap);
            const auto mouse = game_view(now, pic, target, 36, 0);
            REQUIRE(mouse.valid && !mouse.sampled && std::fabs(mouse.yaw - cap) < 1e-6f);
            // Own presentation: every refresh the same, with the live counts (none here).
            pic.refresh = target;
            REQUIRE(std::fabs(presenter_view(now, pic).yaw - game_view(now, pic, target, 0, 0).yaw) < 1e-6f);
            pic.refresh = {};
            REQUIRE(!presenter_view(now, pic).valid);
            // Presented together and shown evenly apart: each picture aims as long before the group's last as it is
            // shown before it. Presents already that far apart aim at their own warps.
            FgState::Burst burst;
            burst.frame = dt;
            burst.gaps = 8;
            const int64_t earlier = fg_earlier(g_fg.cadence, burst);
            REQUIRE(std::llabs(earlier - int64_t(n - 1 - i) * (dt / n)) <= 1);
            GameTarget spaced = target;
            spaced.earlier = earlier;
            const auto early = game_view(now, pic, spaced, 18, 0);
            REQUIRE(early.valid && early.yaw > 0 && (earlier ? early.yaw < pad.yaw : early.yaw == pad.yaw));
            burst.gap = dt / n;
            REQUIRE(fg_earlier(g_fg.cadence, burst) == 0);
            burst.gap = dt / (2 * n);
            REQUIRE(std::llabs(fg_earlier(g_fg.cadence, burst) - int64_t(n - 1 - i) * (dt / n - dt / (2 * n))) <= 1);
            burst.gaps = 3;  // not measured yet
            REQUIRE(fg_earlier(g_fg.cadence, burst) == 0);
        }
    }
    {
        // The previous marker may be missing. The current real marker and
        // both cameras still suffice. Without a camera no such reference exists.
        g_fg.prev = a;
        g_fg.prev.ref_qpc = 0;
        g_fg.cadence.size = 2;
        g_fg.cadence.place = 0;
        p.generated = true;
        p.fg_t = 0.5f;
        CamParams pic = b;
        pic.ref_x = 100000;
        g_fg.current_ok = false;
        fg_camera(p, pic);
        REQUIRE(pic.ref_qpc == 0 && game_target(p, pic, target) && target.follow);
        const float own = std::atan2(pic.base.fwd[0], pic.base.fwd[2]);
        const auto turn = game_view(now, pic, target, 99996, 0);
        REQUIRE(target.real.x == 100000 && turn.valid && std::fabs(own + turn.yaw - 0.028f) < 1e-4f);
        target.follow = false;
        REQUIRE(!game_view(now, pic, target, 100036, 0).valid);
        g_fg.cadence.size = 6;
        g_fg.cadence.place = 5;
        p.generated = false;
    }
    g_fg.cadence.place = 6;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.place = 0;
    p.fg_depth_cached = true;
    p.depth_match = 1;
    REQUIRE(game_target(p, b, target) && target.follow && !target.move);
    REQUIRE(game_view(now, b, target, 0, 0).yaw > 0);
    p.depth_match = 2;
    REQUIRE(game_target(p, b, target) && target.move);
    p.fg_depth_cached = false;
    g_settings.follow_game_camera = false;
    camera::record_mouse(start, 0, 0);
    camera::record_mouse(start + dt, 36, 0);
    camera::record_mouse(now, 400, 0);
    REQUIRE(game_target(p, a, target) && !target.follow && target.grouped);
    // Pure mouse fallback uses the same edge guard and samples the burst at its own time.
    REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - cap) < 1e-6f);
    target.earlier = 3 * dt - dt / 6;
    REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - 0.012f) < 1e-6f);
    REQUIRE(!game_view(now, a, target, 400, 0).sampled);
    REQUIRE(!presenter_view(start + dt, a).sampled);  // before the oldest count
    REQUIRE(presenter_view(now + dt, a).sampled);
    REQUIRE(presenter_view(now + 3 * dt, a).sampled);
    REQUIRE(!presenter_view(now + 3 * dt + 1, a).sampled);  // after the newest count
    g_settings.latency_reduction = 1.0f;
    REQUIRE(!presenter_view(now, a).sampled);
    g_settings.latency_reduction = 0.0f;
    g_settings.follow_game_camera = true;
    g_fg.cadence.size = 0;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.size = 1;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.size = 6;
    g_fg.prev_ok = false;
    p.generated = false;
    REQUIRE(game_target(p, b, target) && target.grouped);  // the game's own picture needs no camera before it
    p.generated = true;
    REQUIRE(!game_target(p, b, target));
    g_fg.prev_ok = true;
    g_fg.current.base.pos[0] = 100;
    REQUIRE(!game_target(p, b, target));
    p.generated = false;
    g_fg = {};
    {
        // Without FG the mouse counts one game frame past the picture's input, not the newest ones. A higher
        // setting goes further, within a wider edge budget, and 100% takes the newest counts (largest correction).
        g_settings.follow_game_camera = false;
        REQUIRE(game_target(p, a, target) && !target.follow && target.reach == 0);
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - 0.04f) < 1e-6f);  // 20 of the 36 counts by 16.7 ms
        g_settings.latency_reduction = 0.5f;
        REQUIRE(game_target(p, a, target));
        const float tan_x = std::tan(a.vfov * 0.5f) * a.aspect;
        const float edge = 2 * kFrameEdge * 2 * tan_x / (1 + tan_x * tan_x);
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - edge) < 1e-5f);
        CamParams orbit = a;
        orbit.orbit = 3.5f;
        const auto around = game_view(now, orbit, target, 400, 0);
        REQUIRE(std::fabs(around.yaw - edge) < 1e-5f && std::fabs(around.eye[0] + std::sin(around.yaw) * orbit.orbit) < 1e-5f);
        g_settings.latency_reduction = 1;
        REQUIRE(game_target(p, a, target));
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - a.max_angle) < 1e-6f);
        g_settings.latency_reduction = 0;
        g_settings.follow_game_camera = true;
    }
    const auto stopped = pose(3, 0.072f, 0.024f);
    REQUIRE(game_target(p, stopped, target));
    REQUIRE(std::fabs(game_view(now + dt, stopped, target, 0, 0).yaw) < 1e-6f);
    REQUIRE(std::fabs(game_view(now, c, target, 0, 0).yaw) < 1e-6f);
    const auto switched = pose(4, 1.0f, 4.0f);
    REQUIRE(!game_view(now + dt, stopped, target, 0, 0).valid);
    REQUIRE(game_view(now + 3 * dt / 4, stopped, target, 0, 0).yaw == 0);
    REQUIRE(game_view(now + dt, stopped, target, 0, 0).yaw == 0);
    const auto after_gap = pose(9, 1.1f, 4.2f);
    REQUIRE(game_view(start + 9 * dt, switched, target, 0, 0).yaw == 0);
    REQUIRE(std::fabs(game_view(start + 10 * dt, after_gap, target, 0, 0).yaw) < 1e-6f);
    CamParams orbit = c;
    orbit.orbit = 3.5f;
    orbit.pitch_per_count = -0.002f;
    for (const int counts : {-300, 300}) {
        const auto fast = limit_game_view(orbit, mouse_view(orbit, counts, 0), true);
        REQUIRE(fast.yaw * counts > 0 && std::fabs(fast.yaw) < 0.024f);
        REQUIRE(std::fabs(fast.eye[0] + std::sin(fast.yaw) * orbit.orbit) < 1e-5f);
        const auto vertical = limit_game_view(orbit, mouse_view(orbit, 0, counts), true);
        REQUIRE(vertical.pitch * counts < 0 && std::fabs(vertical.pitch) < 0.017f);
        REQUIRE(std::fabs(vertical.eye[1] + std::sin(vertical.pitch) * orbit.orbit) < 1e-5f);
    }
    g_settings = Settings{};
    g_show_delay = g_cam_delay = 0;
    std::puts("In-game views OK: gamepad, latch, mouse fallback, frame horizon and edge budget, stop, 2x/6x pictures turned to the "
              "newest input (gamepad, mouse, presented together), cuts and orbit limits");
    return 0;
}

// Alternating pans around a stationary target, with a different FG queue age
// on each picture. Test the actual projection at the pivot as well as the turn.
static int check_group_views() {
    using namespace r2w;
    using namespace DirectX;
    const int64_t ms = qpc_freq() / 1000, dt = 40 * ms, start = qpc_now() + 2 * qpc_freq();
    constexpr float radius = 8.81f;
    const float turns[] = {0, 0.20f, 0.51f, 0.51f, 0.36f, 0.05f, -0.10f, 0.03f, 0.14f, 0.14f, 0.14f};
    CamParams shots[11]{};
    const auto fg_target = [] {
        GameTarget t;
        t.grouped = t.follow = t.move = true;
        return t;
    };
    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.warp_movement_third_person = true;
    for (int i = 0; i < 11; ++i) {
        camera::FrameCam f;
        f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
        f.index = 4500 + i;
        f.qpc = start + dt * i;
        f.up_axis = 2;
        f.pitch = -0.168f;
        f.fwd[0] = std::sin(turns[i]) * std::cos(f.pitch);
        f.fwd[1] = std::cos(turns[i]) * std::cos(f.pitch);
        f.fwd[2] = std::sin(f.pitch);
        f.up[2] = std::cos(f.pitch);
        f.right[0] = std::cos(turns[i]);
        f.right[1] = -std::sin(turns[i]);
        f.pos[0] = -1770.8f - radius * f.fwd[0];
        f.pos[1] = -4367.23f - radius * f.fwd[1];
        f.pos[2] = 3.75f - radius * f.fwd[2];
        f.near_dist = 0.05f;
        camera::on_constants(f);
        REQUIRE(camera::find(true, f.index, f) == 2);
        auto& c = shots[i];
        c.base = camera::pose_of(f);
        c.vfov = 51.3f / 57.29578f;
        c.pitch0 = f.pitch;
        c.aspect = 1.6f;
        c.orbit = radius;
        c.near_o = 0.05f;
        c.depth = c.character_mask = true;
        c.ref_qpc = c.base.t;
        if (i == 6) {
            // Past the newest camera a refresh carries its turn on (0.05 to -0.10: to the left) ...
            c.grouped = true;
            c.refresh = fg_target();
            const auto ahead = presenter_view(c.base.t + dt / 2, c);
            REQUIRE(ahead.valid && !ahead.sampled && ahead.yaw < -0.03f && ahead.yaw > -0.04f);
        } else if (i == 7) {
            // ... and once the next camera turns back (0.03), the same picture's next refresh follows it.
            const auto& previous = shots[6];
            const auto back = presenter_view(previous.base.t + dt / 2, previous);
            REQUIRE(back.valid && back.yaw > 0.03f && back.yaw < 0.04f);
        }
    }
    // Both modes follow the same camera, keep the pivot stable and limit
    // excessive corrections even on a rapid reversal.
    int tested = 0, limited = 0;
    float peak = 0, spread = 0, edge = 0;
    for (const int n : {2, 6}) {
        for (int j = 1; j < 10; ++j) {
            g_fg = {};
            g_fg.on = g_fg.prev_ok = true;
            g_fg.prev = shots[j - 1];
            g_fg.cadence.size = n;
            const int64_t aim = shots[j].base.t + dt / 2;
            const float expected = turns[j] + (turns[j + 1] - turns[j]) * 0.5f;
            for (int i = 0; i < n; ++i) {
                g_fg.cadence.place = i;
                Prep p{};
                p.by_index = p.cam.has_index = true;
                p.cam_match = p.depth_match = 2;
                p.depth_source = DepthSource::streamline;
                p.generated = g_fg.cadence.generated();
                p.fg_t = g_fg.cadence.fraction();
                CamParams c = shots[j];
                fg_camera(p, c);
                REQUIRE(game_target(p, c, c.refresh) && c.refresh.grouped && c.refresh.follow && c.refresh.move);
                const auto check = [&](const View& v) {
                    const auto pair = view_cameras(c, v);
                    const auto pt = XMVectorScale(view_forward(c, 0, 0), radius);
                    const auto subject = XMVector3TransformCoord(pt, pair.target * pair.proj);
                    const float x = 1280 * XMVectorGetX(subject), y = 800 * XMVectorGetY(subject);
                    peak = std::max(peak, std::hypot(x, y));
                    const float request = expected - std::atan2(c.base.fwd[0], c.base.fwd[1]);
                    const float tx = std::tan(c.vfov / 2) * c.aspect;
                    const float cap = 0.08f * tx / (1 + tx * tx);
                    edge = std::max(edge, std::fabs(v.yaw) * (1 + tx * tx) / (2 * tx));
                    if (std::fabs(request) <= cap * 0.8f)
                        spread = std::max(spread, std::fabs(v.yaw - request));
                    else {
                        if (!(v.yaw * request > 0 && std::fabs(v.yaw) > cap * 0.79f)) return false;
                        ++limited;
                    }
                    ++tested;
                    return v.valid && !v.sampled && std::isfinite(x) && std::isfinite(y);
                };
                const View in_game = game_view(aim, c, c.refresh, c.ref_x, c.ref_y);
                REQUIRE(check(in_game));
                const View own = presenter_view(aim, c);
                REQUIRE(check(own) && std::fabs(own.yaw - in_game.yaw) < 1e-6f);
            }
        }
    }
    std::printf("FG orbit: %d views (%d limited), peak subject offset %.4f px at 2560x1600, small-turn error %.6f rad, edge %.2f%%\n",
                tested, limited, peak, spread, 100 * edge);
    REQUIRE(peak < 0.20f && spread < 1e-4f && tested > 100 && limited > 0 && limited < tested && edge <= 0.04001f);
    Prep resume{};
    resume.by_index = resume.generated = true;
    resume.present_index = 4505;
    resume.depth_source = DepthSource::streamline;
    resume.depth_match = 2;
    resume.fg_t = 1.0f / 6.0f;
    resume.cam_match = camera::find(true, resume.present_index, resume.cam);
    REQUIRE(resume.cam_match == 2);
    for (int failure = 0; failure <= 4; ++failure) {
        g_fg = {};
        g_fg.on = true;
        g_fg.cadence.size = 6;
        CamParams first = shots[5];
        Prep p = resume;
        if (failure == 1) p.by_index = false;
        if (failure == 2) p.cam.vfov = 1.3f;
        if (failure == 3) p.cam.qpc += 200 * ms;
        if (failure == 4) first.missing_subject_depth = true;
        fg_camera(p, first);
        REQUIRE(game_target(p, first, first.refresh) == (failure == 0));
        if (!failure) {
            REQUIRE(g_fg.recovered == 1 && g_fg.prev.base.t == shots[4].base.t);
            REQUIRE(first.base.t > shots[4].base.t && first.base.t < shots[5].base.t);
        }
    }
    // A queued picture does not take a later sample across a cut. Missing depth cannot turn a protected subject.
    auto held = shots[10];
    held.first_shown = held.base.t + 80 * ms;
    held.grouped = true;
    held.refresh = fg_target();
    REQUIRE(std::fabs(presenter_view(held.first_shown + dt, held).yaw) < 1e-5f);
    auto next = resume.cam;
    next.index = 4511;
    next.qpc = held.base.t + dt;
    next.pos[0] += 100;
    camera::on_constants(next);
    REQUIRE(!presenter_view(held.first_shown + dt, held).valid);
    WarpStatus st{};
    resume.depth_match = 1;
    resume.fg_depth_cached = true;
    resume.orbit = radius;
    REQUIRE(make_cam(resume, st).missing_subject_depth);
    resume.depth_match = 2;
    REQUIRE(!make_cam(resume, st).missing_subject_depth);
    std::puts("FG recovery OK: adjacent token, no marker, zoom, expired pose, depth mismatch, queued cut and a refresh following a reversal");
    g_fg = {};
    g_settings = Settings{};
    return 0;
}

// Keep the size reported by DLSS-G tied to a single, recent game camera,
// even when the next camera has arrived before the group's first present.
static int check_dynamic_groups() {
    using namespace r2w;
    using namespace r2w::camera;
    const int64_t ms = qpc_freq() / 1000;
    const int64_t start = qpc_now() + 8 * qpc_freq();
    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.protect_character = false;
    g_fg = {};
    g_fg.on = true;
    const auto make_frame = [&](uint32_t i) {
        FrameCam f{};
        f.has_index = f.valid = f.depth_ok = f.orientation_ok = f.position_ok = f.clip_ok = true;
        f.index = 6100 + i;
        f.qpc = start + 32 * ms * i;
        f.near_dist = 0.1f;
        f.vfov = 0.7f;
        const float a = 0.014f * i;
        f.fwd[0] = std::sin(a);
        f.fwd[2] = std::cos(a);
        f.up[1] = 1.0f;
        f.right[0] = f.fwd[2];
        f.right[2] = -f.fwd[0];
        f.clip_to_prev[0] = f.clip_to_prev[5] = f.clip_to_prev[10] = f.clip_to_prev[15] = 1;
        f.clip_to_prev[2] = 0.001f * (1 + i);
        return f;
    };
    on_constants(make_frame(0));
    on_constants(make_frame(1));
    int pictures = 0;
    for (uint32_t frame = 1; frame <= 30; ++frame) {
        const auto f = make_frame(frame);
        const int64_t now = f.qpc + 36 * ms;
        on_constants(make_frame(frame + 1));
        const uint32_t size = 2 + frame % 5;
        float matrix[16]{};
        for (int k = 0; k < 16; ++k) matrix[k] = f.clip_to_prev[frame % 2 ? (k % 4) * 4 + k / 4 : k];
        uint32_t matched_index = 0;
        REQUIRE(note_batch(matrix, 1, size - 1, now, &matched_index) && matched_index == f.index);
        REQUIRE(batch_size(f.index, now) == size && batch_size(f.index + 1, now) == 0);
        if (frame > 1) {
            g_fg.prev_ok = g_fg.current_ok;
            g_fg.prev = g_fg.current;
            g_fg.current_ok = false;
        }
        for (uint32_t pos = 0; pos < size; ++pos) {
            g_fg.cadence.next(f.index, pos ? 0 : batch_size(f.index, now));
            const auto& cadence = g_fg.cadence;
            REQUIRE(cadence.reported && cadence.size == size && cadence.place == pos);
            Prep p{};
            p.w = 2560;
            p.h = 1600;
            p.by_index = true;
            p.present_index = f.index;
            p.cam_match = find(true, f.index, p.cam);
            p.depth_source = DepthSource::streamline;
            p.depth_match = 2;
            p.generated = cadence.generated();
            p.fg_t = cadence.fraction();
            WarpStatus st{};
            CamParams c = make_cam(p, st);
            fg_camera(p, c);
            REQUIRE(game_target(p, c, c.refresh) && c.refresh.follow && c.refresh.grouped);
            c.first_shown = now;
            // Whatever the group's size, each picture turns to the newest camera: the next frame's, 4 ms on.
            const auto in_game = game_view(now, c, c.refresh, c.ref_x, c.ref_y);
            const float own = std::atan2(c.base.fwd[0], c.base.fwd[2]);
            REQUIRE(in_game.valid && std::fabs(own + in_game.yaw - 0.014f * (frame + 1.125f)) < 1e-4f);
            const auto shown = presenter_view(now, c);
            REQUIRE(shown.valid && std::fabs(shown.yaw - game_view(now, c, c.refresh, 0, 0).yaw) < 1e-6f);
            ++pictures;
        }
    }
    const auto f = make_frame(31);
    const int64_t now = f.qpc + ms;
    REQUIRE(!note_batch(f.clip_to_prev, 0, 5, now) && !note_batch(f.clip_to_prev, 6, 5, now));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 8, now) && !note_batch(f.clip_to_prev, 2, 4, now));
    REQUIRE(!note_batch(nullptr, 1, 2, now));
    auto invalid = f;
    invalid.clip_to_prev[5] = NAN;
    REQUIRE(!note_batch(invalid.clip_to_prev, 1, 2, now));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 2, f.qpc - 1));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 2, now + 101 * ms));
    REQUIRE(!batch_size(f.index, now));
    REQUIRE(note_batch(f.clip_to_prev, 1, 4, now));
    REQUIRE(note_batch(f.clip_to_prev, 2, 4, now));
    REQUIRE(!batch_size(f.index, now + 101 * ms));
    REQUIRE(!note_batch(f.clip_to_prev, 3, 5, now) && !batch_size(f.index, now));
    clear_batches();
    auto same = f;
    ++same.index;
    same.qpc = now;
    on_constants(same);
    REQUIRE(!note_batch(f.clip_to_prev, 1, 5, now));
    REQUIRE(!batch_size(f.index, now) && !batch_size(same.index, now));
    same.clip_ok = false;
    on_constants(same);
    REQUIRE(note_batch(f.clip_to_prev, 1, 2, now) && batch_size(f.index, now) == 3);
    clear_batches();
    REQUIRE(!batch_size(f.index, now));
    g_fg = {};
    std::printf("Dynamic MFG OK: %d pictures in both modes, matrix layouts, lookahead, ambiguity, expiry, reset and conflicts\n", pictures);
    return 0;
}

// A separate game queue records a depth copy but does not submit it until the
// first attempt to read it. Then the game laps the ring during a 6x group.
static int check_fg_depth_queues(ID3D12CommandQueue* present) {
    using namespace r2w;
    constexpr UINT w = 256, h = 128, stride = w * h * 4, token = 60123;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    REQUIRE(ensure_frame(w, h, format) && ensure_inband_textures() && ensure_sets());
    ComPtr<ID3D12CommandQueue> game;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC q{};
    auto* dev = g_dev.native;
    REQUIRE(SUCCEEDED(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&game))));
    REQUIRE(SUCCEEDED(dev->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(dev->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    REQUIRE(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    // A signalled event alone cannot release a slot. A new present queue
    // cannot signal a higher value until the old queue has retired.
    SetEvent(g_dev.fence_event);
    REQUIRE(!wait_fence(fence.Get(), g_dev.fence_event, 1, 0));
    REQUIRE(SUCCEEDED(fence->Signal(1)));
    WarpStatus st{};
    REQUIRE(wait_idle());
    g_dev.fence_queue = game.Get();
    ++g_dev.fence_next;
    REQUIRE(!present_queue_ready(present, st) && present_queue_ready(game.Get(), st));
    REQUIRE(SUCCEEDED(game->Signal(g_dev.fence.Get(), g_dev.fence_next)));
    REQUIRE(wait_idle() && present_queue_ready(present, st));
    g_dev.fence_queue = nullptr;
    // Exercise the stop path without removing the test device.
    g_dev.removed = true;
    REQUIRE(!present_queue_ready(present, st));
    g_dev.removed = false;
    REQUIRE(present_queue_ready(present, st));
    if (!(g_dev.depth_marker_support & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT)) {
        REQUIRE(SUCCEEDED(list->Close()));
        std::puts("GPU depth marker unavailable, skipping two-queue test");
        return 0;
    }
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PRESENT, L"FG picture");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, dest, L"FG depth");
    auto upload = make_buffer(2 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"FG depth data");
    auto read = make_buffer(stride + w * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"FG result");
    REQUIRE(back && depth && upload && read);
    auto desc = depth->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    dev->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, nullptr);
    REQUIRE(layout.Footprint.RowPitch == w * 4);
    void* ptr = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
    auto* data = static_cast<float*>(ptr);
    for (UINT i = 0; i < w * h; ++i) {
        const UINT x = i % w, y = i / w;
        data[i] = 0.1f / (x >= 96 && x < 160 && y >= 40 && y < 100 ? 3.5f : 14.f);
        data[i + w * h] = 0.1f / 28.f;
    }
    upload->Unmap(0, nullptr);
    g_settings = Settings{};
    g_settings.hud_enable = false;
    g_settings.pivot_mode = 2;
    g_settings.pivot_distance = 3.5f;
    g_fg = {};
    g_fg.on = g_fg.by_index = true;
    g_fg.index = token;
    g_fg.cadence.size = 6;
    g_sl_depth_qpc = g_snapshot_depth_qpc = 0;
    camera::FrameCam cam{};
    cam.has_index = cam.valid = cam.depth_ok = cam.orientation_ok = cam.position_ok = true;
    cam.index = token;
    cam.qpc = qpc_now();
    cam.vfov = 0.81f;
    cam.aspect = float(w) / h;
    cam.near_dist = cam.lin_b = 0.1f;
    cam.fwd[2] = cam.right[0] = cam.up[1] = 1.f;
    camera::on_constants(cam);
    auto produce = [&](UINT i) -> int {
        if (i) {
            REQUIRE(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
            barrier(list.Get(), depth.Get(), kNpsr, dest);
        }
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = upload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = layout;
        from.PlacedFootprint.Offset = i ? stride : 0;
        to.pResource = depth.Get();
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        barrier(list.Get(), depth.Get(), dest, kNpsr);
        g_warp.on_dlss_depth(list.Get(), depth.Get(), 0, 0, w, h, true, 0);
        REQUIRE(g_depth_latest >= 0);
        auto& e = g_depth[g_depth_latest];
        e.has_after = true;
        e.after_present = token - 1 + i;
        REQUIRE(e.ticket && !depth_written(g_depth_latest));
        REQUIRE(SUCCEEDED(list->Close()));
        return 0;
    };
    auto submit = [&](UINT i) -> int {
        ID3D12CommandList* lists[] = {list.Get()};
        game->ExecuteCommandLists(1, lists);
        REQUIRE(SUCCEEDED(game->Signal(fence.Get(), 2 + i)));
        REQUIRE(wait_fence(fence.Get(), g_dev.fence_event, 2 + i, 2000));
        REQUIRE(depth_written(g_depth_latest));
        return 0;
    };
    REQUIRE(produce(0) == 0);
    const int original = g_depth_latest;
    Prep pending{};
    pending.bb = back.Get();
    pending.w = w;
    pending.h = h;
    REQUIRE(begin_frame(pending, st));
    REQUIRE(!pending.depth_tex && !pending.depth_match && !pending.fg_depth_cached && g_fg.depth.pending == 1);
    REQUIRE(SUCCEEDED(pending.L->Close()));
    REQUIRE(submit(0) == 0);
    auto& f = g_frame;
    for (UINT i = 0; i < 12; ++i) {
        if (i && i < 6) REQUIRE(produce(i) == 0 && submit(i) == 0);
        if (i == 6) {
            REQUIRE(g_fg.depth.cached == 5 && g_fg.depth.frames == 1 && g_depth[original].after_present >= token);
            // The new group's depth (entirely background) is on a different
            // queue. Three generated pictures arrive before it is submitted.
            for (auto& e : g_depth) e.has_after = false;
            REQUIRE(produce(6) == 0);
            g_depth[g_depth_latest].after_present = token;
            g_fg.index = ++cam.index;
            cam.qpc = qpc_now();
            f.depth_camera.input_qpc = cam.qpc - qpc_freq() / 32;
            camera::on_constants(cam);
        }
        if (i == 9) REQUIRE(submit(6) == 0);
        g_fg.cadence.place = i % 6;
        // This test serializes two queues and reads back pixels after every
        // picture. Model a 240 Hz group independently of debug-layer latency.
        const auto eval = qpc_now() - (i % 6 + 1) * qpc_freq() / 240;
        if (!i) g_depth[original].eval_qpc = eval;
        else f.depth_eval = eval;
        if (i >= 6) g_depth[g_depth_latest].eval_qpc = eval;
        Prep p{};
        p.frame = 600 + i;
        p.bb = back.Get();
        p.w = w;
        p.h = h;
        REQUIRE(begin_frame(p, st));
        const bool bridge = i >= 6 && i < 9;
        if (p.cam_match != 2 || p.depth_match != (bridge ? 1 : 2))
            std::fprintf(stderr, "FG picture %u: camera %d, depth %d, cached %d, age %.2f ms\n",
                         i, p.cam_match, p.depth_match, int(f.depth_ok), ms_since(f.depth_eval));
        REQUIRE(p.cam_match == 2 && p.depth_match == (bridge ? 1 : 2) && p.fg_depth_bridge == bridge);
        REQUIRE(p.fg_depth_cached == (i != 0 && i != 9) && bool(p.depth_tex) == !p.fg_depth_cached);
        if (i == 6) {
            auto probe = p;
            probe.depth_match = 0;
            auto& e = g_depth[g_depth_latest];
            REQUIRE(bridge_depth(f, probe, e));
            probe.generated = false;
            REQUIRE(!bridge_depth(f, probe, e));
            probe.generated = true;
            probe.cam.reset = true;
            REQUIRE(!bridge_depth(f, probe, e));
            probe.cam.reset = false;
            probe.cam.fwd[2] = -1;
            REQUIRE(!bridge_depth(f, probe, e));
            probe.cam = p.cam;
            probe.cam.vfov += 0.2f;
            REQUIRE(!bridge_depth(f, probe, e));
            probe.cam = p.cam;
            ++probe.present_index;
            ++probe.cam.index;
            REQUIRE(!bridge_depth(f, probe, e));
        }
        if (!i) {
            REQUIRE(g_depth[original].read_until == g_dev.fence_next + 1);
            g_depth_next = original;
            REQUIRE(free_depth_slot(g_dev.fence_next) != original);
        }
        auto* z = i % 2 ? f.sets[0].depth.Get() : f.depth.Get();
        auto* mask = i % 2 ? f.sets[0].mask.Get() : f.mask.Get();
        record_common(p, f.ui.Get(), mask, z, D3D12_RESOURCE_STATE_PRESENT);
        REQUIRE(p.depth_source == DepthSource::dlss && p.character_mask && f.depth_ok && f.character_ok);
        if (bridge) {
            REQUIRE(f.depth_index == token && f.depth_eval == eval && !make_cam(p, st).missing_subject_depth);
        } else REQUIRE(f.depth_index == g_fg.index);
        auto copy = [&](ID3D12Resource* src, D3D12_RESOURCE_STATES state, UINT offset, UINT pitch) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = src;
            to.pResource = read.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Offset = offset;
            to.PlacedFootprint.Footprint = {src->GetDesc().Format, w, h, 1, pitch};
            barrier(p.L, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.L->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(p.L, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        };
        copy(z, kNpsr, 0, w * 4);
        copy(mask, kAllSrv, stride, w);
        REQUIRE(SUCCEEDED(p.L->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        present->ExecuteCommandLists(1, lists);
        REQUIRE(signal_present(present, st));
        p.slot->fence_value = g_dev.fence_next;
        REQUIRE(wait_idle() && SUCCEEDED(read->Map(0, nullptr, &ptr)));
        const auto* values = static_cast<const float*>(ptr);
        const auto* pixels = static_cast<const uint8_t*>(ptr) + stride;
        for (UINT j : {64 * w + 128, 64 * w + 32}) {
            const bool body = i < 9 && j % w == 128;
            REQUIRE((pixels[j] != 0) == body);
            const float expected = (1.f - p.near_o / (body ? 3.5f : i < 9 ? 14.f : 28.f)) * p.far_o / (p.far_o - p.near_o);
            REQUIRE(std::fabs(values[j] - expected) < 1e-5f);
        }
        read->Unmap(0, nullptr);
    }
    REQUIRE(g_fg.depth.bridged == 3 && g_fg.depth.frames == 2 && g_fg.depth.cached == 7);
    f.depth_eval = qpc_now() - qpc_freq() / 5;
    g_depth[g_depth_latest].eval_qpc = f.depth_eval;
    Prep expired{};
    expired.w = w;
    expired.h = h;
    expired.bb = back.Get();
    REQUIRE(begin_frame(expired, st) && !expired.depth_tex && !expired.fg_depth_cached && !f.character_ok);
    REQUIRE(SUCCEEDED(expired.L->Close()));
    for (auto& e : g_depth) e.read_until = g_dev.fence_next + 1;
    REQUIRE(free_depth_slot(g_dev.fence_next) == -1 && free_depth_slot(UINT64_MAX) == -1);
    for (auto& e : g_depth) e = {};
    g_depth_latest = -1;
    g_depth_next = 0;
    g_fg = {};
    g_settings = Settings{};
    f.depth_ok = f.character_ok = false;
    std::puts("FG depth queues OK: 12/12 depth and mask samples, 3 pending bridged, exact recovery, cut/reset/gap, busy ring and device loss");
    return 0;
}

// 6x frame generation with a Streamline camera and DLSS depth (no depth tag): every picture of group N keeps the
// depth evaluated between the PRESENT_START markers of N-1 and N, also after frame N+1's evaluation arrives halfway
// through the group. Without that pairing a picture had depth only within two presents of the newest evaluation.
static int check_fg_depth_pairing() {
    using namespace r2w;
    const int64_t ms = qpc_freq() / 1000;
    const int64_t base = qpc_now() - 60 * ms;
    constexpr uint32_t N = 5000;
    g_fg = {};
    g_fg.on = true;
    for (auto& e : g_depth) e = {};
    const auto evaluation = [&](int k, uint64_t frame, uint32_t after, int64_t at, uint32_t w = 1280) {
        auto& e = g_depth[k];
        e.frame = frame;
        e.after_present = after;
        e.has_after = true;
        e.eval_qpc = base + at * ms;
        e.w = w;
        e.h = w * 5 / 8;
        g_depth_latest = k;
    };
    evaluation(0, 688, N - 2, 0);   // frame N-1
    evaluation(1, 694, N - 1, 26);  // frame N, during group N-1's pictures
    const auto picture = [&](uint64_t frame) {
        Prep p{};
        p.frame = frame;
        p.by_index = true;
        p.present_index = N;
        p.cam_match = 2;
        return p;
    };
    int kept = 0, before = 0;
    for (int i = 0; i < 6; ++i) {
        if (i == 3) evaluation(2, 703, N, 40);  // frame N+1, while group N is still on screen
        const Prep p = picture(700 + i);
        bool paired = false;
        REQUIRE(depth_copy_for(p, &paired) == 1 && paired && depth_current(p, g_depth[1], paired));
        // What the two-present rule allowed: never this group's own depth, and the next frame's for 3 pictures.
        if (depth_current(p, g_depth[g_depth_latest], false)) {
            REQUIRE(g_depth_latest == 2);
            ++before;
        }
        REQUIRE(!depth_current(p, g_depth[1], false));
        ++kept;
    }
    REQUIRE(before == 3);
    // A game recording ahead: the next frame evaluated before this one is presented. The first after the present.
    evaluation(2, 699, N - 1, 45);
    bool paired = false;
    REQUIRE(depth_copy_for(picture(703), &paired) == 1 && paired);
    // A second, smaller view after the same present: the main view.
    evaluation(2, 695, N - 1, 20, 640);
    REQUIRE(depth_copy_for(picture(703), &paired) == 1 && paired);
    // With a group ID, never fall back to a different game frame.
    evaluation(2, 703, N, 40);
    g_depth[1].eval_qpc = qpc_now() - 101 * ms;
    REQUIRE(depth_copy_for(picture(705), &paired) < 0 && !paired);
    REQUIRE(!depth_current(picture(706), g_depth[2], paired));
    g_depth[1].eval_qpc = base + 26 * ms;
    g_depth[1].has_after = false;
    REQUIRE(depth_copy_for(picture(700), &paired) < 0 && !paired);
    g_depth[1].has_after = true;
    Prep other = picture(700);
    other.present_index = N + 2;
    REQUIRE(depth_copy_for(other, &paired) < 0 && !paired);
    // No frame generation, or no present marker: the newest evaluation.
    other = picture(700);
    other.by_index = false;
    REQUIRE(depth_copy_for(other, &paired) == 2 && !paired);
    g_fg.on = false;
    REQUIRE(depth_copy_for(picture(700), &paired) == 2 && !paired);
    g_fg = {};
    for (auto& e : g_depth) e = {};
    g_depth_latest = -1;
    std::printf("FG depth pairing OK: %d/6 pictures of a 6x group keep their frame's depth (the two-present rule gave %d the next frame's), lookahead, second view, expiry and fallbacks\n",
                kept, before);
    return 0;
}

// Streamline constants. A camera that looks along y with z up (Stingray, as in Darktide) stores its projection with
// permuted rows: its field of view and depth must come out as with Direct3D's layout. A game that moves to another
// viewport (another level) hands its camera over once the first viewport falls silent.
// 15 fps with a limiter can mean 15 or 7.5 game cameras per second at 2x.
// Keep the mouse still. A successful submission alone does not prove that a stick turn moved the view.
static int check_slow_fg() {
    using namespace r2w;
    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.warp_movement_third_person = true;
    g_settings.latency_reduction = 0;
    g_mouse_moved = 0;
    const uint64_t initial = g_warp.status().frames_warped;
    uint64_t pictures = 0;
    for (int factor : {1, 2}) for (uint32_t size : {2u, 6u}) {
        const int64_t now = qpc_now();
        const int64_t dt = qpc_freq() * factor / 15;
        g_fg = {};
        g_fg.on = true;
        for (int i = 0; i < 2; ++i) {
            camera::FrameCam f{};
            f.reset = i == 0;
            f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
            f.index = 8100 + i;
            f.qpc = now - qpc_freq() * 30 / 1000 - (1 - i) * dt;
            f.vfov = 0.384f;
            f.near_dist = 0.1f;
            f.up_axis = 2;
            f.up[2] = 1;
            f.fwd[0] = std::sin(0.04f * i);
            f.fwd[1] = std::cos(0.04f * i);
            f.right[0] = f.fwd[1];
            f.right[1] = -f.fwd[0];
            for (int j = 0; j < 3; ++j) f.pos[j] = -3 * f.fwd[j];
            camera::on_constants(f);
        }
        Prep p{};
        p.by_index = true;
        p.present_index = 8101;
        p.w = 2560;
        p.h = 1440;
        p.orbit = 3;
        p.character_mask = true;
        p.depth_source = DepthSource::streamline;
        p.depth_match = 2;
        pick_camera(p);
        REQUIRE(p.cam_match == 2);
        WarpStatus st{};
        for (uint32_t i = 0; i < size; ++i) {
            g_fg.cadence.next(p.present_index, i ? 0 : size);
            p.generated = g_fg.cadence.generated();
            p.fg_t = g_fg.cadence.fraction();
            auto c = make_cam(p, st);
            fg_camera(p, c);
            REQUIRE(game_target(p, c, c.refresh) && c.refresh.follow && c.refresh.grouped);
            // The stick's turn by now (the newest camera, 0.04, carried on for 30 ms), from each picture's own camera.
            const auto in_game = game_view(now, c, c.refresh, c.ref_x, c.ref_y);
            const float picture = std::atan2(c.base.fwd[0], c.base.fwd[1]);
            const float turned = 0.04f + 0.04f * float(qpc_freq() * 30 / 1000) / float(dt);
            const float tx = std::tan(c.vfov / 2) * c.aspect;
            const float cap = 0.08f * tx / (1 + tx * tx);
            REQUIRE(in_game.valid && in_game.yaw > 0.0001f && in_game.yaw <= cap && picture + in_game.yaw <= turned + 1e-4f);
            if (turned - picture < 0.8f * cap) REQUIRE(std::fabs(picture + in_game.yaw - turned) < 1e-4f);
            else REQUIRE(in_game.yaw >= 0.8f * cap);
            // Own presentation: the first refresh already shows it, later ones carry the turn on.
            c.first_shown = now;
            const auto first = presenter_view(now, c);
            const auto later = presenter_view(now + qpc_freq() / 100, c);
            REQUIRE(first.valid && later.valid && std::fabs(first.yaw - game_view(now, c, c.refresh, 0, 0).yaw) < 1e-6f);
            REQUIRE(later.yaw > first.yaw);
            float m[128]{};
            PictureWarp band, own;
            band.submitted(c, write_matrix_view(m, c, in_game));
            own.submitted(c, false);
            REQUIRE(band.counted && !own.counted);
            own.submitted(c, write_matrix_view(m, c, first));
            own.submitted(c, write_matrix_view(m, c, later));
            ++pictures;
            REQUIRE(g_warp.status().frames_warped == initial + 2 * pictures);
        }
        auto c = make_cam(p, st);
        p.cam.reset = true;
        REQUIRE(!game_target(p, c, c.refresh) && g_fg.misses.cut == 1);
        p.cam.reset = false;
        // A generated picture needs the frame before, adjacent and a plausible interval back; the game's own does not.
        p.generated = true;
        if (factor == 2) {
            --g_fg.prev.base.index;
            REQUIRE(!game_target(p, c, c.refresh));
            ++g_fg.prev.base.index;
        }
        g_fg.prev.base.t = g_fg.current.base.t - qpc_freq() / 5;
        REQUIRE(!game_target(p, c, c.refresh));
        p.generated = false;
        REQUIRE(game_target(p, c, c.refresh));
        g_fg.prev.base.t = g_fg.current.base.t - dt;
        p.depth_source = DepthSource::none;
        auto missing = make_cam(p, st);
        REQUIRE(missing.missing_subject_depth && !game_target(p, missing, c.refresh));
        PictureWarp skipped;
        skipped.submitted(missing, true);
        c.hold_picture = true;
        skipped.submitted(c, true);
        REQUIRE(!skipped.counted);
    }
    g_fg = {};
    WarpStatus paused{};
    publish(paused, 123);
    REQUIRE(g_warp.status().frames_warped == initial + 2 * pictures);
    std::puts("Slow FG OK: 15 and 7.5 fps, 2x/6x, both modes rotate, missing depth, gaps, repeat and pause counters");
    return 0;
}

static int check_fg_mouse() {
    using namespace r2w;
    g_settings = Settings{};
    g_settings.use_markers = false;  // inject the exact frame references below
    g_settings.follow_game_camera = true;
    g_settings.warp_movement_third_person = true;
    camera::clear_mouse_history();
    const int64_t ms = qpc_freq() / 1000, start = qpc_now() - 40 * ms;
    FgState::Burst timing;
    note_burst(timing, true, start, false);
    for (int i = 1; i < 6; ++i) note_burst(timing, false, start + i * ms, false);
    note_burst(timing, true, start + 30 * ms, false);
    REQUIRE(timing.frame == 30 * ms && timing.gaps == 5 && timing.gap == ms);
    note_burst(timing, true, start + 60 * ms, true);  // 6x to 2x
    REQUIRE(timing.frame == 30 * ms && !timing.gaps && !timing.gap);
    note_burst(timing, false, start + 75 * ms, false);
    REQUIRE(timing.gaps == 1 && timing.gap == 15 * ms);
    note_burst(timing, true, start + 300 * ms, false);  // pause
    REQUIRE(!timing.frame && !timing.gaps && !timing.gap);
    const auto camera_at = [&](int i) {
        const float yaw = i * 0.012f, pitch = i * 0.006f;
        camera::FrameCam f{};
        f.qpc = start + i * 28 * ms;
        f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
        f.index = 8800 + i;
        f.reset = !i;
        f.pitch = pitch;
        f.up_axis = 1;
        f.up[1] = 1;
        f.fwd[0] = std::sin(yaw) * std::cos(pitch);
        f.fwd[1] = std::sin(pitch);
        f.fwd[2] = std::cos(yaw) * std::cos(pitch);
        f.right[0] = std::cos(yaw);
        f.right[2] = -std::sin(yaw);
        for (int j = 0; j < 3; ++j) f.pos[j] = -3.21f * f.fwd[j];
        f.near_dist = 0.1f;
        camera::note_input_activity();
        camera::on_constants(f);
        f.input_qpc = f.qpc;
        CamParams c{};
        c.base = camera::pose_of(f);
        c.ref_qpc = f.qpc;
        c.paired_input = true;
        c.ref_x = i ? -4 : 17000;  // the previous counts must NOT enter the target
        c.ref_y = i ? 2 : -16000;
        c.depth = c.character_mask = true;
        c.orbit = 3.21f;
        c.pitch0 = pitch;
        c.vfov = 0.6981317f;
        c.aspect = 1.6f;
        c.yaw_per_count = 0.002f;
        c.pitch_per_count = -0.002f;
        return c;
    };
    const auto a = camera_at(0), b = camera_at(1);
    const auto real = b.base.t, now = real + 6 * ms;
    REQUIRE(camera::follows_mouse() == 1);
    {
        // The marker lookup at Present has expired or changed. Retain the
        // original token's time AND counts, including a constants-only sample.
        g_fg = {};
        g_fg.on = true;
        g_settings.use_markers = true;
        Prep p{};
        p.by_index = true;
        p.present_index = b.base.index;
        p.w = 2560;
        p.h = 1600;
        pick_camera(p);
        REQUIRE(p.cam_match == 2);
        p.cam.input_x = 8765;
        p.cam.input_y = -4321;
        for (bool marker : {false, true}) {
            p.cam.input_marker = marker;
            p.cam.input_qpc = real - (marker ? ms : 0);
            WarpStatus status{};
            const auto c = make_cam(p, status);
            REQUIRE(c.paired_input && c.ref_x == 8765 && c.ref_y == -4321);
            REQUIRE(c.ref_qpc == p.cam.input_qpc && c.ref_qpc == c.base.t && status.reference_from_markers == marker);
        }
        WarpStatus status{};
        ++p.present_index;
        REQUIRE(!make_cam(p, status).paired_input);
        --p.present_index;
        g_settings.use_markers = false;
        REQUIRE(!make_cam(p, status).paired_input);
    }
    g_mouse_moved = real;
    camera::record_mouse(real, -4, 2);
    camera::record_mouse(real + 2 * ms, -3, 1);
    camera::record_mouse(now, 0, 0);
    const auto close = [](float x, float y) { return std::fabs(x - y) < 1e-5f; };
    CamParams last;
    for (uint32_t n : {2u, 6u}) {
        g_fg = {};
        g_fg.on = g_fg.prev_ok = true;
        g_fg.prev = a;
        Prep p{};
        p.by_index = true;
        p.cam_match = p.depth_match = 2;
        p.depth_source = DepthSource::streamline;
        p.present_index = b.base.index;
        for (uint32_t i = 0; i < n; ++i) {
            g_fg.cadence.next(p.present_index, i ? 0 : n);
            p.generated = g_fg.cadence.generated();
            p.fg_t = g_fg.cadence.fraction();
            CamParams pic = b;
            if (i) { // same token reported a second time, after calibration changed
                pic.ref_x += 1000;
                pic.yaw_per_count *= 4;
                pic.pitch0 = pic.base.pitch = -0.05f;
            }
            fg_camera(p, pic);
            REQUIRE(game_target(p, pic, pic.refresh) && pic.refresh.real.x == -4 && pic.refresh.real.qpc == real);
            REQUIRE(fg_uses_mouse(now, pic.refresh, 0, 0));
            const float source = std::atan2(pic.base.fwd[0], pic.base.fwd[2]);
            const auto band = game_view(now, pic, pic.refresh, 0, 0), own = presenter_view(now, pic);
            REQUIRE(close(source, 0.012f * (i + 1) / n));
            REQUIRE(band.valid && own.valid && close(source + band.yaw, 0.020f) && close(pic.pitch0 + band.pitch, 0.010f));
            REQUIRE(own.fg_mouse && band.fg_mouse && close(own.yaw, band.yaw) && close(own.pitch, band.pitch));
            REQUIRE(close(band.eye[0], -pic.orbit * std::sin(band.yaw) * std::cos(0.010f)));
            auto spaced = pic.refresh;
            spaced.earlier = 4 * ms;
            const auto early = game_view(now, pic, spaced, 250, -250);
            REQUIRE(early.valid && close(source + early.yaw, 0.014f) && close(pic.pitch0 + early.pitch, 0.008f));
            spaced.earlier = now - pic.base.t;
            const auto at_source = game_view(now, pic, spaced, 250, -250);
            REQUIRE(at_source.valid && !at_source.fg_mouse && at_source.yaw == 0 && at_source.pitch == 0);
            last = pic;
        }
    }
    const float tx = std::tan(last.vfov / 2) * last.aspect;
    const float limit = edge_angle(tx, 0.04f);
    for (int dir : {-1, 1}) {
        const int64_t t = now + (dir + 2) * 10 * ms;
        last.refresh.real.qpc = last.base.t = t;
        last.refresh.real.x = last.refresh.real.y = 0;
        camera::record_mouse(t, 0, 0);
        camera::record_mouse(t + ms, dir * 250, 0);
        const auto peak = game_view(t + ms, last, last.refresh, dir * 250, 0);
        const auto back = game_view(t + 2 * ms, last, last.refresh, dir * 249, 0);
        const auto repeat = game_view(t + 2 * ms, last, last.refresh, dir * 249, 0);
        REQUIRE(close(peak.yaw, dir * limit) && close(back.yaw, dir * limit * 249 / 251) && repeat.yaw == back.yaw);
        REQUIRE(dir * back.yaw < dir * peak.yaw);
        auto correction = last.refresh;
        correction.real.yaw = dir * 0.1f;  // already at the limit before the first new report
        REQUIRE(close(game_view(t + ms / 2, last, correction, -dir, 0).yaw, dir * limit * 0.098f / 0.102f));
        camera::record_mouse(t + 2 * ms, dir * 249, 0);
        // A large excursion and return must not leave a correction in the
        // opposite direction. A spaced update still sees its own first leg.
        const auto home = game_view(t + 3 * ms, last, last.refresh, 0, 0);
        REQUIRE(home.valid && home.fg_mouse && close(home.yaw, 0));
        auto spaced = last.refresh;
        spaced.earlier = 2 * ms;
        REQUIRE(close(game_view(t + 3 * ms, last, spaced, 0, 0).yaw, peak.yaw));
        // The rendered picture predates the real input. Include motion before
        // the reference in the distance, without adding it to the net aim.
        correction.real.qpc = t + 2 * ms;
        correction.real.x = dir * 249;
        REQUIRE(close(game_view(t + 3 * ms, last, correction, dir * 248, 0).yaw, dir * limit * 0.098f / 0.504f));
        auto zoom = last;
        zoom.vfov *= 0.5f;
        REQUIRE(std::fabs(game_view(t + ms, zoom, zoom.refresh, dir * 250, 0).yaw) < limit);
        zoom.max_angle = 0.005f;
        REQUIRE(close(game_view(t + ms, zoom, zoom.refresh, dir * 250, 0).yaw, dir * 0.005f));
        zoom.missing_subject_depth = true;
        REQUIRE(!game_view(t + ms, zoom, zoom.refresh, dir * 250, 0).valid);
    }
    last.refresh.real.qpc = 0;
    REQUIRE(!fg_uses_mouse(now, last.refresh, 250, 0));

    // Six deliberate changes of direction. A per-report clamp can pass all
    // the single-picture checks yet bounce several times on each reversal
    // as the generated pictures catch up with the latest mouse position.
    const auto at = [&](double t) { return start + std::llround(t * qpc_freq() / 1000.0); };
    const auto counts = [](double t) {
        const double phase = std::fmod(t + 400.0, 400.0);
        return std::llround(0.08 * std::min(phase, 400.0 - phase) / 0.112232);
    };
    const float radians = 0.112232f / 57.29578f;
    constexpr double period = 28.4, gap = 4.03;
    const auto pose = [&](int i) {
        CamParams c = a;
        c.base.index += i;
        c.base.t = c.ref_qpc = at(period * i);
        c.ref_x = counts(period * i);
        c.ref_y = 0;
        c.yaw_per_count = radians;
        const float angle = c.ref_x * radians;
        c.base.fwd[0] = std::sin(angle);
        c.base.fwd[2] = std::cos(angle);
        c.base.right[0] = c.base.fwd[2];
        c.base.right[2] = -c.base.fwd[0];
        for (int j = 0; j < 3; ++j) c.base.pos[j] = -c.orbit * c.base.fwd[j];
        return c;
    };
    for (bool own : {false, true}) {
        g_fg = {};
        g_fg.on = true;
        FgState::Burst burst;
        burst.frame = at(period) - start;
        burst.gap = at(gap) - start;
        burst.gaps = 12;
        int direction = 0, changes = 0;
        float previous = 0;
        for (int i = 1; i <= 45; ++i) {
            g_fg.prev = pose(i - 1);
            g_fg.prev_ok = true;
            g_fg.current_ok = false;
            const auto rendered = pose(i);
            Prep p{};
            p.by_index = true;
            p.cam_match = p.depth_match = 2;
            p.depth_source = DepthSource::streamline;
            p.present_index = rendered.base.index;
            for (int k = 0; k < 6; ++k) {
                g_fg.cadence.next(p.present_index, 6);
                p.generated = g_fg.cadence.generated();
                p.fg_t = g_fg.cadence.fraction();
                auto pic = rendered;
                fg_camera(p, pic);
                REQUIRE(game_target(p, pic, pic.refresh));
                if (!own) pic.refresh.earlier = fg_earlier(g_fg.cadence, burst);
                const double t = period * i + 45.0 + k * (own ? period / 6 : gap);
                // Centre the trace on the helper's live counts (zero in this test).
                const auto live = counts(t);
                pic.refresh.real.x -= live;
                g_mouse_moved = at(t);
                camera::clear_mouse_history();
                for (int m = int(period * (i - 1)) - 1; m <= int(t); ++m)
                    camera::record_mouse(at(m), counts(m) - live, 0);
                const auto v = own ? presenter_view(at(t), pic) : game_view(at(t), pic, pic.refresh, 0, 0);
                REQUIRE(v.valid && v.fg_mouse && std::fabs(v.yaw) <= limit + 1e-6f);
                const float angle = std::atan2(pic.base.fwd[0], pic.base.fwd[2]) + v.yaw;
                const float step = angle - previous;
                previous = angle;
                if (i == 1 && k == 0) continue;
                REQUIRE(std::fabs(step) < 5 * radians);
                if (std::fabs(step) <= 0.25f * radians) continue;
                const int sign = step > 0 ? 1 : -1;
                if (direction && direction != sign) ++changes;
                direction = sign;
            }
        }
        REQUIRE(changes == 6);
    }
    g_mouse_moved = 0;
    g_fg = {};
    camera::clear_mouse_history();
    // Travel must survive ring wrap and interpolation, and ignore stale reports.
    for (int i = 0; i <= 4096; ++i) camera::record_mouse(start + i * ms, i * 2, i % 2 ? -6 : 0);
    camera::record_mouse(start + 4095 * ms, 10000, 10000);
    camera::MouseTravel travel;
    int64_t x = 0, y = 0;
    const auto end = start + 4096 * ms;
    REQUIRE(camera::mouse_window(end - 3 * ms, end - ms / 2, false, x, y, travel));
    REQUIRE(x == 8191 && y == -3 && travel.x == 5 && travel.y == 15);
    REQUIRE(camera::mouse_window(end - 3 * ms, end + ms, true, x, y, travel));
    REQUIRE(travel.x == 7 && travel.y == 21);
    camera::clear_mouse_history();
    REQUIRE(!camera::mouse_window(start, end, false, x, y, travel));
    REQUIRE(camera::mouse_window(start, end, true, x, y, travel) && travel.x == 0 && travel.y == 0);
    std::puts("FG mouse OK: 2x/6x both modes, real marker, same-token updates, burst timing, orbit, reversal, return, ring wrap and zoom");
    return 0;
}

static int check_sl_constants(ID3D12Resource* depth, ID3D12Resource* scene) {
    using namespace r2w;
    using namespace DirectX;
    for (bool rh : {false, true})
        for (bool transpose : {false, true}) {
            const XMMATRIX m = rh ? XMMatrixPerspectiveFovRH(0.9f, 1.6f, 0.1f, 1000.0f) : XMMatrixPerspectiveFovLH(0.9f, 1.6f, 0.1f, 1000.0f);
            XMFLOAT4X4 p;
            XMStoreFloat4x4(&p, transpose ? XMMatrixTranspose(m) : m);
            float sx = 0, sy = 0;
            int axis = -1;
            REQUIRE(hooks::projection_scales(&p._11, sx, sy, &axis));
            REQUIRE(axis == 2 && sx == p._11 && sy == p._22);
        }
    // Darktide's camera as ReShade.log printed it: rows [2.89381 0 0 0] [0 0 1.0001 1] [0 5.14455 0 0] [0 0 -0.10001 0].
    const float darktide[16] = {2.89381f, 0, 0, 0, 0, 0, 1.0001f, 1, 0, 5.14455f, 0, 0, 0, 0, -0.10001f, 0};
    float transposed[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) transposed[c * 4 + r] = darktide[r * 4 + c];
    for (const float* m : {darktide, static_cast<const float*>(transposed)}) {
        float sx = 0, sy = 0;
        int axis = -1;
        REQUIRE(hooks::projection_scales(m, sx, sy, &axis) && axis == 1 && sx == 2.89381f && sy == 5.14455f);
    }
    const float ortho[16] = {0.01f, 0, 0, 0, 0, 0.02f, 0, 0, 0, 0, 0.001f, 0, 0, 0, 0, 1};
    float unused_x, unused_y;
    REQUIRE(!hooks::projection_scales(ortho, unused_x, unused_y));

    // sl::Constants and sl::ViewportHandle the way the game passes them (BaseStructure: next, GUID, version).
    struct Buffer {
        alignas(8) uint8_t b[512];
    };
    const auto guid = [](uint8_t* s, uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t (&d4)[8]) {
        std::memcpy(s + 8, &d1, 4);
        std::memcpy(s + 12, &d2, 2);
        std::memcpy(s + 14, &d3, 2);
        std::memcpy(s + 16, d4, 8);
    };
    static const uint8_t kViewport[8] = {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4};
    static const uint8_t kConstants[8] = {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe};
    Buffer views[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        guid(views[i].b, 0x171b6435, 0x9b3c, 0x4fc8, kViewport);
        const uint32_t id = i ? 77u : 2904288396u;  // character selection, then the hub
        std::memcpy(views[i].b + 32, &id, 4);
    }
    const auto constants = [&](float near_plane, float far_plane, XMFLOAT3 look) {
        Buffer v{};
        guid(v.b, 0xdcd35ad7, 0x4e4a, 0x4bad, kConstants);
        std::memcpy(v.b + 32, darktide, sizeof(darktide));
        const XMVECTOR f = XMVector3Normalize(XMLoadFloat3(&look));
        const XMVECTOR right = XMVector3Normalize(XMVector3Cross(f, XMVectorSet(0, 0, 1, 0)));  // looking along +y: +x
        XMFLOAT3 up, r, fwd;
        XMStoreFloat3(&up, XMVector3Cross(right, f));
        XMStoreFloat3(&r, right);
        XMStoreFloat3(&fwd, f);
        const float pos[3] = {-0.251419f, 1.81456f, 1.00783f}, planes[2] = {near_plane, far_plane};
        std::memcpy(v.b + 376, pos, 12);
        std::memcpy(v.b + 388, &up, 12);
        std::memcpy(v.b + 400, &r, 12);
        std::memcpy(v.b + 412, &fwd, 12);
        std::memcpy(v.b + 424, planes, 8);
        v.b[444] = 0;  // depth not inverted
        return v;
    };
    const float vfov = 2.0f * std::atan(1.0f / 5.14455f), aspect = 5.14455f / 2.89381f;
    camera::FrameCam cam;
    // Field of view and depth from the permuted matrix, also without near and far planes.
    for (float far_plane : {1000.0f, 0.0f}) {
        const Buffer v = constants(far_plane ? 0.1f : 0.0f, far_plane, {-0.009f, 0.999f, 0.054f});
        hooks::on_sl_constants(v.b, nullptr, views[0].b);
        REQUIRE(camera::find(false, 0, cam) == 1);
        REQUIRE(std::fabs(cam.vfov - vfov) < 1e-5f && std::fabs(cam.aspect - aspect) < 1e-4f);
        REQUIRE(std::fabs(hooks::g_info.sl_vfov.load() - vfov) < 1e-5f && ms_since(hooks::g_info.constants_qpc.load()) < 100.0);
        REQUIRE(cam.depth_ok && std::fabs(cam.lin_a - 1.0001f) < 1e-5f && std::fabs(cam.lin_b + 0.10001f) < 1e-5f);
        REQUIRE(std::fabs(cam.near_dist - 0.1f) < 1e-4f && cam.orientation_ok && cam.position_ok && cam.up_axis == 2);
    }
    // The hub's viewport: ignored while character selection still sends constants, then the camera from it.
    const uint64_t ignored = hooks::g_info.sl_other_viewport_constants.load();
    const Buffer hub = constants(0.1f, 1000.0f, {0.6f, 0.8f, 0.0f});
    hooks::on_sl_constants(hub.b, nullptr, views[1].b);
    REQUIRE(hooks::g_info.sl_other_viewport_constants.load() == ignored + 1);
    REQUIRE(camera::find(false, 0, cam) == 1 && cam.fwd[1] > 0.99f && !cam.reset);
    Sleep(550);
    hooks::on_sl_constants(hub.b, nullptr, views[1].b);
    REQUIRE(camera::find(false, 0, cam) == 1 && std::fabs(cam.fwd[0] - 0.6f) < 1e-5f && cam.reset);
    REQUIRE(std::fabs(cam.vfov - vfov) < 1e-5f);
    const Buffer back = constants(0.1f, 1000.0f, {-0.009f, 0.999f, 0.054f});
    hooks::on_sl_constants(back.b, nullptr, views[0].b);
    REQUIRE(hooks::g_info.sl_other_viewport_constants.load() == ignored + 2);
    hooks::on_sl_constants(hub.b, nullptr, views[1].b);
    REQUIRE(camera::find(false, 0, cam) == 1 && std::fabs(cam.fwd[0] - 0.6f) < 1e-5f && !cam.reset);

    // Legacy slSetTag has no frame token, followed immediately by slSetConstants on the render thread.
    g_settings = Settings{};
    g_settings.enabled = g_settings.fg_support = g_settings.hud_enable = g_settings.hud_streamline = g_settings.use_depth = true;
    g_fg = {};
    g_fg.on = true;
    struct Token {
        virtual operator uint32_t() const { return index; }
        uint8_t base[32]{};
        uint32_t index = 9001;
    } token;
    guid(token.base, 0x830a0f35, 0xdb84, 0x4171, {0xa8, 0x04, 0x59, 0xb2, 0x06, 0x49, 0x9b, 0x18});
    Buffer resources[2]{};
    struct LegacyTag { alignas(8) uint8_t b[64]; } tags[2]{};
    const uint32_t state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    for (uint32_t i = 0; i < 2; ++i) {
        auto* tex = i ? scene : depth;
        auto* res = resources[i].b;
        auto* tag = tags[i].b;
        guid(res, 0x3a9d70cf, 0x2418, 0x4b72, {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61});
        std::memcpy(res + 40, &tex, 8);
        std::memcpy(res + 64, &state, 4);
        guid(tag, 0x4c6a5aad, 0xb445, 0x496c, {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53});
        std::memcpy(tag + 32, &res, 8);
        tag[40] = i ? 2 : 0;
        tag[44] = 1;  // valid until present
    }
    const auto send = [&](int vp) { hooks::on_sl_tags(views[vp].b, tags, 2, nullptr); };
    const auto receive = [&]() {
        ++token.index;
        hooks::on_sl_constants(hub.b, &token, views[1].b);
        Prep p{};
        p.by_index = true;
        p.present_index = token.index;
        pick_camera(p);
        return p;
    };
    send(0);
    REQUIRE(!receive().cam.tag_batch);
    std::thread other([&] { send(1); });
    other.join();
    REQUIRE(!receive().cam.tag_batch);
    send(1);
    Sleep(8);
    REQUIRE(!receive().cam.tag_batch);
    send(1);
    auto p = receive();
    REQUIRE(p.cam_match == 2 && p.cam.tag_batch);
    hooks::on_sl_constants(hub.b, &token, views[1].b);
    REQUIRE(camera::find(true, token.index, cam) == 2 && cam.tag_batch == p.cam.tag_batch);
    REQUIRE(!receive().cam.tag_batch);
    TagEntry e;
    REQUIRE(pick_fg_tag(g_tags_depth, p, 0, e) == FgTag::found && !e.has_index && e.index == p.present_index && e.res.Get() == depth);
    REQUIRE(pick_fg_tag(g_tags_hudless, p, 0, e) == FgTag::found && !e.has_index && e.res.Get() == scene);
    REQUIRE(pick_tag(g_tags_depth, g_warp.present_count(), true, p.present_index, e) == 1);
    REQUIRE(pick_fg_tag(g_tags_depth, p, 1, e) == FgTag::none);
    p.cam_match = 1;
    REQUIRE(pick_fg_tag(g_tags_depth, p, 0, e) == FgTag::none);
    p.cam_match = 2;
    ++p.present_index;
    REQUIRE(pick_fg_tag(g_tags_depth, p, 0, e) == FgTag::none);
    --p.present_index;
    SlTag indexed{};
    indexed.has_index = indexed.until_present = true;
    indexed.index = p.present_index;
    indexed.state = state;
    indexed.resource = depth;
    g_warp.on_sl_tag(indexed);
    REQUIRE(pick_fg_tag(g_tags_depth, p, 0, e) == FgTag::found && e.has_index);
    for (auto& t : g_tags_hudless.e) t.qpc -= qpc_freq();
    REQUIRE(pick_fg_tag(g_tags_hudless, p, 0, e) == FgTag::none);
    auto duplicate = p.cam;
    duplicate.tag_batch = 0;
    duplicate.qpc += qpc_freq() / 50;
    camera::on_constants(duplicate);
    REQUIRE(camera::find(true, duplicate.index, cam) == 2 && !cam.tag_batch);
    g_tags_depth = g_tags_hudless = {};
    std::puts("Legacy tag pairing OK: exact camera, first picture, viewport, thread, expiry and explicit frame priority");
    std::printf("Streamline constants OK: Direct3D layouts, Darktide's y-forward projection (vertical FOV %.1f deg, aspect %.3f, depth "
                "from the matrix), orthographic rejected, viewport handover after %.0f ms of silence\n",
                vfov * 57.29578f, aspect, 500.0);
    return 0;
}

// Direct DLSS supplies a pose when RR runs, not a Streamline token or an input timestamp.
// Exercise a fixed subject through left/right reversals, including a 93 ms frame.
static int check_direct_views() {
    using namespace r2w;
    using namespace DirectX;
    using namespace camera::input;
    // A right-handed Z-up view, reversed Z, with both matrix layouts and a small roll.
    for (bool transpose : {false, true}) for (bool origin : {false, true}) {
        const XMVECTOR eye = origin ? XMVectorZero() : XMVectorSet(1275.31f, -306.44f, -1.50f, 1);
        const auto fwd = XMVector3Normalize(XMVectorSet(0.01f, 1.0f, -0.3f, 0));
        const auto up = XMVectorSet(0.025f, 0, 1, 0);
        const auto view = XMMatrixLookToRH(eye, fwd, up);
        const float vfov = 0.23911f;
        const auto proj = XMMatrixPerspectiveFovRH(vfov, 1.6f, 10000.0f, 0.15f);
        XMFLOAT4X4 w, p;
        XMStoreFloat4x4(&w, transpose ? XMMatrixTranspose(view) : view);
        XMStoreFloat4x4(&p, transpose ? XMMatrixTranspose(proj) : proj);
        camera::FrameCam f;
        REQUIRE(hooks::decode_camera(&w._11, &p._11, 1, f));
        REQUIRE(f.ngx && f.orientation_ok && f.position_ok && f.depth_ok && f.up_axis == 2);
        REQUIRE(std::fabs(f.vfov - vfov) < 1e-5f && std::fabs(f.aspect - 1.6f) < 1e-5f);
        REQUIRE(std::fabs(f.near_dist - 0.15f) < 1e-5f && std::fabs(f.fwd[1] - XMVectorGetY(fwd)) < 1e-5f);
        REQUIRE(std::fabs(f.pos[0] - XMVectorGetX(eye)) < 0.001f && std::fabs(f.pos[1] - XMVectorGetY(eye)) < 0.001f);
        p._44 = 1;
        REQUIRE(!hooks::decode_camera(&w._11, &p._11, 1, f));
        p._44 = 0;
        w._13 = NAN;
        REQUIRE(!hooks::decode_camera(&w._11, &p._11, 1, f));
    }
    REQUIRE(!stick_active(7849, -7849, 8689, -8689));
    for (int i = 0; i < 180; ++i) REQUIRE(stick_active(0, 0, -19000, 0));
    REQUIRE(!stick_active(0, 0, 0, 0));
    Step steps[12]{};
    const int dx[] = {12, 53, 32, -39, -58, 0, 34, 41, -75, 0, 0, 0};
    for (int i = 0; i < 12; ++i) {
        steps[i].qpc = 40 * (i + 1);
        steps[i].dx = dx[i];
        steps[i].yaw = i < 2 ? 0 : dx[i - 2] * 0.056;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (int i = 0; i < 12; ++i)
        steps[i].yaw = i < 2 ? 0 : (dx[i - 1] + dx[i - 2]) * 0.028;
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = 1.5;  // scripted pan despite mouse reversals
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = 0;
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.dx = 2;
        s.yaw = 0.112;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = -0.112;
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.yaw = 0;
        s.pitch = -0.112;
    }
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.dx = 0;
        s.dy = 2;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    REQUIRE(!follows_sweep(steps, 0, 1000, 1000, 0.056, -0.056));

    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.warp_movement_third_person = true;
    g_settings.latency_reduction = 0;
    g_fg = {};
    g_cam_delay = qpc_freq() / 100;  // wrong for the new picture
    g_mouse_moved = qpc_now();
    const int64_t ms = qpc_freq() / 1000;
    const int64_t start = qpc_now() - ms * 10;
    constexpr float pivot = 3.5f;
    float radius = pivot, near_plane = 0.15f;
    const auto send = [&](int i, int time, float angle, float shift = 0.0f) {
        camera::FrameCam f;
        f.valid = f.orientation_ok = f.position_ok = f.depth_ok = f.ngx = true;
        f.present = 700 + i;
        f.qpc = start + time * ms;
        f.up_axis = 2;
        f.fwd[0] = std::sin(angle);
        f.fwd[1] = std::cos(angle);
        f.right[0] = f.fwd[1];
        f.right[1] = -f.fwd[0];
        f.up[2] = 1.0f;
        f.pos[0] = 1275.31f - radius * f.fwd[0] + shift;
        f.pos[1] = -306.44f - radius * f.fwd[1];
        f.near_dist = near_plane;
        f.vfov = 1.0471976f;
        camera::note_input_activity();
        camera::on_constants(f);
        return f;
    };
    const auto picture = [&](int i) {
        Prep p;
        p.w = 2560;
        p.h = 1600;
        p.frame = 700 + i;
        p.cam_match = camera::find(true, 12345, p.cam, p.frame);
        p.depth_source = DepthSource::dlss;
        p.depth_w = 1280;
        p.depth_h = 800;
        p.orbit = chosen_pivot();
        p.near_o = std::max(near_plane, p.orbit * 0.02f);
        p.far_o = std::max(p.near_o * 4000, p.orbit * 200);
        WarpStatus st;
        CamParams c = make_cam(p, st);
        c.first_shown = c.base.t + (i % 2 ? 83 : 27) * ms;
        return c;
    };
    send(0, 0, 0);
    send(1, 38, 0.12f);
    auto a = picture(0);
    REQUIRE(a.direct && a.base.ok && a.base.t == start && a.orbit == 0);
    camera::FrameCam future;
    REQUIRE(camera::find(false, 0, future, 699) == 0);
    Prep p;
    p.frame = 700;
    REQUIRE(camera::find(false, 0, p.cam, p.frame) == 1 && p.cam.present == p.frame);
    g_depth[0].frame = 700;
    g_depth[0].camera_qpc = p.cam.qpc;
    g_depth[1].frame = 701;
    g_depth[1].camera_qpc = p.cam.qpc + 38 * ms;
    g_depth_latest = 1;
    REQUIRE(depth_copy_for(p) == 0);
    g_fg.on = g_fg.by_index = true;
    g_fg.index = 45;
    g_fg.cadence.size = 6;
    for (int i = 0; i < 6; ++i) {
        Prep generated;
        generated.frame = 700 + i;
        generated.by_index = true;
        generated.present_index = g_fg.index;
        g_fg.cadence.place = i;
        pick_camera(generated);
        REQUIRE(generated.cam.present == 700 && generated.grouped_camera == (i != 0));
        REQUIRE(depth_copy_for(generated) == 0);
    }
    g_fg = {};
    ++p.cam.qpc;
    REQUIRE(depth_copy_for(p) == -1);
    g_depth[0] = g_depth[1] = {};
    g_depth_latest = -1;
    const auto early = presenter_view(a.first_shown + 22 * ms, a);
    REQUIRE(early.valid && early.yaw > 0 && std::fabs(early.eye[0] + pivot * std::sin(early.yaw)) < 0.0002f);
    REQUIRE(!presenter_view(a.first_shown - ms, a).valid);
    REQUIRE(!presenter_view(a.first_shown + 101 * ms, a).valid);
    const auto stale = picture(2);
    REQUIRE(stale.direct && !stale.base.ok && !presenter_view(start, stale).valid);
    REQUIRE(!game_view(start, stale, {}, 2000, 0).valid);

    send(2, 76, -0.04f);
    send(3, 114, 0.04f);
    REQUIRE(std::fabs(chosen_pivot() - pivot) < 0.002f);
    const int times[] = {114, 207, 245, 319, 357, 395, 433, 471};
    const float angles[] = {0.04f, -0.24f, 0.07f, -0.18f, 0.03f, 0.02f, 0.03f, 0.01f};
    float worst = 0.0f, max_step = 0.0f, last_px = 0.0f;
    int samples = 0;
    for (int i = 0; i < 7; ++i) {
        send(4 + i, times[i + 1], angles[i + 1]);
        CamParams c = picture(3 + i);
        REQUIRE(c.base.ok && std::fabs(c.orbit - pivot) < 0.003f);
        for (int refresh = 0; refresh * 1000 < 240 * (times[i + 1] - times[i]); ++refresh) {
            const auto v = presenter_view(c.first_shown + refresh * qpc_freq() / 240, c);
            REQUIRE(v.valid && v.sampled && std::fabs(v.yaw) <= 0.01801f);
            if (!refresh) REQUIRE(std::fabs(v.yaw) < 1e-6f);
            else REQUIRE(v.yaw * (angles[i + 1] - angles[i]) > 0.0f);
            const Cameras cameras = view_cameras(c, v);
            const auto pos = XMVector3TransformCoord(XMVectorSet(0, 0, pivot, 1), cameras.target * cameras.proj);
            const float px = XMVectorGetX(pos) * 1280.0f;
            worst = std::max(worst, std::fabs(px));
            max_step = std::max(max_step, std::fabs(px - last_px));
            last_px = px;
            ++samples;
        }
        CamParams narrow = c;
        narrow.vfov = 0.23911f;
        const auto tiny = presenter_view(narrow.first_shown + 34 * ms, narrow);
        REQUIRE(tiny.valid && std::fabs(tiny.yaw) < 0.007f);
        narrow.depth = false;
        narrow.orbit = 0;
        const auto fallback = presenter_view(narrow.first_shown + 34 * ms, narrow);
        REQUIRE(fallback.valid && std::fabs(fallback.yaw) < 0.001f && fallback.eye[0] == 0.0f);
    }
    REQUIRE(worst < 0.25f && max_step < 0.25f);
    // Check the mapping used by edge_smear itself. A small centre error can still leave
    // a large reflected strip at a corner when turning diagonally at a steep pitch.
    float max_border = 0.0f, max_flat_border = 0.0f;
    for (bool depth : {true, false}) for (float vfov : {0.23911f, 0.65f, 1.0471976f, 1.5f})
    for (float pitch : {-0.8f, -0.2f, 0.0f, 0.65f}) for (float yaw : {-0.35f, 0.35f})
    for (float tilt : {-0.25f, 0.0f, 0.25f}) {
        CamParams c = a;
        c.depth = depth;
        c.orbit = depth ? pivot : 0.0f;
        c.pitch0 = pitch;
        c.vfov = vfov;
        View raw;
        raw.valid = true;
        raw.yaw = yaw;
        raw.pitch = tilt;
        add_orbit(c, 0, 0, yaw, tilt, raw.eye);
        const View v = limit_game_view(c, raw, false);
        REQUIRE(v.valid && v.yaw * yaw > 0);
        if (depth) {
            const auto k = view_cameras(c, v);
            const auto subject = XMVectorScale(view_forward(c, 0, 0), pivot);
            const auto px = XMVector3TransformCoord(subject, k.target * k.proj);
            REQUIRE(std::fabs(XMVectorGetX(px)) * 1280 < 0.1f && std::fabs(XMVectorGetY(px)) * 800 < 0.1f);
        }
        float m[32];
        build_matrix(m, c, v);
        REQUIRE(finite_matrix(m));
        XMFLOAT4X4 to_drawn;
        std::memcpy(&to_drawn, m, sizeof(to_drawn));
        for (float x : {-1.0f, 1.0f}) for (float y : {-1.0f, 1.0f}) {
            const auto mapped = XMVector3TransformCoord(XMVectorSet(x, y, 0.99999f, 1), XMLoadFloat4x4(&to_drawn));
            const float edge = (std::max(std::fabs(XMVectorGetX(mapped)), std::fabs(XMVectorGetY(mapped))) - 1.0f) * 0.5f;
            REQUIRE(std::isfinite(edge));
            float& peak = depth ? max_border : max_flat_border;
            peak = std::max(peak, edge);
        }
    }
    std::printf("Direct DLSS corners: worst outside original picture %.3f%% with depth, %.3f%% without depth\n",
                max_border * 100, max_flat_border * 100);
    REQUIRE(max_border < 0.045f && max_flat_border < 0.006f);
    const auto last = picture(10);
    REQUIRE(presenter_view(last.first_shown + ms * 8, last).yaw < 0);
    REQUIRE(presenter_view(last.first_shown + ms * 16, last).yaw == presenter_view(last.first_shown + ms * 55, last).yaw);
    camera::Motion m;
    REQUIRE(camera::motion_at(last.base.t + 12 * ms, last.base, false, m, {false, pivot}));
    REQUIRE(m.move[0] == 0.0f && std::fabs(m.yaw) < 1e-6f);
    send(11, 509, 0.01f, 0.1f);
    REQUIRE(presenter_view(last.first_shown + ms * 22, last).eye[0] > 0.01f);
    CamParams flat = last;
    flat.depth = false;
    flat.orbit = 0;
    REQUIRE(presenter_view(flat.first_shown + ms * 22, flat).eye[0] == 0);
    const auto before_cut = picture(11);
    send(12, 547, 1.25f);
    REQUIRE(!presenter_view(before_cut.first_shown + ms * 20, before_cut).valid);
    REQUIRE(chosen_pivot() == 0);
    auto changed = send(13, 585, 1.28f);
    const auto before_zoom = picture(13);
    REQUIRE(presenter_view(before_zoom.first_shown + ms * 10, before_zoom).yaw > 0);
    changed.vfov = 0.23911f;
    changed.qpc += ms * 38;
    ++changed.present;
    camera::on_constants(changed);
    REQUIRE(!presenter_view(before_zoom.first_shown + ms * 10, before_zoom).valid);
    const auto after_zoom = picture(14);
    REQUIRE(after_zoom.base.ok && presenter_view(after_zoom.first_shown + ms * 10, after_zoom).yaw == 0);
    send(15, 650, 0.4f);
    send(16, 677, 0.42f);
    REQUIRE(!chosen_pivot());
    const auto before_switch = picture(16);
    send(17, 704, 0);
    REQUIRE(camera::follows_mouse() != 0 && !presenter_view(before_switch.first_shown + 10 * ms, before_switch).valid);
    for (int i = 1; i <= 4; ++i) send(17 + i, 704 + 27 * i, i * 0.04f);
    REQUIRE(std::fabs(chosen_pivot() - pivot) < 0.003f);
    const auto sweep = [&](int id, bool sampled) {
        auto c = picture(id);
        c.vfov = 51.3f * XM_PI / 180.0f;
        const float f = 800.0f / std::tan(c.vfov * 0.5f);
        float last = 0.0f;
        int advanced = 0;
        DirectTurns turns;
        for (int i = 0; i <= 6; ++i) {
            const View v = presenter_view(c.first_shown + i * qpc_freq() / 240, c);
            REQUIRE(v.valid && (!i || v.sampled == sampled));
            turns.record(v, !i, f);
            const auto k = view_cameras(c, v);
            const auto subject = XMVector3TransformCoord(XMVectorSet(0, 0, pivot, 1), k.target * k.proj);
            REQUIRE(std::fabs(XMVectorGetX(subject)) * 1280 < 0.1f);
            const float px = f * std::tan(v.yaw);
            if (i && px > last + 0.25f) ++advanced;
            last = px;
        }
        REQUIRE(turns.count == 7 && turns.extra == 6 && turns.changed == advanced && turns.peak > 0.8f);
        turns.record(turns.last, false, f);
        turns.record(View{0, 0, {}, true, true}, true, f);
        turns.record({}, false, f);
        REQUIRE(turns.extra == 8 && turns.changed == advanced && turns.missing == 1);
        std::printf("Direct DLSS turn (%s): %d/6 moving refreshes, %.2f px far motion\n",
                    sampled ? "measured" : "predicted", advanced, last);
        return advanced;
    };
    const int predicted = sweep(21, false);
    send(22, 839, 0.20f);
    const int measured = sweep(21, true);
    REQUIRE(predicted == 6 && measured == 6);
    // A near clip plane can be far closer to the eye than the orbit radius.
    // Keep the turn visible and the stationary subject centred even with sparse mouse reports.
    for (int run = 0; run < 2; ++run) {
        const int id = 30 + run * 10, t = 1500 + run * 1000;
        near_plane = run ? 0.15f : 0.02f;
        radius = run ? 26.0f : pivot;
        for (int i = 0; i <= 6; ++i) send(id + i, t + i * 27, i * 0.04f);
        CamParams c = picture(id + 6);
        c.vfov = 51.3f * XM_PI / 180;
        const float focal = 800.0f / std::tan(c.vfov * 0.5f);
        const auto own = presenter_view(c.first_shown + ms * 25, c);
        GameTarget target;
        target.follow = target.move = true;
        int64_t x, y;
        g_input.read(x, y);
        c.ref_x = x;
        c.ref_y = y;
        c.yaw_per_count = 0.0014f;
        camera::record_mouse(c.base.t, x + 60, y);
        const auto quiet = game_view(c.base.t + 14 * ms, c, target, x, y);
        const auto burst = game_view(c.base.t + 14 * ms, c, target, x - 60, y);
        std::printf("Direct near %.3f radius %.2f: pivot %.3f, own %.3f deg (%.2f px), in-game %.2f/%.2f px\n",
                    near_plane, radius, c.orbit, own.yaw * 57.29578f, own.yaw * focal, quiet.yaw * focal, burst.yaw * focal);
        REQUIRE(own.valid && own.yaw * focal > 20 && std::fabs(c.orbit - radius) < 0.005f);
        REQUIRE(quiet.valid && burst.valid && quiet.yaw * focal > 10 && std::fabs(quiet.yaw - burst.yaw) * focal < 1);
        auto project_subject = [&](const CamParams& camera, const View& view) {
            const auto k = view_cameras(camera, view);
            return XMVectorGetX(XMVector3TransformCoord(XMVectorSet(0, 0, radius, 1), k.target * k.proj)) * 1280;
        };
        REQUIRE(std::fabs(project_subject(c, own)) < 0.2f && std::fabs(project_subject(c, burst)) < 0.2f);
        // A translation far outside the budget must not shrink the angular correction.
        View displaced = own;
        displaced.eye[0] += radius;
        const View limited = limit_game_view(c, displaced, false);
        REQUIRE(limited.valid && std::fabs(limited.yaw - own.yaw) * focal < 0.1f);
        REQUIRE(std::fabs(limited.eye[0] - own.eye[0]) < 0.02f * radius);
        // The next camera arrives while this list is waiting, then the player
        // reverses. A late update may refine the current interval only.
        send(id + 7, t + 189, 0.25f);
        const auto late = game_view(c.base.t + 30 * ms, c, target, x, y);
        REQUIRE(late.valid && std::fabs(late.yaw - 0.01f * 16 / 27) * focal < 0.1f);
        send(id + 8, t + 216, 0.21f);
        const auto queued = game_view(c.base.t + 60 * ms, c, target, x - 600, y);
        REQUIRE(queued.valid && std::fabs(queued.yaw - late.yaw) * focal < 0.1f);
        REQUIRE(!game_view(c.base.t + 101 * ms, c, target, x, y).valid);
        send(id + 9, t + 243, 0.21f);
        const auto stopped = picture(id + 9);
        camera::record_mouse(stopped.base.t, x + 100, y);
        const auto idle = game_view(stopped.base.t + 15 * ms, stopped, target, x - 200, y);
        REQUIRE(idle.valid && std::fabs(idle.yaw) * focal < 0.1f);
        send(id + 10, t + 270, -0.9f);
        REQUIRE(!game_view(stopped.base.t + 32 * ms, stopped, target, x, y).valid);
    }
    // One matching evaluation after a missing one must not restart prediction
    // by itself. The same spacing is normal for a confirmed pair of FG groups.
    send(60, 3500, 0);
    send(62, 3554, 0.35f);
    auto older = picture(60), newer = picture(62);
    REQUIRE(!presenter_view(older.first_shown + 20 * ms, older).valid);
    REQUIRE(std::fabs(presenter_view(newer.first_shown + 12 * ms, newer).yaw) < 1e-6f);
    REQUIRE(camera::motion_at(newer.base.t + 12 * ms, newer.base, true, m, {false, 0, true}));
    REQUIRE(m.local_orbit == 0.0f && m.predicted_yaw == 0.0f);
    older.base.present_step = newer.base.present_step = 2;
    REQUIRE(camera::motion_at(newer.base.t + 12 * ms, newer.base, true, m, {false, 0, true}));
    REQUIRE(std::fabs(m.local_orbit - radius) < 0.005f && m.predicted_yaw > 0.0f);
    older.orbit = newer.orbit = radius;
    REQUIRE(!camera::continuous(older.base, newer.base));
    REQUIRE(camera::continuous(older.base, newer.base, radius));
    const auto midpoint = lerp_cam(older, newer, 0.5f);
    REQUIRE(std::fabs(midpoint.base.pos[0] + radius * midpoint.base.fwd[0] - 1275.31f) < 0.0002f);
    REQUIRE(std::fabs(midpoint.base.pos[1] + radius * midpoint.base.fwd[1] + 306.44f) < 0.0002f);
    const auto between = presenter_view(older.first_shown + 20 * ms, older);
    REQUIRE(between.valid && between.sampled && between.yaw > 0.005f);
    auto jumped = newer.base;
    jumped.pos[0] += 4 * radius;
    REQUIRE(!camera::continuous(older.base, jumped, radius));
    // The view can supply good angles but inconsistent translation. Start with
    // no fitted camera pivot, including a side-on foreground and a sloping floor.
    float probes[kProbeRows * kProbeColumns]{};
    for (int r = 0; r < kProbeRows; ++r)
        std::fill_n(probes + r * kProbeColumns, kProbeColumns, 19.0f - r);
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f, 12.0f));
    for (int r = 0; r < kProbeRows; ++r) probes[kProbeColumns * r + 2] = 2.0f;
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    constexpr int shoulder = kProbeColumns / 2 - 1;
    for (int r = 1; r < 3; ++r) probes[kProbeColumns * r + shoulder] = 8.0f;
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    REQUIRE(subject_distance(probes, 0.05f, 200.0f, 8.1f) == 8.1f);
    for (int r = 3; r < 6; ++r) probes[kProbeColumns * r + shoulder] = 8.0f;
    probes[shoulder + 3 * kProbeColumns] = NAN;
    const float inferred = subject_distance(probes, 0.05f, 200.0f);
    REQUIRE(inferred == 8.0f);
    DepthPivot estimate;
    camera::FrameCam stamped;
    stamped.shot = 1;
    stamped.qpc = 9 * ms;
    estimate.observe(1, ms, inferred);
    REQUIRE(!estimate.get(stamped));
    estimate.observe(1, 2 * ms, inferred);
    estimate.observe(1, 3 * ms, 0);
    REQUIRE(estimate.get(stamped) == inferred);
    estimate.observe(1, 4 * ms, inferred * 1.1f);
    REQUIRE(std::fabs(estimate.get(stamped) - inferred) <= 0.016f * inferred);
    // A pan can hide the centre sample for several frames. Keep this shot's
    // distance while the capture is in flight, but not across a cut or a long absence.
    const float prior = estimate.get(stamped);
    for (int i = 1; i <= 5; ++i) {
        estimate.observe(1, (4 + i * 32) * ms, 0);
        stamped.qpc = (4 + (i + 4) * 32) * ms;
        REQUIRE(estimate.get(stamped) == prior);
    }
    auto another_shot = stamped;
    another_shot.shot = 2;
    REQUIRE(!estimate.get(another_shot));
    estimate.observe(1, 196 * ms, inferred);
    REQUIRE(estimate.get(stamped) > 0);
    estimate.observe(2, 160 * ms, 0);  // an older result may never invalidate a newer shot
    REQUIRE(estimate.get(stamped) > 0);
    const auto saved_pivot = g_frame.depth_pivot;
    const auto saved_stats = g_frame.protection;
    g_frame.depth_pivot = estimate;
    g_frame.protection = {};
    Prep partial;
    partial.cam = stamped;
    partial.cam.ngx = true;
    partial.cam_match = 1;
    partial.w = 2560;
    partial.h = 1600;
    WarpStatus status;
    const auto follow_subject = [&](bool visible, bool depth) {
        partial.character_mask = partial.depth_pivot = visible;
        partial.depth_source = depth ? DepthSource::dlss : DepthSource::none;
        partial.orbit = visible ? inferred : 0;
        return make_cam(partial, status);
    };
    const View pan{0.05f, 0.01f, {0.1f, 0, 0}, true};
    REQUIRE(follow_subject(true, true).character_mask);
    const auto missing = follow_subject(false, false);
    REQUIRE(missing.missing_subject_depth);
    const auto held = limit_game_view(missing, pan, false);
    REQUIRE(held.valid && !held.yaw && !held.pitch && !held.eye[0]);
    REQUIRE(!follow_subject(false, true).missing_subject_depth);
    const auto resumed = follow_subject(true, true);
    REQUIRE(resumed.character_mask && !resumed.missing_subject_depth && limit_game_view(resumed, pan, false).yaw > 0);
    const auto& stats = g_frame.protection;
    REQUIRE(stats.masked == 2 && stats.drops == 1 && stats.longest == 2 && stats.no_depth == 1);
    partial.cam.shot = 2;
    REQUIRE(!follow_subject(false, false).missing_subject_depth && stats.drops == 1);
    g_frame.depth_pivot = saved_pivot;
    g_frame.protection = saved_stats;
    for (int i = 1; i <= 10; ++i) estimate.observe(1, (196 + i * 32) * ms, 0);
    stamped.qpc = 644 * ms;
    REQUIRE(!estimate.get(stamped));
    std::puts("Foreground continuity OK: off-centre, partial support, five missed probes, lost depth, recovery, timeout and cut");
    near_plane = 0.05f;
    radius = -inferred;  // incompatible with the measured turn
    for (int i = 0; i < 4; ++i) send(80 + i, 5000 + i * 32, 0.068f * i);
    auto tracked = picture(83);
    REQUIRE(!tracked.orbit);
    tracked.orbit = inferred;
    tracked.vfov = 51.3f / 57.29578f;
    tracked.depth_pivot = tracked.character_mask = true;
    const float focal = 800.0f / std::tan(0.5f * tracked.vfov);
    float previous_px = 0, peak_drift = 0;
    for (int i = 0; i <= 8; ++i) {
        const View v = presenter_view(tracked.first_shown + 4 * ms * i, tracked);
        REQUIRE(v.valid);
        const float dx = v.yaw * focal;
        if (i) REQUIRE(dx - previous_px > 12 && dx - previous_px < 16);
        previous_px = dx;
        const auto pair = view_cameras(tracked, v);
        const auto subject = XMVector3TransformCoord(XMVectorSet(0, 0, inferred, 1), pair.target * pair.proj);
        peak_drift = std::max(peak_drift, std::fabs(XMVectorGetX(subject)) * 1280);
    }
    REQUIRE(peak_drift < 0.1f && previous_px > 110);
    auto unprotected = tracked;
    unprotected.character_mask = unprotected.depth_pivot = false;
    const auto limited_pan = presenter_view(tracked.first_shown + 32 * ms, unprotected);
    REQUIRE(limited_pan.valid && limited_pan.yaw * focal < 30);
    std::printf("Direct pan, 32 ms: %.1f px protected vs %.1f px limited, subject drift %.4f px\n",
                previous_px, limited_pan.yaw * focal, peak_drift);
    send(84, 5128, 0.136f);
    const auto at_next = presenter_view(tracked.first_shown + 32 * ms, tracked);
    const auto still_queued = presenter_view(tracked.first_shown + 38 * ms, tracked);
    REQUIRE(at_next.valid && at_next.yaw < -0.06f && still_queued.yaw == at_next.yaw);
    REQUIRE(!presenter_view(tracked.first_shown + 105 * ms, tracked).valid);
    auto reversed = picture(84);
    reversed.orbit = inferred;
    reversed.depth_pivot = reversed.character_mask = true;
    const auto turn_back = presenter_view(reversed.first_shown + 25 * ms, reversed);
    REQUIRE(turn_back.valid && turn_back.yaw < 0 && std::fabs(turn_back.yaw) < 0.018f);
    send(85, 5160, 0.346f);
    REQUIRE(presenter_view(reversed.first_shown + 10 * ms, reversed).valid);
    auto before_jump = picture(85);
    before_jump.orbit = inferred;
    before_jump.depth_pivot = before_jump.character_mask = true;
    send(86, 5192, 0.356f, 100.0f);
    REQUIRE(!presenter_view(before_jump.first_shown + 10 * ms, before_jump).valid);
    DirectTurns tiny_changes;
    tiny_changes.record(View{0, 0, {}, true}, true, 1600);
    tiny_changes.record(View{0.0001f, 0, {}, true}, false, 1600);
    REQUIRE(tiny_changes.changed == 0 && tiny_changes.active == 0 && tiny_changes.peak_px < 0.25f);
    tiny_changes.record(View{0.0004f, 0, {}, true}, false, 1600);
    REQUIRE(tiny_changes.changed == 1 && tiny_changes.active == 1 && tiny_changes.peak_px > 0.60f);
    g_pub.seq = 42;
    hide_overlay("menu");
    const uint64_t seqs[] = {40, 41, 42, 43};
    bool ready[] = {true, true, true, false};
    REQUIRE(fg::next_picture(seqs, ready, 4, g_pub.discard_through, true) == -1);
    ready[3] = true;
    REQUIRE(fg::next_picture(seqs, ready, 4, g_pub.discard_through, true) == 3);
    g_settings = Settings{};
    g_mouse_moved = g_cam_delay = 0;
    std::printf("Direct DLSS OK: %d refreshes, peak fixed-pivot error %.4f px, adjacent %.4f px at 2560x1600, input, timing, depth, cuts\n",
                samples, worst, max_step);
    return 0;
}

static int check_clean_route() {
    using namespace r2w;
    using namespace DirectX;
    g_settings = Settings{};
    constexpr float deg = 3.14159265f / 180.0f;
    CamParams c;
    c.vfov = 50.0f * deg;
    c.pitch0 = 0.3f;
    View v;
    v.yaw = 1.5f * deg;
    FixedView fixed;
    const auto route = [&](bool last = false) { return clean_route(c, v, 2160, last, fixed); };
    REQUIRE(route() == WarpRoute::clean);
    v.pitch = 1.5f * deg;
    REQUIRE(route() == WarpRoute::turn);  // combined yaw and pitch
    v.pitch = 0;
    v.yaw = kCleanTurn;
    REQUIRE(route() == WarpRoute::turn);
    v.yaw = -1.89f * deg;
    REQUIRE(route() == WarpRoute::clean);
    c.extra_yaw = -0.1f * deg;
    REQUIRE(route() == WarpRoute::turn);
    c.extra_yaw = 0;

    // Orbits really do move the eye relative to nearer scenery, even with a protected character.
    c.orbit = 3.5f;
    v = {};
    v.yaw = 0.9f * deg;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    REQUIRE(route() == WarpRoute::no_mask);
    c.character_mask = true;
    REQUIRE(route() == WarpRoute::moving);
    v = {};
    v.yaw = 0.01f * deg;
    v.pitch = -0.005f * deg;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    REQUIRE(route() == WarpRoute::clean);
    float buffer[128]{};
    build_matrix(buffer, c, v);
    REQUIRE(std::memcmp(fixed.matrix, buffer, 32 * sizeof(float)) == 0);
    const auto load = [&](int i) { return XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(fixed.cameras + 16 * i)); };
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, XMMatrixInverse(nullptr, load(0) * load(1)) * (load(2) * load(3)));
    for (int i = 0; i < 16; ++i) REQUIRE(std::fabs(m.m[i / 4][i % 4] - buffer[i]) <= 1e-4f * (1.0f + std::fabs(buffer[i])));
    c.extra_yaw = 0.5f * deg;
    REQUIRE(route() == WarpRoute::moving);
    c = {};
    v = {};
    const float unit = 2.0f * std::tan(c.vfov * 0.5f) * g_settings.near_exclude / 2160.0f;
    v.eye[0] = unit * 1.49f;
    REQUIRE(route() == WarpRoute::clean);
    c.orbit = 0.001f;  // small positive first-person pivot estimate
    REQUIRE(route() == WarpRoute::clean);
    c.orbit = kThirdPersonPivot;
    REQUIRE(route() == WarpRoute::no_mask);
    c.orbit = 0.0f;
    v.eye[0] = -unit * 1.75f;
    REQUIRE(route() == WarpRoute::moving && route(true) == WarpRoute::clean);
    v.eye[0] = unit * 2.01f;
    REQUIRE(route(true) == WarpRoute::moving);
    v.eye[0] = NAN;
    REQUIRE(route() == WarpRoute::invalid);
    v = {};
    c.aspect = 0;
    REQUIRE(route() == WarpRoute::invalid);
    c.aspect = INFINITY;
    REQUIRE(route() == WarpRoute::invalid);
    c = {};
    c.vfov = NAN;
    REQUIRE(route() == WarpRoute::invalid);
    write_matrix_view(buffer, c, v);
    for (int i = 0; i < 32; ++i) REQUIRE(buffer[i] == ((i % 16) % 5 == 0 ? 1.0f : 0.0f));

    c = {};
    c.ref_qpc = 1000;
    c.base.ok = true;
    c.base.t = 2000;
    int samples = 0;
    const int64_t now = qpc_now();
    const int64_t ms = qpc_freq() / 1000;
    REQUIRE(!presenter_aim_stable(now, now) && !presenter_aim_stable(now - ms, now));
    g_pres_gpu_wait_hi = 2.5f;
    REQUIRE(presenter_aim_stable(now + 3 * ms, now) && !presenter_aim_stable(now + 2 * ms, now));
    g_settings.latency_reduction = 1.0f;
    REQUIRE(!presenter_aim_stable(now + 3 * ms, now));
    g_pres_gpu_wait_hi = 0.0f;
    g_settings.latency_reduction = 0.0f;
    const auto select = [&](bool eligible) {
        return select_route(c, 2160, 0, now, eligible, [&] { ++samples; return v; });
    };
    v.valid = true;
    REQUIRE(select(false) == WarpRoute::live && samples == 0);
    REQUIRE(select(true) == WarpRoute::live && samples == 1);
    v.sampled = true;
    REQUIRE(select(true) == WarpRoute::clean && samples == 2);
    c.direct = c.depth = true;
    REQUIRE(select(true) == WarpRoute::stable_depth && samples == 2);
    c.direct = false;
    c.grouped = true;
    c.orbit = 8.8f;
    REQUIRE(select(true) == WarpRoute::stable_depth && samples == 2);
    g_settings.clean_warp = 2;
    v.sampled = false;
    REQUIRE(select(false) == WarpRoute::clean && samples == 3);
    v.valid = false;
    REQUIRE(select(true) == WarpRoute::invalid && samples == 4);
    g_lw.fixed_failed = true;
    REQUIRE(select(true) == WarpRoute::unsupported && samples == 4);
    g_settings.clean_warp = 0;
    REQUIRE(select(true) == WarpRoute::off && samples == 4);
    release_latewarp(false);
    REQUIRE(!g_lw.fixed_failed);
    g_settings = Settings{};

    RouteHistory history;
    REQUIRE(!history.begin(1, 0, now));
    history.submitted(WarpRoute::clean, 0, now);
    REQUIRE(history.begin(1, 1, now + 1));
    REQUIRE(!history.begin(2, 1, now + 2));  // setting changed
    history.submitted(WarpRoute::clean, 1, now + 2);
    REQUIRE(!history.begin(2, 3, now + 3));  // skipped a frame
    history.submitted(WarpRoute::clean, 3, now + 3);
    REQUIRE(!history.begin(2, 4, now + qpc_freq()));  // long pause
    for (int i = 0; i <= 100; ++i) {
        const int64_t tick = now + qpc_freq() + i * qpc_freq() / 100;
        history.begin(2, 4 + i, tick);
        history.submitted(i % 2 ? WarpRoute::moving : WarpRoute::clean, 4 + i, tick);
    }
    REQUIRE(std::fabs(g_route_share[0].load() - 51.0f / 101.0f) < 1e-6f);
    reset_routes();
    REQUIRE(g_route_share[0] < 0);

    struct Params {
        void* values[5] = {};
        void Set(const char* name, void* p) {
            const char* keys[] = {"Latewarp.MatrixBuffer", "Latewarp.WorldToViewMatrix", "Latewarp.ViewToClipMatrix",
                                  "Latewarp.PrevRenderedWorldToViewMatrix", "Latewarp.PrevRenderedViewToClipMatrix"};
            for (int i = 0; i < 5; ++i)
                if (!std::strcmp(name, keys[i])) values[i] = p;
        }
    } params;
    auto* resource = reinterpret_cast<ID3D12Resource*>(&params);
    for (int i = 0; i < 12; ++i) {
        const bool use_fixed = (i % 3) == 0;
        bind_camera(&params, resource, use_fixed ? fixed.cameras : nullptr);
        REQUIRE(params.values[0] == (use_fixed ? nullptr : resource));
        for (int j = 0; j < 4; ++j) REQUIRE(params.values[j + 1] == (use_fixed ? fixed.cameras + 16 * j : nullptr));
    }
    std::puts("Clean warp OK: rotation, orbit, parallax, invalid poses, history, fallback and camera binding");
    return 0;
}

// Exercise the final blit. Red marks the uncovered border, green the valid scene, blue the HUD and
// magenta the protected foreground. Neither protected colour may appear in reflected scenery.
static int check_edges(ID3D12CommandQueue* queue) {
    using namespace r2w;
    using namespace DirectX;
    constexpr UINT w = 128, h = 64, pixels = w * h, stride = pixels * 4;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto src = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    REQUIRE(ensure_blit_pso(format));
    auto image = make_texture(w, h, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt, L"Edge test output");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Edge test upload");
    auto readback = make_buffer(stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Edge test readback");
    REQUIRE(image && upload && readback);
    ComPtr<ID3D12Resource> textures[3];
    for (UINT i = 0; i < 3; ++i) {
        textures[i] = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Edge test input");
        REQUIRE(textures[i]);
        write_srv(kBlitSrv + i, textures[i].Get(), format);
    }
    const auto rtv = rtv_at(0);
    g_dev.dev->CreateRenderTargetView(image.Get(), nullptr, rtv);
    Slot& slot = g_dev.slots[0];
    CamParams cam;
    cam.aspect = float(w) / h;
    constexpr uint32_t red = 0xff0000ff, green = 0xff00ff00, blue = 0xffff0000, magenta = 0xffff00ff;
    const auto original = [=](UINT i, bool hole) {
        const UINT x = i % w, y = i / w;
        if ((x == 2 || x == w - 3 || x == 11) && y % 4 == 1) return blue;
        if ((y == 2 || y == h - 3 || y == 9) && x % 4 == 2) return magenta;
        return hole ? red : green;
    };
    unsigned tested = 0;
    for (const auto& turn : {View{}, View{0.01f, 0}, View{0.09f, 0}, View{-0.09f, 0}, View{0, 0.1f}, View{0, -0.1f},
                             View{-0.09f, 0.1f}, View{0.09f, -0.1f}, View{0.28f, 0.15f}, View{-0.33f, -0.22f}}) {
        const Cameras k = view_cameras(cam, turn);
        const XMMATRIX m = XMMatrixInverse(nullptr, k.target * k.proj) * (k.rendered * k.proj);
        write_matrix_view(slot.matrix_ptr, cam, turn);
        uint32_t expected[pixels];
        void* mapped = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
        auto* data = static_cast<uint32_t*>(mapped);
        for (UINT i = 0; i < pixels; ++i) {
            const float x = (float(i % w) + 0.5f) * 2 / w - 1, y = 1 - (float(i / w) + 0.5f) * 2 / h;
            XMFLOAT4 v;
            XMStoreFloat4(&v, XMVector4Transform(XMVectorSet(x, y, 0.99999f, 1), m));
            const bool hole = std::max(std::fabs(v.x), std::fabs(v.y)) > v.w;
            data[i] = expected[i] = original(i, hole);
            // Interior content must never be reflected into an exposed edge.
            if (data[i] == green && std::fabs(v.x) < 0.74f * v.w && std::fabs(v.y) < 0.66f * v.w)
                data[i] = expected[i] = 0xff00ffff;
            data[i + pixels] = data[i] == blue ? 0x80000000 : 0;
            data[i + 2 * pixels] = data[i] == magenta ? 255 : 0;
        }
        upload->Unmap(0, nullptr);
        for (float strength : {0.0f, 1.0f, 2.0f}) {
            g_settings.edge_blur = strength;
            REQUIRE(SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)));
            auto* list = slot.list.Get();
            D3D12_TEXTURE_COPY_LOCATION tex{}, buf{};
            tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            buf.PlacedFootprint.Footprint = {format, w, h, 1, w * 4};
            buf.pResource = upload.Get();
            for (UINT i = 0; i < 3; ++i) {
                tex.pResource = textures[i].Get();
                buf.PlacedFootprint.Offset = i * stride;
                list->CopyTextureRegion(&tex, 0, 0, 0, &buf, nullptr);
                barrier(list, tex.pResource, dest, srv);
            }
            ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
            list->SetPipelineState(g_dev.pso_blit.Get());
            list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sc);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            set_blit_params(list, 0, 0, w, h, slot.matrix.Get(), gpu_at(kBlitSrv));
            list->DrawInstanced(3, 1, 0, 0);
            for (auto& t : textures) barrier(list, t.Get(), srv, dest);
            barrier(list, image.Get(), rt, src);
            tex.pResource = image.Get();
            buf.pResource = readback.Get();
            buf.PlacedFootprint.Offset = 0;
            list->CopyTextureRegion(&buf, 0, 0, 0, &tex, nullptr);
            barrier(list, image.Get(), src, rt);
            REQUIRE(SUCCEEDED(list->Close()));
            ID3D12CommandList* lists[] = {slot.exec};
            queue->ExecuteCommandLists(1, lists);
            slot.fence_value = ++g_dev.fence_next;
            REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), slot.fence_value)));
            wait_idle();
            REQUIRE(g_dev.fence->GetCompletedValue() == slot.fence_value);
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
            const auto* got = static_cast<const uint32_t*>(mapped);
            unsigned holes = 0, left = 0, changed = 0;
            for (UINT i = 0; i < pixels; ++i) {
                if (expected[i] == red && strength > 0) {
                    ++holes;
                    if (got[i] != green && left < 12) std::printf("unfilled %u,%u got %08x\n", i % w, i / w, got[i]);
                    left += got[i] != green;
                } else {
                    changed += got[i] != expected[i];
                }
            }
            readback->Unmap(0, nullptr);
            if (left || changed) std::printf("Edge test (%g,%g) strength %g, %u/%u unfilled, %u changed\n",
                                             turn.yaw, turn.pitch, strength, left, holes, changed);
            REQUIRE(!changed && !left);
            tested += holes;
        }
    }
    REQUIRE(tested > 1000);
    g_settings.edge_blur = 1.0f;
    std::printf("Mirrored edges OK: %u pixels, yaw, pitch, corners, HUD, character, disabled and static\n", tested);
    return 0;
}

// A one-pixel stroke, its AA edge, a dim translucent bar, a coloured icon
// and empty pixels. Compare both zero warp and a changed background in 10-bit SDR.
static int check_ue4_hud(ID3D12CommandQueue* queue) {
    using namespace r2w;
    constexpr UINT w = 128, h = 32, pixels = w * h, stride = 4 * pixels;
    constexpr auto format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST, rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    REQUIRE(ensure_frame(w, h, format) && ensure_inband_textures() && ensure_blit_pso(format));
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"UI test picture");
    auto warped = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"UI test scene");
    auto image = make_texture(w, h, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt, L"UI test result");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"UI test upload");
    auto readback = make_buffer(stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"UI test readback");
    REQUIRE(back && warped && image && upload && readback);
    const auto rtv = rtv_at(0);
    g_dev.dev->CreateRenderTargetView(image.Get(), nullptr, rtv);
    g_settings = Settings{};
    g_fg = {};
    g_capture.sdr = true;
    g_settings.use_depth = false;
    const auto pack = [](UINT r, UINT g, UINT b) { return r | (g << 10) | (b << 20) | 0xc0000000u; };
    const auto draw = [&](UINT x, UINT y, UINT bg) {
        if (y < 8 || y >= 24) return bg;
        if (x == 72) return pack(1023, 1023, 1023);
        if (x == 88) return pack(1023, 256, 0);
        // The gradient and the glyph are separate to exercise both endpoints.
        const float a = x == 73 ? 0.5f : x >= 8 && x < 64 ? float(x) / 80.0f : 0.0f;
        const auto mix = [&](UINT v) { return UINT((v & 1023u) * (1 - a) + (x == 73 ? 1023 * a : 0) + 0.5f); };
        return pack(mix(bg), mix(bg >> 10), mix(bg >> 20));
    };
    int worst = 0;
    for (int radius : {0, 1, 4}) for (bool moving : {false, true}) {
        g_settings.hud_dilate = radius;
        void* mapped = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
        auto* data = static_cast<uint32_t*>(mapped);
        uint32_t expected[pixels];
        for (UINT i = 0; i < pixels; ++i) {
            const UINT x = i % w, y = i / w;
            const UINT bg = pack(100 + x, 622 + y, 420 + x);
            const UINT next = moving ? pack(721 + y, 178 + x, 610 - y) : bg;
            data[i] = draw(x, y, bg);
            data[i + pixels] = bg;
            data[i + 2 * pixels] = next;
            expected[i] = draw(x, y, next);
        }
        upload->Unmap(0, nullptr);
        Prep p;
        p.bb = back.Get();
        p.w = w;
        p.h = h;
        p.frame = 90000 + radius * 2 + int(moving);
        WarpStatus st;
        REQUIRE(begin_frame(p, st));
        p.cam.ue4 = p.cam.ngx = true;
        p.cam.qpc = qpc_now();
        p.cam.present = p.frame;
        p.hudless = g_frame.hud[0].Get();
        p.hud_source = HudSource::pattern_final;
        auto* list = p.L;
        D3D12_TEXTURE_COPY_LOCATION tex{}, buf{};
        buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buf.PlacedFootprint.Footprint = {format, w, h, 1, w * 4};
        buf.pResource = upload.Get();
        const auto fill = [&](ID3D12Resource* r, UINT offset, D3D12_RESOURCE_STATES state) {
            tex.pResource = r;
            buf.PlacedFootprint.Offset = offset;
            list->CopyTextureRegion(&tex, 0, 0, 0, &buf, nullptr);
            barrier(list, r, dest, state);
        };
        fill(p.bb, 0, D3D12_RESOURCE_STATE_PRESENT);
        barrier(list, p.hudless, kNpsr, dest);
        fill(p.hudless, stride, kNpsr);
        fill(warped.Get(), 2 * stride, srv);
        record_common(p, g_frame.ui.Get(), g_frame.mask.Get(), g_frame.depth.Get(), dest);
        const auto c = make_cam(p, st);
        REQUIRE(c.blend_ui && p.hud_used && p.slot->stats_pending);
        write_matrix_view(p.slot->matrix_ptr, c, View{});
        const UINT table = p.base + kBlitSrv;
        write_srv(table, warped.Get(), format);
        write_srv(table + 1, g_frame.ui.Get(), kWarpFormat);
        write_srv(table + 2, nullptr, kMaskFormat);
        list->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        list->SetPipelineState(g_dev.pso_blit.Get());
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        set_blit_params(list, 0, 0, w, h, p.slot->matrix.Get(), gpu_at(table), true, 0, false, false, c.blend_ui);
        list->DrawInstanced(3, 1, 0, 0);
        barrier(list, warped.Get(), srv, dest);
        barrier(list, image.Get(), rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
        tex.pResource = image.Get();
        buf.pResource = readback.Get();
        buf.PlacedFootprint.Offset = 0;
        list->CopyTextureRegion(&buf, 0, 0, 0, &tex, nullptr);
        barrier(list, image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, rt);
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* work[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, work);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
        const auto* got = static_cast<const uint32_t*>(mapped);
        for (UINT i = 0; i < pixels; ++i) for (int shift : {0, 10, 20}) {
            const int error = int((got[i] >> shift) & 1023) - int((expected[i] >> shift) & 1023);
            worst = std::max(worst, std::abs(error));
        }
        readback->Unmap(0, nullptr);
        p.slot->stats_pending = false;
    }
    g_capture.sdr = false;
    g_settings = Settings{};
    std::printf("UE4 HUD layer: stationary and moving scenes, shadow, text, icon, 0/1/4 px border, max error %d/1023\n", worst);
    REQUIRE(worst <= 2);
    return 0;
}

// Functions for the far hook check, in a code section of their own (the rest of its page stays unused).
// push rbp; push rbx; push rsi; push rdi; lea rax, [rcx + rdx]; pop rdi; pop rsi; pop rbx; pop rbp; ret
#pragma section(".r2wfar", read, execute)
__declspec(allocate(".r2wfar")) static const unsigned char kAdd[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x48, 0x8D, 0x04, 0x11,
                                                                    0x5F, 0x5E, 0x5B, 0x5D, 0xC3};
// mov rax, [rip]; ret: an instruction that reads relative to where it is cannot be moved.
__declspec(allocate(".r2wfar")) static const unsigned char kRelative[] = {0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3};

using AddFn = int64_t (*)(int64_t, int64_t);
static void* g_add_next = nullptr;
static int g_add_calls = 0;
static int64_t add_detour(int64_t a, int64_t b) {
    ++g_add_calls;
    return reinterpret_cast<AddFn>(g_add_next)(a, b) * 10;
}

// The code as it is now (the compiler would otherwise read the constants it was compiled with).
static bool code_is(const unsigned char* code, const unsigned char* expected, size_t n) {
    const volatile unsigned char* p = code;
    for (size_t i = 0; i < n; ++i)
        if (p[i] != expected[i]) return false;
    return true;
}

// Where the 32-bit jump at the start of a hooked function goes.
static uintptr_t jump_target(const unsigned char* code) {
    const volatile unsigned char* p = code;
    if (p[0] != 0xE9) return 0;
    uint32_t rel = 0;
    for (int i = 0; i < 4; ++i) rel |= uint32_t(p[1 + i]) << (8 * i);
    return reinterpret_cast<uintptr_t>(code) + 5 + int64_t(int32_t(rel));
}

static HMODULE module_at(uintptr_t p) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(p), &m);
    return m;
}

// Reserves all free memory within `reach` of `p`, as in a process whose modules leave none.
static std::vector<void*> fill_free_memory(uintptr_t p, uintptr_t reach) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t grain = si.dwAllocationGranularity, lo = p - reach, hi = p + reach;
    std::vector<void*> blocks;
    for (uintptr_t a = lo; a < hi;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), end = base + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t first = (std::max(base, lo) + grain - 1) / grain * grain, last = std::min(end, hi);
            if (last > first)
                if (void* b = VirtualAlloc(reinterpret_cast<void*>(first), last - first, MEM_RESERVE, PAGE_NOACCESS)) blocks.push_back(b);
        }
        if (end <= a) break;
        a = end;
    }
    return blocks;
}

static void release(std::vector<void*>& blocks) {
    for (void* b : blocks) VirtualFree(b, 0, MEM_RELEASE);
    blocks.clear();
}

// MinHook while there is free memory near a function; a far hook (relay in memory 1 to 2 GB away, or in the unused
// end of the module's code) when there is none; nothing for a function that starts with a relative address.
static int check_far_hooks() {
    using namespace r2w;
    const auto add = reinterpret_cast<AddFn>(const_cast<unsigned char*>(kAdd));
    void* target = const_cast<unsigned char*>(kAdd);
    void* detour = reinterpret_cast<void*>(&add_detour);
    const uintptr_t t = reinterpret_cast<uintptr_t>(target);
    const HMODULE exe = GetModuleHandleW(nullptr);
    static const unsigned char add_start[5] = {0x40, 0x55, 0x53, 0x56, 0x57}, relative_start[5] = {0x48, 0x8B, 0x05, 0x00, 0x00};
    REQUIRE(add(2, 3) == 5);

    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    REQUIRE(add(2, 3) == 50 && g_add_calls == 1);
    hooks::shutdown();
    REQUIRE(add(2, 3) == 5 && code_is(kAdd, add_start, 5));

    std::vector<void*> blocks = fill_free_memory(t, 0x80100000);
    REQUIRE(!blocks.empty());
    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    const uintptr_t cave = jump_target(kAdd);
    REQUIRE(cave && module_at(cave) == exe);
    REQUIRE(add(4, 5) == 90 && g_add_calls == 2);
    void* relative_next = nullptr;
    REQUIRE(!hooks::hook_function(const_cast<unsigned char*>(kRelative), detour, &relative_next, "relative test function"));
    REQUIRE(!relative_next && code_is(kRelative, relative_start, 5));
    hooks::shutdown();
    REQUIRE(add(4, 5) == 9 && code_is(kAdd, add_start, 5));
    release(blocks);

    blocks = fill_free_memory(t, 0x40100000);
    REQUIRE(!blocks.empty());
    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    const uintptr_t fresh = jump_target(kAdd);
    const uint64_t distance = fresh > t ? fresh - t : t - fresh;
    REQUIRE(fresh && !module_at(fresh) && distance > 0x40000000ull && distance < 0x80000000ull);
    REQUIRE(add(6, 7) == 130 && g_add_calls == 3);
    hooks::shutdown();
    REQUIRE(add(6, 7) == 13 && code_is(kAdd, add_start, 5));
    release(blocks);
    std::printf("Far hooks OK: MinHook nearby, relay in unused code bytes (+0x%llX), relay in memory %llu MB away, refused relative start\n",
                static_cast<unsigned long long>(cave - reinterpret_cast<uintptr_t>(exe)), static_cast<unsigned long long>(distance >> 20));
    return 0;
}

// An overlay's hook on kernel32's CreateProcessW, as the Steam overlay installs one to load itself into child processes.
static void* g_create_next = nullptr;
static int g_create_calls = 0;
static BOOL WINAPI create_detour(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inherit,
                                 DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    ++g_create_calls;
    return reinterpret_cast<decltype(&CreateProcessW)>(g_create_next)(app, cmd, pa, ta, inherit, flags, env, dir, si, pi);
}

// Runs cmd.exe /c exit 7 and returns its exit code (-1: it did not start or finish).
static int run_exit_7(bool through_launch_process) {
    wchar_t system[MAX_PATH];
    const UINT n = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH) return -1;
    const std::wstring folder = std::wstring(system) + L"\\", exe = folder + L"cmd.exe";
    std::wstring cmd = L"\"" + exe + L"\" /c exit 7";
    PROCESS_INFORMATION pi{};
    if (through_launch_process) {
        if (r2w::launch_process(exe, cmd, folder, pi) != ERROR_SUCCESS) return -1;
    } else {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.c_str(), &si, &pi))
            return -1;
    }
    DWORD code = DWORD(-1);
    if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0 || !GetExitCodeProcess(pi.hProcess, &code)) code = DWORD(-1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

// The mouse helper starts through KernelBase, past a hook on kernel32's CreateProcessW, and that hook is named.
static int check_helper_launch() {
    using namespace r2w;
    auto* kernel32_create = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateProcessW"));
    auto* kernelbase_create = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CreateProcessW"));
    REQUIRE(kernel32_create && kernelbase_create);
    const std::string before = hook_owner(kernel32_create);
    REQUIRE(before.empty() || _stricmp(before.c_str(), "KernelBase.dll") == 0);  // an import thunk on some builds
    REQUIRE(hook_owner(kernelbase_create).empty());
    REQUIRE(run_exit_7(true) == 7);

    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(kernel32_create, reinterpret_cast<void*>(&create_detour), &g_create_next, "kernel32 CreateProcessW"));
    REQUIRE(run_exit_7(false) == 7 && g_create_calls == 1);  // the hook sees ordinary launches
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
    REQUIRE(n && n < MAX_PATH);
    const std::wstring path(self, n);
    const std::string owner = hook_owner(kernel32_create), name = utf8(path.substr(path_folder(path).size()));
    REQUIRE(_stricmp(owner.c_str(), name.c_str()) == 0);  // through MinHook's relay to the detour in this program
    REQUIRE(hook_owner(kernelbase_create).empty());
    REQUIRE(run_exit_7(true) == 7 && g_create_calls == 1);  // but not the helper's
    hooks::shutdown();
    REQUIRE(hook_owner(kernel32_create) == before);
    REQUIRE(run_exit_7(false) == 7 && g_create_calls == 1);
    std::printf("Helper launch OK: past a hook on kernel32's CreateProcessW (named %s), exit codes, unhooked again\n", owner.c_str());
    return 0;
}

// Without a mod loader rewriting the listed paths, the folder of a module's mapped file (a device path turned back
// into a drive path) is the one the Windows loader lists.
static int check_module_folders() {
    using namespace r2w;
    const auto same = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_EQUAL;
    };
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    REQUIRE(kernel);
    const std::wstring exe = module_folder(nullptr), system = module_folder(kernel);
    REQUIRE(exe.size() > 3 && exe[1] == L':' && exe.back() == L'\\');
    REQUIRE(same(exe, listed_module_folder(nullptr)));
    REQUIRE(same(system, listed_module_folder(kernel)));
    REQUIRE(path_folder(L"C:\\a\\b.dll") == L"C:\\a\\" && path_folder(L"b.dll").empty());
    REQUIRE(utf8(L"\u9b3c\u6b66\u8005") == "\xe9\xac\xbc\xe6\xad\xa6\xe8\x80\x85");
    std::printf("Module folders OK: %s, %s\n", utf8(exe).c_str(), utf8(system).c_str());
    return 0;
}

// A game can supply only a transient HUD-less colour, with no UI alpha.
// The source is overwritten immediately and a newer frame can be tagged before
// the matching Present. Only the rendered pictures may establish a difference mask.
static int check_transient_hud(ID3D12CommandQueue* queue, bool paired = false) {
    using namespace r2w;
    constexpr UINT w = 32, h = 16, pitch = 256, stride = pitch * (h + 2);
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto tagged = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | copy;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets() && ensure_inband_textures());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test FG picture");
    auto source = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test transient scene");
    auto padded = make_texture(w + 8, h + 2, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test scene with padding");
    auto upload = make_buffer(6 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Test HUD input");
    auto readback = make_buffer(2 * stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Test HUD readback");
    REQUIRE(back && source && padded && upload && readback);
    g_settings = Settings{};
    g_settings.hud_dilate = 0;
    g_fg = {};
    g_fg.on = g_fg.by_index = true;
    // At startup the game can already supply temporary scene tags before
    // the first FG evaluation tells us to keep a copy. Only bridge that gap.
    {
        Prep p{};
        CamParams cam{};
        cam.grouped = true;
        g_frame.color_time = 0;
        g_fg.started = qpc_now();
        hooks::g_info.sl_hudless_qpc = 0;
        REQUIRE(!protect_unmasked_picture(p, cam));
        hooks::g_info.sl_hudless_qpc = g_fg.started;
        REQUIRE(protect_unmasked_picture(p, cam));
        g_settings.hud_streamline = false;
        REQUIRE(!protect_unmasked_picture(p, cam));
        g_settings.hud_streamline = true;
        g_fg.started -= qpc_freq();
        REQUIRE(!protect_unmasked_picture(p, cam));
        hooks::g_info.sl_hudless_qpc = 0;
        g_frame.color_time = qpc_now();
        REQUIRE(protect_unmasked_picture(p, cam));
        g_frame.color_time -= qpc_freq();
        REQUIRE(!protect_unmasked_picture(p, cam));
    }
    const auto covered = [paired](UINT x, UINT y, UINT group) {
        return (x < 5 && y >= 11) || (x >= 9 && x <= 22 && y == 13) ||
               (x < 8 && y == 3 + (paired && group >= 3 && group < 5 ? 2 : 0));
    };
    // Warm up, exercise both modes for a full group each, then a dropped
    // original and a long group whose sixth picture is still interpolated.
    constexpr uint32_t first = 8000;
    constexpr UINT sizes[] = {1, 6, 6, 6, 5, 6, 7, 6, 6, 6, 6, 1};
    TagEntry late_draw;
    int late_slot = -1;
    const auto scene = [first](UINT frame) { return 0xff001000u + (frame - first + 1) * 0x1000u; };
    UINT group = 0, pos = 0;
    for (UINT i = 0; group < std::size(sizes); ++i) {
        const bool seed = group == 0, own = group == 3 || group == 4 || group == 7 || (paired && group >= 5 && group <= 9);
        const bool regular = group == std::size(sizes) - 1;
        const bool to_regular = group == std::size(sizes) - 2 && pos == 5;
        const bool crop = group == 2 || group == 3;
        const bool visible = group < 8 || (!paired && group == 8 && pos < 5) || group >= 10;
        const uint32_t index = first - 1 + group;
        const bool last = pos + 1 == sizes[group];
        g_overlay_mode = own;
        g_settings.present_mode = own ? 1 : 0;
        g_presents = i + 2;
        if (regular) {
            REQUIRE(g_fg.tag_copied == 10 && g_fg.differences == (paired ? 11 : 9) && g_fg.masks == 0);
            REQUIRE(g_fg.draws == (paired ? 10 : 0) && g_fg.rejected == (paired ? 3 : 1));
            REQUIRE(g_fg.rejected_draws == (paired ? 2 : 0));
            track_fg();
            REQUIRE(!g_fg.on && !g_frame.last_ui_ok && !g_frame.previous_ok && !g_frame.color_ok);
            for (const auto& e : g_tags_hudless.e) REQUIRE(!e.snapshot);
            for (const auto& e : g_tags_draw.e) REQUIRE(!e.snapshot);
        } else {
            g_fg.index = index;
            g_fg.cadence.next(index);
            if (group == 1) g_fg.cadence.size = g_fg.cadence.estimate = 6;  // already learned from the markers
            REQUIRE(g_fg.cadence.place == pos && (seed || g_fg.cadence.size == 6));
            hooks::g_info.fg_qpc = qpc_now();
        }
        if (paired && group == 6) {
            // The exact draw arrives after the estimate on picture six. It must
            // replace the estimate without erasing the adjacent valid fallback.
            if (!pos) {
                for (int k = kTagRing; k < kTagRing + kSlots; ++k) {
                    auto& e = g_tags_draw.e[k];
                    if (e.res && e.index == index && (!late_draw.res || e.qpc > late_draw.qpc)) {
                        late_draw = e;
                        late_slot = k;
                    }
                }
                REQUIRE(late_slot >= 0);
                g_tags_draw.e[late_slot] = {};
            } else if (last) {
                REQUIRE(g_frame.previous_ok && !g_frame.draw_ui && g_frame.mask_index == index);
                g_tags_draw.e[late_slot] = std::move(late_draw);
            }
        }
        if (group == 10 && !pos) {
            // A token can be reused on resume. Never trust cached pixels for
            // that token after a long interruption, even with fresh markers.
            g_frame.color_index = g_frame.mask_index = index;
            g_frame.color_time -= qpc_freq();
            g_frame.mask_time -= qpc_freq();
        }
        const uint32_t rendered = scene(index);
        // Every displayed picture can be different from the tagged scene, even
        // where the marker cadence says "original". Only the UI survives.
        const uint32_t bg = regular || (!paired && last && sizes[group] >= 6) ? rendered : 0xff300000u + pos * 0x100000u;
        const uint32_t text = 0xff000080u + (i * 13 % 128);
        void* ptr = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
        auto* pixels = static_cast<uint32_t*>(ptr);
        std::fill_n(pixels, 6 * stride / 4, 0xfff0f0f0u);
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
            const UINT k = y * pitch / 4 + x;
            const UINT offset = crop ? pitch / 4 + 4 : 0;
            pixels[k] = visible && covered(x, y, group) ? text : bg;
            pixels[stride / 4 + offset + k] = scene(index + 1);
            pixels[2 * stride / 4 + offset + k] = scene(index + 2);
            for (UINT ahead = 1; ahead <= 2; ++ahead) {
                const UINT next = group + ahead;
                const bool ui = (next < 8 || next >= 10) && covered(x, y, next);
                // Two consecutive mismatches: use the last good coverage once,
                // then protect the whole current picture. A valid empty mask clears both.
                pixels[(3 + ahead) * stride / 4 + k] = (next == 6 || next == 7) ? 0xffbbaaccu :
                                                      ui ? 0xff0000ffu : scene(index + ahead);
            }
        }
        upload->Unmap(0, nullptr);
        Prep p{};
        p.frame = g_presents.load();
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st{};
        REQUIRE(begin_frame(p, st));
        auto* list = p.L;
        const auto fill = [&](ID3D12Resource* tex, UINT slot) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = slot * stride;
            const auto d = tex->GetDesc();
            from.PlacedFootprint.Footprint = {format, UINT(d.Width), d.Height, 1, pitch};
            to.pResource = tex;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        };
        if (last && !regular) {
            auto* src = crop ? padded.Get() : source.Get();
            if (to_regular) {
                hooks::g_info.fg_qpc = 0;
                ++g_presents;
            }
            for (UINT ahead = 1; ahead <= (to_regular ? 1u : 2u); ++ahead) {
                fill(src, ahead);
                barrier(list, src, dest, tagged);
                SlTag t{};
                t.type = 2;
                t.has_index = !to_regular;
                t.index = index + ahead;
                t.list = list;
                t.resource = src;
                t.extent[0] = crop ? 1 : 0;
                t.extent[1] = crop ? 4 : 0;
                t.extent[2] = w;
                t.extent[3] = h;
                t.state = tagged;
                g_warp.on_sl_tag(t);
                barrier(list, src, tagged, dest);
                if (paired && !to_regular) {
                    REQUIRE(t_hud_draw.tagged && t_hud_draw.index == t.index);
                    auto* finished = source.Get();
                    fill(finished, 3 + ahead);
                    const uint64_t target = reinterpret_cast<uint64_t>(finished);
                    t_hud_draw.copy(list, target);
                    t_hud_draw.begin(&t, target);
                    t_hud_draw.draw(list, target, true);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.begin(list, target);
                    t_hud_draw.draw(&t, target, true);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.draw(list, target, true);
                    t_hud_draw.draw(list, target, false);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.copy(list, target);
                    t_hud_draw.begin(list, target);
                    t_hud_draw.draw(list, target, true);
                    REQUIRE(t_hud_draw.finished(list, target) && !t_hud_draw.finished(&t, target));
                    barrier(list, finished, dest, D3D12_RESOURCE_STATE_COMMON);
                    const int64_t scene_tag = t_hud_draw.tagged;
                    if (!g_warp.capture_hud_draw(list, finished, D3D12_RESOURCE_STATE_COMMON)) {
                        std::fprintf(stderr, "Missing draw for frame %u during group %u, fence %llu\n", t.index, group, g_dev.fence_next);
                        for (const auto& e : g_tags_draw.e)
                            if (e.res) std::fprintf(stderr, "  stored frame %u reserved through %llu\n", e.index, e.read_until);
                        REQUIRE(false);
                    }
                    REQUIRE(!t_hud_draw.tagged);
                    TagEntry mismatch{};
                    Prep other{};
                    other.present_index = t.index;
                    REQUIRE(pick_fg_tag(g_tags_draw, other, 0, mismatch, scene_tag - 1) != FgTag::found && !mismatch.res);
                    for (const auto& e : g_tags_draw.e)
                        if (e.scene_tag == scene_tag) REQUIRE(!e.read_until);
                    barrier(list, finished, D3D12_RESOURCE_STATE_COMMON, dest);
                    fill(finished, 3);
                }
            }
            fill(src, 3);
        }
        if (regular) {
            REQUIRE(p.hud_source == HudSource::streamline && p.hudless && !p.sl_res);
        } else if (!seed) {
            REQUIRE(p.hud_match == 2 && p.hudless && p.sl_index == index);
            REQUIRE((p.sl_res != nullptr) == (pos == 0) && p.sl_res.Get() != source.Get() && p.sl_res.Get() != padded.Get());
        }
        auto& f = g_frame;
        auto& set = f.sets[0];
        auto* color = own ? set.color.Get() : f.gen.Get();
        auto* ui = own ? set.ui.Get() : f.ui.Get();
        fill(back.Get(), 0);
        barrier(list, back.Get(), dest, D3D12_RESOURCE_STATE_PRESENT);
        record_common(p, ui, own ? set.mask.Get() : f.mask.Get(), own ? set.depth.Get() : f.depth.Get(), dest);
        const bool late = paired && group == 6;
        const bool measured = regular || (!seed && (late ? pos >= 5 : pos == (paired ? 0 : 5)));
        const bool protected_ui = (paired ? !seed : (group >= 2 && group < 10)) || measured;
        REQUIRE((p.hud_draw != nullptr) == (paired && !regular && !seed && (late ? last : !pos)));
        if (late && last) REQUIRE(f.draw_ui && f.previous_ok && f.previous_index == index - 1);
        if (!regular) {
            CamParams c{};
            c.grouped = true;
            c.first_shown = qpc_now();
            c.extra_yaw = 0.1f;
            c.refresh.grouped = true;
            const bool expect_guard = !protected_ui && !seed;
            REQUIRE(protect_unmasked_picture(p, c) == expect_guard);
            if (expect_guard) {
                REQUIRE(!c.extra_yaw && !c.refresh.grouped);
                for (int j = 0; j < 6; ++j) {
                    const auto v = presenter_view(c.first_shown + j * qpc_freq() / 240, c);
                    REQUIRE(!v.valid && !v.yaw && !v.pitch && !v.eye[0] && !v.eye[1] && !v.eye[2]);
                }
                g_settings.hud_enable = false;
                REQUIRE(!protect_unmasked_picture(p, c));
                g_settings.hud_enable = true;
            }
        }
        if (p.hud_used != protected_ui) std::fprintf(stderr, "HUD mismatch in group %u at picture %u\n", group, pos + 1);
        REQUIRE(p.hud_measured == measured && p.hud_used == protected_ui);
        // The panel reports the source of the mask in use, including the brief
        // estimate before a late pair arrives and the return to ordinary frames.
        make_cam(p, st);
        REQUIRE(!st.fg_native_ui);
        REQUIRE(st.fg_paired_ui == (paired && !seed && !regular && !(late && pos == 5)));
        REQUIRE(st.fg_reused_ui == (protected_ui && !regular && (!paired || late) && pos < 5));
        if (protected_ui) {
            if (regular) color = p.hudless;
            else REQUIRE(record_compose(p, color, ui, kNpsr));
            const auto read = [&](ID3D12Resource* tex, D3D12_RESOURCE_STATES state, UINT offset) {
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = tex;
                to.pResource = readback.Get();
                to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                to.PlacedFootprint.Offset = offset;
                to.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, pitch};
                barrier(list, tex, state, copy);
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                barrier(list, tex, copy, state);
            };
            read(color, kNpsr, 0);
            read(ui, kAllSrv, stride);
        }
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        if (protected_ui) {
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const auto rgb = static_cast<const uint32_t*>(ptr)[y * pitch / 4 + x];
                const auto* rgba = static_cast<const uint16_t*>(ptr) + (stride + y * pitch) / 2 + x * 4;
                const bool hud = visible && covered(x, y, group);
                const bool hold = paired && group == 7;
                const uint32_t want = hud ? (hold ? text : rendered) : bg;
                if (rgb != want) std::fprintf(stderr, "HUD colour mismatch in group %u at picture %u, %u,%u\n", group, pos + 1, x, y);
                REQUIRE(rgb == want);
                REQUIRE(rgba[3] == (hud || hold ? 0x3c00 : 0));
                const auto r = DirectX::PackedVector::XMConvertHalfToFloat(rgba[0]);
                REQUIRE(std::fabs(r - (hud ? float(text & 255) / 255.0f : 0.0f)) < 0.001f);
            }
            readback->Unmap(0, nullptr);
        }
        if (last) {
            ++group;
            pos = 0;
        } else ++pos;
    }
    g_overlay_mode = false;
    g_settings = Settings{};
    std::puts(paired ? "Paired HUD OK: startup, late draws, shifted markers, moving UI, consecutive rejects, reused tokens, both modes" :
                       "Transient HUD OK: 6x, overwrite, render ahead, crop, short/long groups, both modes, vanishing UI, expiry, FG off");
    return 0;
}

// No Streamline tags. The NGX list owns 10-bit colour and a typeless BGRA
// UI, recycles both immediately, and executes independently of Present.
// Model the game holding an outer add-on's lock as the presenter arrives.
// Try the inner lock on the game thread instead of actually deadlocking on
// failure. With no installed callback the API wrapper must serialize itself.
static int probe_ngx_order() {
    std::recursive_mutex outer;
    bool available = false;
    std::thread game([&] {
        std::lock_guard<std::recursive_mutex> other(outer);
        std::unique_lock<std::recursive_mutex> core(r2w::hooks::ngx_mutex(), std::try_to_lock);
        available = core.owns_lock();
    });
    game.join();
    std::lock_guard<std::recursive_mutex> other(outer);
    std::lock_guard<std::recursive_mutex> core(r2w::hooks::ngx_mutex());
    return int(available);
}

static int check_ngx_order() {
    r2w::hooks::NgxApi api{};
    api.create_feature = [](ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**) {
        return probe_ngx_order();
    };
    api.evaluate_feature = [](ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*) {
        return probe_ngx_order();
    };
    for (int flags = 0; flags < 4; ++flags) {
        api.create_hooked = (flags & 1) != 0;
        api.evaluate_hooked = (flags & 2) != 0;
        REQUIRE(api.create(nullptr, r2w::kLatewarpFeature, nullptr, nullptr) == int(api.create_hooked));
        REQUIRE(api.evaluate(nullptr, nullptr, nullptr) == int(api.evaluate_hooked));
    }
    std::puts("NGX order OK: game and presenter, create/evaluate, all four callback and fallback combinations");
    return 0;
}

static int check_fg_inputs(ID3D12CommandQueue* present) {
    using namespace r2w;
    // Alternate verified and inferred six-picture groups, then reopen after a pause.
    FgWindow window;
    fg::Cadence cadence{};
    cadence.have_index = true;
    const int64_t start = qpc_now();
    for (int i = 0; i < 192; ++i) {
        cadence.place = i % 6;
        cadence.reported = (i / 6) % 2 == 0;
        window.record(start + int64_t(i) * qpc_freq() / 191, cadence, i % 6 != 5, true, i % 6 < 3);
    }
    REQUIRE(window.last.pictures == 192 && window.last.hud == 192 && window.last.corrected == 160);
    REQUIRE(window.last.bridged == 96 && window.last.groups == 32 && window.last.matched == 16);
    window.record(start + 2 * qpc_freq(), cadence, true, false, false);
    REQUIRE(!window.last.pictures && window.current.pictures == 1);
    std::puts("FG status OK: 32 alternating groups at 6x, 192 pictures, pause and restart");
    constexpr UINT w = 32, h = 16, pitch = 256, stride = pitch * h, token = 72000;
    constexpr auto format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    if (!(g_dev.depth_marker_support & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT)) return 0;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets() && ensure_inband_textures() && ensure_blit_pso(format));
    auto scene = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"FG input test scene");
    auto ui = make_texture(w, h, DXGI_FORMAT_B8G8R8A8_TYPELESS, D3D12_RESOURCE_FLAG_NONE, dest, L"FG input test UI");
    auto alpha = make_texture(w, h, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE, dest, L"FG input test alpha");
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"FG input test picture");
    auto upload = make_buffer(6 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"FG input pixels");
    auto read = make_buffer(4 * stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"FG output pixels");
    constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET, ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    auto image = make_texture(w, h, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt, L"FG final picture");
    REQUIRE(scene && ui && alpha && back && upload && read && image);
    const auto rtv = rtv_at(0);
    g_dev.dev->CreateRenderTargetView(image.Get(), nullptr, rtv);
    ComPtr<ID3D12CommandQueue> producer;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC q{};
    auto* dev = g_dev.native;
    REQUIRE(SUCCEEDED(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&producer))));
    REQUIRE(SUCCEEDED(dev->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(dev->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    REQUIRE(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    g_settings = Settings{};
    g_settings.use_depth = false;
    g_settings.hud_dilate = 4;  // even the maximum must not expand the native alpha
    g_settings.edge_blur = 0;
    g_capture.sdr = true;
    g_fg = {};
    g_fg.on = g_fg.by_index = true;
    g_fg.cadence.size = 6;
    g_fg.index = token;
    auto& f = g_frame;
    void* ptr = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
    auto* bytes = static_cast<uint8_t*>(ptr);
    std::memset(bytes, 0, 4 * stride);
    std::fill_n(reinterpret_cast<UINT*>(bytes + 4 * stride), stride / 4, 0xfff00000u);
    const auto blend = [](int ink, int a, UINT bg) { return (ink * 1023 + (255 - a) * int(bg) + 127) / 255; };
    for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
        auto* line = reinterpret_cast<uint32_t*>(bytes + y * pitch);
        line[x] = 0xc00ffc00u;  // green background behind text
        line[stride / 4 + x] = x < 5 ? 0xff000000u : x == 5 ? 0xfdffff00u : x == 8 ? 0x08000000u :
                                x == 9 ? 0x60000000u : x == 10 ? 0x80400000u : 0x00ffffffu;
        const int a = line[stride / 4 + x] >> 24;
        line[5 * stride / 4 + x] = 0xc0000000u | (blend(0, a, 1023) << 10) | blend(x == 10 ? 64 : 0, a, 0);
        bytes[2 * stride + y * pitch + x] = x >= 26 ? 255 : x == 9 ? 96 : 0;
    }
    upload->Unmap(0, nullptr);
    auto fill = [&](ID3D12GraphicsCommandList* L, ID3D12Resource* tex, UINT offset) {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = upload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = offset;
        from.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, pitch};
        to.pResource = tex;
        L->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    };
    WarpStatus st;
    int worst = 0, stationary = 0, shifted = 0, identity = 0;
    for (UINT group = 0; group < 6; ++group) {
        const bool only_alpha = group >= 3;
        g_capture.sdr = group != 2;  // same texture format, SDR -> HDR -> SDR
        g_overlay_mode = group != 0 && group != 5;
        if (group) {
            REQUIRE(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
            ++g_fg.index;
        }
        auto* layer = only_alpha ? alpha.Get() : ui.Get();
        if (group == 1) {
            // The supplied RGB looks premultiplied but does not reproduce the
            // finished frame. A dark strip and a red icon would turn green.
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y) {
                auto* row = reinterpret_cast<UINT*>(static_cast<uint8_t*>(ptr) + stride + y * pitch);
                row[8] = 0x08000800u;
                row[9] = 0x60485b00u;
                row[10] = 0x80707e74u;
            }
            upload->Unmap(0, nullptr);
        }
        fill(list.Get(), scene.Get(), 0);
        fill(list.Get(), layer, (1 + UINT(only_alpha)) * stride);
        fill(list.Get(), back.Get(), 5 * stride);
        barrier(list.Get(), scene.Get(), dest, kNpsr);
        barrier(list.Get(), layer, dest, kNpsr);
        barrier(list.Get(), back.Get(), dest, kNpsr);
        const auto recorded = g_fg_hud_copies.load();
        // Missing, aliased and incompatible colour references are all safe
        // alpha-only fallbacks, even after the paired slot has been reused.
        auto* reference = group == 3 ? nullptr : group == 4 ? scene.Get() : group == 5 ? ui.Get() : back.Get();
        g_warp.on_fg_hud(list.Get(), scene.Get(), layer, only_alpha, g_fg.index - UINT(only_alpha), !only_alpha, reference);
        REQUIRE(g_fg_hud_copies.load() == recorded + 1);
        const UINT slot = group % kFgHudSlots;
        auto& entry = g_fg_hud[slot];
        REQUIRE(entry.ticket && !copy_written(kDepthEntries + slot, entry.ticket));
        barrier(list.Get(), scene.Get(), kNpsr, dest);
        barrier(list.Get(), layer, kNpsr, dest);
        barrier(list.Get(), back.Get(), kNpsr, dest);
        fill(list.Get(), back.Get(), 3 * stride);
        fill(list.Get(), scene.Get(), 3 * stride);
        fill(list.Get(), layer, 3 * stride);
        REQUIRE(SUCCEEDED(list->Close()));
        Prep probe{};
        probe.by_index = true;
        probe.present_index = g_fg.index;
        pick_fg_input(probe);
        REQUIRE(!probe.sl_res && !probe.sl_ui.res);  // no speculative reads
        ID3D12CommandList* commands[] = {list.Get()};
        producer->ExecuteCommandLists(1, commands);
        REQUIRE(SUCCEEDED(producer->Signal(fence.Get(), group + 1)));
        REQUIRE(wait_fence(fence.Get(), g_dev.fence_event, group + 1, 2000));
        REQUIRE(copy_written(kDepthEntries + slot, entry.ticket));
        REQUIRE(!recent_fg_input(probe, qpc_now(), g_fg.index + 1, true));
        REQUIRE(!recent_fg_input(probe, qpc_now() - qpc_freq(), g_fg.index, true));
        REQUIRE(!recent_fg_input(probe, qpc_now(), g_fg.index - 2, true));
        probe.cam.reset = true;
        REQUIRE(!recent_fg_input(probe, qpc_now(), g_fg.index - 1, false));
        entry.time = qpc_now();
        for (UINT i = 0; i < 6; ++i) {
            g_fg.cadence.place = i;
            Prep p{};
            p.frame = 100 + group * 6 + i;
            p.w = w;
            p.h = h;
            p.bb = back.Get();
            REQUIRE(begin_frame(p, st) && p.hud_source == HudSource::dlssg && p.hudless);
            REQUIRE(bool(p.sl_ui.res) == (i == 0) && p.hud_match == (only_alpha ? 1 : 2));
            if (!i) REQUIRE(entry.read_until > g_dev.fence->GetCompletedValue());
            const UINT red = 160 + 100 * i;
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            const auto opacity = [&](UINT x) {
                if (only_alpha) return x >= 26 ? 255 : x == 9 ? 96 : 0;
                return x < 5 ? 255 : x == 5 ? 253 : x == 8 ? 8 : x == 9 ? 96 : x == 10 ? 128 : 0;
            };
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const int a = opacity(x);
                // The cached scene is green. Translucent UI sees a moving red
                // background instead, except the single-channel test over green.
                const int r = a == 255 ? red : blend(x == 10 && !only_alpha ? 64 : 0, a, only_alpha && a ? 0 : red);
                const int g = only_alpha && a == 96 ? blend(0, a, 1023) : 0;
                reinterpret_cast<UINT*>(static_cast<uint8_t*>(ptr) + 3 * stride + y * pitch)[x] = 0xc0000000u | r | (g << 10);
            }
            upload->Unmap(0, nullptr);
            fill(p.L, back.Get(), 3 * stride);
            barrier(p.L, back.Get(), dest, D3D12_RESOURCE_STATE_PRESENT);
            auto& set = f.sets[0];
            auto* color = g_overlay_mode ? set.color.Get() : f.gen.Get();
            auto* hud = g_overlay_mode ? set.ui.Get() : f.ui.Get();
            record_common(p, hud, g_overlay_mode ? set.mask.Get() : f.mask.Get(), g_overlay_mode ? set.depth.Get() : f.depth.Get(), dest);
            const auto camera = make_cam(p, st);
            REQUIRE(p.hud_used && f.native_ui && camera.blend_ui == g_capture.sdr && f.layer_valid == g_capture.sdr);
            REQUIRE(f.layer_paired == (g_capture.sdr && !only_alpha));
            REQUIRE(f.mask_time == entry.time && f.color_time == entry.time);
            REQUIRE(record_compose(p, color, hud, kNpsr));
            auto sample = [&](ID3D12Resource* tex, D3D12_RESOURCE_STATES state, UINT offset) {
                D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                src.pResource = tex;
                dst.pResource = read.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Offset = offset;
                dst.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, pitch};
                barrier(p.L, tex, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                p.L->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                barrier(p.L, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
            };
            sample(color, kNpsr, 0);
            sample(hud, kAllSrv, stride);
            // Simulate a camera turn replacing the scene by blue. Run the
            // actual final pass and check the colours behind the text.
            fill(p.L, back.Get(), 4 * stride);
            barrier(p.L, back.Get(), dest, ps);
            const UINT table = p.base + kBlitSrv;
            write_matrix_view(p.slot->matrix_ptr, camera, View{});
            write_srv(table, back.Get(), format);
            write_srv(table + 1, hud, kWarpFormat);
            write_srv(table + 2, nullptr, kMaskFormat);
            p.L->SetPipelineState(g_dev.pso_blit.Get());
            p.L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            set_blit_params(p.L, 0, 0, w, h, p.slot->matrix.Get(), gpu_at(table), true, 0, false, false, camera.blend_ui);
            p.L->DrawInstanced(3, 1, 0, 0);
            barrier(p.L, back.Get(), ps, dest);
            sample(image.Get(), rt, 2 * stride);
            // Round-trip the reconstructed background through the real blit.
            // Use a separate descriptor table so the first draw still sees blue.
            if (g_capture.sdr) {
                const UINT current = kPresBase;
                barrier(p.L, color, kNpsr, ps);
                write_srv(current, color, format);
                write_srv(current + 1, hud, kWarpFormat);
                write_srv(current + 2, nullptr, kMaskFormat);
                set_blit_params(p.L, 0, 0, w, h, p.slot->matrix.Get(), gpu_at(current), true, 0, false, false, true);
                p.L->DrawInstanced(3, 1, 0, 0);
                barrier(p.L, color, ps, kNpsr);
                sample(image.Get(), rt, 3 * stride);
            }
            REQUIRE(SUCCEEDED(p.L->Close()));
            ID3D12CommandList* lists[] = {p.slot->exec};
            present->ExecuteCommandLists(1, lists);
            REQUIRE(signal_present(present, st));
            p.slot->fence_value = g_dev.fence_next;
            REQUIRE(wait_idle() && SUCCEEDED(read->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const int a = opacity(x);
                const auto* row = static_cast<const uint8_t*>(ptr) + y * pitch;
                const auto* rgba = reinterpret_cast<const uint16_t*>(row + stride) + x * 4;
                const UINT clean = reinterpret_cast<const UINT*>(row)[x] & 0x3fffffffu;
                if (!g_capture.sdr) {
                    // The conventional HDR mask expands the last sample at
                    // x=10 by four pixels and sends it to Latewarp as opaque.
                    REQUIRE(clean == (x <= 14 ? 1023u << 10 : red));
                    REQUIRE(rgba[3] == (x <= 14 ? 0x3c00 : 0));
                    continue;
                }
                const UINT unchanged = reinterpret_cast<const UINT*>(row + 3 * stride)[x];
                const int orig_r = a == 255 ? red : blend(x == 10 && !only_alpha ? 64 : 0, a, only_alpha && a ? 0 : red);
                const int orig_g = only_alpha && a == 96 ? blend(0, a, 1023) : 0;
                identity = std::max({identity, std::abs(int(unchanged & 1023) - orig_r),
                                     std::abs(int((unchanged >> 10) & 1023) - orig_g), int((unchanged >> 20) & 1023)});
                if (a >= 253 || (only_alpha && a)) REQUIRE(clean == (1023u << 10));
                else REQUIRE(std::abs(int(clean) - int(red)) <= 2);
                if (a == 253) {
                    // Almost opaque edge over a changed background. The old
                    // green channel must not turn black text green on blue.
                    const UINT edge = reinterpret_cast<const UINT*>(row + 2 * stride)[x];
                    REQUIRE(rgba[3] == 0x3c00 && (edge & 0x3fffffffu) == UINT(orig_r));
                    continue;
                }
                if (group == 1) {
                    // Shift the actual recovered image both ways. Unlike a
                    // solid replacement background this exposes any HUD left
                    // in the input to Latewarp at its original position.
                    for (int dx : {-4, 0, 4}) {
                        const int from = int(x) + dx;
                        if (from < 6 || from >= int(w)) continue;
                        const UINT scene_pixel = reinterpret_cast<const UINT*>(row)[from];
                        for (int ch = 0; ch < 3; ++ch) {
                            const float fg = DirectX::PackedVector::XMConvertHalfToFloat(rgba[ch]);
                            const float t = 1.f - DirectX::PackedVector::XMConvertHalfToFloat(rgba[3]);
                            const int out = int(std::lround(1023 * fg + t * ((scene_pixel >> (10 * ch)) & 1023)));
                            const int ref = ch ? 0 : a == 255 ? red : blend(x == 10 ? 64 : 0, a, red);
                            int& error = dx ? shifted : stationary;
                            error = std::max(error, std::abs(out - ref));
                        }
                    }
                }
                REQUIRE(std::fabs(DirectX::PackedVector::XMConvertHalfToFloat(rgba[3]) - a / 255.f) < .001f);
                const UINT pixel = reinterpret_cast<const UINT*>(row + 2 * stride)[x];
                const int ink = a == 255 ? red : x == 10 && !only_alpha ? blend(64, a, 0) : 0;
                worst = std::max({worst, std::abs(int(pixel & 1023) - ink), int((pixel >> 10) & 1023),
                                  std::abs(int((pixel >> 20) & 1023) - blend(0, a, 1023))});
            }
            read->Unmap(0, nullptr);
        }
    }
    std::printf("FG UI final blend: moving background, 4 px border, translucent panels and glyphs, max error %d/1023\n", worst);
    std::printf("FG UI inconsistent RGB: no shift %d/1023, left/right %d/1023\n", stationary, shifted);
    REQUIRE(stationary <= 2 && shifted <= 2);
    std::printf("FG UI identity: all SDR pictures, max error %d/1023, near-opaque and missing references OK\n", identity);
    REQUIRE(identity <= 2 && worst <= 2 && g_fg.input_composed == 36 && g_fg.masks == 6 && !g_fg.differences);
    REQUIRE(g_fg.layer_paired == 12 && g_fg.layer_alpha == 18);
    for (auto& e : g_fg_hud) e.time = qpc_now() - qpc_freq();
    f.fg_input_time = qpc_now() - qpc_freq();
    Prep expired{};
    expired.w = w;
    expired.h = h;
    expired.bb = back.Get();
    REQUIRE(begin_frame(expired, st) && !expired.hudless && !f.last_ui_ok);
    REQUIRE(SUCCEEDED(expired.L->Close()));
    REQUIRE(!fg_hud_gap(expired));
    f.fg_input_time = qpc_now() - qpc_freq() * 15 / 100;
    REQUIRE(fg_hud_gap(expired));
    expired.hud_used = true;
    REQUIRE(!fg_hud_gap(expired));
    expired.hud_used = false;
    g_settings.hud_streamline = false;
    REQUIRE(!fg_hud_gap(expired));
    g_settings.hud_streamline = true;
    f.fg_input_time = 0;
    REQUIRE(!fg_hud_gap(expired));
    g_overlay_mode = false;
    g_fg = {};
    g_settings = Settings{};
    g_capture.sdr = false;
    std::puts("FG inputs OK: 36/36 RGB10A2 pictures in both modes, BGRA8 and R8 alpha, SDR/HDR/SDR, independent queues, expiry");
    return 0;
}

static int check_pacing() {
    using namespace r2w;
    for (const int hz : {60, 144, 240}) {
        PresenterPacing p;
        const int64_t display = qpc_freq() / hz;
        int64_t t = qpc_freq();
        REQUIRE(!p.configure(0, display) && p.interval == display);
        REQUIRE(p.begin(t, 2) == t + display && !p.next);
        for (const int rate : {1, 120, 240, 360, 480, 500}) {
            const int64_t step = (qpc_freq() + rate / 2) / rate;
            REQUIRE(p.configure(rate, display) && !p.next && p.interval == step);
            if (rate > hz) REQUIRE(step < display);
            REQUIRE(p.begin(t, 1) == t && p.next == t + step);
            for (int i = 1; i <= 1000; ++i) {
                const int64_t work = step / 10;
                REQUIRE(!p.configure(rate, display) && p.next == t + step * i);
                const int64_t start = p.next + work;
                REQUIRE(p.begin(start, 3) == start + 2 * step);
            }
            t = p.next + 4 * step;
            REQUIRE(p.begin(t, 2) == t + step && p.next == t + step);
            t += step;
        }
        REQUIRE(p.configure(-1, display) && !p.cap && !p.next && p.interval == display);
        REQUIRE(!p.configure(0, display * 2) && p.begin(t, 2) == t + 2 * display && !p.next);
    }
    std::puts("Presenter pacing OK: sync, 1-500 fps, 60/144/240 Hz, queue lead, no drift, stall and reset");
    return 0;
}

// Exercise the real presenter on a hidden window. Never Present on the DXGI
// chain here: in a process with RTSS that is exactly the conflict we avoid.
static int check_presentation(ID3D12CommandQueue* queue) {
    using namespace r2w;
    REQUIRE(check_pacing() == 0);
    REQUIRE(g_settings.present_mode == 1 && update_presentation_mode(true));
    const auto total = g_warp.status().frames_warped;
    CamParams view{};
    view.vfov = 0.8f;
    view.aspect = 1.6f;
    view.max_angle = 0.2f;
    float matrix[128]{};
    PictureWarp own;
    for (int i = 0; i < 16; ++i) own.submitted(view, write_presenter_matrix(matrix, view, qpc_now()));
    REQUIRE(g_warp.status().frames_warped == total + 1);
    g_rtss_fallback = true;  // simulate an unavailable composition API on the presenter
    for (int i = 0; i < 120; ++i)
        REQUIRE(!update_presentation_mode(g_settings.present_mode != 0) && !g_overlay_mode && g_rtss_fallback.load());
    REQUIRE(g_settings.present_mode == 1 && !update_presentation_mode(false) && !g_rtss_fallback.load());
    PictureWarp band;
    band.submitted(view, write_matrix_view(matrix, view, game_view(qpc_now(), view, GameTarget{}, 0, 0)));
    REQUIRE(g_warp.status().frames_warped == total + 2);
    REQUIRE(update_presentation_mode(true) && g_overlay_mode);
    REQUIRE(!update_presentation_mode(false));
    REQUIRE(g_warp.status().frames_warped == total + 2);
    std::puts("Warp counter OK: no FG, static view, 16 refreshes counted once, presentation switch and fallback");
    std::puts("RTSS fallback OK: 120 game frames, preference retained, manual retry");
    struct Window {
        HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"Reflex2Warp check", WS_POPUP,
                                    0, 0, 64, 32, nullptr, nullptr, nullptr, nullptr);
        ~Window() { if (hwnd) DestroyWindow(hwnd); }
    } window;
    REQUIRE(window.hwnd);
    Overlay o;
    Overlay::Config c;
    c.game = window.hwnd;
    c.queue = queue;
    c.width = 64;
    c.height = 32;
    c.format = DXGI_FORMAT_R10G10B10A2_UNORM;
    char why[320]{};
    if (!o.ensure(c, why, sizeof(why))) {
        std::printf("Presentation skipped: %s\n", why);
        return 0;
    }
    REQUIRE(o.matches(c) && o.swapchain() && !o.composed() && o.current_back_buffer());
    const bool rtss = Overlay::rtss_loaded();
    if (rtss) REQUIRE(o.present(0) == S_FALSE && o.present(0, false) == S_FALSE);
    c.composition = true;
    REQUIRE(!o.matches(c));
    if (!o.ensure(c, why, sizeof(why))) {
        std::printf("Windows composition unavailable: %s\n", why);
        REQUIRE(!o.matches(c) && !o.swapchain() && !o.composed());
        return 0;
    }
    Slot& slot = g_dev.slots[0];
    for (int i = 0; i < 18; ++i) {
        c.latency = 1 + i % 3;
        REQUIRE(o.matches(c));  // target times can change without rebuilding
        if (i == 6 || i == 12) {
            c.width += 8;
            c.format = i == 6 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (i == 12) c.color_space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
            REQUIRE(!o.matches(c) && o.ensure(c, why, sizeof(why)));
        }
        REQUIRE(o.matches(c) && !o.swapchain() && o.composed());
        const bool sync = i % 6 < 2 || i % 6 == 5;
        const HRESULT tick = o.wait_composition(sync);
        if (tick == DXGI_STATUS_OCCLUDED) {
            std::printf("Windows composition paused after %d frames (no display tick or free texture)\n", i);
            return 0;
        }
        REQUIRE(tick == S_OK);
        auto* back = o.current_back_buffer();
        REQUIRE(back && back->GetDesc().Width == c.width && back->GetDesc().Height == c.height && back->GetDesc().Format == o.format());
        REQUIRE(SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)));
        auto* list = slot.list.Get();
        const auto rtv = rtv_at(0);
        g_dev.dev->CreateRenderTargetView(back, nullptr, rtv);
        const float color[] = {0.0f, i / 18.0f, 0.0f, 1.0f};
        barrier(list, back, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ClearRenderTargetView(rtv, color, 0, nullptr);
        barrier(list, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {slot.exec};
        queue->ExecuteCommandLists(1, lists);
        REQUIRE(o.present(qpc_now() + (c.latency - 1) * qpc_freq() / (sync ? 240 : 480), sync) == S_OK);
        slot.fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), slot.fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == slot.fence_value && g_dev.dev->GetDeviceRemovedReason() == S_OK);
    }
    o.destroy();
    REQUIRE(!o.composed() && !o.swapchain() && !o.current_back_buffer());
    std::printf("Presentation OK: DXGI to Windows composition, 10/8/16-bit, resize, latency 1-3, RTSS present guard %s\n",
                rtss ? "tested" : "not loaded");
    return 0;
}

// Synthetic UE4 view uniform, centimetres, +X forward, +Z up. The eye
// orbits a fixed subject so that the expected translation is independent
// of projection jitter, packing and the focal length.
static void make_ue4_buffer(float* data, const r2w::ue4::Frame& frame, float yaw, float pitch,
                            bool transpose = false, int extra = 0, bool origin = false) {
    using namespace DirectX;
    std::memset(data, 0, r2w::ue4::kPrefix);
    const XMVECTOR fwd = XMVectorSet(std::cos(yaw)*std::cos(pitch), std::sin(yaw)*std::cos(pitch), std::sin(pitch), 0);
    const XMVECTOR eye = origin ? XMVectorZero() : XMVectorSet(12500, -3500, 325, 1) - fwd * 350;
    const XMVECTOR up = XMVectorSet(0, 0, 1, 0);
    const auto view = XMMatrixLookToLH(XMVectorZero(), fwd, up);
    const auto abs_view = XMMatrixLookToLH(eye, fwd, up);
    const float y = 1.0f / std::tan(0.5f);
    const XMMATRIX noaa(y * frame.height / frame.width, 0, 0, 0,  0, y, 0, 0,
                         0, 0, 0, 1,  0, 0, 10, 0);
    auto proj = noaa;
    proj.r[2] = XMVectorSet(2 * frame.jitter_x / frame.width, -2 * frame.jitter_y / frame.height, 0, 1);
    const auto store = [&](int i, const XMMATRIX& m) {
        XMFLOAT4X4 a;
        XMStoreFloat4x4(&a, transpose ? XMMatrixTranspose(m) : m);
        std::memcpy(data + i * 16, &a, sizeof(a));
    };
    store(0, view * proj);
    // Some UE4 versions insert ClipToWorld immediately after WorldToClip.
    store(extra == 1 ? 1 : 1 + extra, abs_view * proj);
    if (extra == 1) store(2, XMMatrixInverse(nullptr, abs_view * proj));
    store(2 + extra, view);
    store(3 + extra, XMMatrixInverse(nullptr, view));
    store(4 + extra, view);
    store(5 + extra, XMMatrixInverse(nullptr, view));
    store(6 + extra, proj);
    store(7 + extra, noaa);
    store(8 + extra, XMMatrixInverse(nullptr, proj));
    store(9 + extra, XMMatrixInverse(nullptr, view * proj));
    const int axes = (13 + extra) * 16;
    for (int i = 0; i < 3; ++i) {
        data[axes+i] = XMVectorGetZ(view.r[i]);
        data[axes+4+i] = XMVectorGetY(view.r[i]);
        data[axes+8+i] = XMVectorGetX(view.r[i]);
        data[axes+28+i] = XMVectorGetByIndex(eye, i);
    }
    float* size = data + 122 * 4 + extra * 16;
    size[0] = float(frame.width); size[1] = float(frame.height);
    size[2] = 1 / size[0]; size[3] = 1 / size[1];
    size[4] = 2560; size[5] = 1600; size[6] = 1.0f / 2560; size[7] = 1.0f / 1600;
}

static int check_ue4_views() {
    using namespace r2w;
    using namespace r2w::ue4;
    alignas(16) float data[kPrefix / sizeof(float)];
    const ue4::Frame input{1280, 800, 0.25f, -0.375f, true};
    ue4::View decoded{};
    for (bool transposed : {false, true}) for (bool origin : {false, true}) for (int extra : {0, 1, 2}) {
        make_ue4_buffer(data, input, 0.8f, -0.12f, transposed, extra, origin);
        REQUIRE(decode(data, sizeof(data), decoded));
        const auto& c = decoded.cam;
        REQUIRE(c.ue4 && c.ngx && c.up_axis == 2 && c.position_ok && c.orientation_ok && c.depth_ok);
        REQUIRE(decoded.width == 1280 && decoded.height == 800 && c.inverted == 1);
        REQUIRE(std::fabs(c.vfov - 1) < 1e-5f && std::fabs(c.pitch + 0.12f) < 1e-5f && std::fabs(c.aspect - 1.6f) < 1e-5f);
        REQUIRE(std::fabs(c.near_dist - 0.1f) < 1e-6f && std::fabs(c.lin_b / (0.02f - c.lin_a) - 5.0f) < 1e-5f);
        REQUIRE(std::fabs(c.pos[0] - (origin ? 0 : 125 - 3.5f * c.fwd[0])) < 2e-5f);
        REQUIRE(std::fabs(c.pos[2] - (origin ? 0 : 3.25f - 3.5f * c.fwd[2])) < 2e-5f);
        Candidates batch{};
        Rejection reason{};
        REQUIRE(!batch.select(input, &reason) && reason == Rejection::no_view);
        batch.add(decoded);
        batch.add(decoded);
        REQUIRE(batch.count == 1 && batch.select(input));
        REQUIRE(!batch.select({2560, 1600}, &reason) && reason == Rejection::size);
        REQUIRE(!batch.select({1280, 800, 0.25f, 0.1f, true}, &reason) && reason == Rejection::jitter);
        REQUIRE(!batch.select({1280, 800, 0, 0, true}));
        REQUIRE(batch.select({1280, 800, -input.jitter_x, -input.jitter_y, true}));
        auto other = decoded;
        other.width = 640;
        other.height = 400;
        batch.add(other);
        REQUIRE(batch.select(input));
        other = decoded;
        other.cam.pos[0] += 1;
        batch.add(other);
        REQUIRE(!batch.select(input, &reason) && reason == Rejection::ambiguous);
        REQUIRE(!decode(data, 8 * 64, decoded));
        data[16 * (8 + extra)] = NAN;
        REQUIRE(!decode(data, sizeof(data), decoded));
    }
    make_ue4_buffer(data, input, 0.2f, -0.5f);
    data[16 + 13] = NAN;
    REQUIRE(!decode(data, sizeof(data), decoded));
    make_ue4_buffer(data, input, 0.2f, -0.5f);
    data[3 * 16] += 0.5f;
    REQUIRE(!decode(data, sizeof(data), decoded));
    make_ue4_buffer(data, input, 0.8f, -0.12f, true, 1);
    REQUIRE(decode(data, 10 * 64, decoded) && !decoded.width);
    Candidates partial{};
    partial.add(decoded);
    REQUIRE(partial.select(input) && !partial.select({1280, 800}));
    for (int j = 0; j < 12; ++j) {
        decoded.cam.pos[0] += 0.1f;
        partial.add(decoded);
    }
    REQUIRE(partial.overflow && !partial.select(input));
    const int64_t step = qpc_freq() / 60, start = qpc_now() - step * 91;
    camera::note_input_activity();
    ue4::View old{};
    for (int i = 0; i <= 90; ++i) {
        auto f = input;
        f.jitter_x = float(i % 7 - 3) / 7;
        f.jitter_y = float(i % 11 - 5) / 11;
        make_ue4_buffer(data, f, i * 0.012f, -0.1f, i % 2 != 0);
        REQUIRE(decode(data, sizeof(data), decoded));
        Candidates batch{};
        if (i) batch.add(old); // last picture bound again during post processing
        batch.add(decoded);
        const auto* chosen = batch.select(f);
        REQUIRE(chosen && chosen->cam.fwd[1] == decoded.cam.fwd[1]);
        old = decoded;
        auto c = decoded.cam;
        c.qpc = start + i * step;
        c.present = 50000 + i;
        c.reset = i == 0;
        camera::on_constants(c);
    }
    camera::FrameCam recent;
    REQUIRE(camera::find(false, 0, recent, 50090) && recent.ue4 && recent.shot == start);
    REQUIRE(std::fabs(camera::pivot_estimate() - 3.5f) < 0.005f);
    camera::Motion m;
    camera::FrameCam prior;
    REQUIRE(camera::find(false, 0, prior, 50089) && prior.present == 50089);
    REQUIRE(camera::motion_at(prior.qpc + step / 2, camera::pose_of(prior), true, m, {false, 3.5f}));
    REQUIRE(std::fabs(m.yaw - 0.006f) < 0.0001f && std::fabs(m.pitch) < 1e-5f);
    recent.reset = true;
    recent.qpc += step;
    ++recent.present;
    camera::on_constants(recent);
    REQUIRE(camera::find(false, 0, recent, 50091) && recent.shot == recent.qpc && camera::pivot_estimate() == 0);
    camera::release_ue4();
    REQUIRE(!camera::find(false, 0, prior, 50091) && camera::follows_mouse() == -1);
    camera::on_constants(recent);
    recent.ue4 = recent.reset = false;
    recent.qpc += step;
    ++recent.present;
    camera::on_constants(recent);
    camera::release_ue4();
    REQUIRE(camera::find(false, 0, recent, 50092) && !recent.ue4 && recent.shot == recent.qpc);
    REQUIRE(!camera::find(false, 0, prior, 50091)); // a native camera superseded the UE4 shot
    std::puts("UE4 view OK: 91-frame orbit, units, interpolation, jitter, layout, secondary views, invalid data and cut");
    return 0;
}

static int check_ue4_motion() {
    using namespace r2w;
    g_settings = Settings{};
    g_settings.warp_movement_third_person = true;
    g_steady_delay = 0;  // each picture from its own delay (check_ue4_timeline: the presenter's smoothed one)
    const int64_t step = qpc_freq() / 30, start = qpc_now() - 10 * step;
    const ue4::Frame input{1280, 800, 0.25f, -0.375f, true};
    const auto send = [&](int n, float angle, float forward, float side, bool reset = false) {
        float data[ue4::kPrefix / sizeof(float)];
        make_ue4_buffer(data, input, angle, -0.10f, (n & 1) != 0);
        ue4::View capture{};
        REQUIRE(ue4::decode(data, sizeof(data), capture));
        auto& cam = capture.cam;
        cam.pos[0] += forward;
        cam.pos[1] += side;
        cam.qpc = start + n * step;
        cam.present = 71000 + n;
        cam.reset = reset;
        camera::on_constants(cam);
        return 0;
    };
    const auto picture = [&](int n) {
        camera::FrameCam f{};
        camera::find(false, 0, f, 71000 + n);
        CamParams c;
        c.base = camera::pose_of(f);
        c.first_shown = c.base.t + step;
        c.vfov = 46.7f * 0.01745329252f;
        c.aspect = 1.6f;
        c.orbit = 3.5f;
        c.pitch0 = f.pitch;
        c.depth = c.character_mask = true;
        c.direct = f.ngx;
        c.ue4 = f.ue4;
        return c;
    };
    int advanced = 0;
    for (int frames : {4, 8, 12}) for (bool sampled : {false, true}) for (int path = 0; path < 4; ++path) {
        const float yaw = path >= 2 ? 0.090f : 0, dz = path == 2 ? 0 : 0.175f, dx = path & 1 ? 0.093f : 0;
        for (int i = -3; i <= int(sampled); ++i) REQUIRE(!send(i, i * yaw, i * dz, i * dx, i == -3));
        auto c = picture(0);
        REQUIRE(c.base.ok && c.ue4 && c.direct);
        DirectTurns turns;
        for (int j = 0; j <= frames; ++j) {
            const auto t = c.first_shown + j * step / frames;
            View v = presenter_view(t, c);
            REQUIRE(v.valid);
            turns.record(v, j == 0, focal_pixels(c, 1600), &c);
            const float u = float(j) / frames;
            REQUIRE(std::fabs(v.yaw - yaw * u) < 0.0001f);
            add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
            REQUIRE(std::fabs(v.eye[0] - dx * u) < 0.0001f && std::fabs(v.eye[2] - dz * u) < 0.0001f);
            if (j) ++advanced;
        }
        REQUIRE(turns.moved == (dz ? frames : 0) && turns.changed == (yaw ? frames : 0));
        g_settings.warp_movement_third_person = false;
        View turn = presenter_view(c.first_shown + step * 7 / 8, c);
        add_orbit(c, turn.yaw, turn.pitch, 0, 0, turn.eye);
        REQUIRE(std::fabs(turn.eye[0]) + std::fabs(turn.eye[2]) < 0.0001f);
        g_settings.warp_movement_third_person = true;
        c.ue4 = false;
        View limited = presenter_view(c.first_shown + step * 7 / 8, c);
        add_orbit(c, limited.yaw, limited.pitch, 0, 0, limited.eye);
        REQUIRE(limited.travel_phase == 0 && std::fabs(limited.eye[2]) < 0.025f && limited.yaw < 0.060f);
    }
    REQUIRE(!send(0, 0, 0, 0, true) && !send(1, 0, 0.2f, 0) && !send(2, 0, 0.4f, 0));
    auto c = picture(2);
    const auto at = c.first_shown + step * 7 / 8;
    REQUIRE(presenter_view(at, c).eye[2] > 0.17f);
    c.character_mask = false;
    REQUIRE(presenter_view(at, c).eye[2] < 0.025f);
    c.character_mask = true;
    c.depth = false;
    REQUIRE(presenter_view(at, c).eye[2] == 0);
    c.depth = true;
    g_settings.latency_reduction = 0.25f;
    REQUIRE(presenter_view(at, c).travel_phase == 0);
    g_settings.latency_reduction = 0;
    REQUIRE(!send(3, 0, 0.4f, 0));
    REQUIRE(std::fabs(presenter_view(at, c).eye[2]) < 0.0001f);
    c = picture(3);
    REQUIRE(presenter_view(c.first_shown + step, c).eye[2] == 0);
    REQUIRE(!send(4, 0, 0.2f, 0));
    c = picture(4);
    const View reversal = presenter_view(c.first_shown + step, c);
    REQUIRE(reversal.travel_phase == 0 && reversal.eye[2] > -0.025f && reversal.eye[2] < 0);
    REQUIRE(!send(5, 0, 20, 0));
    REQUIRE(!presenter_view(c.first_shown + step / 2, c).valid);
    camera::release_ue4();
    std::printf("UE4 travel OK: %d steps at 30 to 120/240/360, pan, run, orbit, reversal, stop, gap and guards\n", advanced);
    return 0;
}

// The presenter's refreshes of UE4 pictures on one timeline. DLSS timestamps 30 fps pictures with up to 2 ms of
// jitter; at 240 Hz a picture then stays 7, 8 or 9 refreshes. Aimed each from its own camera, the refresh where
// the next picture appears repeated the view or stepped up to 2.4 times as far as the others. Each refresh must
// now advance the turn, and separately the run, by a similar step, including the first one of a picture.
static int check_ue4_timeline() {
    using namespace r2w;
    const int64_t freq = qpc_freq(), step = freq / 30, refresh = freq / 240, ms = freq / 1000;
    const int64_t start = qpc_now() - 400 * step, gpu = 3 * ms, queue = 2 * refresh;
    const ue4::Frame input{1280, 800, 0.25f, -0.375f, true};
    const int jitter[] = {0, 2, -1, 1, -2, 0, 1, -1};
    const auto time_of = [&](int n) { return start + n * step + jitter[n % 8] * ms; };
    const float turn_step = 0.09f, run_step = 0.175f;
    float low[2] = {9, 9}, high[2] = {0, 0};
    int checked = 0, repeats[10] = {};
    for (int moving = 0; moving < 2; ++moving) {
        const float turn = moving ? 0 : turn_step, run = moving ? run_step : 0;
        const int64_t origin = start + moving * 200 * step;
        const auto camera_time = [&](int n) { return time_of(n) + moving * 200 * step; };
        g_settings = Settings{};
        g_settings.warp_movement_third_person = true;
        g_steady_delay = 0;
        camera::release_ue4();
        int sent = -1, shown = -1, stay = 0;
        static camera::FrameCam cams[160];  // (camera::find only returns cameras of the last 500 ms)
        CamParams c;
        double last = 0;
        bool have_last = false;
        const double nominal = double(moving ? run : turn) * double(refresh) / double(step);
        for (int64_t due = origin + 2 * step; due < origin + 150 * step; due += refresh) {
            const int64_t now = due - queue;  // the presenter works ahead of the refresh it aims at
            while (camera_time(sent + 1) <= now) {
                ++sent;
                float data[ue4::kPrefix / sizeof(float)];
                make_ue4_buffer(data, input, sent * turn, -0.10f, (sent & 1) != 0);
                ue4::View capture{};
                REQUIRE(ue4::decode(data, sizeof(data), capture));
                capture.cam.pos[0] += sent * run;
                capture.cam.qpc = camera_time(sent);
                capture.cam.present = 81000 + sent;
                capture.cam.reset = sent == 0;
                camera::on_constants(capture.cam);
                REQUIRE(sent < 160);
                cams[sent] = capture.cam;
                cams[sent].input_qpc = capture.cam.qpc;
                cams[sent].valid = true;
            }
            int ready = shown;
            while (ready < sent && camera_time(ready + 1) + gpu <= now) ++ready;
            if (ready < 0) continue;
            if (ready != shown) {
                if (shown >= 0) ++repeats[std::min(stay, 9)];
                shown = ready;
                stay = 0;
                const camera::FrameCam& f = cams[shown];
                REQUIRE(f.ue4 && f.ngx);
                c = CamParams{};
                c.base = camera::pose_of(f);
                c.vfov = 46.7f * 0.01745329252f;
                c.aspect = 1.6f;
                c.orbit = 3.5f;
                c.pitch0 = f.pitch;
                c.depth = c.character_mask = true;
                c.direct = c.ue4 = true;
                c.first_shown = due;
                note_shown(c, due);
            }
            ++stay;
            View v = presenter_view(due, c);
            if (!v.valid)
                std::fprintf(stderr, "UE4 timeline: case %d, picture %d (camera %d), %.2f ms after its camera, delay %.2f ms\n", moving, shown,
                             sent, qpc_ms(due - c.base.t), qpc_ms(g_steady_delay.load()));
            REQUIRE(v.valid);
            add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
            const double at = moving ? shown * run + v.eye[2] : shown * turn + v.yaw;
            if (have_last && due >= origin + 20 * step) {
                const double ratio = (at - last) / nominal;
                low[moving] = std::min(low[moving], float(ratio));
                high[moving] = std::max(high[moving], float(ratio));
                ++checked;
            }
            last = at;
            have_last = true;
        }
        REQUIRE(low[moving] > 0.7f && high[moving] < 1.3f);
    }
    REQUIRE(repeats[7] && repeats[8] && repeats[9] && !repeats[6]);  // the uneven case
    g_steady_delay = 0;
    camera::release_ue4();
    std::printf("UE4 timeline OK: %d refreshes at 30 fps +-2 ms, 240 Hz, 7/8/9 per picture, turn %.2f-%.2f, run %.2f-%.2f of a refresh's step\n",
                checked, low[0], high[0], low[1], high[1]);
    return 0;
}

int main() {
    using namespace r2w;
    REQUIRE(check_ngx_order() == 0);
    REQUIRE(check_module_folders() == 0);
    REQUIRE(check_far_hooks() == 0);
    REQUIRE(check_helper_launch() == 0);
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<ID3D12Device> device;
    REQUIRE(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    ComPtr<ID3D12InfoQueue> messages;
    device.As(&messages);
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC q{};
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))));
    g_ngx_device = device;
    char why[256]{};
    REQUIRE(init_device(device.Get(), why, sizeof(why)));
    REQUIRE(check_fg_mouse_gate(queue.Get()) == 0);  // stops the live latch before deterministic tests
    REQUIRE(check_presentation(queue.Get()) == 0);
    REQUIRE(check_edges(queue.Get()) == 0);
    REQUIRE(check_ue4_hud(queue.Get()) == 0);
    REQUIRE(check_relative_depth(queue.Get()) == 0);
    REQUIRE(check_fg_depth_queues(queue.Get()) == 0);
    REQUIRE(check_fg_inputs(queue.Get()) == 0);
    REQUIRE(check_character(queue.Get()) == 0);
    REQUIRE(check_transient_hud(queue.Get()) == 0);
    REQUIRE(check_transient_hud(queue.Get(), true) == 0);
    constexpr UINT w = 32, h = 16;
    constexpr auto format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr auto writable = D3D12_RESOURCE_STATE_COPY_DEST;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, writable, L"Test picture");
    auto scene = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, writable, L"Test scene");
    auto ui = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_NONE, writable, L"Test UI");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, writable, L"Test depth");
    auto legacy_depth = make_texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                     writable, L"Legacy depth, stencil left in COPY_DEST");
    REQUIRE(legacy_depth);
    const auto desc = legacy_depth->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT plane{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &plane, nullptr, nullptr, nullptr);
    const UINT depth_pitch = plane.Footprint.RowPitch;
    REQUIRE(depth_pitch >= w * sizeof(float) && depth_pitch <= 4096 && plane.Footprint.Height == h);
    constexpr UINT stride = 256 * h;
    auto upload = make_buffer(6 * stride + 2 * depth_pitch * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Test input");
    auto readback = make_buffer(2 * stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_COPY_DEST, L"Test readback");
    REQUIRE(back && scene && ui && depth && upload && readback);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
    auto* pixels = static_cast<uint32_t*>(mapped);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const UINT k = 64 * y + x;
            pixels[k] = 0xc00003ff;
            pixels[stride / 4 + k] = 0xc00ffc00;
            pixels[2 * stride / 4 + k] = x < 8 ? 0xff000000 : 0;
            pixels[3 * stride / 4 + k] = 0xff000000;
            pixels[4 * stride / 4 + k] = 0x3f000000; // 0.5f
            pixels[5 * stride / 4 + k] = x < 8 ? 0xc00ffc00 : 0xc00003ff;
            pixels[(6 * stride + y * depth_pitch) / 4 + x] = 0x3f000000;
            pixels[(6 * stride + (y + h) * depth_pitch) / 4 + x] = 0;
        }
    upload->Unmap(0, nullptr);
    g_fg.on = g_fg.by_index = true;
    g_settings.hud_dilate = 0;
    g_settings.use_depth = true;
    g_settings.pivot_mode = 1;
    Set& out = g_frame.sets[0];
    // The picture is red, the HUD-less scene green: what Latewarp moves turns green where the HUD mask is. The game's
    // depth is 0.5 when a picture should read it (0.500125 in the warp's projection), else something else.
    struct Step {
        uint32_t frame;              // the game frame of this picture
        int tags;                    // tags sent just before it: 0 none, 1 its own frame's, 2 only a later frame's
        bool ui;                     // ... with the UI alpha
        bool narrow;                 // the UI alpha covers only x < 8 (else the whole screen)
        int match;                   // expected p.hud_match: 2 its own frame's HUD-less picture, 1 an earlier frame's
        bool reads_ui, reads_depth;  // expected: it reads the game's UI alpha / depth texture
        int green;                   // expected green: 0 nowhere, 1 the strip x < 8, 2 everywhere
        uint32_t size;               // pictures per game frame (1: every picture is a rendered one)
    };
    const Step steps[] = {
        {1, 1, true, true, 2, true, true, 1, 6},     // its own tags
        {1, 0, false, true, 2, false, false, 1, 6},  // its next picture: the snapshots (the game's depth now differs)
        {2, 1, true, false, 2, true, true, 2, 6},    // UI alpha over the whole screen (a menu): it stays in place
        {3, 0, false, true, 1, false, false, 2, 6},  // not tagged yet: frame 2's snapshots stand in
        {3, 1, true, true, 2, true, true, 1, 6},     // tagged by its next picture: its own
        {4, 2, true, true, 1, false, false, 1, 6},   // only frame 5 tagged: frame 3's snapshots stand in
        {6, 1, false, true, 2, false, true, 0, 1},   // no UI alpha: the difference mask covers too much, not used
        {7, 1, false, true, 2, false, true, 0, 1},
        {8, 1, false, true, 2, false, true, 0, 2},   // legacy tags without UI alpha, previous mask over limit
        {8, 0, false, true, 2, false, false, 1, 2},  // game's depth overwritten, read our snapshots
        {9, 1, false, true, 2, false, true, 1, 2},   // next generated picture can use frame 8's difference mask
        {9, 0, false, true, 2, false, false, 1, 2},
    };
    constexpr UINT kSteps = UINT(sizeof(steps) / sizeof(steps[0]));
    for (UINT i = 0; i <= kSteps; ++i) {
        const bool regular = i == kSteps;  // frame generation stopped
        const Step s = regular ? Step{0, 1, false, true, 1, false, true, 0, 1} : steps[i];
        if (regular) {
            REQUIRE(g_fg.tag_first == 6 && g_fg.tag_not_yet == 1 && g_fg.tag_late == 1 && g_fg.tag_newer == 1);
            REQUIRE(g_fg.depth.legacy == 2 && g_fg.depth.legacy_color == 2);
            REQUIRE(g_fg.reused == 4);
            for (auto& e : g_tags_hudless.e) e.qpc = 0;
            track_fg();
            REQUIRE(!g_fg.on && !g_frame.last_ui_ok && !g_frame.depth_ok);
            TagEntry expired;
            REQUIRE(!pick_tag(g_tags_hudless, i, false, 0, expired, true));
            ++g_fg.index;
        } else {
            g_fg.index = s.frame;
        }
        g_fg.cadence.next(g_fg.index);
        g_fg.cadence.size = s.size;
        g_presents = i;
        const bool legacy = s.frame >= 8;
        auto* zbuf = legacy ? legacy_depth.Get() : depth.Get();
        const auto scene_state = legacy ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : kAllSrv;
        SlTag tag{};
        tag.has_index = !legacy;
        tag.until_present = true;
        tag.index = legacy ? 0 : g_fg.index + (s.tags == 2 ? 1 : 0);
        tag.state = scene_state;
        if (s.tags) {
            if (legacy) {
                camera::FrameCam f{};
                f.valid = f.has_index = f.orientation_ok = true;
                f.reset = s.frame == 8;
                f.index = s.frame;
                f.qpc = qpc_now();
                f.tag_batch = tag.tag_batch = 1234 + s.frame;
                f.fwd[2] = f.right[0] = f.up[1] = 1;
                camera::on_constants(f);
            }
            tag.resource = scene.Get();
            tag.type = 2;
            g_warp.on_sl_tag(tag);
            tag.resource = zbuf;
            tag.type = 0;
            g_warp.on_sl_tag(tag);
            if (s.ui) {
                tag.state = kAllSrv;
                tag.resource = ui.Get();
                tag.type = 23;
                g_warp.on_sl_tag(tag);
            }
        }
        Prep p{};
        p.frame = i;
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st;
        REQUIRE(begin_frame(p, st));
        REQUIRE(p.hudless != nullptr);
        REQUIRE(regular || p.hud_match == s.match);
        REQUIRE((p.sl_ui.res != nullptr) == s.reads_ui);
        REQUIRE((p.sl_depth.res != nullptr) == s.reads_depth);
        if (legacy) {
            REQUIRE(p.cam_match == 2 && p.cam.tag_batch == 1234 + s.frame);
            REQUIRE(p.depth_match == 2 && p.fg_depth_cached == !s.tags);
        }
        p.cam_match = 2;
        p.cam.depth_ok = true;
        p.cam.lin_a = 0;
        p.cam.lin_b = 0.1f;
        auto* list = p.L;
        const auto fill = [&](ID3D12Resource* tex, UINT slot) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = slot * stride;
            from.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, 256};
            if (tex == legacy_depth.Get()) {
                from.PlacedFootprint.Footprint = plane.Footprint;
                from.PlacedFootprint.Offset = 6 * stride + (slot ? 0 : depth_pitch * h);
            }
            to.pResource = tex;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        };
        fill(back.Get(), 0);
        fill(scene.Get(), legacy ? (s.tags ? 5 : 0) : 1);
        fill(ui.Get(), s.narrow ? 2 : 3);
        fill(zbuf, s.reads_depth ? 4 : 0);
        barrier(list, back.Get(), writable, D3D12_RESOURCE_STATE_PRESENT);
        barrier(list, scene.Get(), writable, scene_state);
        barrier(list, ui.Get(), writable, kAllSrv);
        auto depth_barrier = transition(zbuf, writable, scene_state);
        depth_barrier.Transition.Subresource = 0;
        list->ResourceBarrier(1, &depth_barrier);
        record_common(p, out.ui.Get(), out.mask.Get(), out.depth.Get(), writable);
        REQUIRE(p.depth_source == DepthSource::streamline);
        if (regular) {
            REQUIRE(p.hud_used);
            record_copy(list, g_frame.bb_copy.Get(), kNpsr, out.color.Get());
        } else {
            REQUIRE(record_compose(p, out.color.Get(), out.ui.Get(), kNpsr));
        }
        barrier(list, scene.Get(), scene_state, writable);
        barrier(list, ui.Get(), kAllSrv, writable);
        std::swap(depth_barrier.Transition.StateBefore, depth_barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &depth_barrier);
        barrier(list, out.color.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = out.color.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {format, w, h, 1, 256};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(list, out.color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
        barrier(list, out.depth.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_SOURCE);
        src.pResource = out.depth.Get();
        dst.PlacedFootprint.Offset = stride;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(list, out.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        void* data = nullptr;
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &data)));
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const auto pixel = static_cast<const uint32_t*>(data)[64 * y + x];
                const bool green = s.green == 2 || (s.green == 1 && x < 8);
                if ((pixel & 0x3fffffff) != (green ? 1023u << 10 : 1023u)) std::fprintf(stderr, "step %u, pixel %u,%u\n", i, x, y);
                REQUIRE((pixel & 0x3fffffff) == (green ? 1023u << 10 : 1023u));
                const auto z = static_cast<const float*>(data)[stride / 4 + 64 * y + x];
                if (std::fabs(z - 0.500125f) >= 0.00001f) std::fprintf(stderr, "step %u, depth %g at %u,%u\n", i, z, x, y);
                REQUIRE(std::fabs(z - 0.500125f) < 0.00001f);
            }
        readback->Unmap(0, nullptr);
    }
    std::puts("Legacy FG GPU OK: R32G8X24 depth plane, separate stencil state, HUD difference without UI alpha, snapshots");
    auto legacy_scene = make_texture(128, 72, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, L"Legacy HUD-less");
    REQUIRE(legacy_depth && legacy_scene);
    teardown();
    REQUIRE(check_game_view() == 0);
    REQUIRE(check_group_views() == 0);
    REQUIRE(check_clean_route() == 0);
    REQUIRE(check_direct_views() == 0);
    REQUIRE(check_dynamic_groups() == 0);
    REQUIRE(check_fg_depth_pairing() == 0);
    REQUIRE(check_ue4_views() == 0);
    REQUIRE(check_ue4_motion() == 0);
    REQUIRE(check_ue4_timeline() == 0);
    REQUIRE(check_sl_constants(legacy_depth.Get(), legacy_scene.Get()) == 0);
    REQUIRE(check_slow_fg() == 0);
    REQUIRE(check_fg_mouse() == 0);
    if (messages) {
        bool ok = true;
        for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> bytes(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            REQUIRE(SUCCEEDED(messages->GetMessage(i, msg, &size)));
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                std::fprintf(stderr, "%s\n", msg->pDescription);
                ok = false;
            }
        }
        REQUIRE(ok);
    }
    std::printf("Composite pixels, late and missing tags, snapshot reuse and FG reset OK, D3D12 debug layer %s\n",
                messages ? "clean" : "unavailable");
    return 0;
}
