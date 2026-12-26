#include "hud_capture.h"
#include "no_bridge.h"
#include "settings.h"
#include "warp.h"

#include <d3d12.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace r2w::hud {

namespace {

using namespace reshade::api;

// Textures that end up on the screen, as indices into g_targets:
constexpr int kBackBuffers = 8;   // [0, 8) the swap chain's back buffers
constexpr int kFinals = 4;        // [8, 12) game textures copied onto the back buffer
constexpr int kComposites = 4;    // [12, 16) back-buffer-sized textures of the back buffer's format that receive a full-screen picture
constexpr int kFinalBase = kBackBuffers;
constexpr int kCompositeBase = kBackBuffers + kFinals;
constexpr int kTargets = kCompositeBase + kComposites;
constexpr uint64_t kNever = ~0ull;
constexpr uint32_t kSpecialUsage = 0x80000000u;  // resource_usage::general and the states built on it
constexpr uint64_t kTraceFrames = 2;
constexpr uint64_t kTraceBudget = 3000;

struct Target {
    std::atomic<uint64_t> res{0};                  // ID3D12Resource*
    std::atomic<uint64_t> scene_frame{kNever};     // frame in which the full picture was written into it
    std::atomic<uint64_t> scene_pipeline{0};       // pipeline of that full-screen draw (0 = a copy or compute shaders)
    std::atomic<uint64_t> captured_frame{kNever};  // frame in which it was copied before the HUD
    std::atomic<uint64_t> seen_frame{0};           // finals: last frame it was copied onto the back buffer
    std::atomic<bool> drawn_full_screen{false};    // finals: has ever received a full-screen opaque draw
};
Target g_targets[kTargets];
std::atomic<uint32_t> g_bb_w{0}, g_bb_h{0}, g_bb_format{0};
std::atomic<bool> g_active{false};

// What matters about a graphics pipeline: blending of render target 0 and depth testing.
enum : uint8_t {
    kBlendOff = 0,    // overwrites
    kBlendAlpha = 1,  // src alpha (or one) * src + (1 - src alpha) * dst: how HUDs are drawn
    kBlendOther = 2,
    kBlendMask = 0x03,
    kDepthTest = 0x04,
    kKnown = 0x80,
};
std::shared_mutex g_pipe_mutex;
std::unordered_map<uint64_t, uint8_t> g_pipes;

std::atomic<uint64_t> g_captures_bb{0}, g_captures_final{0}, g_captures_compute{0}, g_invalidated{0};

// Trace.
std::atomic<bool> g_trace_request{false};
std::atomic<uint64_t> g_trace_from{kNever}, g_trace_to{0};
std::atomic<uint64_t> g_trace_lines{0}, g_trace_last_lines{0};

// Per thread: the command list being recorded and its relevant state.
struct ListState {
    command_list* cmd = nullptr;
    uint64_t bound = 0;  // the actual binding, independent of the shared final-texture cache
    int target = -1;     // render target 0 as an index into g_targets
    uint64_t cand = 0;   // render target 0 when it could become a composite
    bool dsv = false;
    bool in_pass = false;
    uint64_t pipeline = 0;
    uint8_t info = 0;
    // Trace: draws into one screen-sized render target, written as one line.
    uint64_t run_res = 0, run_frame = 0, run_pipeline = 0;
    uint32_t run_draws = 0, run_full = 0, run_alpha = 0, run_depth = 0, run_unknown = 0;
    char run_name[96] = "";
    bool trace_dispatches = false;  // this list changed a screen-sized texture: its dispatches are traced
};
thread_local ListState t_list;

bool tracing(uint64_t frame) {
    const uint64_t from = g_trace_from.load(std::memory_order_relaxed);
    return from != kNever && frame >= from && frame < g_trace_to.load(std::memory_order_relaxed);
}

void trace_line(uint64_t frame, const char* fmt, ...) {
    const uint64_t n = ++g_trace_lines;
    if (n > kTraceBudget) return;
    char text[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    logf(Log::info, "trace frame %llu thread %lu: %s", static_cast<unsigned long long>(frame), GetCurrentThreadId(), text);
}

void flush_run(ListState& s) {
    if (!s.run_res) return;
    if (s.run_draws)
        trace_line(s.run_frame, "%u draw(s) into %s: %u full-screen opaque, %u alpha-blended, %u depth-tested, %u unknown pipeline (first pipeline %llx)",
                   s.run_draws, s.run_name, s.run_full, s.run_alpha, s.run_depth, s.run_unknown,
                   static_cast<unsigned long long>(s.run_pipeline));
    s.run_res = 0;
    s.run_draws = s.run_full = s.run_alpha = s.run_depth = s.run_unknown = 0;
}

ListState& list_state(command_list* cmd) {
    if (t_list.cmd != cmd) {
        flush_run(t_list);
        t_list = ListState{};
        t_list.cmd = cmd;
    }
    return t_list;
}

bool watching() { return g_active.load(std::memory_order_relaxed) && !t_own_commands; }
bool patterns_on() { return g_settings.enabled && g_settings.hud_enable && g_settings.hud_patterns; }

int find_target(uint64_t res) {
    if (!res) return -1;
    for (int i = 0; i < kTargets; ++i)
        if (g_targets[i].res.load(std::memory_order_relaxed) == res) return i;
    return -1;
}

void reset_target(Target& t, uint64_t res) {
    t.res = res;
    t.scene_frame = kNever;
    t.scene_pipeline = 0;
    t.captured_frame = kNever;
    t.seen_frame = 0;
    t.drawn_full_screen = false;
}

bool screen_sized(const resource_desc& d) {
    return d.type == resource_type::texture_2d && d.texture.width == g_bb_w.load() && d.texture.height == g_bb_h.load();
}

// "back buffer 1 (2560x1600, format 24)" for the trace.
void describe(char* out, size_t size, device* dev, uint64_t res) {
    const int ti = find_target(res);
    int n;
    if (ti >= 0 && ti < kFinalBase)
        n = std::snprintf(out, size, "back buffer %d", ti);
    else if (ti >= kFinalBase && ti < kCompositeBase)
        n = std::snprintf(out, size, "final texture %llx", static_cast<unsigned long long>(res));
    else if (ti >= kCompositeBase)
        n = std::snprintf(out, size, "picture texture %llx", static_cast<unsigned long long>(res));
    else
        n = std::snprintf(out, size, "texture %llx", static_cast<unsigned long long>(res));
    if (dev && res && n > 0 && size_t(n) < size) {
        const resource_desc d = dev->get_resource_desc(resource{res});
        if (d.type == resource_type::texture_2d)
            std::snprintf(out + n, size - size_t(n), " (%ux%u, format %u)", d.texture.width, d.texture.height, unsigned(d.texture.format));
    }
}

// The trace covers the back buffers and textures of their size.
bool traced_resource(device* dev, uint64_t res) {
    if (!res) return false;
    if (find_target(res) >= 0) return true;
    return dev && screen_sized(dev->get_resource_desc(resource{res}));
}

uint8_t describe_pipeline(uint32_t count, const pipeline_subobject* subobjects) {
    const blend_desc* blend = nullptr;
    const depth_stencil_desc* depth = nullptr;
    bool graphics = false;
    for (uint32_t i = 0; i < count; ++i) {
        switch (subobjects[i].type) {
            case pipeline_subobject_type::blend_state: blend = static_cast<const blend_desc*>(subobjects[i].data); break;
            case pipeline_subobject_type::depth_stencil_state: depth = static_cast<const depth_stencil_desc*>(subobjects[i].data); break;
            case pipeline_subobject_type::vertex_shader:
            case pipeline_subobject_type::pixel_shader:
            case pipeline_subobject_type::mesh_shader: graphics = true; break;
            default: break;
        }
    }
    if (!graphics) return 0;
    uint8_t info = kKnown;
    if (depth && depth->depth_enable) info |= kDepthTest;
    if (blend && blend->render_target_write_mask[0] == 0) {
        info |= kBlendOther;  // writes no colour
    } else if (blend && blend->blend_enable[0]) {
        const blend_factor src = blend->source_color_blend_factor[0];
        const blend_factor dst = blend->dest_color_blend_factor[0];
        if (src == blend_factor::one && dst == blend_factor::zero && blend->color_blend_op[0] == blend_op::add) {
            // enabled, but overwrites
        } else {
            const bool alpha = (src == blend_factor::source_alpha || src == blend_factor::one) && dst == blend_factor::one_minus_source_alpha;
            info |= alpha ? kBlendAlpha : kBlendOther;
        }
    }
    return info;
}

// Copies target `ti` (in D3D12 state `state`) as this frame's HUD-less picture.
bool capture(command_list* cmd, int ti, uint32_t state, uint64_t frame, bool before_compute) {
    Target& t = g_targets[ti];
    const HudSource source = ti < kFinalBase ? HudSource::pattern_backbuffer : HudSource::pattern_final;
    if (!g_warp.wants_capture(source)) return false;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    auto* res = reinterpret_cast<ID3D12Resource*>(t.res.load());
    if (!list || !res || !g_warp.capture_hudless(list, res, state, source)) return false;
    t.captured_frame = frame;
    if (before_compute)
        ++g_captures_compute;
    else
        ++(ti < kFinalBase ? g_captures_bb : g_captures_final);
    if (tracing(frame)) {
        char name[128];
        describe(name, sizeof(name), cmd->get_device(), t.res.load());
        trace_line(frame, "HUD-less copy of %s (%s)", name, before_compute ? "before compute shaders change it" : "before an alpha-blended draw");
    }
    return true;
}

// A back-buffer-sized texture received a full-screen picture: remember it (replacing the stalest).
int add_composite(uint64_t res) {
    int slot = -1;
    uint64_t oldest = kNever;
    for (int i = kCompositeBase; i < kTargets; ++i) {
        if (!g_targets[i].res.load()) {
            slot = i;
            break;
        }
        const uint64_t f = g_targets[i].scene_frame.load();
        const uint64_t age = f == kNever ? 0 : f;
        if (slot < 0 || age < oldest) {
            oldest = age;
            slot = i;
        }
    }
    if (slot >= 0) reset_target(g_targets[slot], res);
    return slot;
}

// ----------------------------------------------------------------------------------------------------
// Events
// ----------------------------------------------------------------------------------------------------

void on_init_pipeline(device* dev, pipeline_layout, uint32_t count, const pipeline_subobject* subobjects, pipeline pipe) {
    if (!dev || dev->get_api() != device_api::d3d12 || !pipe.handle) return;
    const uint8_t info = describe_pipeline(count, subobjects);
    if (!info) return;
    std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
    g_pipes[pipe.handle] = info;
}

void on_destroy_pipeline(device*, pipeline pipe) {
    std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
    g_pipes.erase(pipe.handle);
}

void on_bind_pipeline(command_list* cmd, pipeline_stage, pipeline pipe) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    s.pipeline = pipe.handle;
    std::shared_lock<std::shared_mutex> lock(g_pipe_mutex);
    const auto it = g_pipes.find(pipe.handle);
    s.info = it != g_pipes.end() ? it->second : 0;
}

// Render target 0 changed to `res`.
void bind_target(command_list* cmd, ListState& s, uint64_t res) {
    flush_run(s);
    s.bound = res;
    s.target = find_target(res);
    s.cand = 0;
    if (!res) return;
    if (g_settings.no_bridge_enable) {
        const uint64_t raw = no_bridge::hudless_ptr();
        const uint64_t resolved = no_bridge::hudless_resolved_ptr();
        if (res == raw || (resolved && res == resolved)) {
            no_bridge::note_hudless_barrier(res, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    const uint64_t frame = g_warp.present_count();
    const bool trace = tracing(frame);
    const bool patterns = patterns_on();
    if (!trace && (s.target >= 0 || !patterns)) return;
    device* dev = cmd->get_device();
    const resource_desc d = dev->get_resource_desc(resource{res});
    if (s.target < 0 && !screen_sized(d)) return;
    if (trace) {
        s.run_res = res;
        s.run_frame = frame;
        s.run_pipeline = 0;
        describe(s.run_name, sizeof(s.run_name), dev, res);
        s.trace_dispatches = true;  // a list working on screen-sized textures (after the upscaler)
    }
    if (s.target < 0 && patterns && d.texture.samples == 1 && d.texture.levels == 1 && d.texture.depth_or_layers == 1 &&
        format_to_typeless(d.texture.format) == format_to_typeless(format(g_bb_format.load())))
        s.cand = res;
}

void on_bind_render_targets(command_list* cmd, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    s.dsv = dsv.handle != 0;
    const uint64_t res = count && rtvs && rtvs[0].handle ? cmd->get_device()->get_resource_from_view(rtvs[0]).handle : 0;
    bind_target(cmd, s, res);
}

bool on_begin_render_pass(command_list* cmd, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds,
                          render_pass_flags) {
    if (!watching()) return false;
    ListState& s = list_state(cmd);
    s.in_pass = true;
    s.dsv = ds && ds->view.handle;
    const uint64_t res = count && rts && rts[0].view.handle ? cmd->get_device()->get_resource_from_view(rts[0].view).handle : 0;
    bind_target(cmd, s, res);
    return false;
}

bool on_end_render_pass(command_list* cmd) {
    if (!watching()) return false;
    list_state(cmd).in_pass = false;
    return false;
}

void on_reset_command_list(command_list* cmd) {
    if (t_hud_draw.list == cmd) t_hud_draw.copy(nullptr, 0);
    if (t_list.cmd == cmd) {
        flush_run(t_list);
        t_list = ListState{};
        t_list.cmd = cmd;
    }
}

void on_draw_any(command_list* cmd, bool full_screen) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    const bool known = (s.info & kKnown) != 0;
    const bool depth_tested = s.dsv && (s.info & kDepthTest);
    const uint8_t blend = s.info & kBlendMask;
    if (s.run_res) {
        if (!s.run_draws) s.run_pipeline = s.pipeline;
        ++s.run_draws;
        if (!known)
            ++s.run_unknown;
        else if (depth_tested)
            ++s.run_depth;
        else if (blend == kBlendAlpha)
            ++s.run_alpha;
        else if (blend == kBlendOff && full_screen)
            ++s.run_full;
    }
    if (t_hud_draw.rendering)
        t_hud_draw.draw(cmd, s.bound, known && !depth_tested && !s.in_pass && blend == kBlendAlpha);
    if (!known || depth_tested || !patterns_on()) return;  // depth-tested draws are 3D geometry, not HUD
    const uint64_t frame = g_warp.present_count();

    if (s.target < 0) {
        // A texture of the back buffer's size and format receives a full-screen picture.
        if (s.cand && full_screen && blend == kBlendOff) {
            s.target = add_composite(s.cand);
            s.cand = 0;
            if (s.target >= 0) {
                g_targets[s.target].scene_frame = frame;
                g_targets[s.target].scene_pipeline = s.pipeline;
                g_targets[s.target].drawn_full_screen = true;
            }
        }
        return;
    }
    Target& t = g_targets[s.target];
    const bool back_buffer = s.target < kFinalBase;
    const bool composite = s.target >= kCompositeBase;

    if (blend == kBlendOff) {
        if (!full_screen) return;
        // The full picture is (re)drawn. If it was already copied in this frame by the same pass,
        // that copy came too early (what looked like HUD was part of the picture).
        if (t.captured_frame.load() == frame && t.scene_pipeline.load() == s.pipeline) {
            g_warp.invalidate_capture(back_buffer ? HudSource::pattern_backbuffer : HudSource::pattern_final);
            t.captured_frame = kNever;
            ++g_invalidated;
        }
        t.scene_frame = frame;
        t.scene_pipeline = s.pipeline;
        t.drawn_full_screen = true;
        return;
    }
    // Composites are only copied before compute shaders change them (they may never reach the screen).
    if (composite || s.in_pass || blend != kBlendAlpha || t.captured_frame.load() == frame) return;
    // The back buffer holds this frame's picture only once it was drawn or copied there. A game texture
    // that is never drawn full screen is written by compute shaders, which are not tracked.
    const bool picture_ready = t.scene_frame.load() == frame || (!back_buffer && !t.drawn_full_screen.load());
    if (!picture_ready) return;
    if (!back_buffer && t.seen_frame.load() + 240 < frame) return;  // no longer copied to the screen
    capture(cmd, s.target, D3D12_RESOURCE_STATE_RENDER_TARGET, frame, false);
}

bool on_draw(command_list* cmd, uint32_t vertices, uint32_t instances, uint32_t, uint32_t) {
    on_draw_any(cmd, (vertices == 3 || vertices == 4) && instances == 1);
    return false;
}

bool on_draw_indexed(command_list* cmd, uint32_t indices, uint32_t instances, uint32_t, int32_t, uint32_t) {
    on_draw_any(cmd, (indices == 3 || indices == 6) && instances == 1);
    return false;
}

bool on_dispatch(command_list* cmd, uint32_t x, uint32_t y, uint32_t z) {
    if (!watching()) return false;
    const uint64_t frame = g_warp.present_count();
    if (!tracing(frame)) return false;
    ListState& s = list_state(cmd);
    flush_run(s);
    if (s.trace_dispatches)
        trace_line(frame, "dispatch %ux%ux%u groups, pipeline %llx", x, y, z, static_cast<unsigned long long>(s.pipeline));
    return false;
}

void on_barrier(command_list* cmd, uint32_t count, const resource* resources, const resource_usage* old_states, const resource_usage* new_states) {
    if (!watching() || !resources || !old_states || !new_states) return;
    if (g_settings.no_bridge_enable) {
        const uint64_t raw = no_bridge::hudless_ptr();
        const uint64_t resolved = no_bridge::hudless_resolved_ptr();
        if (raw || resolved) {
            for (int i = 0; i < count; ++i) {
                const uint64_t h = resources[i].handle;
                if (h == raw || (resolved && h == resolved)) {
                    const uint32_t after = uint32_t(new_states[i]);
                    const uint32_t d3d_state = (after & kSpecialUsage) ? 0u : (after & 0x3FFFu);
                    no_bridge::note_hudless_barrier(h, d3d_state);
                }
            }
        }
    }
    const uint64_t frame = g_warp.present_count();
    const bool trace = tracing(frame);
    const bool patterns = patterns_on();
    if (!trace && !patterns) return;
    ListState& s = list_state(cmd);
    if (trace) flush_run(s);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t res = resources[i].handle;
        if (!res) continue;
        const uint32_t before = uint32_t(old_states[i]), after = uint32_t(new_states[i]);
        if (trace && traced_resource(cmd->get_device(), res)) {
            char name[128];
            describe(name, sizeof(name), cmd->get_device(), res);
            trace_line(frame, "barrier %s: 0x%X -> 0x%X", name, before, after);
            s.trace_dispatches = true;
        }
        if (!patterns) continue;
        const bool special_before = (before & kSpecialUsage) != 0, special_after = (after & kSpecialUsage) != 0;
        const bool rt_before = !special_before && (before & uint32_t(resource_usage::render_target));
        // A swap-chain wrapper may never copy the original target to a real back
        // buffer once interpolation starts. Do not depend on the finals cache here.
        if (t_hud_draw.target == res && t_hud_draw.list == cmd) {
            if (before == uint32_t(resource_usage::copy_dest) && after == uint32_t(resource_usage::render_target)) {
                t_hud_draw.begin(cmd, res);
            } else {
                if (rt_before && !s.in_pass && t_hud_draw.finished(cmd, res) &&
                    (after == uint32_t(resource_usage::general) || after == uint32_t(resource_usage::present) ||
                     after == uint32_t(resource_usage::copy_source))) {
                    const auto state = special_after ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_SOURCE;
                    if (g_warp.capture_hud_draw(reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native()),
                                                reinterpret_cast<ID3D12Resource*>(res), state) && trace)
                        trace_line(frame, "copied the finished UI draw before interpolation");
                }
                t_hud_draw.copy(nullptr, 0);
            }
        }
        const int ti = find_target(res);
        if (ti < 0) continue;
        Target& t = g_targets[ti];
        const bool srv_before = !special_before && (before & uint32_t(resource_usage::shader_resource));
        const bool uav_before = !special_before && (before & uint32_t(resource_usage::unordered_access));
        const bool uav_after = !special_after && (after & uint32_t(resource_usage::unordered_access));
        const bool rt_after = !special_after && (after & uint32_t(resource_usage::render_target));
        if ((rt_before || srv_before) && uav_after && !uav_before) {
            // A compute pass may be about to blend the HUD onto the finished picture.
            // The event comes after the barrier, so the texture is already an unordered-access resource.
            if (t.scene_frame.load() == frame && t.captured_frame.load() != frame)
                capture(cmd, ti, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, frame, true);
        } else if (uav_before && !uav_after && rt_after) {
            // Compute shaders wrote the picture; draws follow.
            if (t.captured_frame.load() != frame) {
                t.scene_frame = frame;
                t.scene_pipeline = 0;
            }
        } else if (rt_before && !rt_after && !uav_after && ti >= kFinalBase) {
            // Drawing into a game texture that reaches the screen is finished (it is read next): this frame's picture.
            if (t.captured_frame.load() != frame) {
                t.scene_frame = frame;
                t.scene_pipeline = 0;
            }
        }
    }
}

bool on_clear_render_target_view(command_list* cmd, resource_view rtv, const float color[4], uint32_t, const rect*) {
    if (!watching()) return false;
    const uint64_t frame = g_warp.present_count();
    const bool trace = tracing(frame);
    if (!trace && !(t_hud_draw.rendering && t_hud_draw.list == cmd)) return false;
    device* dev = cmd->get_device();
    const uint64_t res = dev->get_resource_from_view(rtv).handle;
    if (t_hud_draw.list == cmd && t_hud_draw.target == res) t_hud_draw.copy(nullptr, 0);
    if (!trace || !traced_resource(dev, res)) return false;
    ListState& s = list_state(cmd);
    flush_run(s);
    char name[128];
    describe(name, sizeof(name), dev, res);
    trace_line(frame, "clear %s to (%.3f, %.3f, %.3f, %.3f)", name, color ? color[0] : 0.0f, color ? color[1] : 0.0f, color ? color[2] : 0.0f,
               color ? color[3] : 0.0f);
    return false;
}

void add_final(uint64_t res, uint64_t frame) {
    int slot = -1;
    uint64_t oldest = kNever;
    for (int i = kFinalBase; i < kCompositeBase; ++i) {
        const uint64_t r = g_targets[i].res.load();
        if (!r) {
            slot = i;
            break;
        }
        if (g_targets[i].seen_frame.load() < oldest) {
            oldest = g_targets[i].seen_frame.load();
            slot = i;
        }
    }
    if (slot < 0) return;
    reset_target(g_targets[slot], res);
    g_targets[slot].seen_frame = frame;
}

// A copy into a back buffer: its source is the game's finished picture.
void on_copy_to(command_list* cmd, uint64_t src, uint64_t dst, bool full_copy = true) {
    const uint64_t frame = g_warp.present_count();
    if (t_hud_draw.tagged && patterns_on()) {
        if (ms_since(t_hud_draw.tagged) > 100.0)
            t_hud_draw = {};
        else if (full_copy)
            t_hud_draw.copy(cmd, dst);
        else if (dst == t_hud_draw.target)
            t_hud_draw.copy(nullptr, 0);
    }
    if (tracing(frame) && (traced_resource(cmd->get_device(), src) || traced_resource(cmd->get_device(), dst))) {
        ListState& s = list_state(cmd);
        flush_run(s);
        char a[128], b[128];
        describe(a, sizeof(a), cmd->get_device(), src);
        describe(b, sizeof(b), cmd->get_device(), dst);
        trace_line(frame, "copy %s -> %s", a, b);
    }
    const int ti = find_target(dst);
    if (ti < 0) return;
    Target& t = g_targets[ti];
    t.scene_frame = frame;
    t.scene_pipeline = 0;
    if (ti >= kFinalBase || !src) return;
    const int si = find_target(src);
    if (si >= kFinalBase && si < kCompositeBase) {
        g_targets[si].seen_frame = frame;
        return;
    }
    if (si >= 0 && si < kFinalBase) return;
    if (si >= kCompositeBase) reset_target(g_targets[si], 0);  // it is a final texture
    const resource_desc d = cmd->get_device()->get_resource_desc(resource{src});
    if (screen_sized(d) && d.texture.samples == 1) add_final(src, frame);
}

bool on_copy_resource(command_list* cmd, resource src, resource dst) {
    if (watching()) on_copy_to(cmd, src.handle, dst.handle);
    return false;
}

bool on_copy_texture_region(command_list* cmd, resource src, uint32_t src_sub, const subresource_box* src_box, resource dst, uint32_t dst_sub,
                            const subresource_box* dst_box, filter_mode) {
    if (!watching() || dst_sub != 0) return false;
    if (src_sub != 0 || (src_box && (src_box->left || src_box->top || src_box->right != g_bb_w.load() ||
                                    src_box->bottom != g_bb_h.load()))) {
        if (dst.handle == t_hud_draw.target && t_hud_draw.list == cmd) t_hud_draw.copy(nullptr, 0);
        return false;
    }
    on_copy_to(cmd, src.handle, dst.handle, !dst_box ||
               (!dst_box->left && !dst_box->top && dst_box->right == g_bb_w.load() && dst_box->bottom == g_bb_h.load()));
    return false;
}

void on_destroy_resource(device*, resource res) {
    if (!res.handle) return;
    no_bridge::invalidate_hudless(res.handle);
    for (int i = kFinalBase; i < kTargets; ++i)
        if (g_targets[i].res.load() == res.handle) reset_target(g_targets[i], 0);
}

}  // namespace

