#include "settings.h"
#include "common.h"
#ifndef NO_ATW_STANDALONE
#include "rs.h"
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace r2w {

Settings g_settings;

namespace {
constexpr const char* kSection = "Reflex2Warp";
std::atomic<uint32_t> g_settings_gen{1};
uint64_t g_last_ini_mtime = 0;

uint64_t file_mtime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    return (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(data.ftLastWriteTime.dwLowDateTime);
}

template <class F>
void each(Settings& s, F&& f) {
    f("Enabled", s.enabled);
    f("ToggleKey", s.toggle_key);
    f("CalibrateKey", s.calibrate_key);
    f("TraceKey", s.trace_key);
    f("PresentMode", s.present_mode);
    f("PresentFpsCap", s.present_fps_cap);
    f("LatencyReduction", s.latency_reduction);
    f("OutOfBandQueue", s.out_of_band_queue);
    f("PresentLowLatencyQueue", s.present_low_latency_queue);
    f("PresentQueuedFrames", s.present_queued_frames);
    f("FollowGameCamera", s.follow_game_camera);
    f("UE4Camera", s.ue4_camera);
    f("WarpMovement", s.warp_movement);
    f("WarpMovementThirdPerson", s.warp_movement_third_person);
    f("ProtectCharacter", s.protect_character);
    f("SensitivityAuto", s.sens_auto);
    f("SensitivityYaw", s.sens_yaw);
    f("SensitivityPitch", s.sens_pitch);
    f("InvertY", s.invert_y);
    f("AutoFov", s.auto_fov);
    f("Fov", s.fov);
    f("FovHorizontal", s.fov_horizontal);
    f("MaxAngle", s.max_angle);
    f("UseGameDepth", s.use_depth);
    f("PivotMode", s.pivot_mode);
    f("PivotDistance", s.pivot_distance);
    f("UseReflexMarkers", s.use_markers);
    f("PresentsAgo", s.presents_ago);
    f("SkipWhenCursorVisible", s.skip_when_cursor);
    f("SkipWhenNoDlss", s.skip_when_no_dlss);
    f("HudEnable", s.hud_enable);
    f("HudStreamline", s.hud_streamline);
    f("HudPatterns", s.hud_patterns);
    f("HudThreshold", s.hud_threshold);
    f("HudDilate", s.hud_dilate);
    f("HudMaxCoverage", s.hud_max_coverage);
    f("WeaponMask", s.weapon_mask);
    f("WeaponDepth", s.weapon_depth);
    f("FrameGenerationSupport", s.fg_support);
    f("WarpEngine", s.warp_engine);
    f("CleanWarp", s.clean_warp);
    f("EdgeBlur", s.edge_blur);
    f("NearExclusion", s.near_exclude);
    f("NoBridgeEnable", s.no_bridge_enable);
    f("NoBridgeBlockRawMouse", s.no_bridge_block_raw_mouse);
    f("NoBridgeOmegaSource", s.no_bridge_omega_source);
    f("NoBridgeTranslate", s.no_bridge_translate);
    f("NoBridgeWithFg", s.no_bridge_with_fg);
    f("NoBridgeMaxHorizonMs", s.no_bridge_max_horizon_ms);
    f("NoBridgeStrength", s.no_bridge_strength);
    f("NoBridgeMaxShiftMeters", s.no_bridge_max_shift_m);
}

// Reflex2Warp.ini: in standalone BepInEx mode (NoAtwNative.dll inside BepInEx\plugins\), store in the game root
// folder so AtwSettingsUi.cs and NoAtwNative.dll always share the exact same Reflex2Warp.ini.
const std::wstring& ini_path() {
#ifdef NO_ATW_STANDALONE
    static const std::wstring path = []() -> std::wstring {
        const std::wstring root = module_folder(nullptr);
        if (!root.empty()) return root + L"Reflex2Warp.ini";
        return module_folder(self_module()) + L"Reflex2Warp.ini";
    }();
#else
    static const std::wstring path = module_folder(self_module()) + L"Reflex2Warp.ini";
#endif
    return path;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

void parse(const char* text, bool& v) { v = std::atoi(text) != 0; }
void parse(const char* text, int& v) { v = std::atoi(text); }
void parse(const char* text, float& v) { v = float(std::atof(text)); }
void format(char* out, size_t n, bool v) { std::snprintf(out, n, "%d", v ? 1 : 0); }
void format(char* out, size_t n, int v) { std::snprintf(out, n, "%d", v); }
void format(char* out, size_t n, float v) { std::snprintf(out, n, "%.6g", double(v)); }

}  // namespace

void load_settings() {
    std::wstring path = ini_path();
    // Earlier versions saved it in the folder the Windows loader lists for the add-on, which a mod loader may have
    // pointed elsewhere (REFramework's "_storage_"): read that one and save it next to the add-on.
    const std::wstring listed = listed_module_folder(self_module());
    const bool moved = !exists(path) && !listed.empty() && exists(listed + L"Reflex2Warp.ini");
    if (moved) path = listed + L"Reflex2Warp.ini";
    if (exists(path)) {
        each(g_settings, [&](const char* key, auto& value) {
            wchar_t wkey[64], wtext[64];
            MultiByteToWideChar(CP_UTF8, 0, key, -1, wkey, 64);
            if (!GetPrivateProfileStringW(L"Reflex2Warp", wkey, L"", wtext, 64, path.c_str())) return;
            char text[64];
            WideCharToMultiByte(CP_UTF8, 0, wtext, -1, text, sizeof(text), nullptr, nullptr);
            parse(text, value);
        });
        g_last_ini_mtime = file_mtime(path);
        g_settings_gen.fetch_add(1, std::memory_order_relaxed);
        if (moved) {
            save_settings();
            logf(Log::info, "settings: read %s, saved to %s from now on", utf8(path).c_str(), utf8(ini_path()).c_str());
        }
        return;
    }
#ifndef NO_ATW_STANDALONE
    // Earlier versions kept the settings in ReShade.ini.
    each(g_settings, [](const char* key, auto& value) {
        auto v = value;
        if (reshade::get_config_value(nullptr, kSection, key, v)) value = v;
    });
#endif
    g_settings_gen.fetch_add(1, std::memory_order_relaxed);
}

bool reload_settings_if_changed() {
    const std::wstring& path = ini_path();
    const uint64_t mtime = file_mtime(path);
    if (!mtime || mtime == g_last_ini_mtime) return false;
    load_settings();
    logf(Log::info, "settings: hot-reloaded Reflex2Warp.ini (enabled=%d, cap=%d, clean=%d, edgeBlur=%.2f, trans=%d)",
         g_settings.enabled ? 1 : 0, g_settings.present_fps_cap, g_settings.clean_warp,
         g_settings.edge_blur, g_settings.no_bridge_translate ? 1 : 0);
    return true;
}

std::string settings_ini_path_utf8() {
    return utf8(ini_path());
}

uint32_t settings_generation() {
    return g_settings_gen.load(std::memory_order_relaxed);
}

void save_settings() {
    std::string text = "[Reflex2Warp]\r\n";
    each(g_settings, [&](const char* key, auto& value) {
        char v[64];
        format(v, sizeof(v), value);
        text += key;
        text += '=';
        text += v;
        text += "\r\n";
    });
    // Written in one go (fast enough for the present thread), through a temporary file.
    const std::wstring path = ini_path(), temp = path + L".tmp";
    const HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const BOOL ok = WriteFile(f, text.data(), DWORD(text.size()), &written, nullptr);
    CloseHandle(f);
    if (ok && written == text.size()) {
        MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        g_last_ini_mtime = file_mtime(path);
        g_settings_gen.fetch_add(1, std::memory_order_relaxed);
    } else {
        DeleteFileW(temp.c_str());
    }
}

}  // namespace r2w
