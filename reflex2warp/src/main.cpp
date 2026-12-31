// Reflex2Warp: NVIDIA Reflex 2 Frame Warp for DLSS games, as a ReShade add-on.
// Single-player games only: the add-on hooks the game's NVIDIA libraries.
#include "rs.h"
#include "camera.h"
#include "hooks.h"
#include "hud_capture.h"
#include "input_client.h"
#include "no_bridge.h"
#include "settings.h"
#include "ue4_view.h"
#include "warp.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>

extern "C" __declspec(dllexport) const char* NAME = "Reflex2Warp";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Nuclear Option 6-DoF Cockpit Asynchronous Timewarp (v0.10.1), built on Reflex2Warp by JeanueOW. "
    "Standalone vendor-agnostic O(1) HLSL 6-DoF Layer-1 warper + 4-layer cockpit composition — "
    "runs natively without DLSS, Streamline, NGX, or nvngx_latewarp.dll (with optional legacy Latewarp A/B).";

// v0.10.0 Phase 2: Deterministic Unity render-thread frame-ID handshake (CommandBuffer.IssuePluginEventAndData).
extern "C" __declspec(dllexport) void __stdcall NoAtwRenderEvent(int eventId, void* /*data*/) {
    if (eventId > 0) {
        r2w::no_bridge::note_render_event(static_cast<uint32_t>(eventId), r2w::qpc_now());
    }
}

namespace r2w {

namespace {
HMODULE g_module = nullptr;
bool g_started = false;
bool g_settings_dirty = false;
int64_t g_settings_changed_qpc = 0;

// A generated present can arrive on a different thread during the handoff.
// Both callbacks use the same frame, capture and submission slots. Never
// block a nested present while the outer one is flushing ReShade's queue.
std::atomic_flag g_presenting = ATOMIC_FLAG_INIT;
struct PresentGuard {
    const bool entered = !g_presenting.test_and_set(std::memory_order_acquire);
    ~PresentGuard() {
        if (entered) g_presenting.clear(std::memory_order_release);
    }
};
}  // namespace

HMODULE self_module() { return g_module; }

void logf(Log level, const char* fmt, ...) {
    char text[1024];
    const int prefix = std::snprintf(text, sizeof(text), "Reflex2Warp: ");
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text + prefix, sizeof(text) - size_t(prefix), fmt, args);
    va_end(args);
    reshade::log::message(static_cast<reshade::log::level>(level), text);
}

namespace {

void start() {
    if (g_started) return;
    g_started = true;
    load_settings();
    hooks::init();
    if (!g_input.start()) logf(Log::warning, "mouse helper: %s", g_input.status());
}

// ----------------------------------------------------------------------------------------------------
// Events
// ----------------------------------------------------------------------------------------------------

void on_init_swapchain(reshade::api::swapchain* swapchain, bool) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    start();
    ue4::attach(swapchain->get_device());
    hud::on_init_swapchain(swapchain);
    g_warp.on_init_swapchain(swapchain);
}

void on_destroy_swapchain(reshade::api::swapchain* swapchain, bool) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    ue4::suspend();
    hud::on_destroy_swapchain(swapchain);
    g_warp.on_destroy_swapchain(swapchain);
}

void on_destroy_device(reshade::api::device* device) {
    ue4::detach(device);
    if (device && device->get_api() == reshade::api::device_api::d3d12) g_warp.on_destroy_device(device);
}

void on_init_command_list(reshade::api::command_list* cmd_list) { g_warp.on_init_command_list(cmd_list); }

bool game_in_foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

void on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*, const reshade::api::rect*,
                uint32_t, const reshade::api::rect*) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    const PresentGuard guard;
    if (!guard.entered) return;
    start();
    g_input.poll();
    static bool trace_down = false;
    const int vk = g_settings.trace_key;
    const bool down = vk > 0 && vk < 256 && (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down && !trace_down && game_in_foreground()) hud::request_trace();
    trace_down = down;
    hud::on_present(g_warp.present_count());
    g_warp.on_present(queue, swapchain);
}

// After ReShade's effects and overlay: the own presentation captures the frame here.
void on_reshade_present(reshade::api::effect_runtime* runtime) {
    const PresentGuard guard;
    if (guard.entered) g_warp.on_reshade_present(runtime);
}

// ----------------------------------------------------------------------------------------------------
// Settings panel (ReShade overlay, Add-ons tab)
// ----------------------------------------------------------------------------------------------------

void changed(bool c) {
    if (!c) return;
    g_settings_dirty = true;
    g_settings_changed_qpc = qpc_now();
}

const char* key_name(int vk) {
    static char name[32];
    if (vk >= VK_F1 && vk <= VK_F24) {
        std::snprintf(name, sizeof(name), "F%d", vk - VK_F1 + 1);
        return name;
    }
    std::snprintf(name, sizeof(name), "key 0x%02X", vk);
    return name;
}

void yes_no(const char* label, bool ok, const char* yes = "yes", const char* no = "no") {
    ImGui::Text("%s", label);
    ImGui::SameLine();
    ImGui::TextColored(ok ? ImVec4(0.4f, 0.9f, 0.4f, 1.0f) : ImVec4(1.0f, 0.55f, 0.3f, 1.0f), "%s", ok ? yes : no);
}