void on_init_swapchain(swapchain* sc) {
    device* dev = sc ? sc->get_device() : nullptr;
    if (!dev || dev->get_api() != device_api::d3d12) return;
    const uint32_t n = std::min<uint32_t>(sc->get_back_buffer_count(), kBackBuffers);
    for (int i = 0; i < kTargets; ++i) reset_target(g_targets[i], 0);
    for (uint32_t i = 0; i < n; ++i) g_targets[i].res = sc->get_back_buffer(i).handle;
    if (n) {
        const resource_desc d = dev->get_resource_desc(sc->get_back_buffer(0));
        g_bb_w = d.texture.width;
        g_bb_h = d.texture.height;
        g_bb_format = uint32_t(d.texture.format);
    }
    g_active = n > 0;
}

void on_destroy_swapchain(swapchain*) {
    g_active = false;
    for (int i = 0; i < kTargets; ++i) reset_target(g_targets[i], 0);
}

void request_trace() { g_trace_request = true; }

void on_present(uint64_t frame) {
    if (g_trace_request.exchange(false)) {
        g_trace_lines = 0;
        g_trace_to = frame + 1 + kTraceFrames;
        g_trace_from = frame + 1;
        logf(Log::info, "trace: recording frames %llu to %llu (back buffer %ux%u, format %u); HUD copies so far: back buffer %llu, "
                        "final texture %llu, before compute %llu",
             static_cast<unsigned long long>(frame + 1), static_cast<unsigned long long>(frame + kTraceFrames), g_bb_w.load(), g_bb_h.load(),
             g_bb_format.load(), static_cast<unsigned long long>(g_captures_bb.load()), static_cast<unsigned long long>(g_captures_final.load()),
             static_cast<unsigned long long>(g_captures_compute.load()));
        for (int i = kFinalBase; i < kTargets; ++i)
            if (const uint64_t r = g_targets[i].res.load())
                logf(Log::info, "trace: known %s texture %llx (picture in frame %lld, copied in frame %lld)",
                     i < kCompositeBase ? "final" : "picture", static_cast<unsigned long long>(r),
                     static_cast<long long>(g_targets[i].scene_frame.load() == kNever ? -1 : int64_t(g_targets[i].scene_frame.load())),
                     static_cast<long long>(g_targets[i].captured_frame.load() == kNever ? -1 : int64_t(g_targets[i].captured_frame.load())));
        return;
    }
    const uint64_t from = g_trace_from.load();
    if (from == kNever) return;
    if (frame >= from && frame < g_trace_to.load()) trace_line(frame, "---- present ----");
    if (frame + 1 >= g_trace_to.load()) {
        const uint64_t lines = g_trace_lines.load();
        g_trace_last_lines = lines;
        g_trace_from = kNever;
        logf(Log::info, "trace: end, %llu lines%s", static_cast<unsigned long long>(lines), lines > kTraceBudget ? " (cut short)" : "");
    }
}

bool g_cmd_events_registered = false;

// Checks Reflex2Warp.ini at DLL attach time so ReShade never wraps D3D12 command lists, PSO binds,
// barriers, or draw calls across Unity's worker threads when NuclearOptionWarpBridge supplies explicit RTs.
bool want_command_list_hud_events() {
    std::wstring path = module_folder(self_module()) + L"Reflex2Warp.ini";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::wstring listed = listed_module_folder(self_module());
        if (!listed.empty() && GetFileAttributesW((listed + L"Reflex2Warp.ini").c_str()) != INVALID_FILE_ATTRIBUTES)
            path = listed + L"Reflex2Warp.ini";
    }
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const UINT nb = GetPrivateProfileIntW(L"Reflex2Warp", L"NoBridgeEnable", 1, path.c_str());
        if (nb != 0) return false;
        const UINT hp = GetPrivateProfileIntW(L"Reflex2Warp", L"HudPatterns", 0, path.c_str());
        return hp != 0;
    }
    // Default Settings::no_bridge_enable is true for NuclearOption-ATW.
    return false;
}

void register_events() {
    reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
    g_cmd_events_registered = want_command_list_hud_events();
    if (!g_cmd_events_registered) return;
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets);
    reshade::register_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
    reshade::register_event<reshade::addon_event::end_render_pass>(on_end_render_pass);
    reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
    reshade::register_event<reshade::addon_event::draw>(on_draw);
    reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
    reshade::register_event<reshade::addon_event::barrier>(on_barrier);
    reshade::register_event<reshade::addon_event::clear_render_target_view>(on_clear_render_target_view);
    reshade::register_event<reshade::addon_event::copy_resource>(on_copy_resource);
    reshade::register_event<reshade::addon_event::copy_texture_region>(on_copy_texture_region);
}