const ImVec4 kGood(0.4f, 0.9f, 0.4f, 1.0f), kWarn(1.0f, 0.55f, 0.3f, 1.0f);

void draw_third_person_settings(Settings& s) {
    ImGui::SeparatorText("Third-person games");
    ImGui::BeginDisabled(!s.use_depth || s.weapon_mask);
    changed(ImGui::Checkbox("Reduce character ghosting", &s.protect_character));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Keep the character steady during turns and sideways movement.\n"
                          "Works even with background motion smoothing off. Requires game depth.");

    const bool movement = s.follow_game_camera && s.warp_movement;
    ImGui::BeginDisabled(!movement);
    changed(ImGui::Checkbox("Smooth background motion as you move", &s.warp_movement_third_person));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Enable this in third-person games to smooth the scenery as you walk, run or strafe.\n"
                          "With it off, Frame Warp only follows camera turns in third person.");

    if (s.protect_character && !s.use_depth)
        ImGui::TextWrapped("Reducing character ghosting needs game depth in Advanced > Camera.");
    else if (s.protect_character && s.weapon_mask)
        ImGui::TextWrapped("The first-person weapon mask in Advanced > HUD and weapon replaces character ghosting reduction.");
    if (!s.follow_game_camera)
        ImGui::TextWrapped("Camera following is off in Advanced > Camera.");
    else if (!s.warp_movement)
        ImGui::TextWrapped("Warp for movement is off in Advanced > Camera.");
}

void draw_clean_warp(Settings& s) {
    const char* modes[] = {"Off", "Auto (default)", "Prefer for small turns"};
    int mode = std::clamp(s.clean_warp, 0, 2);
    if (ImGui::Combo("Clean warp (experimental)", &mode, modes, 3, -1)) {
        s.clean_warp = mode;
        changed(true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("May reduce dotted edges on small turns. Large turns and parallax keep late updates.\n"
                          "Auto requires recorded input at the target time. Prefer can also use a predicted view\n"
                          "and may increase input latency. Off keeps late updates on every frame.");
}

void draw_route_status(const WarpStatus& st, const Settings& s) {
    if (!s.enabled || s.clean_warp <= 0 || st.route_share[0] < 0.0f) return;
    ImGui::Text("Clean warp (last active second)  %.0f%%", st.route_share[0] * 100.0f);
    static const char* const reasons[] = {"", "off", "large turn", "parallax", "live or predicted input",
                                          "no character mask", "invalid camera", "runtime rejected fixed cameras", "consistent depth edges"};
    static_assert(sizeof(reasons) / sizeof(*reasons) == kRoutes);
    const float* most = std::max_element(st.route_share + 1, st.route_share + kRoutes);
    if (*most >= 0.005f) {
        ImGui::TextDisabled("Most common reason for late updates  %s (%.0f%%)", reasons[most - st.route_share], *most * 100.0f);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip()) {
            for (int i = 1; i < kRoutes; ++i)
                if (st.route_share[i] >= 0.005f) ImGui::Text("%s  %.0f%%", reasons[i], st.route_share[i] * 100.0f);
            ImGui::EndTooltip();
        }
    }
}

void draw_overlay(reshade::api::effect_runtime*) {
    const WarpStatus st = g_warp.status();
    const hooks::Info& info = hooks::g_info;
    Settings& s = g_settings;

    // Main settings
    const auto& stats = st.fg_stats;
    if (st.fg_active && stats.pictures) {
        const float percent = 100.0f / stats.pictures;
        const bool good = stats.corrected >= 0.95f * stats.pictures && (!s.hud_enable || stats.hud >= 0.95f * stats.pictures);
        ImGui::TextColored(good ? kGood : kWarn, "Last second: %.0f%% warped, %u skipped", stats.corrected * percent,
                           stats.pictures - stats.corrected);
        if (s.hud_enable) {
            ImGui::SameLine();
            ImGui::Text(" | HUD separated on %.0f%%", stats.hud * percent);
        }
    } else if (st.fg_active) {
        ImGui::TextDisabled("Measuring Frame Warp and HUD separation...");
    } else {
        ImGui::TextColored(st.warping ? kGood : ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", st.state);
    }
    changed(ImGui::Checkbox("Frame Warp on", &s.enabled));
    ImGui::SameLine();
    ImGui::TextDisabled("(%s toggles)", key_name(s.toggle_key));
    ImGui::TextWrapped("Single-player games only. Turn DLSS (super resolution) on; DLSS Frame Generation can stay on. Borderless or windowed mode.");
    {
        const char* modes[] = {"In the game's frames (game frame rate)",
                               s.present_fps_cap > 0 ? "Own presentation (custom rate)" : "Own presentation (display refresh rate)"};
        int mode = s.present_mode != 0 ? 1 : 0;
        if (ImGui::Combo("Presentation", &mode, modes, 2, -1)) {
            s.present_mode = mode;
            changed(true);
        }
        const bool own = s.present_mode && !st.rtss_fallback;
        if (s.present_mode && st.rtss_fallback) {
            ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
            ImGui::TextWrapped("RTSS detected. Windows composition is unavailable. Using \"In the game's frames\" temporarily. "
                               "Switch presentation modes to retry.");
            ImGui::PopStyleColor();
        } else if (st.fg_on) {
            ImGui::PushStyleColor(ImGuiCol_Text, own ? ImVec4(1.0f, 0.84f, 0.25f, 1.0f) : kGood);
            if (own)
                ImGui::TextWrapped("DLSS Frame Generation detected. We recommend switching to \"In the game's frames\" for lower input latency.");
            else
                ImGui::TextWrapped("DLSS Frame Generation detected. \"In the game's frames\" is selected, as recommended for lower input latency.");
            ImGui::PopStyleColor();
        }
        if (st.fg_on) {
            ImGui::TextWrapped("Frame Generation uses automatic timing. Fast turns are limited to reduce stretching at the edges. "
                               "Latency reduction applies when Frame Generation is off.");
        } else {
            float percent = s.latency_reduction * 100.0f;
            if (ImGui::SliderFloat("Latency reduction", &percent, 0.0f, 100.0f, percent < 0.5f ? "0%% (smoothest)" : "%.0f%%", 0)) {
                s.latency_reduction = std::clamp(percent / 100.0f, 0.0f, 1.0f);
                changed(true);
            }
            if (!own)
                ImGui::TextWrapped("0%% turns each frame towards newer input by one game frame at most (up to 16.7 ms), which keeps "
                                   "stretched edges small. Higher values aim closer to the latest input: lower latency, but fast turns "
                                   "stretch and mirror the screen's edges and can show near objects twice.");
            else if (st.relative_depth && s.follow_game_camera)
                ImGui::TextWrapped("At 0%% the view follows estimated background turns when possible. Higher values use more "
                                   "mouse input. Set the field of view and calibrate the mouse for accurate turns.");
            else
                ImGui::TextWrapped("0%% fills in camera motion between game frames. Higher values aim closer to the latest input "
                                   "and may stretch edges and the HUD. Direct DLSS limits prediction to reduce sudden jumps.");
        }
    }

    draw_third_person_settings(s);

    if (ImGui::CollapsingHeader("Status", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (st.overlay_mode) {
            if (st.fg_on) ImGui::Text("Game (Reflex) %.0f fps, including FG %.0f fps", st.game_fps, st.picture_fps);
            else ImGui::Text("Game %.0f fps", st.game_fps);
            ImGui::SameLine();
            ImGui::Text("  |  %s %.0f submissions/s", !st.overlay_shown && st.presented_fps > 0 ? "Last active Warp" : "Warp", st.presented_fps);
            if (st.refresh_hz > 0) {
                ImGui::SameLine();
                ImGui::TextDisabled("  |  Refresh %.0f Hz", st.refresh_hz);
            }
            if (st.composed_fps >= 0)
                ImGui::Text("Windows composition  |  %.0f distinct presents/s, %.0f skipped/s", st.composed_fps, st.skipped_fps);
            if (st.overlay_shown) {
                const bool few = st.shown_fps < 0.7f * std::min(st.picture_fps, st.presented_fps);
                ImGui::TextColored(few ? kWarn : kGood, "Distinct pictures used %.0f/s", st.shown_fps);
                ImGui::SameLine();
                ImGui::TextColored(st.late_share > 0.05f ? kWarn : kGood, "  late frames %.0f%%", st.late_share * 100.0f);
                ImGui::SameLine();
                ImGui::TextDisabled("  (frame delay %.0f ms, the presenter aims %.0f ms back)", st.show_delay_ms, st.aim_delay_ms);
            }
            if (st.overlay_shown && st.gpu_work_ms > 0.0f)
                ImGui::TextDisabled("  presenter GPU work: starts %.1f ms after it is submitted (90%%: %.1f ms), takes %.2f ms; %d frame%s queued ahead",
                                    st.gpu_wait_ms, st.gpu_wait_hi_ms, st.gpu_work_ms, st.queued_frames, st.queued_frames == 1 ? "" : "s");
            if (st.late_share > 0.05f && st.overlay_shown)
                ImGui::TextWrapped("Frequent late submissions. Try lowering the Warp rate or leaving more GPU time free by limiting the game's frame rate.");
        } else if (st.fg_on) {
            ImGui::Text("Game (Reflex) %.0f fps, including FG %.0f fps", st.game_fps, st.picture_fps);
        } else {
            ImGui::Text("Game %.0f fps", st.game_fps);
        }
        {
            const int follow = camera::follows_mouse();
            ImGui::Text("Game camera:");
            ImGui::SameLine();
            if (st.ue4_camera && st.direct_matched)
                ImGui::TextColored(kGood, "UE4 view matrices");
            else if (st.relative_depth)
                ImGui::TextDisabled("DLSS relative depth (no camera matrices)");
            else if (follow < 0 && (st.direct_camera || st.camera_match))
                ImGui::TextDisabled("waiting for camera motion and player input");
            else if (follow < 0)
                ImGui::TextDisabled("no game camera data (sensitivity and field of view come from the Advanced settings)");
            else
                ImGui::TextColored(follow ? kGood : kWarn, "%s", camera::follow_reason());
            if (st.relative_depth) {
                const auto& t = st.turns;
                if (st.overlay_mode && s.follow_game_camera && s.latency_reduction < 1 && t.relative_pictures) {
                    ImGui::TextColored(t.estimated_pictures ? kGood : kWarn, "DLSS background in the last active second");
                    ImGui::Text("  %d pictures, %d sampled, %d used for estimated turns",
                                t.relative_pictures, t.sampled_pictures, t.estimated_pictures);
                    if (t.extra) ImGui::TextDisabled("  Turn changed by at least 0.25 px on %d/%d extra submissions", t.changed, t.extra);
                    if (!t.estimated_pictures)
                        ImGui::TextWrapped("Using mouse input. No consistent background turn was available.");
                } else if (st.overlay_mode && s.follow_game_camera && s.latency_reduction < 1 && st.background_motion && st.turn_source == 4)
                    ImGui::TextColored(kGood, "Background turn estimated from DLSS motion vectors");
                else if (st.overlay_mode && s.follow_game_camera && st.background_motion && s.latency_reduction < 1)
                    ImGui::TextDisabled("DLSS motion sampled. Using mouse input when the estimate is unavailable.");
                else
                    ImGui::TextDisabled("Using mouse input for turns. Check sensitivity and FOV in Advanced.");
                if (s.follow_game_camera && s.warp_movement)
                    ImGui::TextWrapped("Walking and strafing need camera positions. Only turns are available here.");
            } else if (((st.overlay_mode && st.overlay_shown) || (!st.overlay_mode && s.enabled)) && st.turn_source) {
                const char* sources[] = {"", "the mouse",
                                         st.movement_warped ? "the game's camera (turning and movement)"
                                         : st.pivot > 0.0f  ? "the game's camera (turning around the character)"
                                                            : "the game's camera (turning)",
                                         "the game's camera, and the mouse past it", "estimated background motion",
                                         "Nuclear Option 6-DoF aircraft bridge"};
                ImGui::SameLine();
                ImGui::TextDisabled("  (last warp followed %s)", sources[std::clamp(st.turn_source, 0, 5)]);
            }
        }
        if (st.direct_camera) {
            const char* source = st.ue4_camera ? "UE4 view" : "Direct DLSS";
            if (!st.direct_matched && s.follow_game_camera)
                ImGui::TextColored(kWarn, "%s  |  No matching camera. Skipping this correction.", source);
            else if (st.depth_source == DepthSource::none)
                ImGui::TextColored(kWarn, "%s  |  No matching depth. Small turns only.", source);
            else
                ImGui::TextDisabled("%s  |  Camera and depth paired. Fast turns are limited to reduce stretching.", source);
            const auto& t = st.turns;
            if (s.follow_game_camera && (!st.overlay_mode || s.latency_reduction == 0.0f) && t.count) {
                if (st.overlay_mode)
                    ImGui::Text("Last active second  |  Turn changes >= 0.25 px on %d/%d extra submissions", t.changed, t.extra);
                else
                    ImGui::Text("Last active second  |  Turns >= 0.25 px at submission on %d/%d frames", t.active, t.count);
                ImGui::Text("Peak turn %.3f deg (est. %.1f px at centre)  |  Missing views %d/%d",
                            t.peak, t.peak_px, t.missing, t.count);
                if (st.ue4_camera && st.overlay_mode && st.movement_warped)
                    ImGui::Text("Camera travel  |  %d/%d repeats advanced, peak %.2f%% of orbit radius",
                                t.moved, t.extra, 100.0f * t.peak_move);
            }
        }
        ImGui::Text("Sensitivity: %.4f deg per count horizontally, %.4f vertically%s", std::fabs(st.sens_yaw), std::fabs(st.sens_pitch),
                    st.sens_pitch > 0.0f ? " (inverted)" : "");
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", st.sens_source);
        ImGui::Text("Field of view: %.1f deg vertically%s", st.vfov_deg, st.camera_match && s.auto_fov ? " (from the game)" : " (Advanced settings)");
        {
            const char* sources[] = {"none (the warp turns around the camera only)", "the game's (Streamline)", "the game's (from DLSS)"};
            const int ds = std::clamp(int(st.depth_source), 0, 2);
            ImGui::Text("Depth: %s", sources[ds]);
            if (st.pivot > 0.0f) {
                ImGui::SameLine();
                if (st.relative_depth) ImGui::Text("  relative character distance %.2f", st.pivot);
                else ImGui::Text("  third-person pivot %.2f units ahead%s", st.pivot, st.depth_pivot ? " (from scene depth)" : "");
            }
        }
        if (character_protection(s)) {
            if (st.character_mask)
                ImGui::Text("Last character mask  %s", st.character_motion ? "depth + motion vectors" : "depth only");
            else if (st.relative_depth)
                ImGui::TextWrapped(s.pivot_mode == 1 ? "Character mask off. The pivot is set to first person."
                                                     : "No character mask yet. Waiting for a stable foreground in DLSS depth.");
            else
                ImGui::TextWrapped("Character ghosting reduction is waiting for a third-person camera and depth data.");
        }
        draw_route_status(st, s);
        const char* hud = !s.hud_enable ? "off" : st.hud_guarded ? "waiting for a mask, showing the current picture without warp"
                          : st.hud_source == HudSource::none ? "no HUD separation" : hud_source_name(st.hud_source);
        ImGui::TextWrapped("HUD: %s", hud);
        if (s.hud_enable && st.hud_source == HudSource::streamline) {
            ImGui::SameLine();
            ImGui::TextDisabled(st.fg_reused_ui ? "(recent mask)" : st.fg_native_ui ? "(native UI alpha)" :
                                st.fg_paired_ui ? "(paired before interpolation)" : st.fg_on ? "(estimated original)" :
                                st.hud_stale ? "(tagged long ago)" :
                                st.hud_match == 2 ? "(this frame's)" : "(newest)");
        }
        if (s.hud_enable && st.hud_coverage >= 0.0f) {
            const bool good = st.hud_trusted && !st.big_ui;
            ImGui::TextColored(good ? kGood : kWarn, "Last HUD measurement  %.1f%% of the screen%s", st.hud_coverage * 100.0f,
                               st.big_ui ? " (large UI, warp paused)" : st.hud_trusted ? "" : " (over limit)");
        }
        if (st.fg_on) {
            if (!s.fg_support)
                ImGui::TextColored(kWarn, "DLSS Frame Generation is on: Frame Warp pauses (warping with it is off under Advanced).");
            else if (st.fg_steady)
                ImGui::TextColored(kGood, "DLSS Frame Generation: %ux", st.fg_size);
            else
                ImGui::TextColored(kWarn, "DLSS Frame Generation: waiting for stable frame markers");
        }

        ImGui::SeparatorText("Details");
        ImGui::Text("Frame Warp feature: %s", st.latewarp);
        yes_no("nvngx_latewarp.dll loaded by the game:", st.latewarp_dll_loaded);
        const wchar_t* folder = hooks::dlss_folder();
        if (folder && *folder) {
            char narrow[520];
            WideCharToMultiByte(CP_UTF8, 0, folder, -1, narrow, sizeof(narrow), nullptr, nullptr);
            ImGui::TextWrapped("DLSS folder (nvngx_latewarp.dll goes here): %s", narrow);
        } else {
            ImGui::TextWrapped("DLSS folder: nvngx_dlss.dll is not loaded yet.");
        }
        yes_no("NGX hooked:", info.ngx_hooked.load());
        ImGui::SameLine();
        ImGui::Text("  DLSS evaluations: %llu (last %.0f ms ago)", static_cast<unsigned long long>(info.dlss_calls.load()),
                    std::min(ms_since(info.dlss_qpc.load()), 99999.0));
        yes_no("Reflex markers:", info.marker_hooked.load() && info.marker_calls.load() > 0, "received", "none");
        ImGui::SameLine();
        ImGui::Text("  reference from markers this frame: %s", st.reference_from_markers ? "yes" : "no");
        if (st.ue4_camera && st.direct_matched) ImGui::TextDisabled("Streamline: no current camera constants. Using the UE4 view.");
        else if (st.relative_depth) ImGui::TextDisabled("Streamline: no current camera constants. Using DLSS depth.");
        else yes_no("Streamline:", info.sl_hooked.load() && info.sl_constants_calls.load() > 0, "camera constants received", "no constants");
        const auto ue = ue4::status();
        if (ue.listening)
            ImGui::Text("UE4 view: %u/%u DLSS frames matched, %u candidate views, %u buffers read",
                        ue.matches, ue.samples, ue.views, ue.reads);
        if (ue.listening && ue.samples > ue.matches)
            ImGui::TextDisabled("  Misses: no view %u, size %u, jitter %u, ambiguous %u, expired %u",
                                ue.no_view, ue.wrong_size, ue.wrong_jitter, ue.ambiguous, ue.expired);
        if (info.ngx_camera_calls.load() > 0) yes_no("DLSS camera matrices:", true, "received");
        const char* helper_status = g_input.status();
        yes_no("Mouse helper:", g_input.alive(), helper_status, helper_status);
        if (g_input.alive()) {
            ImGui::SameLine();
            ImGui::Text("  Motion events: %lld", static_cast<long long>(g_input.events()));
        }
        if (st.relative_depth) ImGui::Text("Frame %ux%u, camera pitch unknown, relative depth from this frame", st.width, st.height);
        else ImGui::Text("Frame %ux%u, camera pitch %.1f deg, camera data: %s", st.width, st.height, st.pitch_deg,
                         st.direct_matched ? (st.ue4_camera ? "UE4 view" : "direct DLSS") :
                         st.camera_match == 2 ? "this frame's" : st.camera_match == 1 ? "newest" : "none");
        ImGui::Text("Depth tag: %s", st.depth_source == DepthSource::dlss ? "DLSS depth copy" : st.depth_match == 2 ? "this frame's Streamline tag"
                                   : st.depth_match == 1 ? "newest Streamline tag" : "no Streamline tag");
        {
            int samples = 0;
            const float estimate = camera::pivot_estimate(&samples);
            if (!st.relative_depth) ImGui::Text("Third-person pivot estimate: %.2f units (%d turns measured)", estimate, samples);
            const camera::Sensitivity m = camera::measured();
            ImGui::Text("Measured sensitivity: horizontal %.5f (%d stretches), vertical %.5f (%d)", m.yaw, m.yaw_samples, m.pitch, m.pitch_samples);
        }
        if (st.overlay_mode) {
            yes_no("Own presentation:", st.overlay_shown, "shown", "not shown");
            ImGui::SameLine();
            ImGui::TextWrapped("(%s)", st.overlay);
            ImGui::TextWrapped("Presenter queue: %s (%llu submissions)", st.queue, static_cast<unsigned long long>(st.presented));
        }
        if (st.fg_on && stats.pictures) {
            ImGui::Text("Last active second: %u/%u groups matched by camera, others timed by markers", stats.matched, stats.groups);
            ImGui::Text("FG pictures: %u/%u %s, %u with HUD separation, %u using previous depth",
                        stats.corrected, stats.pictures, st.overlay_mode ? "ready for correction" : "warped", stats.hud, stats.bridged);
        }
        const hud::Status hs = hud::status();
        ImGui::Text("HUD copies: back buffer %llu, final texture %llu, before compute %llu, dropped %llu; Streamline HUD-less tags %llu",
                    static_cast<unsigned long long>(hs.captures_backbuffer), static_cast<unsigned long long>(hs.captures_final),
                    static_cast<unsigned long long>(hs.captures_compute), static_cast<unsigned long long>(hs.invalidated),
                    static_cast<unsigned long long>(info.sl_tag_calls.load()));
        ImGui::Text("Frames warped: %llu, recording %.2f ms, %s device", static_cast<unsigned long long>(st.frames_warped), st.record_ms,
                    st.proxy_device ? "ReShade proxy" : "native");
        ImGui::SetItemTooltip("Counts each picture submitted with a valid warp view once, including generated pictures.\n"
                              "Repeated refreshes of the same picture do not increase this count. A still camera can give zero motion.");
        {
            const no_bridge::Status nb = no_bridge::status();
            yes_no("Nuclear Option 6-DoF bridge:", nb.connected && nb.active,
                   nb.cockpit ? "active (cockpit)" : "active",
                   nb.connected ? "connected (idle)" : "not connected");
            if (nb.connected) {
                ImGui::TextDisabled("  mode=%d rb=%d epoch=%u age=%.1f ms | |w|=%.1f deg/s | |v|=%.1f m/s | extraps=%llu",
                                    nb.camera_mode, int(nb.has_rb), nb.origin_epoch, nb.age_ms,
                                    nb.omega_deg_s, nb.speed_m_s, static_cast<unsigned long long>(nb.extrapolations));
            }
        }
    }

    if (!ImGui::CollapsingHeader("Advanced", 0)) {
        if (g_settings_dirty && ms_since(g_settings_changed_qpc) > 500.0) {
            save_settings();
            g_settings_dirty = false;
        }
        return;
    }
    ImGui::Indent();

    if (ImGui::CollapsingHeader("Frame generation and artefacts", 0)) {
        {
            const char* engines[] = {"Custom HLSL (v0.10.1, no Latewarp DLL)", "NVIDIA Latewarp (legacy v0.9.7)"};
            int eng = std::clamp(s.warp_engine, 0, 1);
            if (ImGui::Combo("Layer-1 warp engine", &eng, engines, 2, -1)) {
                s.warp_engine = eng;
                changed(true);
            }
        }
        changed(ImGui::Checkbox("Warp with DLSS Frame Generation on", &s.fg_support));
        ImGui::TextDisabled("Off: Frame Warp pauses while frame generation runs.");
        draw_clean_warp(s);
        changed(ImGui::SliderFloat("Edge blur", &s.edge_blur, 0.0f, 2.0f, s.edge_blur < 0.05f ? "off" : "%.1f", 0));
        ImGui::TextDisabled("Mirrors and softens the scenery at uncovered edges. Set to zero to disable.");
        changed(ImGui::SliderFloat("First-person near exclusion", &s.near_exclude, 0.0f, 12.0f, s.near_exclude < 0.01f ? "off" : "%.2f units", 0));
        ImGui::TextDisabled("First-person cameras only: what is nearer (hands, weapon) is not warped. Game units, usually metres.");
    }

    if (ImGui::CollapsingHeader("Presentation", 0)) {
        changed(ImGui::SliderInt("Warp submissions per second", &s.present_fps_cap, 0, 500, s.present_fps_cap > 0 ? "%d/s" : "display refresh", 0));
        ImGui::TextWrapped("Own presentation only. 0 follows the display. A higher rate samples the camera more often and uses more GPU time. "
                           "Windows can skip older updates before the next refresh.");
        changed(ImGui::Checkbox("Tell the NVIDIA driver the presenter runs outside the game's frames (out-of-band queue)", &s.out_of_band_queue));
        ImGui::TextDisabled("(takes effect when the presenter starts again: switch the presentation off and on)");
        changed(ImGui::Checkbox("NVIDIA low-latency queue for the presenter (driver hint)", &s.present_low_latency_queue));
        if (ImGui::SliderInt("Frames queued ahead", &s.present_queued_frames, 1, 3, "%d", 0)) {
            s.present_queued_frames = std::clamp(s.present_queued_frames, 1, 3);
            changed(true);
        }
        ImGui::TextWrapped("1 has the lowest latency. 2 or 3 lets the presenter work ahead when the GPU is busy. "
                           "Each step advances the camera target by one submission interval.");
    }

    if (ImGui::CollapsingHeader("Camera", 0)) {
        changed(ImGui::Checkbox("Measure the sensitivity from the game's camera", &s.sens_auto));
        if (s.sens_auto) {
            if (st.relative_depth)
                ImGui::TextWrapped("No camera matrices for automatic measurement. Press %s, turn exactly 360 degrees, "
                                   "then press the same key again.", key_name(s.calibrate_key));
            else
                ImGui::TextWrapped("Measured from the game's camera as you turn with the mouse. Saved for the next start.");
        } else {
            changed(ImGui::DragFloat("Yaw degrees per mouse count", &s.sens_yaw, 0.0001f, 0.0001f, 1.0f, "%.5f", 0));
            changed(ImGui::DragFloat("Pitch degrees per mouse count", &s.sens_pitch, 0.0001f, 0.0001f, 1.0f, "%.5f", 0));
            changed(ImGui::Checkbox("Inverted mouse Y", &s.invert_y));
            if (ImGui::Button(st.calibrating ? "Finish calibration" : "Calibrate (360 degree turn)")) g_warp.toggle_calibration();
            ImGui::SameLine();
            ImGui::TextDisabled("(or %s)", key_name(s.calibrate_key));
            if (st.calibrating) {
                ImGui::SameLine();
                ImGui::Text("%lld counts so far", static_cast<long long>(st.calibration_counts));
            }
            if (st.calibration_result[0]) ImGui::TextWrapped("%s", st.calibration_result);
        }
        if (ue4::available()) {
            changed(ImGui::Checkbox("Use UE4 view matrices when the game supplies no camera", &s.ue4_camera));
            ImGui::SetItemTooltip("Experimental. Matches a UE4 view to each DLSS frame when Streamline and DLSS supply no camera.\n"
                                  "Disable if turning becomes unstable or the game slows down.");
        }
        changed(ImGui::Checkbox("Between frames, follow the game's camera (gamepad, keys, movement)", &s.follow_game_camera));
        if (!s.follow_game_camera) ImGui::TextDisabled("(off: the view turns with the mouse only, around the estimated pivot)");
        ImGui::BeginDisabled(!s.follow_game_camera);
        changed(ImGui::Checkbox("  ...and its movement (warp for movement)", &s.warp_movement));
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Follows walking and running in first person. For third person, also enable\n"
                              "Smooth background motion as you move on the main panel.");
        if (s.follow_game_camera && !s.warp_movement)
            ImGui::TextDisabled("(off: turning only; a third-person camera orbits the estimated pivot)");
        changed(ImGui::Checkbox("Field of view from the game", &s.auto_fov));
        ImGui::BeginDisabled(s.auto_fov && st.camera_match);
        changed(ImGui::SliderFloat("Field of view", &s.fov, 30.0f, 150.0f, "%.1f deg", 0));
        changed(ImGui::Checkbox("Field of view is horizontal", &s.fov_horizontal));
        ImGui::EndDisabled();
        if (s.auto_fov && st.camera_match) ImGui::TextDisabled("(the game's field of view is used: %.1f deg vertically)", st.vfov_deg);
        changed(ImGui::SliderFloat("Largest correction", &s.max_angle, 1.0f, 45.0f, "%.0f deg", 0));
        if (st.fg_on) ImGui::TextWrapped("Frame Generation may use a smaller angle depending on field of view and depth.");
        changed(ImGui::Checkbox("Use the game's depth (Streamline or DLSS)", &s.use_depth));
        {
            const char* pivots[] = {"Auto (camera or scene depth)", "Off: turn around the camera (first person)", "Manual distance"};
            changed(ImGui::Combo("Third-person pivot", &s.pivot_mode, pivots, 3, -1));
            if (s.pivot_mode == 2)
                changed(ImGui::DragFloat(st.relative_depth ? "Pivot distance (relative)" : "Pivot distance (game units)",
                                         &s.pivot_distance, 0.01f, 0.0f, 1000.0f, "%.2f", 0));
            if (st.relative_depth) {
                if (st.depth_pivot) ImGui::TextDisabled("Estimated from scene depth: %.2f (relative)", st.pivot);
            } else {
                int samples = 0;
                const float estimate = camera::pivot_estimate(&samples);
                ImGui::TextDisabled("Estimate from the game's camera: %.2f units (%d turns measured)", estimate, samples);
            }
            ImGui::TextWrapped("A third-person camera turns around the character: with the game's depth the character stays in place while "
                               "the background turns.");
        }
        changed(ImGui::Checkbox("Use Reflex markers for the frame's mouse position", &s.use_markers));
        changed(ImGui::SliderInt("Otherwise: input read this many frames ago", &s.presents_ago, 0, 4, "%d", 0));
    }

    if (ImGui::CollapsingHeader("HUD and weapon", 0)) {
        changed(ImGui::Checkbox("Keep the HUD in place", &s.hud_enable));
        ImGui::BeginDisabled(!s.hud_enable);
        changed(ImGui::Checkbox("HUD-less picture from Streamline or DLSS-G", &s.hud_streamline));
        changed(ImGui::Checkbox("Copy the picture before the HUD is drawn", &s.hud_patterns));
        ImGui::SetItemTooltip("With Frame Generation, leave both HUD sources on to detect UI draws before interpolation.");
        changed(ImGui::SliderFloat("HUD colour difference", &s.hud_threshold, 0.005f, 0.2f, "%.3f", 0));
        changed(ImGui::SliderInt("HUD border (pixels)", &s.hud_dilate, 0, 4, "%d", 0));
        changed(ImGui::SliderFloat("Largest HUD share of the screen", &s.hud_max_coverage, 0.05f, 1.0f, "%.2f", 0));
        ImGui::EndDisabled();
        changed(ImGui::Checkbox("Keep the first-person weapon in place (depth from DLSS)", &s.weapon_mask));
        ImGui::BeginDisabled(!s.weapon_mask);
        changed(ImGui::SliderFloat("Weapon depth", &s.weapon_depth, 0.001f, 1.0f, "%.3f", 0));
        ImGui::EndDisabled();
        changed(ImGui::Checkbox("Pause while a mouse cursor is visible", &s.skip_when_cursor));
        changed(ImGui::Checkbox("Pause in frames without DLSS", &s.skip_when_no_dlss));
    }

    if (ImGui::CollapsingHeader("Nuclear Option 6-DoF Bridge", 0)) {
        changed(ImGui::Checkbox("Enable Nuclear Option 6-DoF extrapolation", &s.no_bridge_enable));
        ImGui::BeginDisabled(!s.no_bridge_enable);
        changed(ImGui::Checkbox("Block raw FPS mouse warping (virtual joystick fix)", &s.no_bridge_block_raw_mouse));
        const char* omega_modes[] = {"Auto (RB in cockpit unless head moving)", "Camera finite-diff", "Aircraft Rigidbody"};
        int om = std::clamp(s.no_bridge_omega_source, 0, 2);
        if (ImGui::Combo("Angular velocity source", &om, omega_modes, 3, -1)) {
            s.no_bridge_omega_source = om;
            changed(true);
        }
        changed(ImGui::Checkbox("Extrapolate linear velocity (requires depth)", &s.no_bridge_translate));
        changed(ImGui::Checkbox("Also run while DLSS Frame Generation groups frames", &s.no_bridge_with_fg));
        changed(ImGui::SliderFloat("Max prediction horizon", &s.no_bridge_max_horizon_ms, 0.0f, 80.0f, "%.0f ms", 0));
        changed(ImGui::SliderFloat("Extrapolation strength", &s.no_bridge_strength, 0.0f, 1.5f, "%.2f", 0));
        changed(ImGui::SliderFloat("Max linear shift", &s.no_bridge_max_shift_m, 0.0f, 50.0f, "%.1f m", 0));
        ImGui::EndDisabled();
    }

    if (ImGui::CollapsingHeader("Debug", 0)) {
        const char* views[] = {"Off", "Tint the HUD (magenta)", "Tint the character or weapon mask (green)"};
        ImGui::Combo("Show", &s.debug_view, views, 3, -1);
        ImGui::SliderFloat("Test turn", &s.test_yaw, -10.0f, 10.0f, "%.1f deg", 0);
        ImGui::TextWrapped("The test turn is added to every frame (also while the overlay is open) to check the warp and the HUD handling. "
                           "It is not saved.");
        const hud::Status hs = hud::status();
        if (ImGui::Button("Trace two frames to ReShade.log")) hud::request_trace();
        ImGui::SameLine();
        if (hs.tracing)
            ImGui::Text("tracing...");
        else if (hs.trace_lines)
            ImGui::Text("last trace: %llu lines", static_cast<unsigned long long>(hs.trace_lines));
        else
            ImGui::TextDisabled("(or %s in the game)", key_name(s.trace_key));
        ImGui::TextWrapped("The trace lists what the game does with screen-sized textures (draws, compute, copies), to find where its HUD "
                           "is drawn when the HUD is not kept in place.");
    }
    ImGui::Unindent();

    if (g_settings_dirty && ms_since(g_settings_changed_qpc) > 500.0) {
        save_settings();
        g_settings_dirty = false;
    }
}

}  // namespace
}  // namespace r2w

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    using namespace r2w;
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_module = module;
            if (!reshade::register_addon(module)) return FALSE;
            reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
            reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
            reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
            reshade::register_event<reshade::addon_event::present>(on_present);
            reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
            hud::register_events();
            ue4::register_events();
            reshade::register_overlay(nullptr, &draw_overlay);
            break;
        case DLL_PROCESS_DETACH:
            if (reserved) break;  // the process is ending
            reshade::unregister_overlay(nullptr, &draw_overlay);
            ue4::unregister_events();
            hud::unregister_events();
            reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
            reshade::unregister_event<reshade::addon_event::present>(on_present);
            reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
            reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
            reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
            reshade::unregister_addon(module);
            hooks::shutdown();
            no_bridge::shutdown();
            g_input.stop();
            break;
        default:
            break;
    }
    return TRUE;
}