void unregister_events() {
    if (g_cmd_events_registered) {
        reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets);
        reshade::unregister_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
        reshade::unregister_event<reshade::addon_event::end_render_pass>(on_end_render_pass);
        reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
        reshade::unregister_event<reshade::addon_event::draw>(on_draw);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::unregister_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::unregister_event<reshade::addon_event::barrier>(on_barrier);
        reshade::unregister_event<reshade::addon_event::clear_render_target_view>(on_clear_render_target_view);
        reshade::unregister_event<reshade::addon_event::copy_resource>(on_copy_resource);
        reshade::unregister_event<reshade::addon_event::copy_texture_region>(on_copy_texture_region);
        g_cmd_events_registered = false;
    }
    reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
}

Status status() {
    Status s;
    s.captures_backbuffer = g_captures_bb.load();
    s.captures_final = g_captures_final.load();
    s.captures_compute = g_captures_compute.load();
    s.invalidated = g_invalidated.load();
    for (int i = kFinalBase; i < kCompositeBase; ++i)
        if (g_targets[i].res.load()) ++s.finals_known;
    for (int i = kCompositeBase; i < kTargets; ++i)
        if (g_targets[i].res.load()) ++s.composites_known;
    s.tracing = g_trace_from.load() != kNever;
    s.trace_lines = s.tracing ? g_trace_lines.load() : g_trace_last_lines.load();
    std::shared_lock<std::shared_mutex> lock(g_pipe_mutex);
    s.pipelines_known = g_pipes.size();
    return s;
}

}  // namespace r2w::hud
