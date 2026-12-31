#include "warp.h"
#include "camera.h"
#include "frame_generation.h"
#include "hooks.h"
#include "input_client.h"
#ifdef EVAL_HARNESS
#include "eval_telemetry_hook.h"
#include "NoAtwEvalAbi.h"
#endif
#include "no_bridge.h"
#include "overlay.h"
#include "settings.h"
#include "shaders.h"
#ifndef NO_ATW_STANDALONE
#include "rs.h"
#endif

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <emmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace r2w {

Warp g_warp;
thread_local bool t_own_commands = false;
thread_local HudDraw t_hud_draw;

const char* hud_source_name(HudSource s) {
    switch (s) {
        case HudSource::streamline: return "Streamline HUD-less tag";
        case HudSource::dlssg: return "DLSS-G UI alpha";
        case HudSource::pattern_final: return "copy before the HUD (game's final texture)";
        case HudSource::pattern_backbuffer: return "copy before the HUD (back buffer)";
        default: return "none";
    }
}

namespace {

// ----------------------------------------------------------------------------------------------------
// Constants
// ----------------------------------------------------------------------------------------------------

constexpr int kSlots = 4;                 // game-queue frames the add-on can have in flight
constexpr UINT kSlotDescriptors = 80;
constexpr int kDepthRing = 3;             // usual number of DLSS depth copies and optional motion grids
constexpr int kDepthEntries = kDepthRing + kSlots;  // grow only if the GPU is still using the usual slots
constexpr UINT kDepthSets = 16;           // descriptor sets for the depth copies recorded into game lists
constexpr UINT kDepthSetSize = 8;
constexpr UINT kDepthBase = kSlots * kSlotDescriptors;
constexpr int kSets = 5;                  // captured pictures handed to the presenter (writing + newest_done + reading + reading_prev + spare)
constexpr int kPSlots = 4;                // presenter frames in flight (up to three queued, one being recorded)
constexpr UINT kPSlotDescriptors = 30;    // v0.10.0: 13 blit SRVs (0..12) + 4 env SRVs (14..17) + 4 env UAVs (18..21) + 5 warp SRVs (22..26) + 2 warp UAVs (27..28)
constexpr int kFgHudSlots = 3;  // one being read, one ready and one being written
constexpr UINT kFgHudBase = kDepthBase + kDepthSets * kDepthSetSize;
constexpr UINT kPresBase = kFgHudBase + kFgHudSlots * kDepthSetSize;
constexpr UINT kHeapSize = kPresBase + kPSlots * kPSlotDescriptors;
constexpr UINT kRtvs = kSlots + kPSlots + 2 * kSlots;  // + two per slot: the pictures frame generation made (record_compose)
constexpr int kLatewarpFeature = 15;      // NVSDK_NGX_Feature_Reserved15
constexpr DXGI_FORMAT kWarpFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // Latewarp output and UI layer
constexpr DXGI_FORMAT kWarpDepthFormat = DXGI_FORMAT_R32_FLOAT;  // the warp's depth (its own projection)
constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R8_UNORM;
constexpr DXGI_FORMAT kFgLayerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthCopyFormat = DXGI_FORMAT_R32_FLOAT;
constexpr D3D12_RESOURCE_STATES kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kAllSrv = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
constexpr int kProbeColumns = 13, kShoulderColumns = 25, kProbeRows = 9;
constexpr UINT kStatsBytes = (1 + kShoulderColumns * kProbeRows) * sizeof(float);
constexpr UINT kFlowCols = 16, kFlowRows = 10;
struct FlowSample { float u, v, depth; };
static_assert(sizeof(FlowSample) == 12);
constexpr UINT kFlowBytes = kFlowCols * kFlowRows * sizeof(FlowSample);

// Descriptors inside a slot.
enum : UINT {
    kCovSrv = 0,      // t0 finished frame, t1 HUD-less, t2 tagged UI
    kCovUav = 4,      // u0 UI layer, u1 statistics
    kMaskSrv = 8,     // t0 depth, t1 optional motion
    kMaskUav = 12,    // u0 no-warp mask
    kBlitSrv = 16,    // t0..t12 (13 SRVs: warped, UI, mask, count, prev_mask, cockpit, world_hud, prev_color, prev_depth, prev_cockpit, curr_color, cockpit_env, cockpit_env_dist)
    kFillUav = 30,    // u0 the warp's depth (filled with the far plane)
    kConvSrv = 34,    // t0 the game's depth
    kConvUav = 38,    // u0 the warp's depth (converted), u1 optional depth probes
    kComposeSrv = 42, // t0..t12 (13 SRVs: finished frame, HUD-less, mask, mask counts, previous mask, ...)
    kSplitSrv = 56,   // V8.3: t0 preHud, t1 worldHdr, t2 cockpitDepth, t3 postWorldHud, t4 postAircraftHud, t5 worldDepth
    kSplitUav = 62,   // V9.3: u0 worldOut, u1 cockpitOut, u2 worldHudOut, u3 exposureTex (16x16), u4 cockpitDistOut (half-res R16F)
    kWarpSrv = 72,    // v0.10.0: t0 src_color, t1 src_depth, t2 src_ui, t3 src_mask, t4 src_seed
    kWarpUav = 77,    // v0.10.0: u0 dst_out, +1 dst_seed
};
bool slot_descriptor_is_uav(UINT local) {
    return (local >= kCovUav && local < kMaskSrv) || (local >= kMaskUav && local < kBlitSrv) || (local >= kFillUav && local < kConvSrv) ||
           (local >= kConvUav && local < kComposeSrv) || (local >= kSplitUav && local < kWarpSrv) || (local >= kWarpUav);
}

// ----------------------------------------------------------------------------------------------------
// Small helpers
// ----------------------------------------------------------------------------------------------------

DXGI_FORMAT typed_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return f;
    }
}

// Formats that can be copied into each other (same "typeless" family).
int format_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT: return 1;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 3;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT: return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT: return 5;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: return 6;
        default: return 1000 + int(f);
    }
}

// Shader-readable view format of a depth buffer (or depth-like texture) DLSS was given.
DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

#ifndef NO_ATW_STANDALONE
// The colour space the game presents in, as DXGI names it.
DXGI_COLOR_SPACE_TYPE dxgi_space(reshade::api::color_space cs, DXGI_FORMAT f) {
    switch (cs) {
        case reshade::api::color_space::srgb: return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        case reshade::api::color_space::scrgb: return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        case reshade::api::color_space::hdr10_pq: return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        default:
            return typed_format(f) == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                      : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
}
#endif

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_BARRIER b = transition(r, before, after);
    l->ResourceBarrier(1, &b);
}

const char* ngx_result_hint(unsigned r) {
    switch (r) {
        case 0xBAD00001u: return "feature not supported (GPU, driver or OS)";
        case 0xBAD00002u: return "platform error";
        case 0xBAD00004u: return "feature not found: put nvngx_latewarp.dll next to nvngx_dlss.dll and restart the game";
        case 0xBAD00005u: return "invalid parameter";
        case 0xBAD00007u: return "NGX not initialised for this device";
        case 0xBAD00008u: return "unsupported input format";
        case 0xBAD0000Bu: return "unable to initialise the feature";
        case 0xBAD0000Cu: return "driver or feature out of date";
        case 0xBAD0000Du: return "out of GPU memory";
        case 0xBAD00011u: return "denied by NGX";
        default: return "";
    }
}

// ----------------------------------------------------------------------------------------------------
// Shaders (compiled once with the system's d3dcompiler_47.dll)
// ----------------------------------------------------------------------------------------------------

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);

struct Blobs {
    ComPtr<ID3DBlob> depth_copy, depth_convert, clear_seed, fg_hud, fill, coverage, mask, near_mask, cockpit_mask, exposure_fit, split_layers, clear_cockpit_depth, cockpit_env_update, character_mask, layer1_seed, layer1_warp, blit_vs, blit_ps, compose_ps;
    int state = 0;  // 0 not tried, 1 ready, -1 failed
} g_blobs;

bool compile_shaders() {
    if (g_blobs.state) return g_blobs.state > 0;
    g_blobs.state = -1;
    HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = m ? reinterpret_cast<PfnD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    if (!compile) {
        logf(Log::error, "d3dcompiler_47.dll could not be loaded from System32");
        return false;
    }
    const auto one = [&](const char* source, const char* name, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compile(source, std::strlen(source), name, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                   out.ReleaseAndGetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr)) {
            logf(Log::error, "shader %s failed to compile (0x%08X): %s", name, unsigned(hr),
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            return false;
        }
        return true;
    };
    const bool ok = one(shaders::kDepthCopy, "depth_copy", "main", "cs_5_1", g_blobs.depth_copy) &&
                    one(shaders::kFgHud, "fg_hud", "main", "cs_5_1", g_blobs.fg_hud) &&
                    one(shaders::kDepthConvert, "depth_convert", "main", "cs_5_1", g_blobs.depth_convert) &&
                    one(shaders::kClearSeedDepth, "clear_seed", "main", "cs_5_1", g_blobs.clear_seed) &&
                    one(shaders::kFill, "fill", "main", "cs_5_1", g_blobs.fill) &&
                    one(shaders::kCoverage, "coverage", "main", "cs_5_1", g_blobs.coverage) &&
                    one(shaders::kMask, "mask", "main", "cs_5_1", g_blobs.mask) &&
                    one(shaders::kNearMask, "near_mask", "main", "cs_5_1", g_blobs.near_mask) &&
                    one(shaders::kCockpitMask, "cockpit_mask", "main", "cs_5_1", g_blobs.cockpit_mask) &&
                    one(shaders::kExposureFit, "exposure_fit", "main", "cs_5_1", g_blobs.exposure_fit) &&
                    one(shaders::kSplitLayers, "split_layers", "main", "cs_5_1", g_blobs.split_layers) &&
                    one(shaders::kClearCockpitDepth, "clear_cockpit_depth", "main", "cs_5_1", g_blobs.clear_cockpit_depth) &&
                    one(shaders::kCockpitEnvUpdate, "cockpit_env_update", "main", "cs_5_1", g_blobs.cockpit_env_update) &&
                    one(shaders::kCharacterMask, "character_mask", "main", "cs_5_1", g_blobs.character_mask) &&
                    one(shaders::kLayer1Seed, "layer1_seed", "main", "cs_5_1", g_blobs.layer1_seed) &&
                    one(shaders::kLayer1Warp, "layer1_warp", "main", "cs_5_1", g_blobs.layer1_warp) &&
                    one(shaders::kBlit, "blit_vs", "vs_main", "vs_5_1", g_blobs.blit_vs) &&
                    one(shaders::kBlit, "blit_ps", "ps_main", "ps_5_1", g_blobs.blit_ps) &&
                    one(shaders::kBlit, "compose_ps", "ps_compose", "ps_5_1", g_blobs.compose_ps);
    g_blobs.state = ok ? 1 : -1;
    return ok;
}

// ----------------------------------------------------------------------------------------------------
// Camera model
// ----------------------------------------------------------------------------------------------------

// Captured with the picture. A queued list may outlive the group that produced it.
struct GameTarget {
    // DLSS Frame Generation: turn the picture to the newest input (fg_view), aimed `earlier` than the warp runs when
    // its group's pictures are presented together and shown apart (fg_earlier).
    bool grouped = false;
    int64_t earlier = 0;
    bool follow = false, move = false;
    int64_t horizon = 0;  // without FG: at most this far past the picture's own input (0: no limit) ...
    float reach = 1.0f;   // ... then this share of the rest of the way to the newest input (the latency setting)
    // Real frame at the end of the group. The source pose interpolates, the
    // input reference does not. Keep both with the queued picture for late updates.
    struct {
        int64_t x = 0, y = 0, qpc = 0;
        float yaw = 0, pitch = 0;  // from this picture's camera to the real one
    } real;
};

struct CamParams {
    int64_t ref_x = 0, ref_y = 0;   // mouse counts the frame was rendered with
    int64_t ref_qpc = 0;            // when they were read (0: unknown)
    bool paired_input = false;      // from this token's camera, never from the present history
    float yaw_per_count = 0.0f;     // radians per count (mouse right = turn right)
    float pitch_per_count = 0.0f;   // radians per count, sign included (mouse down = look down)
    float max_angle = 0.35f;        // radians
    float extra_yaw = 0.0f;         // radians (test setting)
    float pitch0 = 0.0f;            // camera pitch of the rendered frame, radians
    float vfov = 1.0f, aspect = 16.0f / 9.0f;
    float orbit = 0.0f;             // the camera turns around a point this far in front of it (0: around itself)
    bool character_mask = false;    // this picture has a third-person mask, independent of the current settings
    bool depth_pivot = false;       // camera translation could not establish an orbit
    bool missing_subject_depth = false;
    float near_o = 0.1f, far_o = 1000.0f;  // the warp's projection (its depth texture is written with it)
    camera::Pose base;              // the frame's own camera (views that follow the game's camera)
    bool direct = false;            // direct DLSS camera path, without a Streamline frame token
    bool ue4 = false;               // paired view from the game's UE4 view constants
    bool blend_ui = false;          // apply the premultiplied layer after the warp and edge fill
    bool depth = false;             // the warp has real depth for this picture
    bool relative_depth = false;    // DLSS depth ratios only, no view/projection matrices
    int64_t picture_period = 0;     // time between renders, independent of overlay rate
    bool hold_picture = false;      // a DLSS history reset or a brief gap in paired depth
    bool inverted_depth = false;    // native DLSS depth used by the small motion grid
    int64_t first_shown = 0;        // this picture's first refresh, also used for its late updates
    bool grouped = false;           // captured while FG was active, even if the marker was missing
    bool cockpit_mask = false;      // V7: mask texture is pixel-exact cockpitCamRender mask (enable when head is static)
    bool four_layer = false;        // V8: 4-layer XR compositor active (unoccluded world + cockpit RGBA + world HUD + static UI)
    GameTarget refresh;             // frozen at capture, never read the present thread's group on a refresh
    no_bridge::Snapshot no_snap;    // Nuclear Option 6-DoF bridge snapshot for this picture
};

// A view to warp a frame to, from its rendered camera: turned `yaw` radians to the right and `pitch` up, its eye
// moved by `eye` (along the rendered camera's right, the world's up, and its forward on the horizontal plane).
struct View {
    float yaw = 0.0f, pitch = 0.0f;
    float eye[3] = {};
    bool valid = false;    // mouse or camera available, including live and predicted views
    bool sampled = false;  // the requested time was covered by input history
    float travel_phase = 0.0f;  // paired or steady travel, separate from the turn horizon
    bool fg_mouse = false;      // this view can be refined from mouse reports alone
    bool has_quat_pose = false; // full 3D camera-local axis-angle rotation (pitch/yaw/roll) in rot_vec
    float rot_vec[3] = {};      // rad in rendered camera LH basis (+X right, +Y up, +Z forward)
    float head_rot_vec[3] = {}; // V8: pure 3-DoF head-only delta rotation for Layer 2 (Cockpit RGBA)
    // V8.3: Exact world-space target pose & play_qpc for two-frame Layer 1 fill from Frame prev.
    bool has_target_pose = false;
    float target_cam_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float target_cam_pos[3] = {};
    bool has_target_pos = false;
    float eye_blend = 0.0f;
    int64_t play_qpc = 0;
};

// The direction of a view turned `yaw` right and `dpitch` up from the rendered camera (in its frame: x right, y up,
// z forward on the horizontal plane).
DirectX::XMVECTOR view_forward(const CamParams& c, float yaw, float dpitch) {
    const float pt = std::clamp(std::clamp(c.pitch0, -1.5f, 1.5f) + dpitch, -1.5f, 1.5f);
    return DirectX::XMVectorSet(std::sin(yaw) * std::cos(pt), std::sin(pt), std::cos(yaw) * std::cos(pt), 0.0f);
}

// A third-person camera orbits: turning from (yaw0, pitch0) to (yaw1, pitch1), the point `c.orbit` in front of it
// stays where it is, so its eye moves by orbit * (f0 - f1).
void add_orbit(const CamParams& c, float yaw0, float pitch0, float yaw1, float pitch1, float eye[3]) {
    if (c.orbit <= 0.0f) return;
    using namespace DirectX;
    XMFLOAT3 d;
    XMStoreFloat3(&d, XMVectorScale(XMVectorSubtract(view_forward(c, yaw0, pitch0), view_forward(c, yaw1, pitch1)), c.orbit));
    eye[0] += d.x;
    eye[1] += d.y;
    eye[2] += d.z;
}

// Within the largest correction.
View clamped(const CamParams& c, View v) {
    v.yaw = std::clamp(v.yaw, -c.max_angle, c.max_angle);
    v.pitch = std::clamp(v.pitch, -c.max_angle, c.max_angle);
    return v;
}

// The two cameras of the view `v`, as Latewarp takes them (row vectors): the rendered picture's world-to-view matrix
// (its camera at the origin), the shown view's, and the projection of both (the warp's depth is written with it).
struct Cameras {
    DirectX::XMMATRIX rendered, target, proj;
};

Cameras view_cameras(const CamParams& c, const View& v) {
    using namespace DirectX;
    const float near_o = std::max(c.near_o, 1e-5f), far_o = std::max(c.far_o, near_o * 2.0f);
    Cameras k;
    k.proj = XMMatrixPerspectiveFovLH(c.vfov, c.aspect, near_o, far_o);
    if (v.has_quat_pose) {
        const float rx = v.rot_vec[0];
        const float ry = v.rot_vec[1] + c.extra_yaw;
        const float rz = v.rot_vec[2];
        const float angle = std::sqrt(rx * rx + ry * ry + rz * rz);
        const XMMATRIX R_cam = (angle > 1e-6f)
                                   ? XMMatrixRotationNormal(XMVectorSet(rx / angle, ry / angle, rz / angle, 0.0f), angle)
                                   : XMMatrixIdentity();
        k.rendered = XMMatrixIdentity();
        k.target = XMMatrixTranslation(-v.eye[0], -v.eye[1], -v.eye[2]) * XMMatrixTranspose(R_cam);
        return k;
    }
    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (c.extra_yaw != 0.0f) add_orbit(c, v.yaw, v.pitch, v.yaw + c.extra_yaw, v.pitch, eye);  // the test turn
    const XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    k.rendered = XMMatrixLookToLH(XMVectorZero(), view_forward(c, 0.0f, 0.0f), up);
    k.target = XMMatrixLookToLH(XMVectorSet(eye[0], eye[1], eye[2], 0.0f), view_forward(c, v.yaw + c.extra_yaw, v.pitch), up);
    return k;
}

void build_matrix(float out[32], const Cameras& k) {
    using namespace DirectX;
    // Row vectors: target clip -> world -> rendered clip.
    const XMMATRIX m = XMMatrixInverse(nullptr, k.target * k.proj) * (k.rendered * k.proj);
    const XMMATRIX mi = XMMatrixInverse(nullptr, m);
    XMFLOAT4X4 a, b;
    XMStoreFloat4x4(&a, m);
    XMStoreFloat4x4(&b, mi);
    std::memcpy(out, &a, 64);
    std::memcpy(out + 16, &b, 64);
}

void build_matrix(float out[32], const CamParams& c, const View& v) {
    build_matrix(out, view_cameras(c, v));
}

template <size_t N> bool finite_matrix(const float (&m)[N]) {
    for (float x : m)
        if (!std::isfinite(x)) return false;
    return true;
}

// The blit must use exactly the same view as the warp, including the debug turn, V8 Layer 2/3 homographies,
// and V8.3 two-frame Layer 1 previous-frame reprojection matrices.
void build_rot_homography(float out[16], const CamParams& c, const float rot_vec[3], float extra_yaw = 0.0f);

void fill_prev_matrix_block(float out[64], const CamParams& c, const View& v, const CamParams* prev_cam,
                            bool has_curr_color = false, bool has_cockpit_env = false) {
    // out[0..15]  = to_prev_drawn
    // out[16..31] = from_prev_drawn
    // out[32..35] = prev_params    (x = z_near_check @ 10m, y = has_prev)
    // out[36..39] = horizon_params (V9: xyz = Frame N camera-local world-Up unit vector, w = has_up)
    // out[40..43] = proj_params    (V9: x = tan_hx, y = tan_hy, z = has_curr_color, w = has_cockpit_env)
    // out[44..55] = head_basis_x/y/z (V9: target camera -> aircraft-local 3x3 basis for cockpit_env sphere)
    // out[56..63] = zero padding (total 64 floats = 256 bytes; whole CB = 128 floats = 512 bytes)
    std::memset(out, 0, 256);
    for (int i = 0; i < 4; ++i) out[i * 5] = out[16 + i * 5] = 1.0f;
    const float near_o = std::max(c.near_o, 1e-4f);
    const float far_o = std::max(c.far_o, near_o * 2.0f);
    out[32] = (10.0f > near_o) ? (far_o / (far_o - near_o) * (1.0f - near_o / 10.0f)) : 0.0f;
    out[33] = 0.0f;

    // V9: Projection half-tangents + clean-source & cockpit-env flags (populated even when prev_cam is absent).
    const bool valid_proj = (c.vfov > 0.05f && c.vfov < 3.05f && c.aspect > 0.1f && c.aspect < 10.0f);
    if (valid_proj) {
        const float tan_hy = std::tan(0.5f * c.vfov);
        out[40] = tan_hy * c.aspect;
        out[41] = tan_hy;
    }
    out[42] = has_curr_color ? 1.0f : 0.0f;

    // V9: Frame N camera-local world-Up vector (for constant-world-elevation banked horizon infill)
    //     and target camera -> aircraft-local 3x3 basis (for 360x180 cockpit sphere lookup).
    if (c.no_snap.valid && c.no_snap.has_ring_pose) {
        float inv_cam[4], up_cam[3];
        const float world_up[3] = {0.0f, 1.0f, 0.0f};
        no_bridge::quat_inv(c.no_snap.cam_rot, inv_cam);
        no_bridge::quat_rotate_vec(inv_cam, world_up, up_cam);
        const float un = std::sqrt(up_cam[0] * up_cam[0] + up_cam[1] * up_cam[1] + up_cam[2] * up_cam[2]);
        if (std::isfinite(un) && un > 0.5f) {
            out[36] = up_cam[0] / un;
            out[37] = up_cam[1] / un;
            out[38] = up_cam[2] / un;
            out[39] = 1.0f;
        }
        if (has_cockpit_env && valid_proj && c.no_snap.cockpit) {
            float inv_ac[4], q_head_n[4], q_head_t[4];
            no_bridge::quat_inv(c.no_snap.aircraft_rot, inv_ac);
            no_bridge::quat_mul(inv_ac, c.no_snap.cam_rot, q_head_n);
            no_bridge::quat_normalize(q_head_n);
            const float hang = v.has_quat_pose
                                   ? std::sqrt(v.head_rot_vec[0] * v.head_rot_vec[0] +
                                               v.head_rot_vec[1] * v.head_rot_vec[1] +
                                               v.head_rot_vec[2] * v.head_rot_vec[2])
                                   : 0.0f;
            if (hang > 1e-7f && std::isfinite(hang)) {
                const float hh = 0.5f * hang;
                const float hs = std::sin(hh) / hang;
                const float q_step[4] = {v.head_rot_vec[0] * hs, v.head_rot_vec[1] * hs, v.head_rot_vec[2] * hs, std::cos(hh)};
                no_bridge::quat_mul(q_head_n, q_step, q_head_t);
                no_bridge::quat_normalize(q_head_t);
            } else {
                std::memcpy(q_head_t, q_head_n, sizeof(q_head_t));
            }
            const float ex[3] = {1.0f, 0.0f, 0.0f};
            const float ey[3] = {0.0f, 1.0f, 0.0f};
            const float ez[3] = {0.0f, 0.0f, 1.0f};
            no_bridge::quat_rotate_vec(q_head_t, ex, out + 44);
            no_bridge::quat_rotate_vec(q_head_t, ey, out + 48);
            no_bridge::quat_rotate_vec(q_head_t, ez, out + 52);
            out[43] = 1.0f;
            if (c.no_snap.has_head_local) {
                out[56] = c.no_snap.head_local_pos[0];
                out[57] = c.no_snap.head_local_pos[1];
                out[58] = c.no_snap.head_local_pos[2];
                out[59] = 1.0f;
            }
        }
    }

    if (!prev_cam || !v.has_target_pose || !prev_cam->no_snap.valid || !c.no_snap.valid) return;

    const auto& ps = prev_cam->no_snap;
    float inv_prev[4], dq_prev[4];
    no_bridge::quat_inv(ps.cam_rot, inv_prev);
    no_bridge::quat_mul(inv_prev, v.target_cam_rot, dq_prev);
    View v_prev;
    v_prev.valid = true;
    v_prev.has_quat_pose = true;
    no_bridge::quat_to_rot_vec(dq_prev, v_prev.rot_vec);
    const float ang = std::sqrt(v_prev.rot_vec[0] * v_prev.rot_vec[0] +
                                v_prev.rot_vec[1] * v_prev.rot_vec[1] +
                                v_prev.rot_vec[2] * v_prev.rot_vec[2]);
    if (!std::isfinite(ang) || ang > 0.85f) return;  // guard > ~48 deg cuts

    if (v.has_target_pos && ps.has_cam_pos && ps.origin_epoch == c.no_snap.origin_epoch) {
        const float dw[3] = {
            v.target_cam_pos[0] - ps.cam_pos[0],
            v.target_cam_pos[1] - ps.cam_pos[1],
            v.target_cam_pos[2] - ps.cam_pos[2],
        };
        const float dist = std::sqrt(dw[0] * dw[0] + dw[1] * dw[1] + dw[2] * dw[2]);
        if (std::isfinite(dist) && dist < 60.0f) {
            no_bridge::quat_rotate_vec(inv_prev, dw, v_prev.eye);
        }
    }
    float pm[32];
    build_matrix(pm, *prev_cam, v_prev);
    if (!finite_matrix(pm)) return;
    std::memcpy(out, pm, sizeof(pm));
    out[33] = 1.0f;
}

struct FixedView {
    float cameras[64];  // target view, projection, rendered view, projection
    float matrix[128];  // edge blur + V8 Layer 2/3 + V8.3 two-frame prev matrices + V9 horizon/cockpit-env (512 bytes)
};

bool build_fixed(FixedView& out, const Cameras& k, const CamParams& c, const View& v, const CamParams* prev_cam = nullptr,
                 bool has_curr_color = false, bool has_cockpit_env = false) {
    using namespace DirectX;
    const XMMATRIX m[4] = {k.target, k.proj, k.rendered, k.proj};
    for (int i = 0; i < 4; ++i) XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out.cameras + 16 * i), m[i]);
    if (!finite_matrix(out.cameras)) return false;
    build_matrix(out.matrix, k);
    if (v.has_quat_pose) {
        build_rot_homography(out.matrix + 32, c, v.head_rot_vec, 0.0f);
        build_rot_homography(out.matrix + 48, c, v.rot_vec, c.extra_yaw);
    } else {
        std::memset(out.matrix + 32, 0, 128);
        for (int i = 0; i < 4; ++i) out.matrix[32 + i * 5] = out.matrix[48 + i * 5] = 1.0f;
    }
    fill_prev_matrix_block(out.matrix + 64, c, v, prev_cam, has_curr_color, has_cockpit_env);
    return finite_matrix(out.matrix);
}

// tomk134's Latewarp notes suggest a cheaper gather for small turns with fixed matrices. The exact
// kernel is runtime-dependent. On 310.7.0 this reduced dotted edges for rotations, but eroded nearby
// objects during translation, including an orbit around an otherwise stationary character.
constexpr float kCleanTurn = 1.9f * 3.14159265f / 180.0f;
constexpr float kCleanShift = 1.5f, kCleanExit = 2.0f;  // estimated pixels of parallax
constexpr float kThirdPersonPivot = 0.3f;

WarpRoute clean_route(const CamParams& c, const View& v, uint32_t height, bool was_clean, FixedView& out, const CamParams* prev_cam = nullptr,
                      bool has_curr_color = false, bool has_cockpit_env = false) {
    if (!height || !(c.vfov > 0 && c.vfov < 3.14159265f && c.aspect > 0 && c.near_o > 0 && c.far_o > c.near_o) ||
        !std::isfinite(c.far_o) || !std::isfinite(c.aspect) || !std::isfinite(c.pitch0) || !std::isfinite(c.orbit) ||
        !std::isfinite(v.yaw + c.extra_yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return WarpRoute::invalid;

    if (v.has_quat_pose) {
        if (!finite_matrix(v.rot_vec)) return WarpRoute::invalid;
        const float rx = v.rot_vec[0];
        const float ry = v.rot_vec[1] + c.extra_yaw;
        const float rz = v.rot_vec[2];
        if (std::sqrt(rx * rx + ry * ry + rz * rz) >= kCleanTurn) return WarpRoute::turn;
    } else {
        // Yaw and pitch are rotations about orthogonal axes. Their half-angle cosines multiply.
        const float yaw = v.yaw + c.extra_yaw;
        const float pitch0 = std::clamp(c.pitch0, -1.5f, 1.5f);
        const float pitch = std::clamp(pitch0 + v.pitch, -1.5f, 1.5f) - pitch0;
        if (std::fabs(yaw) >= kCleanTurn || std::fabs(pitch) >= kCleanTurn ||
            std::cos(0.5f * yaw) * std::cos(0.5f * pitch) <= std::cos(0.5f * kCleanTurn)) return WarpRoute::turn;
    }

    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (!v.has_quat_pose && c.extra_yaw != 0.0f) {
        add_orbit(c, v.yaw, v.pitch, v.yaw + c.extra_yaw, v.pitch, eye);
    }
    const float d2 = eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2];
    if (d2 > 0) {
        const bool third_person = c.orbit >= kThirdPersonPivot;
        if (third_person && !c.character_mask) return WarpRoute::no_mask;
        // A post halfway to the character can move twice as far as the pivot against distant scenery.
        const float z = third_person ? 0.5f * c.orbit : std::max(g_settings.near_exclude, 4.0f * c.near_o);
        const float limit = (was_clean ? kCleanExit : kCleanShift) * 2.0f * std::tan(0.5f * c.vfov) * z / float(height);
        if (!(d2 <= limit * limit)) return WarpRoute::moving;
    }
    return build_fixed(out, view_cameras(c, v), c, v, prev_cam, has_curr_color, has_cockpit_env) ? WarpRoute::clean : WarpRoute::invalid;
}

// Only the thread using the feature updates these counts. The panel can read the last completed
// interval even while opening ReShade pauses the warp.
std::atomic<float> g_route_share[kRoutes] = {-1.0f};
struct RouteHistory {
    int mode = -1;
    int64_t start = 0, last = 0;
    uint64_t next = 0;
    bool clean = false;
    unsigned count[kRoutes] = {}, total = 0;

    bool begin(int setting, uint64_t frame, int64_t now) {
        if (mode != setting || frame != next || now - last > qpc_freq() / 10) {
            *this = {};
            mode = setting;
            start = now;
        }
        return clean;
    }
    void submitted(WarpRoute route, uint64_t frame, int64_t now) {
        clean = route == WarpRoute::clean;
        next = frame + 1;
        last = now;
        ++count[int(route)];
        ++total;
        if (now - start < qpc_freq()) return;
        for (int i = 0; i < kRoutes; ++i) {
            g_route_share[i] = float(count[i]) / float(total);
            count[i] = 0;
        }
        start = now;
        total = 0;
    }
};

void build_rot_homography(float out[16], const CamParams& c, const float rot_vec[3], float extra_yaw) {
    using namespace DirectX;
    const float rx = rot_vec[0];
    const float ry = rot_vec[1] + extra_yaw;
    const float rz = rot_vec[2];
    const float angle = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (!(angle > 1e-6f) || !(c.vfov > 0.0f && c.vfov < 3.14159265f && c.aspect > 0.0f)) {
        std::memset(out, 0, 64);
        out[0] = out[5] = out[10] = out[15] = 1.0f;
        return;
    }
    const float near_o = std::max(c.near_o, 1e-5f), far_o = std::max(c.far_o, near_o * 2.0f);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(c.vfov, c.aspect, near_o, far_o);
    const XMMATRIX R_cam = XMMatrixRotationNormal(XMVectorSet(rx / angle, ry / angle, rz / angle, 0.0f), angle);
    const XMMATRIX target = XMMatrixTranspose(R_cam);
    const XMMATRIX m = XMMatrixInverse(nullptr, target * proj) * proj;
    XMFLOAT4X4 a;
    XMStoreFloat4x4(&a, m);
    std::memcpy(out, &a, 64);
}

void store_matrix(float* dst, const float (&m)[32]) {
    float full[128];
    std::memcpy(full, m, 128);
    std::memset(full + 32, 0, sizeof(full) - 128);
    for (int i = 0; i < 4; ++i)
        full[32 + i * 5] = full[48 + i * 5] = full[64 + i * 5] = full[80 + i * 5] = 1.0f;
    full[96] = 0.96f;
    full[97] = 0.0f;
    std::memcpy(dst, full, sizeof(full));
    _mm_sfence();
}

void store_matrix(float* dst, const float (&m)[128]) {
    std::memcpy(dst, m, 512);
    _mm_sfence();
}

bool write_matrix_view(float* dst, const CamParams& c, const View& v, const CamParams* prev_cam = nullptr,
                       bool has_curr_color = false, bool has_cockpit_env = false) {
    if (!dst) return false;
    float m[128];
    build_matrix(m, c, v);
    if (v.has_quat_pose) {
        build_rot_homography(m + 32, c, v.head_rot_vec, 0.0f);
        build_rot_homography(m + 48, c, v.rot_vec, c.extra_yaw);
    } else {
        std::memset(m + 32, 0, 128);
        for (int i = 0; i < 4; ++i) m[32 + i * 5] = m[48 + i * 5] = 1.0f;
    }
    fill_prev_matrix_block(m + 64, c, v, prev_cam, has_curr_color, has_cockpit_env);
    const bool finite = finite_matrix(m);
    if (!finite) {
        std::memset(m, 0, sizeof(m));
        for (int i = 0; i < 4; ++i)
            m[i * 5] = m[16 + i * 5] = m[32 + i * 5] = m[48 + i * 5] = m[64 + i * 5] = m[80 + i * 5] = 1.0f;
        m[96] = 0.96f;
        m[97] = 0.0f;
    }
    std::memcpy(dst, m, sizeof(m));
    _mm_sfence();
    return finite && v.valid;
}

// The view turned by the mouse, from the counts the frame was rendered with to (x, y).
View mouse_view(const CamParams& c, int64_t x, int64_t y) {
    View v;
    v.valid = true;
    v.yaw = float(x - c.ref_x) * c.yaw_per_count;
    v.pitch = float(y - c.ref_y) * c.pitch_per_count;
    v = clamped(c, v);
    add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    return v;
}

void write_matrix(float* dst, const CamParams& c, int64_t x, int64_t y) { write_matrix_view(dst, c, mouse_view(c, x, y)); }

// ----------------------------------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------------------------------

// A command list executed on the game's present queue (the warp in the game's frames, or a capture).
struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;  // recorded through (ReShade's proxy when the device is wrapped)
    ID3D12CommandList* exec = nullptr;        // executed on the native queue (the native list behind `list`)
    ComPtr<ID3D12Resource> matrix;            // Latewarp.MatrixBuffer, upload heap, persistently mapped
    float* matrix_ptr = nullptr;
    ComPtr<ID3D12Resource> stats, readback;
    uint64_t fence_value = 0;
    bool stats_pending = false;
    int64_t probe_qpc = 0, probe_shot = 0;
    bool probe_shoulders = false;
    float probe_near = 0, probe_far = 0;
    uint32_t stats_pixels = 0;
    uint32_t stats_index = 0;
    bool stats_native = false, stats_draw = false;
    HudSource stats_source = HudSource::none;  // where the measured frame's HUD-less picture came from
    ComPtr<ID3D12Resource> held[13];          // game resources this slot's list reads
    std::mutex cam_mutex;
    CamParams cam;
    GameTarget target;
    // Per-slot fences: a later picture on another queue must never open this
    // one's gate. Armed only for a live FG mouse correction, under cam_mutex.
    struct {
        ComPtr<ID3D12Fence> ready, go;
        uint64_t value = 0;
        int64_t armed = 0;
        float yaw = 0, pitch = 0;  // compare with submission without reading the upload heap
        bool unavailable = false;
    } gate;
    std::atomic<bool> active{false};          // the latch thread keeps the matrix current
};

struct Dev {
    ID3D12Device* native = nullptr;  // ReShade's native device (not owned)
    ComPtr<ID3D12Device> dev;        // the device the game's NGX calls use
    bool proxy = false;
    ComPtr<ID3D12Fence> fence;       // signalled on the game's present queue
    HANDLE fence_event = nullptr;
    uint64_t fence_next = 0;
    ID3D12CommandQueue* fence_queue = nullptr;  // identity only, never dereferenced
    bool fence_failed = false;
    std::atomic<bool> removed{false};
    ComPtr<ID3D12Resource> depth_progress;
    const volatile uint32_t* depth_done = nullptr;
    UINT depth_marker_support = 0;
    ComPtr<ID3D12DescriptorHeap> heap, rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0{};
    UINT inc = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv0{};
    UINT rtv_inc = 0;
    ComPtr<ID3D12RootSignature> cs_rs, cs_rs_split, cs_rs_seed, cs_rs_warp, gfx_rs;
    ComPtr<ID3D12PipelineState> pso_depth_copy, pso_depth_convert, pso_clear_seed, pso_fill, pso_coverage, pso_mask, pso_near_mask, pso_cockpit_mask, pso_exposure_fit, pso_split_layers, pso_clear_cockpit_depth, pso_cockpit_env, pso_layer1_seed, pso_layer1_warp, pso_blit, pso_compose;
    ComPtr<ID3D12PipelineState> pso_character_mask, pso_fg_hud;
    ComPtr<ID3D12Resource> exposure; // V8: 1x1 RGBA16F dynamic exposure calibration texture
    DXGI_FORMAT blit_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT compose_format = DXGI_FORMAT_UNKNOWN;  // (pso_compose was made for it; null when it could not be)
    ComPtr<ID3D12Resource> zeros;
    Slot slots[kSlots];
    int next_slot = 0;
    std::atomic<bool> ready{false};
};
Dev g_dev;
std::shared_mutex g_dev_lock;  // exclusive while the device objects are created or destroyed

// A captured game frame, warped by the presenter for every display refresh until the next one is ready.
struct Set {
    ComPtr<ID3D12Resource> color, ui, mask, depth;  // what Latewarp moves, the HUD layer, the weapon mask, the warp's depth
    ComPtr<ID3D12Resource> cockpit, world_hud;      // V8: Layer 2 (Cockpit RGBA) & Layer 3 (World-Locked Flight HUD RGBA)
    ComPtr<ID3D12Resource> cockpit_dist;            // V9.3: Half-res R16_FLOAT linear cockpit distance (meters)
    ComPtr<ID3D12Resource> flow_readback;           // written on the capture queue, read once after ready
    bool has_flow = false;
    uint64_t ready = 0;                             // g_dev.fence value that completes the capture (0: none yet)
    int64_t submitted_qpc = 0;                      // V6.3: QPC when capture was submitted (for safe GPU-side wait)
    uint64_t last_read = 0;                         // g_pres.fence value of the last presenter frame reading it
    uint64_t seq = 0;                               // publication number (0: never published, or being rewritten)
    CamParams cam;
    bool hud = false, masked = false, four_layer = false;
    uint64_t frame = 0;
};

// The view matrix can carry reliable angles but no usable orbital translation.
// At the same screen height a raised subject should be closer than both sides.
// Keep one distance per row so a wide base cannot outweigh a narrow torso.
float subject_distance(const float* grid, float near_o, float far_o, float tracked = 0, bool shoulders = false) {
    const int columns = shoulders ? kShoulderColumns : kProbeColumns;
    float rows[kProbeRows];
    int count = 0, matches = 0;
    for (int y = 0; y < kProbeRows; ++y) {
        const float* row = grid + columns * y;
        const float back = std::min(std::max(row[0], row[1]), std::max(row[columns - 2], row[columns - 1]));
        float candidates[kShoulderColumns - 4];
        int n = 0;
        bool central = false, match = false;
        for (int i = 2; i < columns - 2; ++i) {
            const float z = row[i];
            if (!(z >= std::max(kThirdPersonPivot, 4 * near_o) && z < far_o * 0.8f)) continue;
            const bool mid = std::abs(i - columns / 2) <= (shoulders ? 6 : 2);
            if (mid && std::fabs(z - tracked) < tracked * 0.16f && z * 1.09f < back) match = true;
            if (!(z * 1.15f < back)) continue;
            central |= mid;
            candidates[n++] = z;
        }
        matches += match;
        if (!central && n < 2) continue;
        std::sort(candidates, candidates + n);
        rows[count++] = candidates[n / 2];
    }
    if (count >= 3) {
        std::sort(rows, rows + count);
        const float median = rows[count / 2];
        int support = 0;
        for (int i = 0; i < count; ++i) support += std::fabs(rows[i] - median) < median * 0.20f;
        if (support >= 3 && (matches < 2 || std::fabs(median - tracked) < tracked * 0.25f)) return median;
    }
    // Partial silhouettes can support an existing distance, never acquire or move it.
    return matches >= 2 ? tracked : 0.0f;
}

struct DepthPivot {
    int64_t shot = 0, last = 0, confirmed = 0;
    float radius = 0, candidate = 0;

    float tracked(int64_t id, int64_t t) const {
        return shot && id == shot && t >= confirmed && t - confirmed <= qpc_freq() / 5 ? radius : 0.0f;
    }

    void observe(int64_t id, int64_t t, float sample) {
        if (!id || t <= last) return;
        if (shot != id || t - last > qpc_freq() / 4) *this = {};
        shot = id;
        last = t;
        radius = tracked(id, t);
        if (sample > 0 && radius > 0 && std::fabs(sample - radius) < radius * 0.25f) {
            // Limit distance noise from idle animation and quantised, upscaled depth.
            radius += std::clamp((sample - radius) * 0.15f, -0.015f * radius, 0.015f * radius);
            confirmed = t;
        } else if (sample > 0 && candidate > 0 && std::fabs(sample - candidate) < candidate * 0.15f) {
            radius = (candidate + sample) * 0.5f;
            confirmed = t;
        }
        candidate = sample;
    }

    float get(int64_t id, int64_t t) const {
        return shot && id == shot && t >= last && t - last <= qpc_freq() / 4 &&
               t - confirmed <= qpc_freq() / 3 ? radius : 0.0f;
    }
    float get(const camera::FrameCam& c) const { return get(c.shot, c.qpc); }
};

// A single status snapshot can miss brief losses of protection during a pan.
struct ProtectionStats {
    int total = 0, masked = 0, held = 0, no_depth = 0, drops = 0, gap = 0, longest = 0;
    int64_t shot = 0;
    bool acquired = false;

    void record(int64_t id, bool enabled, bool depth, bool mask, bool holding) {
        if (shot != id || !enabled) {
            shot = id;
            acquired = false;
            gap = 0;
        }
        if (!enabled || !id) return;
        ++total;
        no_depth += !depth;
        if (mask) {
            ++masked;
            held += holding;
            acquired = true;
            gap = 0;
        } else if (acquired) {
            if (!gap) ++drops;
            longest = std::max(longest, ++gap);
        }
    }

    void report() {
        if (!total) return;
        logf(Log::info, "automatic foreground: mask %d/%d, held distance %d, missing depth %d, interruptions %d, longest gap %d pictures",
             masked, total, held, no_depth, drops, longest);
        total = masked = held = no_depth = drops = longest = 0;
    }
};

struct Frame {
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> bb_copy;            // the finished frame
    ComPtr<ID3D12Resource> hud[2];             // HUD-less captures
    ComPtr<ID3D12Resource> ui, out, mask, depth;  // warp in the game's frames
    ComPtr<ID3D12Resource> seed_depth;            // v0.10.0: half-res R32_UINT target-space depth seed (in-band)
    ComPtr<ID3D12Resource> gen;                // warp in the game's frames: what Latewarp moves of a picture frame generation made
    Set sets[kSets];                           // own presentation
    // Difference masks carry only coverage. For translucent DLSS-G layers
    // retain the blend coefficients to separate each picture's own colours.
    ComPtr<ID3D12Resource> fg_color, fg_depth, last_ui, previous_ui, mask_count;
    ComPtr<ID3D12Resource> fg_layer;
    bool layer_valid = false, layer_paired = false, color_sdr = false;
    uint32_t mask_slot = 0, previous_index = 0;
    bool previous_ok = false;
    int64_t mask_time = 0;  // most recent picture of the mask's own group, never extended by reuse
    ComPtr<ID3D12Resource> fg_character;  // computed with fg_depth before the game's motion texture can be reused
    bool character_ok = false, character_motion = false;
    bool color_ok = false, depth_ok = false, last_ui_ok = false, native_ui = false, draw_ui = false;
    int64_t scene_tag = 0, color_time = 0;
    int64_t fg_input_time = 0;   // actual DLSS-G sample time, never refreshed by reuse
    uint32_t fg_input_index = 0;
    bool fg_input_matched = false;
    uint32_t color_index = 0, depth_index = 0, mask_index = 0;  // the game frame each snapshot belongs to
    float depth_near = 0, depth_far = 0;
    DepthSource depth_source = DepthSource::none;
    int64_t depth_eval = 0;
    camera::FrameCam depth_camera;  // original camera, never the interpolated pose
    DepthPivot depth_pivot;
    int64_t relative_shot = 0, relative_time = 0;
    uint64_t relative_frame = 0;
    bool relative_inverted = false;
    ProtectionStats protection;
};
Frame g_frame;

// HUD-less captures. g_hud_mutex guards g_frame.hud and the bookkeeping writes.
std::mutex g_hud_mutex;
std::atomic<int> g_hud_latest{-1};
std::atomic<uint64_t> g_hud_frame[2];
std::atomic<int> g_hud_source[2];
std::atomic<uint64_t> g_captures[5];

// Owned by the add-on. Guarded by g_hud_mutex, like the frame dimensions.
// An invalidated entry still owns its descriptors until both queues retire.
struct FgHudEntry {
    ComPtr<ID3D12Resource> scene, layer;
    uint32_t index = 0, ticket = 0;
    int64_t time = 0;
    uint64_t read_until = 0;
    bool matched = false, paired = false;
};
FgHudEntry g_fg_hud[kFgHudSlots];
std::atomic<uint64_t> g_fg_hud_copies{0}, g_fg_hud_busy{0}, g_fg_hud_rejected{0};

// Either valid until present or copied into a texture we own at tag time.
struct TagEntry {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t extent[4] = {};  // top, left, width, height
    bool has_index = false;
    uint32_t index = 0;
    uint64_t tag_batch = 0;   // legacy tags adjacent to a particular Streamline camera
    uint64_t present = 0;     // g_presents when it was tagged
    int64_t qpc = 0;
    int64_t scene_tag = 0;    // exact tag that preceded the finished UI draw, even if tokens repeat
    bool stale = false;       // (pick_tag's result) tagged more than a couple of frames ago
    bool snapshot = false;
    uint64_t read_until = 0;
};
constexpr int kTagRing = 8;
struct TagRing {
    // Keep the normal tag history intact when the game switches lifetimes.
    TagEntry e[kTagRing + kSlots];
    int next = 0;
};
std::mutex g_tags_mutex;
TagRing g_tags_hudless, g_tags_draw, g_tags_depth, g_tags_motion, g_tags_ui, g_tags_alpha;
std::atomic<int64_t> g_sl_depth_qpc{0};
std::atomic<int64_t> g_snapshot_depth_qpc{0};

struct DepthEntry {
    ComPtr<ID3D12Resource> tex;
    ComPtr<ID3D12Resource> flow;
    bool has_flow = false, reset = false;
    int64_t eval_qpc = 0;
    uint32_t tex_w = 0, tex_h = 0, w = 0, h = 0;
    bool inverted = true;
    uint64_t frame = ~0ull;
    int64_t camera_qpc = 0;
    // The newest Reflex PRESENT_START frame when the evaluation was recorded. A game evaluates frame N's DLSS
    // after presenting frame N-1 and before presenting N: with frame generation, that is the depth of every picture
    // of group N (depth_copy_for).
    uint32_t after_present = 0;
    bool has_after = false;
    uint32_t ticket = 0;       // MARKER_OUT recorded after the last depth/motion barrier
    uint64_t read_until = 0;   // present queue fence of the last consumer
};
std::mutex g_depth_mutex;
DepthEntry g_depth[kDepthEntries];
int g_depth_latest = -1, g_depth_next = 0;
UINT g_depth_set_next = 0;
std::atomic<uint64_t> g_depth_busy{0};

// The DLSS callback records commands, it does not submit them. The FG present
// queue can run independently, even before the game submits that list.
bool copy_written(int k, uint32_t ticket) {
    return ticket && g_dev.depth_done && g_dev.depth_done[k] == ticket;
}
bool depth_written(int k) {
    return copy_written(k, g_depth[k].ticket);
}

// Only after all output transitions. A recorded list may not yet be submitted.
uint32_t mark_copy(ID3D12GraphicsCommandList2* list, int k) {
    uint32_t ticket = g_dev.depth_done[k] + 1;
    if (!ticket) ticket = 1;
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark{
        g_dev.depth_progress->GetGPUVirtualAddress() + sizeof(uint32_t) * k, ticket};
    constexpr auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    list->WriteBufferImmediate(1, &mark, &mode);
    return ticket;
}

// Under g_depth_mutex. Never overwrite a descriptor or texture while either
// the game is still writing it or the present queue is still sampling it.
int free_depth_slot(uint64_t done) {
    if (done == UINT64_MAX) return -1;
    for (int i = 0; i < kDepthEntries; ++i) {
        const int k = i < kDepthRing ? (g_depth_next + i) % kDepthRing : i;
        const auto& e = g_depth[k];
        if (e.read_until > done || (e.ticket && !depth_written(k))) continue;
        if (k < kDepthRing) g_depth_next = (k + 1) % kDepthRing;
        return k;
    }
    return -1;
}

std::mutex g_ngx_dev_mutex;
ComPtr<ID3D12Device> g_ngx_device;  // the device of the command lists the game hands to NGX
std::atomic<bool> g_reset_requested{false};

struct LatewarpFeature {
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    uint32_t w = 0, h = 0;
    int64_t retry_qpc = 0;
    unsigned frame_id = 0;
    unsigned last_error = 0;
    char status[256] = "not created yet";
    FixedView fixed = {};  // stable addresses for the runtime's four camera parameters
    RouteHistory routes;
    bool fixed_failed = false;
} g_lw;  // used by one thread at a time: the present thread (in the game's frames) or the presenter

void reset_routes() {
    g_lw.routes = {};
    g_route_share[0] = -1.0f;
}

std::mutex g_grave_mutex;
std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> g_grave;  // released some presents later

std::atomic<uint64_t> g_presents{0};
std::mutex g_status_mutex;
WarpStatus g_status;
bool g_calibrating = false;
int64_t g_calib_x0 = 0;
char g_calib_result[128] = "";
int64_t g_hist_x[32] = {}, g_hist_y[32] = {}, g_hist_qpc[32] = {};
// One per input picture, including generated pictures. Count only after a successful submission
// (and Present on the presenter thread). A repeat can be the first refresh with a usable view.
std::atomic<uint64_t> g_frames_warped{0};
struct PictureWarp {
    bool counted = false;
    void submitted(const CamParams& cam, bool valid_view) {
        if (counted || cam.hold_picture || cam.missing_subject_depth || !valid_view) return;
        counted = true;
        ++g_frames_warped;
    }
};
float g_last_coverage = -1.0f;
uint64_t g_hud_untrusted_until = 0;
// HUD-less pictures (by source) that have kept a real HUD in place: when more of the screen than the limit differs
// from one of them, a menu or another large UI is on screen (not a picture that does not match).
bool g_hud_proven[4] = {};
constexpr float kRealHud = 0.005f;  // less: no HUD at all (or the "HUD-less" picture is the finished frame)
uint64_t g_big_ui_until = 0;        // (frame) Frame Warp pauses: a menu or another large UI on screen
bool g_latewarp_dll = false;
float g_game_fps = 0.0f, g_picture_fps = 0.0f;

thread_local bool t_want_native_list = false;
thread_local ID3D12GraphicsCommandList* t_native_list = nullptr;

// What the game's present thread hands the presenter (guarded by g_sets_mutex, as are g_frame.sets).
struct Publication {
    HWND hwnd = nullptr;
    uint32_t w = 0, h = 0;
    int fps_cap = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // typed
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    int64_t wanted_until = 0;  // QPC; the overlay is shown until then (0: hidden)
    char hide_reason[192] = "waiting for the game";
    int latest = -1;           // newest captured set (the GPU may still be rendering it)
    int reading = -1;          // the set the presenter shows
    int reading_prev = -1;     // V8.3: bracketing older set (t_prev <= play_qpc) pinned for two-frame fill
    uint64_t generation = 0;   // the sets were recreated
    uint64_t seq = 0;          // the last publication number
    uint64_t discard_through = 0;  // never show a picture from before a pause
};
std::mutex g_sets_mutex;
Publication g_pub;

// The presenter: its own native queue, command lists, and the overlay (owned by its thread).
struct PSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12CommandList* exec = nullptr;
    ComPtr<ID3D12Resource> matrix;
    float* matrix_ptr = nullptr;
    uint64_t fence_value = 0;
    ComPtr<ID3D12Resource> held[10];
    std::mutex cam_mutex;
    CamParams cam;
    int64_t target = 0;  // when the frame is meant to be seen (QPC): the latch aims there, or at the present if later
    std::atomic<bool> active{false};
    int64_t submitted = 0;  // ExecuteCommandLists (QPC)
    bool timed = false;     // its GPU timestamps are waiting in the readback buffer
};
struct Pres {
    ComPtr<ID3D12CommandQueue> queue;  // native, high priority
    bool low_latency = false;          // created with the setting for NVIDIA's low-latency queue hint on
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event = nullptr;
    uint64_t fence_next = 0;
    PSlot slots[kPSlots];
    int next = 0;
    ComPtr<ID3D12Resource> out;
    ComPtr<ID3D12Resource> seed_depth;  // v0.10.0: half-res R32_UINT forward-splatted target depth seed
    uint32_t out_w = 0, out_h = 0;
    ComPtr<ID3D12Resource> cockpit_env;       // V9: presenter-owned 2048x1024 RGBA16F 360x180 cockpit sphere (PSR state when idle)
    ComPtr<ID3D12Resource> cockpit_env_dist;  // V9.3: presenter-owned 2048x1024 R16F canonical pivot distance sphere (meters)
    bool cockpit_env_ready = false;
    uint64_t cockpit_env_seq = 0;
    int64_t cockpit_env_last_qpc = 0;
    uint32_t cockpit_env_warm_frames = 0;
    float cockpit_env_last_q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float cockpit_env_last_pos[3] = {0.0f, 0.0f, 0.0f};
    ComPtr<ID3D12PipelineState> pso;
    DXGI_FORMAT pso_format = DXGI_FORMAT_UNKNOWN;
    // GPU timestamps of each frame's work (start, end): how long the GPU lets it wait while the game keeps it busy.
    ComPtr<ID3D12QueryHeap> ts_heap;
    ComPtr<ID3D12Resource> ts_readback;  // kPSlots * 2 values
    uint64_t ts_freq = 0;
    uint64_t cal_gpu = 0, cal_cpu = 0;   // the same moment on the GPU's clock and as a QPC value
    std::atomic<bool> ready{false};
};
Pres g_pres;
std::mutex g_pres_latch_mutex;  // held by the latch thread while it reads presenter slots, and while they change
HANDLE g_pres_thread = nullptr;
HANDLE g_pres_wake = nullptr;
std::atomic<bool> g_pres_stop{false};
// Latched until a device change or an explicit switch away from own presentation.
// Only the game thread changes mode and takes over the shared Latewarp feature.
std::atomic<bool> g_rtss_fallback{false};
std::mutex g_pres_status_mutex;
char g_pres_status[256] = "not started";
std::atomic<bool> g_pres_shown{false};
std::atomic<uint64_t> g_pres_presented{0};
std::atomic<float> g_pres_fps{0.0f};
std::atomic<float> g_refresh_hz{0.0f};
std::atomic<float> g_composed_fps{-1.0f}, g_skipped_fps{0.0f};
std::atomic<float> g_pres_late{0.0f};  // share of presenter frames later than one target interval
std::atomic<float> g_pres_new_fps{0.0f};  // game frames the presenter moved on to per second
TurnStats g_own_turns, g_game_turns;  // protected by g_pres_status_mutex
char g_pres_queue[256] = "not created";  // the presenter queue's priority and NVIDIA hints (g_pres_status_mutex)
// The presenter's GPU work over the last second: from submission until the GPU starts it (median, 90th percentile)
// and how long it runs (median), in ms; and the frames queued ahead of the display.
std::atomic<float> g_pres_gpu_wait{0.0f}, g_pres_gpu_wait_hi{0.0f}, g_pres_gpu_work{0.0f};
std::atomic<int> g_pres_queued{1};
// From a game frame's input (its Reflex marker) to the presenter first showing it, smoothed (QPC ticks).
std::atomic<int64_t> g_show_delay{0};
std::atomic<int64_t> g_cam_delay{0};    // the same from the frame's camera time (camera::Pose::t)
// The same for UE4 views, changing by at most 1 ms per picture: the presenter aims all of them from it (presenter_view).
std::atomic<int64_t> g_steady_delay{0};
std::atomic<int64_t> g_mouse_moved{0};  // when the mouse last moved (QPC, latch thread)
std::atomic<int> g_turn_source{0};  // 1 mouse, 2 game camera, 3 both, 4 DLSS motion
std::atomic<uint64_t> g_fg_mouse_late{0}, g_fg_mouse_changed{0}, g_fg_mouse_fallback{0}, g_fg_mouse_own{0};

// When the own presentation captures the frame (present thread only).
struct CaptureSchedule {
    bool sdr = false;         // current swap chain, also used by the deferred ReShade callback
    bool pending = false;     // the present event ran; reshade_present captures this frame
    bool in_present = false;  // reshade_present does not come: capture in the present event
    bool probe = false;       // captured in the present event; does reshade_present come again?
    int missed = 0, again = 0;
    uint64_t frame = 0;
    HWND hwnd = nullptr;
} g_capture;
bool g_overlay_mode = false;  // the mode of the last present

// A count can be verified for one camera and inferred from markers on the
// next. Keep per-picture scheduling intact, report the outcomes together.
struct FgWindow {
    FgStats current, last;
    int64_t start = 0, previous = 0;
    void record(int64_t now, const fg::Cadence& cadence, bool corrected, bool hud, bool bridge) {
        if (!previous || now - previous > qpc_freq() / 4) {
            current = {};
            last = {};
            start = now;
        }
        previous = now;
        ++current.pictures;
        current.corrected += corrected;
        current.hud += hud;
        current.bridged += bridge;
        if (cadence.have_index && !cadence.place) {
            ++current.groups;
            current.matched += cadence.reported;
        }
        if (now - start >= qpc_freq()) {
            last = current;
            current = {};
            start = now;
        }
    }
};

// Snapshot the marker once per present. The render thread can advance while ReShade runs.
// Generated pictures precede the rendered one (chasmlol's reflex2-framewarp-reshade, MIT).
struct FgState {
    bool on = false, by_index = false;
    int64_t started = 0;
    uint32_t index = 0;
    fg::Cadence cadence;
    FgWindow window;
    fg::Menu menu;
    CamParams prev, current;
    camera::FrameCam direct_camera;  // pinned for the remaining presents of this Reflex group
    bool prev_ok = false, current_ok = false;
    // When groups are presented (fg_earlier): the first present of the current one, the last present, and smoothed,
    // the time between the game's frames and between two presents of one group.
    struct Burst {
        int64_t first = 0, last = 0, frame = 0, gap = 0;
        uint32_t gaps = 0;
    } burst, group_timing;
    uint64_t made = 0, own = 0, unknown = 0, unmatched = 0, composed = 0, sizes[8] = {};
    uint64_t recovered = 0, untimed = 0, paired_depth = 0, protected_pictures = 0;
    uint64_t batches = 0, reported = 0;
    struct FrameDepth {  // pictures with the DLSS depth of their own game frame (depth_copy_for), and when it was
        uint64_t frames = 0;  // evaluated relative to that frame's Streamline camera
        uint64_t cached = 0, pending = 0, bridged = 0, unmatched = 0, legacy = 0, legacy_color = 0;
        float min_ms = 0.0f, max_ms = 0.0f;
    } depth;
    bool logged_depth = false, logged_warmup = false;
    struct TimingMisses {
        uint64_t cadence = 0, pose = 0, depth = 0, cut = 0, interval = 0;
    } misses;
    uint64_t masks = 0, differences = 0, rejected = 0, lost = 0;
    uint64_t draws = 0, rejected_draws = 0, unwarped = 0;
    uint64_t input_composed = 0, layer_paired = 0, layer_alpha = 0;
    bool logged_draw = false;
    // The HUD-less tag of a group's game frame, looked for at the group's first picture: found there, not tagged yet,
    // only newer frames tagged; found at a later picture of the group. Pictures that kept the HUD in place with an
    // earlier frame's mask, and pictures warped together with their HUD.
    uint64_t tag_first = 0, tag_not_yet = 0, tag_newer = 0, tag_late = 0, tag_copied = 0, reused = 0, bare = 0;
} g_fg;

// A group's game frame may lack its own tags (see pick_fg_tag): the HUD-less picture, HUD mask and depth of the
// frame before (or the one before that) stand in.
constexpr uint32_t kFgReuse = 2;
constexpr double kDifferenceLifetimeMs = 250.0;  // never carry a difference mask through a long pause
// The game may tag a frame a little after its Reflex present marker: the first pictures of a group may still take it.
constexpr uint32_t kFgLatePlaces = 2;

void bury(ComPtr<ID3D12Resource>&& r);

// One present of a Frame Generation group at `now` (`first`: the group's first).
void note_burst(FgState::Burst& b, bool first, int64_t now, bool rate_changed) {
    if (b.last && (now < b.last || now - b.last >= qpc_freq() / 5)) b = {};
    if (first) {
        const int64_t frame = now - b.first;
        if (frame >= qpc_freq() / 5) b = {};
        // A new multiplier changes the interval between generated pictures,
        // even when the underlying game runs at exactly the same rate.
        if (rate_changed) {
            b.gap = 0;
            b.gaps = 0;
        }
        if (b.first && frame > qpc_freq() / 500 && frame < qpc_freq() / 5)
            b.frame = b.frame ? b.frame + (frame - b.frame) / 8 : frame;
        b.first = now;
    } else if (b.last && now >= b.last && now - b.last < qpc_freq() / 10) {
        const int64_t gap = now - b.last;
        b.gap = b.gaps ? b.gap + (gap - b.gap) / 8 : gap;
        b.gaps = std::min(b.gaps + 1, 1000u);
    }
    b.last = now;
}

// How much earlier than its warp a picture aims (fg_view). The display shows a group's pictures evenly apart, the
// game's own last; DLSS-G may present them together (chasmlol's reflex2-framewarp-reshade, MIT, aims each picture
// as long before the group's last as it is shown before it). Presents already as far apart as the pictures are
// shown need nothing: each aims at its own warp.
int64_t fg_earlier(const fg::Cadence& cadence, const FgState::Burst& b) {
    if (!cadence.generated() || cadence.size < 2 || b.frame <= 0 || b.gaps < 4) return 0;
    const int64_t shown = b.frame / cadence.size;
    return int64_t(cadence.size - 1 - cadence.place) * std::max<int64_t>(0, shown - b.gap);
}

void track_fg() {
    const int64_t last_fg = hooks::g_info.fg_qpc.load();
    const bool on = ms_since(last_fg) < 1000.0;
    if (on != g_fg.on) {
        if (!on) {
            camera::clear_batches();
            // Retain fresh game tags that arrived during the NGX activity timeout.
            std::lock_guard<std::mutex> lock(g_tags_mutex);
            g_snapshot_depth_qpc = 0;
            for (auto* ring : {&g_tags_hudless, &g_tags_draw, &g_tags_depth, &g_tags_motion, &g_tags_ui, &g_tags_alpha})
                for (auto& e : ring->e) {
                    if (e.snapshot) bury(std::move(e.res));
                    if (e.snapshot || e.qpc <= last_fg || ms_since(e.qpc) > 100.0) e = {};
                }
        }
        g_fg = {};
        g_fg.on = on;
        g_fg_mouse_late = g_fg_mouse_changed = g_fg_mouse_fallback = g_fg_mouse_own = 0;
        if (on) g_fg.started = qpc_now();
        g_big_ui_until = g_hud_untrusted_until = 0;
        g_last_coverage = -1.0f;
        g_frame.color_ok = g_frame.depth_ok = g_frame.character_ok = g_frame.last_ui_ok = false;
        g_frame.scene_tag = g_frame.color_time = g_frame.fg_input_time = 0;
        g_frame.previous_ok = false;
        std::fill_n(g_hud_proven, 4, false);
        g_frame.depth_pivot = {};
        g_frame.relative_shot = 0;
        g_frame.protection = {};
        for (Slot& s : g_dev.slots) {
            s.stats_pending = false;
            s.probe_qpc = 0;
        }
        logf(Log::info, "frame generation: interpolation evaluations %s", on ? "active" : "stopped");
    }
    g_fg.by_index = hooks::present_frame(g_fg.index, on);
    if (!on) return;
    auto& cadence = g_fg.cadence;
    // A missing or discontinuous marker breaks the identity of cached HUD data.
    // An indexed tag can still be picked up when the next marker arrives.
    if (!g_fg.by_index || !cadence.have_index || (g_fg.index != cadence.index && g_fg.index != cadence.index + 1)) {
        if (cadence.have_index) {
            std::lock_guard<std::mutex> lock(g_hud_mutex);
            for (auto& e : g_fg_hud)
                if (!g_fg.by_index || !e.matched || e.index != g_fg.index) e.time = 0;
        }
        g_fg.menu = {};
        g_fg.burst = g_fg.group_timing = {};
        g_big_ui_until = 0;
        g_frame.last_ui_ok = g_frame.previous_ok = g_frame.color_ok = false;
        g_frame.depth_ok = g_frame.character_ok = false;
    }
    if (!g_fg.by_index) {
        cadence = {};
        g_fg.prev_ok = g_fg.current_ok = false;
        g_fg.direct_camera = {};
        ++g_fg.lost;
    } else {
        const bool first = !cadence.have_index || g_fg.index != cadence.index;
        if (first) {
            g_fg.direct_camera = {};
            g_fg.prev_ok = g_fg.current_ok && cadence.have_index && g_fg.index == cadence.index + 1;
            if (g_fg.prev_ok) g_fg.prev = g_fg.current;
            g_fg.current_ok = false;
        }
        const int64_t now = qpc_now();
        const uint32_t previous_size = cadence.size;
        const uint32_t batch = first && g_settings.fg_support ? camera::batch_size(g_fg.index, now) : 0;
        const uint32_t count = cadence.next(g_fg.index, batch);
        note_burst(g_fg.burst, first, now, previous_size != cadence.size);
        if (first) {
            // Don't change the spacing partway through a burst as its gaps arrive.
            g_fg.group_timing = g_fg.burst;
            ++g_fg.batches;
            if (cadence.reported) ++g_fg.reported;
        }
        if (count) ++g_fg.sizes[std::min<uint32_t>(count, 7)];
        if (cadence.generated()) ++g_fg.made;
        else if (cadence.original()) ++g_fg.own;
        else ++g_fg.unknown;
    }
    static int64_t last_log = 0;
    if ((!g_fg.logged_warmup && ms_since(g_fg.started) > 1500.0) || ms_since(last_log) > 10000.0) {
        if (ms_since(g_fg.started) > 1500.0) g_fg.logged_warmup = true;
        last_log = qpc_now();
        logf(Log::info,
             "frame generation: groups 1/2/3/4/5/6/7+ = %llu/%llu/%llu/%llu/%llu/%llu/%llu, %s %ux; "
             "generated %llu, original %llu, unknown %llu, no marker %llu, missing previous camera %llu; "
             "HUD masks: native %llu, difference %llu, over limit %llu, composite passes %llu; "
             "HUD-less tag at a group's first picture: found %llu, not tagged yet %llu, only newer frames tagged %llu, "
             "found at a later picture %llu, matched temporary copies %llu; "
             "pictures with an earlier frame's HUD mask %llu, without HUD separation %llu",
             (unsigned long long)g_fg.sizes[1], (unsigned long long)g_fg.sizes[2], (unsigned long long)g_fg.sizes[3],
             (unsigned long long)g_fg.sizes[4], (unsigned long long)g_fg.sizes[5], (unsigned long long)g_fg.sizes[6],
             (unsigned long long)g_fg.sizes[7], cadence.reported ? "matched" : "estimate", cadence.size,
             g_fg.made, g_fg.own, g_fg.unknown, g_fg.lost, g_fg.unmatched,
             g_fg.masks, g_fg.differences, g_fg.rejected, g_fg.composed, g_fg.tag_first, g_fg.tag_not_yet, g_fg.tag_newer,
             g_fg.tag_late, g_fg.tag_copied, g_fg.reused, g_fg.bare);
        logf(Log::info, "FG pictures: recovered previous camera for %llu groups, %llu pictures without a safe correction, "
             "%llu with matched depth, %llu with character protection, %llu matched DLSS captures "
             "(evaluated %.1f to %.1f ms from its camera)", g_fg.recovered, g_fg.untimed,
             g_fg.paired_depth, g_fg.protected_pictures, g_fg.depth.frames, g_fg.depth.min_ms, g_fg.depth.max_ms);
        logf(Log::info, "FG depth: %llu cached pictures, %llu writes pending (%llu covered by adjacent depth and character mask), "
             "%llu without a matching copy, %llu busy ring skips, legacy tags paired by camera: %llu depth, %llu HUD-less",
             g_fg.depth.cached, g_fg.depth.pending, g_fg.depth.bridged, g_fg.depth.unmatched, g_depth_busy.exchange(0),
             g_fg.depth.legacy, g_fg.depth.legacy_color);
        g_fg.depth = {};
        const auto& m = g_fg.misses;
        fg::Cadence first = cadence;
        first.place = 0;
        logf(Log::info, "FG timing: %llu/%llu groups with a matched count, %llu/%llu indexed evaluations matched a camera; "
             "skipped pictures: cadence %llu, camera %llu, depth %llu, cut %llu, interval %llu; game frames %.1f ms apart, "
             "presents of a group %.2f ms apart: in the game's frames a %ux group's first picture aims %.1f ms before its warp",
             g_fg.reported, g_fg.batches, hooks::g_info.fg_matches.exchange(0), hooks::g_info.fg_reports.exchange(0),
             m.cadence, m.pose, m.depth, m.cut, m.interval, qpc_ms(g_fg.burst.frame), qpc_ms(g_fg.burst.gap), cadence.size,
             qpc_ms(fg_earlier(first, g_fg.group_timing)));
        g_fg.batches = g_fg.reported = 0;
        g_fg.misses = {};
        logf(Log::info, "FG mouse: %llu updates at GPU arrival (%llu changed angle), %llu kept at submission, "
             "%llu own presentation refreshes", g_fg_mouse_late.exchange(0), g_fg_mouse_changed.exchange(0),
             g_fg_mouse_fallback.exchange(0), g_fg_mouse_own.exchange(0));
        logf(Log::info, "FG HUD: %llu masks from pre-interpolation draws (%llu over limit), %llu estimated originals, "
             "%llu own presentation pictures held unwarped for missing HUD data",
             g_fg.draws, g_fg.rejected_draws, g_fg.differences - g_fg.draws, g_fg.unwarped);
        g_fg.draws = g_fg.rejected_draws = g_fg.unwarped = 0;
        logf(Log::info, "FG UI inputs: %llu/%llu pairs available, %llu pairs recorded, %llu pictures composed, %llu busy, %llu incompatible, "
                        "SDR layers: %llu paired with backbuffer, %llu alpha only",
             hooks::g_info.fg_hud_pairs.exchange(0), hooks::g_info.fg_hud_checks.exchange(0),
             g_fg_hud_copies.exchange(0), g_fg.input_composed, g_fg_hud_busy.exchange(0), g_fg_hud_rejected.exchange(0),
             g_fg.layer_paired, g_fg.layer_alpha);
        g_fg.input_composed = g_fg.layer_paired = g_fg.layer_alpha = 0;
        g_fg.recovered = g_fg.untimed = g_fg.paired_depth = g_fg.protected_pictures = 0;
        std::memset(g_fg.sizes, 0, sizeof(g_fg.sizes));
        g_fg.made = g_fg.own = g_fg.unknown = g_fg.lost = g_fg.unmatched = g_fg.composed = 0;
        g_fg.masks = g_fg.differences = g_fg.rejected = 0;
        g_fg.tag_first = g_fg.tag_not_yet = g_fg.tag_newer = g_fg.tag_late = g_fg.tag_copied = g_fg.reused = g_fg.bare = 0;
    }
}

void set_pres_status(const char* fmt, ...) {
    char text[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(g_pres_status_mutex);
    std::memcpy(g_pres_status, text, sizeof(text));
}

void bury(ComPtr<ID3D12Resource>&& r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.emplace_back(g_presents.load() + 16, std::move(r));
}

void dig(uint64_t now) {
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.erase(std::remove_if(g_grave.begin(), g_grave.end(), [now](const auto& e) { return e.first <= now; }), g_grave.end());
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.cpu0;
    c.ptr += SIZE_T(i) * g_dev.inc;
    return c;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_dev.gpu0;
    g.ptr += UINT64(i) * g_dev.inc;
    return g;
}
D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.rtv0;
    c.ptr += SIZE_T(i) * g_dev.rtv_inc;
    return c;
}

void write_srv(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_dev.dev->CreateShaderResourceView(r, &d, cpu_at(at));
}
void write_uav(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}
void write_uav_raw(UINT at, ID3D12Resource* r, UINT bytes) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = bytes / 4;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}

ComPtr<ID3D12Resource> make_texture(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                    const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a %ux%u texture (format %d): 0x%08X", w, h, int(f), unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

ComPtr<ID3D12Resource> make_buffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                   const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a buffer: 0x%08X", unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

// Creates a command list through the NGX device and finds the native list behind it (ReShade reports
// it in init_command_list, see Warp::on_init_command_list).
HRESULT make_list(ID3D12CommandAllocator* allocator, ComPtr<ID3D12GraphicsCommandList>& list, ID3D12CommandList*& exec) {
    t_want_native_list = true;
    t_native_list = nullptr;
    HRESULT hr = g_dev.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    t_want_native_list = false;
    if (FAILED(hr)) return hr;
    if (g_dev.proxy) {
        if (!t_native_list) return E_NOINTERFACE;
        exec = t_native_list;
    } else {
        exec = list.Get();
    }
    list->Close();
    return S_OK;
}

// An earlier timed-out request can still signal this event. Only the fence
// value proves the slot is reusable. UINT64_MAX means the device was removed.
bool wait_fence(ID3D12Fence* fence, HANDLE event, uint64_t value, DWORD ms) {
    if (!fence) return !value;
    uint64_t done = fence->GetCompletedValue();
    if (done < value) {
        if (!event || FAILED(fence->SetEventOnCompletion(value, event))) return false;
        const auto start = qpc_now();
        DWORD left = ms;
        do {
            const auto wake = WaitForSingleObject(event, left);
            done = fence->GetCompletedValue();
            if (wake != WAIT_OBJECT_0 || done >= value) break;
            const auto elapsed = qpc_ms(qpc_now() - start);
            if (elapsed >= ms) break;
            left = ms - DWORD(elapsed);
        } while (left);
    }
    return done != UINT64_MAX && done >= value;
}
void release_stale_fg_gates(int64_t now);
bool wait_idle() {
    if (wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 100)) return true;
    if (!g_dev.fence || g_dev.fence->GetCompletedValue() == UINT64_MAX) return false;
    release_stale_fg_gates(qpc_now());
    return wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 1900);
}
bool wait_pres_idle() { return wait_fence(g_pres.fence.Get(), g_pres.fence_event, g_pres.fence_next, 2000); }

// No changes to the game's debug settings. If the runtime already collected
// breadcrumbs, record a bounded list of unfinished work once per device.
void report_device_loss() {
    if (g_dev.removed.exchange(true)) return;
    ComPtr<ID3D12Device> dev = g_dev.native;
    if (!dev) return;
    logf(Log::error, "GPU device removed at present %llu, reason 0x%08X, busy depth slots skipped %llu",
         g_presents.load(), unsigned(dev->GetDeviceRemovedReason()), g_depth_busy.load());
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT data{};
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dred))) || FAILED(dred->GetAutoBreadcrumbsOutput(&data)) ||
        !data.pHeadAutoBreadcrumbNode) {
        logf(Log::warning, "DRED breadcrumbs unavailable");
        return;
    }
    unsigned seen = 0, logged = 0;
    for (auto* n = data.pHeadAutoBreadcrumbNode; n && seen < 256 && logged < 12; n = n->pNext, ++seen) {
        if (!n->pLastBreadcrumbValue) continue;
        const UINT done = *n->pLastBreadcrumbValue;
        if (done >= n->BreadcrumbCount) continue;
        logf(Log::warning, "DRED unfinished list %p (%.80ls), queue %p, progress %u/%u",
             n->pCommandList, n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"unnamed",
             n->pCommandQueue, done, n->BreadcrumbCount);
        ++logged;
    }
}

// FG can move presents to another queue. A larger value signalled there could
// overtake all our outstanding work. Never make game queues wait on each other.
bool present_queue_ready(ID3D12CommandQueue* queue, WarpStatus& st) {
    const auto done = g_dev.fence->GetCompletedValue();
    if (!queue || g_dev.fence_failed || done == UINT64_MAX || g_dev.removed.load()) {
        std::snprintf(st.state, sizeof(st.state), "present queue unavailable (see ReShade.log)");
        return false;
    }
    if (g_dev.fence_queue && g_dev.fence_queue != queue && done < g_dev.fence_next) {
        std::snprintf(st.state, sizeof(st.state), "waiting for the previous present queue");
        return false;
    }
    return true;
}

bool signal_present(ID3D12CommandQueue* queue, WarpStatus& st) {
    g_dev.fence_queue = queue;
    const HRESULT hr = queue->Signal(g_dev.fence.Get(), ++g_dev.fence_next);
    if (SUCCEEDED(hr)) return true;
    g_dev.fence_failed = true;
    std::snprintf(st.state, sizeof(st.state), "present fence signal failed (0x%08X)", unsigned(hr));
    logf(Log::error, "%s, device status 0x%08X", st.state, unsigned(g_dev.native->GetDeviceRemovedReason()));
    return false;
}

// ----------------------------------------------------------------------------------------------------
// Late-latch thread. FG uses a single update before the GPU reads the matrix.
// ----------------------------------------------------------------------------------------------------

HANDLE g_latch_thread = nullptr;
HANDLE g_latch_wake = nullptr;
std::atomic<bool> g_latch_stop{false};

// How far back the presenter aims: the game shows its frames this late after reading their input, so aiming at
// the mouse position that long ago, a new frame needs no warp when it appears and the warp only fills in the
// motion between frames (small warps). The latency setting takes part of the delay back (larger warps).
int64_t aim_delay() {
    const double keep = 1.0 - std::clamp(double(g_settings.latency_reduction), 0.0, 1.0);
    return int64_t(double(g_show_delay.load()) * keep);
}

// The presenter shows a newly captured frame for the first time, in its frame meant to be seen at `at` (QPC).
void note_shown(const CamParams& c, int64_t at) {
    const auto smooth = [at](std::atomic<int64_t>& delay, int64_t since) {
        if (!since) return;
        const int64_t d = at - since;
        if (d <= 0 || d > qpc_freq() / 4) return;  // over 250 ms: a hitch, not the usual delay
        const int64_t old = delay.load();
        delay = old > 0 ? old + (d - old) / 8 : d;
    };
    smooth(g_show_delay, c.ref_qpc);
    if (c.base.ok) smooth(g_cam_delay, c.base.t);
    // A picture's own delay varies by up to a refresh with the game's frame pacing and the refresh it
    // lands on. A lasting change (GPU load, frame cap) is followed by at most 1 ms per picture.
    if (c.base.ok && c.direct && c.ue4) {
        const int64_t d = at - c.base.t, old = g_steady_delay.load(), ms = qpc_freq() / 1000;
        if (d > 0 && d <= qpc_freq() / 4) g_steady_delay = old > 0 ? old + std::clamp<int64_t>((d - old) / 8, -ms, ms) : d;
    }
}

// The mouse is in use: it moved within the last 150 ms (or two frame delays, the longer).
bool mouse_in_use(int64_t now) {
    const int64_t moved = std::max(g_mouse_moved.load(), g_input.last_moved_qpc());
    return moved && now - moved < std::max(qpc_freq() * 150 / 1000, 2 * g_show_delay.load());
}

bool first_person();

// Views between the game's pictures follow the camera's position too: a first-person camera's, and a third-person
// one's only when asked. A third-person camera follows its character, which a warp for the camera's movement treats
// as scenery: the character would slide back between pictures and jump forward with each new one. Without it the
// view turns around the character (the estimated pivot), which stays where the picture has it.
bool movement_warped() { return g_settings.warp_movement && (g_settings.warp_movement_third_person || first_person()); }

View limit_game_view(const CamParams& c, View v, bool fg, float phase = 1.0f, bool smooth_pan = false);

// A direct evaluation is timestamped at rendering, not at input sampling. Its mouse tail
// can be empty, or contain the start of a different turn. Use only the part that agrees
// with the observed direction, and only to refine the extrapolated part of the turn.
float direct_tail_gain(const camera::Motion& m, float yaw, float pitch) {
    const float x = m.predicted_yaw, y = m.predicted_pitch;
    const float speed2 = x * x + y * y, dot = x * yaw + y * pitch;
    if (!(speed2 > 1e-10f && dot > 0 && dot * dot >= 0.75f * speed2 * (yaw * yaw + pitch * pitch))) return 0;
    const float ratio = dot / speed2;
    if (!(ratio > 0.25f && ratio < 2.0f)) return 0;
    return (ratio - 1.0f) * 0.125f;
}

// Both presentation modes use the game's camera for controller turns and movement.
bool camera_view_at(CamParams& c, int64_t aim, int64_t now, bool mouse, bool move, View& v, bool in_game = false,
                    float* phase = nullptr, int64_t live_x = 0, int64_t live_y = 0, bool* smooth_pan = nullptr,
                    bool before_picture = false) {
    camera::Motion m;
    camera::MotionOptions options;
    options.in_game = in_game;
    options.grouped = c.grouped;
    options.before_picture = before_picture;
    options.orbit = c.direct || c.grouped ? c.orbit : 0.0f;
    options.fit_local = c.direct && c.depth && c.orbit == 0 && g_settings.pivot_mode == 0;
    options.depth_pivot = c.depth_pivot;
    options.smooth_picture = phase && c.character_mask;
    options.smooth_travel = c.ue4 && move && c.depth && !c.grouped && c.orbit >= kThirdPersonPivot;
    if (!camera::motion_at(aim, c.base, c.direct || !mouse, m, options)) return false;
    if (m.local_orbit > 0) c.orbit = m.local_orbit;
    if (phase) *phase = m.phase;
    if (smooth_pan) *smooth_pan = m.sampled || m.steady;
    v.valid = true;
    v.sampled = m.sampled;
    v.yaw = m.yaw;
    v.pitch = m.pitch;
    // If translation didn't fit the observed turn, adding its residual back
    // can cancel the depth-derived orbit. Keep straight travel and fade it out on turns.
    if (move) {
        v.travel_phase = m.travel_phase;
        const float travel = c.depth_pivot && m.phase > 0
            ? std::clamp(1.0f - std::hypot(v.yaw, v.pitch) * 160.0f / m.phase, 0.0f, 1.0f) : 1.0f;
        for (int i = 0; i < 3; ++i) v.eye[i] = m.move[i] * travel;
    }
    if (!move || c.direct || c.grouped) add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    int source = 2;
    int64_t x0, y0, x1, y1;
    if (mouse && aim > m.known && camera::mouse_at(m.known, x0, y0)) {
        if (aim >= now || !camera::mouse_at(aim, x1, y1)) {
            if (in_game) {
                x1 = live_x;
                y1 = live_y;
            } else g_input.read(x1, y1);
        }
        float dx = float(x1 - x0) * c.yaw_per_count, dy = float(y1 - y0) * c.pitch_per_count;
        if (c.direct) {
            const float gain = direct_tail_gain(m, dx, dy);
            dx = m.predicted_yaw * gain;
            dy = m.predicted_pitch * gain;
        }
        const float yaw1 = v.yaw + dx;
        const float pitch1 = v.pitch + dy;
        add_orbit(c, v.yaw, v.pitch, yaw1, pitch1, v.eye);
        v.yaw = yaw1;
        v.pitch = pitch1;
        if (dx != 0 || dy != 0) source = 3;
    }
    g_turn_source.store(source, std::memory_order_relaxed);
    return true;
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y);

// A picture without camera matrices has one estimate of the background's turn (from DLSS motion), read once.
struct GroupRefresh {
    View end;
    bool sampled = false;
};

// DLSS reports where each current pixel was in the previous picture. Estimate
// the common background turn, in radians per rendered frame. Nearby objects,
// unrendered sky, large cuts and competing directions cannot steer the view.
View background_turn(const CamParams& c, const FlowSample* grid, bool inverted) {
    if (!grid || !c.relative_depth || !(c.vfov > 0.05f && c.vfov < 3 && c.aspect > 0)) return {};
    constexpr int count = kFlowCols * kFlowRows;
    struct Sample { float x, y, z; UINT column; };
    Sample turns[count];
    float dist[count], yaw[count], pitch[count];
    const float ty = std::tan(c.vfov * 0.5f), tx = ty * c.aspect;
    int n = 0;
    for (UINT j = 0; j < kFlowRows; ++j) for (UINT i = 0; i < kFlowCols; ++i) {
        const auto& s = grid[j * kFlowCols + i];
        const float d = inverted ? s.depth : 1 - s.depth;
        if (!(d > 1e-7f && d < 1.0f && std::fabs(s.u) < 0.24f && std::fabs(s.v) < 0.24f)) continue;
        const float x = ((2 * i + 1.0f) / kFlowCols - 1) * tx;
        const float y = (1 - (2 * j + 1.0f) / kFlowRows) * ty;
        const float dx = 2 * s.u * tx, dy = -2 * s.v * ty;
        // First-order pinhole projection. A third-person orbit cancels the
        // rotation near the character. Discard those ill-conditioned samples.
        const float a = 1.0f - c.orbit * d / 0.1f;
        if (a < 0.40f) continue;
        const float det = a * (a + x * x + y * y);
        const float u = ((a + y * y) * dx - x * y * dy) / det;
        const float v = ((a + x * x) * dy - x * y * dx) / det;
        if (!(std::fabs(u) < 0.18f && std::fabs(v) < 0.18f)) continue;
        dist[n] = d;
        turns[n++] = {u, v, d, i};
    }
    if (n < 24) return {};
    const auto quantile = [](float* v, int size, int k) {
        std::nth_element(v, v + k, v + size);
        return v[k];
    };
    const float far_limit = quantile(dist, n, n * 3 / 5);
    int m = 0;
    for (int i = 0; i < n; ++i) if (turns[i].z <= far_limit) {
        yaw[m] = turns[i].x;
        pitch[m++] = turns[i].y;
    }
    const float u = quantile(yaw, m, m / 2), v = quantile(pitch, m, m / 2);
    const float length = std::hypot(u, v);
    if (length > 0.14f) return {};
    const float tolerance = std::max(0.0012f, 0.28f * length);
    int agree = 0, left = 0, right = 0;
    for (int i = 0; i < n; ++i) if (turns[i].z <= far_limit) {
        const float x = turns[i].x - u, y = turns[i].y - v;
        if (x * x + y * y <= tolerance * tolerance) {
            ++agree;
            left += turns[i].column < kFlowCols * 3 / 8;
            right += turns[i].column >= kFlowCols * 5 / 8;
        }
    }
    if (agree * 5 < m * 3 || left < 3 || right < 3) return {};
    if (length < 0.00012f) return View{0, 0, {}, true, true};
    return View{u, v, {}, true, true};
}

// A captured picture has one motion estimate. Repeats advance smoothly from
// the unmodified picture, without applying the same delta once per submission.
View relative_view(const CamParams& c, int64_t at, const View& turn) {
    if (!c.first_shown || c.picture_period <= 0) return View{0, 0, {}, true, true};
    const float phase = std::clamp(float(at - c.first_shown) / float(c.picture_period), 0.0f, 1.0f);
    const float reach = std::clamp(g_settings.latency_reduction, 0.0f, 1.0f);
    const bool estimate = g_settings.follow_game_camera && turn.valid && reach < 1.0f;
    View v{0, 0, {}, true, estimate && reach == 0.0f};
    if (estimate) {
        v.yaw = turn.yaw * phase;
        v.pitch = turn.pitch * phase;
    }
    if (!estimate || reach > 0) {
        int64_t x = c.ref_x, y = c.ref_y;
        bool covered = false;
        const int64_t sample = c.ref_qpc + int64_t(double(phase) * c.picture_period);
        if (!estimate && reach < 1 && c.ref_qpc && camera::mouse_at(sample, x, y, &covered)) {
            // A sample just beyond the input history returns its newest value.
            // Don't jump to zero on the last repeat of a slow picture.
            v.yaw = float(x - c.ref_x) * c.yaw_per_count;
            v.pitch = float(y - c.ref_y) * c.pitch_per_count;
            v.sampled = covered && reach == 0.0f;
        }
        if (reach > 0 && c.ref_qpc) {
            g_input.read(x, y);
            const View live = mouse_view(c, x, y);
            v.yaw += (live.yaw - v.yaw) * reach;
            v.pitch += (live.pitch - v.pitch) * reach;
        }
    }
    g_turn_source.store(estimate ? 4 : 1, std::memory_order_relaxed);
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return limit_game_view(c, v, false, phase + (1 - phase) * reach, estimate);
}

bool no_bridge_blocks_mouse(const CamParams& c) {
    return g_settings.no_bridge_enable && g_settings.no_bridge_block_raw_mouse &&
           (c.no_snap.valid ? !c.no_snap.mouse_look : no_bridge::status().connected);
}

// V5.9: Presenter-thread-only adaptive raw-mouse smoother (zero thread race).
// - Slow 1-2 count drift (<=2 counts/frame): 4ms micro-ease turns discrete 6px steps into a smooth 120 Hz arc.
// - Normal/circular/fast motion (>2 counts/frame): 0ms lag (tau=0) so circles stay round with zero waviness.
struct NbPresMouseSmoother {
    bool init = false;
    int64_t last_qpc = 0;
    int64_t last_lx = 0;
    int64_t last_ly = 0;
    double sx = 0.0;
    double sy = 0.0;

    void sample(int64_t at, int64_t lx, int64_t ly, double& out_x, double& out_y) {
        const double dt_s = last_qpc > 0 ? std::clamp(double(at - last_qpc) / double(qpc_freq()), 0.001, 0.1) : 0.0;
        if (!init || dt_s >= 0.09) {
            sx = double(lx);
            sy = double(ly);
            init = true;
        } else {
            const double step_cnt = std::hypot(double(lx - last_lx), double(ly - last_ly));
            if (step_cnt > 2.0) {
                sx = double(lx);
                sy = double(ly);
            } else {
                constexpr double kSlowTauS = 0.0045;
                const double alpha = 1.0 - std::exp(-dt_s / kSlowTauS);
                sx += (double(lx) - sx) * alpha;
                sy += (double(ly) - sy) * alpha;
            }
        }
        last_lx = lx;
        last_ly = ly;
        last_qpc = at;
        out_x = sx;
        out_y = sy;
    }

    void reset() { init = false; }
};
std::atomic<int64_t> g_nb_steady_delay{0};  // V6.7: smoothed Update->Present delay (QPC ticks) for steady zero-snap aim
std::mutex g_nb_v7_mutex;
no_bridge::V7Controller g_nb_v7_ctrl;       // V7: unified always-on aircraft SLERP + exact closed-form head integrator

thread_local NbPresMouseSmoother t_nb_mouse_smooth;

View presenter_view(int64_t at, CamParams c, GroupRefresh* step = nullptr) {
    if (c.hold_picture) return View{0, 0, {}, true, true};
    // V7: Unified always-on aircraft quaternion SLERP + exact closed-form live mouse head integrator + TrackIR.
    // Active at all times inside the cockpit with zero mode switching:
    //  - Aircraft world rotation smoothly interpolates via SLERP over the 16-slot ring buffer (zero overshoot).
    //  - Mouse Free Look integrates live 1000 Hz raw mouse counts clamped to [-165,165]/[-65,65] and drift-locked
    //    to frame N's exact headPanDeg/headTiltDeg (0 ms extra latency, minimal infill, 0 frame-boundary jumps).
    //  - Cockpit interior stays bolted at 0 px via pixel-exact cockpitCamRender depth mask when head is not turning.
    if (g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.cockpit && c.no_snap.has_ring_pose &&
        (!c.grouped || g_settings.no_bridge_with_fg)) {
        int64_t lx = 0, ly = 0;
        g_input.read(lx, ly);
        constexpr float kRadToDeg = 180.0f / 3.14159265358979f;
        const float deg_pan = c.yaw_per_count * kRadToDeg;
        const float deg_tilt = -c.pitch_per_count * kRadToDeg;
        const float reach = std::clamp(g_settings.latency_reduction, 0.0f, 1.0f);
        no_bridge::V7WarpResult r;
        const bool allow_trans = c.depth && g_settings.no_bridge_translate;
        {
            std::lock_guard<std::mutex> lock(g_nb_v7_mutex);
            r = g_nb_v7_ctrl.compute(at, qpc_freq(), c.no_snap, lx, ly, deg_pan, deg_tilt, c.max_angle, reach, allow_trans, c.four_layer);
        }
        if (r.valid) {
            View v;
            v.has_quat_pose = true;
            v.rot_vec[0] = r.rot_vec[0];
            v.rot_vec[1] = r.rot_vec[1];
            v.rot_vec[2] = r.rot_vec[2];
            v.head_rot_vec[0] = r.head_rot_vec[0];
            v.head_rot_vec[1] = r.head_rot_vec[1];
            v.head_rot_vec[2] = r.head_rot_vec[2];
            v.eye[0] = r.eye[0];
            v.eye[1] = r.eye[1];
            v.eye[2] = r.eye[2];
            v.has_target_pose = true;
            std::memcpy(v.target_cam_rot, r.target_cam_rot, sizeof(v.target_cam_rot));
            std::memcpy(v.target_cam_pos, r.target_cam_pos, sizeof(v.target_cam_pos));
            v.has_target_pos = r.has_target_pos;
            v.eye_blend = r.eye_blend;
            v.play_qpc = r.play_qpc;
            v.valid = true;
            v.sampled = true;
            g_turn_source.store(c.no_snap.mouse_look ? 1 : 5, std::memory_order_relaxed);
            return v;
        }
    }
    const bool nb_mouse_look = g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.mouse_look;
    if (nb_mouse_look && (!c.grouped || g_settings.no_bridge_with_fg)) {
        int64_t lx = 0, ly = 0;
        const int64_t steady_d = c.paired_input ? g_nb_steady_delay.load(std::memory_order_relaxed) : 0;
        bool aim_covered = false;
        if (steady_d > 0 && camera::mouse_at(at - steady_d, lx, ly, &aim_covered) && aim_covered) {
            // Aimed at steady smoothed delay (at - D_smooth): M(at - D) is 100% continuous across variable-FPS
            // Unity frame boundaries (0 reversal snaps, 0 momentum) while clearing edge infill on new frames.
        } else {
            g_input.read(lx, ly);
        }
        double sx = double(lx), sy = double(ly);
        t_nb_mouse_smooth.sample(at, lx, ly, sx, sy);
        const float dx_cnt = float(sx - double(c.ref_x));
        const float dy_cnt = float(sy - double(c.ref_y));
        const float reach = std::clamp(g_settings.latency_reduction, 0.0f, 1.0f);
        View v;
        v.yaw = dx_cnt * c.yaw_per_count * reach;
        v.pitch = dy_cnt * c.pitch_per_count * reach;
        v.valid = std::isfinite(v.yaw) && std::isfinite(v.pitch);
        v.sampled = false;
        g_turn_source.store(1, std::memory_order_relaxed);
        return clamped(c, v);
    }
    t_nb_mouse_smooth.reset();
    // V5.5: Inside the cockpit with Free Look OFF, the cockpit interior is bolted to the aircraft (0px screen motion).
    // Warping the whole frame by rbAngularVel rocks the stationary cockpit and snaps it back every Unity frame.
    // Keep identity 0° warp when Free Look is OFF so rolls & pitches have zero cockpit stutter.
    if (g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.cockpit && !c.no_snap.mouse_look) {
        g_turn_source.store(0, std::memory_order_relaxed);
        return View{0, 0, {}, true, true};
    }
    const bool nb_raw_mouse_active = false;
    if (g_settings.no_bridge_enable && c.no_snap.valid && !nb_raw_mouse_active && (!c.grouped || g_settings.no_bridge_with_fg)) {
        View v;
        constexpr float kVelMaxAngle = 5.0f * 3.14159265f / 180.0f;
        const float vel_cap = std::min(c.max_angle, kVelMaxAngle);
        if (no_bridge::extrapolate(c.no_snap, at, c.first_shown, 0.0f,
                                   vel_cap, c.depth && g_settings.no_bridge_translate, v.rot_vec, v.eye)) {
            v.has_quat_pose = true;
            v.valid = true;
            v.sampled = false;
            g_turn_source.store(5, std::memory_order_relaxed);
            return v;
        }
    }
    if (c.relative_depth && !c.grouped) return relative_view(c, at, step ? step->end : View{});
    if (c.grouped) {
        // Missing group timing at capture means we must show this picture as drawn.
        if (!c.refresh.grouped) return {};
        int64_t x, y;
        g_input.read(x, y);
        return game_view(at, c, c.refresh, x, y);
    }
    if (c.direct && g_settings.follow_game_camera && !c.base.ok) return {};
    if (g_settings.follow_game_camera && c.base.ok) {
        const double keep = 1.0 - std::clamp(double(g_settings.latency_reduction), 0.0, 1.0);
        // NGX reports when DLSS ran, not when the game sampled input. At 0% the first refresh
        // should therefore show exactly this picture, regardless of how long the GPU took.
        // A UE4 view is aimed from one smoothed delay instead (g_steady_delay). With a picture's own
        // delay each one restarts the motion: at 30 fps and 240 Hz a picture stays 7, 8 or 9 refreshes,
        // and the refresh where the next one appears repeats the view or skips more than twice as far.
        // Its first refresh can then come before its camera: back towards the previous one (camera.cpp).
        const int64_t steady_delay = g_steady_delay.load();
        const bool steady = c.direct && c.ue4 && !c.grouped && keep == 1.0 && c.first_shown && steady_delay > 0;
        const int64_t delay = steady ? steady_delay
            : c.direct && c.first_shown ? std::max<int64_t>(0, c.first_shown - c.base.t) : g_cam_delay.load();
        const int64_t aim = at - int64_t(double(delay) * keep);
        View v;
        // Only add raw mouse counts beyond the game's camera when the camera actually follows the mouse;
        // in a cutscene or menu (follows_mouse() == 0) that would rotate a picture the game does not turn.
        const bool mouse = !no_bridge_blocks_mouse(c) &&
                           (!c.direct || keep < 1.0 || nb_raw_mouse_active) && mouse_in_use(at) &&
                           (camera::follows_mouse() == 1 || nb_raw_mouse_active);
        float phase = 1.0f;
        bool smooth_pan = false;
        if (camera_view_at(c, aim, at, mouse, c.depth && movement_warped(), v, false,
                           c.direct && keep == 1.0 ? &phase : nullptr, 0, 0, &smooth_pan, steady)) {
            v.sampled = v.sampled && aim < at;
            return c.direct ? limit_game_view(c, v, false, phase, keep == 1.0 && smooth_pan) : clamped(c, v);
        }
        if (c.direct) return {};  // never substitute an unrelated raw turn across a cut or a gap
    }
    if (no_bridge_blocks_mouse(c)) {
        return View{0, 0, {}, true, true};
    }
    int64_t x, y;
    const int64_t delay = aim_delay();
    bool sampled = false;
    if (delay <= 0 || !camera::mouse_at(at - delay, x, y, &sampled)) g_input.read(x, y);
    g_turn_source.store(1, std::memory_order_relaxed);
    View v = mouse_view(c, x, y);
    v.sampled = sampled;
    return c.direct ? limit_game_view(c, v, false) : v;
}

// False when there is no view to warp to (the matrix then shows the picture as it is).
bool write_presenter_matrix(float* dst, const CamParams& c, int64_t now) {
    return write_matrix_view(dst, c, presenter_view(now, c));
}

// For a turn through a small angle a, the exposed fraction at the far edge
// is about a * (1 + tan(fov/2)^2) / (2 * tan(fov/2)). Keep the mouse and
// camera paths on the same budget, including zooms and narrow vertical FOV.
float edge_angle(float tangent, float fraction) {
    return fraction * 2.0f * tangent / (1.0f + tangent * tangent);
}

float edge_budget(const CamParams& c, bool fg) {
    if (c.direct) return c.depth ? 0.018f : 0.0025f;
    return fg && c.depth && c.base.ok ? 0.04f : 0.025f;
}

// Interpolated pictures and unindexed DLSS cameras have uncertain scene timing. Limit the
// exposed edge at a distant plane, with a separate budget for translation at the pivot.
View limit_game_view(const CamParams& c, View v, bool fg, float phase, bool smooth_pan) {
    const bool limited = fg || c.direct || c.relative_depth;
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return {};
    // A rotation without the paired depth would briefly move a previously pinned subject.
    if (c.missing_subject_depth) return View{0, 0, {}, v.valid, v.sampled};
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    // With no paired depth even a pure rotation drags the whole foreground across the screen.
    const float fraction = edge_budget(c, fg);
    // Spread the same finite correction across the picture's refreshes. Otherwise
    // a fast pan spends the entire budget on the first one and repeats until the next picture.
    if (phase <= 0) return View{0, 0, {}, v.valid, v.sampled};
    const auto limit = [&](float tangent, float budget) {
        const float edge = edge_angle(tangent, budget);
        return limited ? std::min(c.max_angle, edge) * phase : c.max_angle;
    };
    // A fixed one-degree budget leaves a conspicuous jump on the next game
    // picture. Spend more at the sides only on a protected, continuous pan.
    const bool pan = smooth_pan && !fg && (c.direct || c.relative_depth) && c.depth && c.character_mask && c.orbit >= kThirdPersonPivot;
    // At 30 fps a continuous 155 deg/s turn spans 5.2 degrees per picture.
    // Leave room for the entire step only on a paired and protected UE4 view.
    const bool smooth_ue4 = pan && c.ue4 && !c.grouped;
    const float yaw_limit = limit(tan_x, smooth_ue4 ? 0.11f : pan ? 0.072f : fraction);
    const float pitch_limit = limit(tan_y, smooth_ue4 ? 0.06f : fraction);
    if (!(yaw_limit > 0 && pitch_limit > 0)) return {};
    const float ratio = std::max(std::fabs(v.yaw) / yaw_limit, std::fabs(v.pitch) / pitch_limit);
    // Ease a continuing camera pan into the limit instead of freezing the
    // first refresh that touches it. Mouse reports are bounded individually.
    const float k = fg && ratio > 0.8f ? (1.0f - 0.04f / (ratio - 0.6f)) / ratio
                                       : 1.0f / std::max(1.0f, ratio);
    if (!limited && k == 1.0f) return v;
    // Remove the original orbit, then rebuild it at the limited angles. Clamping just the turn
    // would still translate the camera by the entire unclamped orbit.
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    float scale = k;
    if (limited) {
        const float dist = std::max(c.orbit, 10.0f * c.near_o);
        // At a 3.5 m pivot, 46.7 degree vertical FOV, the old 1.5% clamp
        // allowed only 2.3 cm. A protected 30 Hz stride can be about 20 cm.
        const bool travel = v.travel_phase > 0 && c.ue4 && c.depth && c.character_mask && !fg && !c.grouped;
        const float shift = travel ? 0.18f * v.travel_phase : (c.direct ? 0.015f : 0.03f) * phase;
        const float max_shift = c.direct && !c.depth ? 0.0f : shift * dist * std::min(tan_x, tan_y);
        if (travel) scale = 1.0f;
        const float length = std::sqrt(v.eye[0] * v.eye[0] + v.eye[1] * v.eye[1] + v.eye[2] * v.eye[2]);
        if (length > max_shift) scale = std::min(scale, max_shift / length);
    }
    // A large independent translation must never suppress a valid turn.
    v.yaw *= k;
    v.pitch *= k;
    for (float& d : v.eye) d *= scale;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return v;
}

// Without Frame Generation the game's own latency can be several frames (Monster Hunter Wilds: three or four at
// 60 fps). Following the input all the way there turns a fast pan by many degrees per picture: Latewarp fills a
// wide strip at the screen's edge with mirrored scenery and near objects appear twice. A picture follows the
// newer input for one game frame at most (16.7 ms at most, as with FG), and the latency setting takes it the rest
// of the way (100%: the newest input, as before).
int64_t game_frame_horizon() {
    const int64_t longest = qpc_freq() / 60;
    const float fps = g_game_fps;
    if (!(fps > 1.0f)) return longest;
    return std::clamp<int64_t>(int64_t(double(qpc_freq()) / double(fps)), qpc_freq() / 1000, longest);
}

// When a picture without FG aims: `now`, or at most its horizon past `start` (its own input) and then the
// latency setting's share of the rest of the way to `now`.
int64_t horizon_aim(const GameTarget& t, int64_t start, int64_t now) {
    if (t.horizon <= 0 || t.reach >= 1.0f || start <= 0) return now;
    const int64_t limit = start + t.horizon;
    if (now <= limit) return now;
    return limit + int64_t(double(now - limit) * double(std::max(t.reach, 0.0f)));
}

// How much of the screen's width the turn of a picture without FG may expose at an edge, at 0%. A higher latency
// setting widens it; 100% leaves only the largest correction.
constexpr float kFrameEdge = 0.072f;

View limit_frame_turn(const CamParams& c, View v, float reach) {
    if (!v.valid || reach >= 1.0f || !std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return v;
    const float budget = kFrameEdge / std::max(1.0f - std::max(reach, 0.0f), 1e-3f);
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    const auto limit = [&](float tangent) { return budget * 2.0f * tangent / (1.0f + tangent * tangent); };
    const float k = 1.0f / std::max({1.0f, std::fabs(v.yaw) / limit(tan_x), std::fabs(v.pitch) / limit(tan_y)});
    if (k == 1.0f) return v;
    // The orbit around a third-person character follows the limited turn (see limit_game_view).
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    v.yaw *= k;
    v.pitch *= k;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return v;
}

// The mouse turns the game's camera: counts since the picture's input, not just sensor noise, while the game's camera
// follows the mouse (not in a cutscene or menu).
bool mouse_turned(const CamParams& c, int64_t now, int64_t x, int64_t y) {
    if (no_bridge_blocks_mouse(c)) return false;
    return (x != c.ref_x || y != c.ref_y) && (mouse_in_use(now) || std::abs(x - c.ref_x) + std::abs(y - c.ref_y) >= 3) &&
           camera::follows_mouse() == 1;
}

// Like chasmlol's reflex2-framewarp-reshade (MIT), distinguish the camera
// drawn on this picture from the real frame's camera plus newer mouse input.
// Input at a Reflex marker (or at constants arrival) estimates what the game
// read. Without a paired sample, use measured camera motion when available.
bool fg_uses_mouse(int64_t now, const GameTarget& target, int64_t x, int64_t y) {
    if (g_settings.no_bridge_enable && g_settings.no_bridge_block_raw_mouse && !no_bridge::status().mouse_look) return false;
    const auto& r = target.real;
    return !target.follow || (r.qpc && camera::follows_mouse() == 1 &&
        (mouse_in_use(now) || std::abs(double(x) - double(r.x)) + std::abs(double(y) - double(r.y)) >= 3));
}

// No camera history, game calls or queue operations on the GPU's critical path.
View fg_mouse_view(int64_t now, const CamParams& c, const GameTarget& target, int64_t x, int64_t y) {
    const bool follow = target.follow && c.base.ok;
    const int64_t floor = follow ? c.base.t : c.ref_qpc;
    if (!floor || c.missing_subject_depth || !(c.max_angle > 0) || (target.follow && (!follow || !target.real.qpc))) return {};
    const int64_t aim = now - std::max<int64_t>(target.earlier, 0);
    camera::MouseTravel travel;
    if (aim <= floor || !camera::mouse_window(floor, aim, aim == now, x, y, travel)) return View{0, 0, {}, true, false};
    const auto& r = target.real;
    const float ty = std::tan(c.vfov * 0.5f);
    const float budget = edge_budget(c, true);
    const float yaw = std::min(c.max_angle, edge_angle(ty * c.aspect, budget));
    const float pitch = std::min(c.max_angle, edge_angle(ty, budget));
    if (!(yaw > 0 && pitch > 0)) return {};
    // Net displacement selects the target. Scale it by the distance travelled
    // since this picture, including both legs of a reversal. Clipping each
    // report separately can make the output oscillate as the source advances.
    // Without samples spanning the picture's input time, only the net angle
    // is known. Don't infer a reversal from two different camera references.
    const bool split = follow && c.ref_qpc && travel.has_start && aim > r.qpc;
    const auto turn = [split](float to_real, int64_t value, int64_t reference, float per_count, double distance, float cap) {
        const float tail = float(double(value) - double(reference)) * per_count;
        const float angle = to_real + tail;
        const float extent = split ? std::fabs(to_real) + std::fabs(tail) : std::fabs(angle);
        const float path = std::max(extent, float(distance) * std::fabs(per_count));
        return path > cap ? angle * (cap / path) : angle;
    };
    View v{turn(follow ? r.yaw : 0, x, follow ? r.x : c.ref_x, c.yaw_per_count, travel.x, yaw),
           turn(follow ? r.pitch : 0, y, follow ? r.y : c.ref_y, c.pitch_per_count, travel.y, pitch), {}, true, false};
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return {};
    v.fg_mouse = true;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    g_turn_source.store(1, std::memory_order_relaxed);
    return v;
}

View fg_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y) {
    if (fg_uses_mouse(now, target, x, y)) return fg_mouse_view(now, c, target, x, y);
    const int64_t aim = now - std::max<int64_t>(target.earlier, 0);
    if (!c.base.ok || !c.base.t || c.missing_subject_depth || !(c.max_angle > 0)) return {};
    if (aim <= c.base.t) return View{0, 0, {}, true, false};
    View v;
    if (!camera_view_at(c, aim, now, false, target.move, v, true, nullptr, x, y)) return {};
    v.sampled = false;  // re-evaluate at submission rather than fixing this while recording
    return limit_game_view(c, v, true);
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y) {
    if (c.hold_picture) return View{0, 0, {}, true, true};
    const bool nb_raw_mouse_active = g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.mouse_look && mouse_in_use(now);
    if (g_settings.no_bridge_enable && c.no_snap.valid && !nb_raw_mouse_active && (!c.grouped || g_settings.no_bridge_with_fg)) {
        View v;
        constexpr float kVelMaxAngle = 5.0f * 3.14159265f / 180.0f;
        const float vel_cap = std::min(c.max_angle, kVelMaxAngle);
        if (no_bridge::extrapolate(c.no_snap, now, 0, 0.0f,
                                   vel_cap, c.depth && g_settings.no_bridge_translate, v.rot_vec, v.eye)) {
            v.has_quat_pose = true;
            v.valid = true;
            v.sampled = false;
            g_turn_source.store(5, std::memory_order_relaxed);
            return v;
        }
    }
    if (c.direct && g_settings.follow_game_camera && !c.base.ok) return {};
    if (target.grouped) return fg_view(now, c, target, x, y);
    const bool mouse = mouse_turned(c, now, x, y);
    // Bound the target from this picture's own timestamp, even if another
    // evaluation arrives while its command list is waiting for the GPU.
    if (target.follow && c.base.ok && (c.direct || !mouse)) {
        if (c.direct && now - c.base.t > qpc_freq() / 10) return {};
        const int64_t lead = c.direct ? qpc_freq() * 16 / 1000 : 0;
        const int64_t aim = lead ? std::min(now, c.base.t + lead) : horizon_aim(target, c.base.t, now);
        View v;
        if (!camera_view_at(c, aim, now, mouse, target.move, v, true, nullptr, x, y)) return {};
        v.sampled = false;
        return limit_game_view(c, lead ? v : limit_frame_turn(c, v, target.reach), false);
    }
    if (no_bridge_blocks_mouse(c)) {
        return View{0, 0, {}, true, true};
    }
    g_turn_source.store(1, std::memory_order_relaxed);
    // The counts at the aim, when the history (written every millisecond) covers it; else the live ones.
    const int64_t aim = horizon_aim(target, c.ref_qpc, now);
    int64_t hx = x, hy = y;
    bool covered = false;
    if (aim < now && camera::mouse_at(aim, hx, hy, &covered) && covered) {
        x = hx;
        y = hy;
    }
    View v = mouse_view(c, x, y);
    v.sampled = false;
    return limit_game_view(c, limit_frame_turn(c, v, target.reach), false);
}

// The presenter latches at max(now, due). After the deadline even an interpolated target moves
// on every update. Keep latching if recent queue waits suggest the GPU may miss that deadline.
bool presenter_aim_stable(int64_t due, int64_t now) {
    return g_settings.latency_reduction < 1.0f && due > now && qpc_ms(due - now) > g_pres_gpu_wait_hi.load();
}

// Called with cam_mutex held. The submission-time matrix is already valid.
// Do not touch it again after opening the gate, even if the list is still running.
void finish_fg_mouse(Slot& s, bool update) {
    auto& gate = s.gate;
    if (!gate.armed) return;
    if (update) {
        int64_t x, y;
        g_input.read(x, y);
        const View v = fg_mouse_view(qpc_now(), s.cam, s.target, x, y);
        float matrix[32];
        if (v.valid) build_matrix(matrix, s.cam, v);
        update = v.valid && finite_matrix(matrix);
        if (update) {
            store_matrix(s.matrix_ptr, matrix);
            if (std::fabs(v.yaw - gate.yaw) > 1e-6f || std::fabs(v.pitch - gate.pitch) > 1e-6f)
                ++g_fg_mouse_changed;
        }
    }
    gate.armed = 0;
    s.active = false;
    if (update) ++g_fg_mouse_late;
    else ++g_fg_mouse_fallback;
    gate.go->Signal(gate.value);
}

// A temporarily stalled latch thread must not keep the present queue waiting.
// Never race a matrix write or open a newer slot merely because an older one expired.
void release_stale_fg_gates(int64_t now) {
    for (Slot& s : g_dev.slots) {
        if (!s.active.load(std::memory_order_acquire)) continue;
        std::unique_lock<std::mutex> lock(s.cam_mutex, std::try_to_lock);
        if (lock && s.gate.armed && now - s.gate.armed >= qpc_freq() / 10)
            finish_fg_mouse(s, false);
    }
}

// Like chasmlol's in-game warp, wait on the GPU only at the boundary between
// game rendering and reprojection. A slot has no dependency on another queue,
// another picture, the presenter, or work in the next Present callback.
bool arm_fg_mouse(ID3D12CommandQueue* queue, Slot& s, const CamParams& cam, const GameTarget& target, const View& submitted) {
    auto& gate = s.gate;
    if (!g_latch_thread || !g_latch_wake || g_latch_stop || gate.unavailable || !target.grouped ||
        cam.hold_picture || cam.missing_subject_depth || !(target.follow ? target.real.qpc : cam.ref_qpc)) return false;
    if (!gate.ready || !gate.go) {
        if (FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.ready))) ||
            FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.go)))) {
            gate.unavailable = true;
            return false;
        }
    }
    const uint64_t value = ++gate.value;
    if (FAILED(queue->Signal(gate.ready.Get(), value)) ||
        FAILED(gate.ready->SetEventOnCompletion(value, g_latch_wake))) {
        gate.unavailable = true;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        if (g_latch_stop) return false;
        s.cam = cam;
        s.target = target;
        gate.yaw = submitted.yaw;
        gate.pitch = submitted.pitch;
        gate.armed = qpc_now();
        s.active = true;
    }
    // The arrival event may have fired before the slot was published.
    if (gate.ready->GetCompletedValue() >= value) SetEvent(g_latch_wake);
    if (SUCCEEDED(queue->Wait(gate.go.Get(), value))) return true;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    gate.unavailable = true;
    finish_fg_mouse(s, false);
    return true;  // published and already accounted for, including a possible early arrival
}

bool latch_slot(Slot& s, uint64_t done, int64_t now, int64_t x, int64_t y) {
    if (!s.active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    if (!s.active.load(std::memory_order_relaxed)) return false;
    if (s.gate.armed) {
        const uint64_t ready = s.gate.ready->GetCompletedValue();
        const bool stale = ready == UINT64_MAX || g_latch_stop || now - s.gate.armed >= qpc_freq() / 10;
        if (!stale && ready < s.gate.value) return true;
        finish_fg_mouse(s, !stale);
        return false;
    }
    if (done >= s.fence_value) {
        s.active.store(false, std::memory_order_relaxed);
        return false;
    }
    write_matrix_view(s.matrix_ptr, s.cam, game_view(now, s.cam, s.target, x, y));
    return true;
}

bool latch_presenter_slot(PSlot& s, uint64_t done, int64_t now) {
    if (!s.active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    if (!s.active.load(std::memory_order_relaxed)) return false;
    if (done >= s.fence_value) {
        s.active.store(false, std::memory_order_relaxed);
        return false;
    }
    write_presenter_matrix(s.matrix_ptr, s.cam, std::max(now, s.target));
    return true;
}

bool latch_once() {
    int64_t x, y;
    g_input.read(x, y);
    const int64_t now = qpc_now();
    if (!g_input.has_history()) {
        camera::record_mouse(now, x, y);
        // Moved, not just nudged: a few counts from where it last moved (sensor noise, a bumped desk stay below).
        static int64_t anchor_x = 0, anchor_y = 0;
        const int64_t moved = (x > anchor_x ? x - anchor_x : anchor_x - x) + (y > anchor_y ? y - anchor_y : anchor_y - y);
        if (moved >= 3) {
            anchor_x = x;
            anchor_y = y;
            g_mouse_moved = now;
        }
    }
    bool any = false;
    if (g_dev.ready.load(std::memory_order_acquire)) {
        const uint64_t done = g_dev.fence->GetCompletedValue();
        if (done == UINT64_MAX) {
            report_device_loss();
            return false;
        }
        for (Slot& s : g_dev.slots) any |= latch_slot(s, done, now, x, y);
    }
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    if (g_pres.ready.load(std::memory_order_acquire)) {
        const uint64_t done = g_pres.fence->GetCompletedValue();
        for (PSlot& s : g_pres.slots) any |= latch_presenter_slot(s, done, now);
    }
    return any;
}

DWORD WINAPI latch_main(void* module) {
    hooks::ignore_markers_on_this_thread();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    while (!g_latch_stop.load()) {
        const bool busy = latch_once();
        if (!busy && g_input.has_history() && g_latch_wake) {
            // v0.9.7: reflex2warp_input.exe records exact WM_INPUT QPC timestamps directly into shared memory.
            // Sleep indefinitely with zero wakeups while no late-latch GPU matrix slot is active.
            WaitForSingleObject(g_latch_wake, INFINITE);
            continue;
        }
        LARGE_INTEGER due;
        due.QuadPart = busy ? -5000 : -10000;  // 0.5 ms while a frame waits for the GPU, else 1 ms
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE waits[] = {timer, g_latch_wake};
            WaitForMultipleObjects(g_latch_wake ? 2 : 1, waits, FALSE, 20);
        } else if (g_latch_wake)
            WaitForSingleObject(g_latch_wake, 1);
        else
            Sleep(1);
    }
    if (timer) CloseHandle(timer);
    if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

HANDLE start_thread(LPTHREAD_START_ROUTINE fn) {
    HMODULE self = nullptr;  // the thread keeps the add-on loaded until it ends
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(fn), &self);
    HANDLE t = CreateThread(nullptr, 0, fn, self, 0, nullptr);
    if (!t && self) FreeLibrary(self);
    return t;
}

void start_latch() {
    if (g_latch_thread) return;
    g_latch_stop = false;
    g_latch_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_latch_thread = start_thread(latch_main);
    if (!g_latch_thread && g_latch_wake) {
        CloseHandle(g_latch_wake);
        g_latch_wake = nullptr;
    }
}

void stop_latch() {
    if (!g_latch_thread) return;
    g_latch_stop = true;
    if (g_latch_wake) SetEvent(g_latch_wake);
    for (Slot& s : g_dev.slots) {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        finish_fg_mouse(s, false);
    }
    WaitForSingleObject(g_latch_thread, 2000);
    CloseHandle(g_latch_thread);
    g_latch_thread = nullptr;
    if (g_latch_wake) CloseHandle(g_latch_wake);
    g_latch_wake = nullptr;
    camera::clear_mouse_history();  // never interpolate across a device restart
    g_mouse_moved = 0;
}

// ----------------------------------------------------------------------------------------------------
// Latewarp through the game's NGX context
// ----------------------------------------------------------------------------------------------------

int seh_release(int (*fn)(NVSDK_NGX_Handle*), NVSDK_NGX_Handle* h) {
    __try {
        return fn(h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
int seh_destroy(int (*fn)(NVSDK_NGX_Parameter*), NVSDK_NGX_Parameter* p) {
    __try {
        return fn(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void release_latewarp(bool params_too) {
    const hooks::NgxApi* api = hooks::ngx();
    const bool loaded = GetModuleHandleW(L"_nvngx.dll") || GetModuleHandleW(L"nvngx.dll");
    if (g_lw.handle && api && loaded) {
        std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
        seh_release(api->release_feature, g_lw.handle);
    }
    hooks::set_own_handle(nullptr);
    g_lw.handle = nullptr;
    g_lw.w = g_lw.h = 0;
    g_lw.fixed_failed = false;
    reset_routes();
    if (params_too) {
        if (g_lw.params && api && loaded) {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            seh_destroy(api->destroy_parameters, g_lw.params);
        }
        g_lw.params = nullptr;
    }
}

// `idle` waits until no submitted work of the calling path uses the feature any more.
bool ensure_latewarp(ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h, bool (*idle)()) {
    const hooks::NgxApi* api = hooks::ngx();
    if (!api) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "the game's NGX library is not loaded yet");
        return false;
    }
    if (g_lw.handle && g_lw.w == w && g_lw.h == h) return true;
    if (g_lw.handle) {
        if (!idle()) return false;
        release_latewarp(false);
    }
    if (ms_since(g_lw.retry_qpc) < 3000.0) return false;  // after a failure
    g_lw.retry_qpc = qpc_now();
    if (!g_lw.params) {
        NVSDK_NGX_Parameter* p = nullptr;
        int r;
        {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            r = api->allocate_parameters(&p);
        }
        if (!NVSDK_NGX_SUCCEED(r) || !p) {
            std::snprintf(g_lw.status, sizeof(g_lw.status), "NGX AllocateParameters failed: 0x%08X %s", unsigned(r),
                          ngx_result_hint(unsigned(r)));
            logf(Log::error, "%s", g_lw.status);
            return false;
        }
        g_lw.params = p;
    }
    g_lw.params->Set("Latewarp.Output.Width", w);
    g_lw.params->Set("Latewarp.Output.Height", h);
    NVSDK_NGX_Handle* handle = nullptr;
    const int r = api->create(list, kLatewarpFeature, g_lw.params, &handle);
    if (!NVSDK_NGX_SUCCEED(r) || !handle) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "creating Frame Warp failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) logf(Log::error, "%s", g_lw.status);
        g_lw.last_error = unsigned(r);
        return false;
    }
    g_lw.handle = handle;
    g_lw.w = w;
    g_lw.h = h;
    g_lw.last_error = 0;
    hooks::set_own_handle(handle);
    std::snprintf(g_lw.status, sizeof(g_lw.status), "created (%ux%u)", w, h);
    logf(Log::info, "Frame Warp (Latewarp) created on the game's NGX context, %ux%u", w, h);
    return true;
}

void set_subrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
    p->Set(name, w);
    std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
    p->Set(name, h);
}

struct WarpInputs {
    ID3D12Resource* out = nullptr;      // UNORDERED_ACCESS
    ID3D12Resource* hudless = nullptr;  // shader readable
    ID3D12Resource* ui = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* mask = nullptr;
    ID3D12Resource* seed_depth = nullptr;  // v0.10.0: half-res R32_UINT (UNORDERED_ACCESS)
    ID3D12Resource* matrix = nullptr;   // the matrix buffer the GPU reads (late-latched)
    WarpRoute route = WarpRoute::off;
    uint32_t w = 0, h = 0;
};

// Evaluate a candidate only when it could replace a late update. In Auto, a timestamp in the
// past is insufficient: the game can still be computing that pose or the mouse history can be short.
template <typename Sample>
WarpRoute select_route(const CamParams& c, uint32_t height, uint64_t frame, int64_t now, bool can_sample, Sample sample,
                       const CamParams* prev_cam = nullptr, bool has_curr_color = false, bool has_cockpit_env = false) {
    const int mode = std::clamp(g_settings.clean_warp, 0, 2);
    const bool was_clean = g_lw.routes.begin(mode, frame, now);
    if (!mode) return WarpRoute::off;
    if (g_lw.fixed_failed) return WarpRoute::unsupported;
    // A zero-turn first refresh and its moving repeats must agree on depth edges.
    if (mode == 1 && c.depth && g_settings.follow_game_camera &&
        (c.direct || c.relative_depth || (c.grouped && c.orbit >= kThirdPersonPivot))) return WarpRoute::stable_depth;
    if (mode == 1 && !can_sample) return WarpRoute::live;
    const View v = sample();
    if (!v.valid) return WarpRoute::invalid;
    if (mode == 1 && !v.sampled) return WarpRoute::live;
    return clean_route(c, v, height, was_clean, g_lw.fixed, prev_cam, has_curr_color, has_cockpit_env);
}

// NGX parameters are reused. Clear both directions explicitly so a previous view cannot leak
// into a later evaluation when the camera source changes.
template <typename Params>
void bind_camera(Params* p, ID3D12Resource* matrix, float* cameras) {
    p->Set("Latewarp.MatrixBuffer", cameras ? nullptr : static_cast<void*>(matrix));
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(cameras));
    p->Set("Latewarp.ViewToClipMatrix", cameras ? static_cast<void*>(cameras + 16) : nullptr);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", cameras ? static_cast<void*>(cameras + 32) : nullptr);
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", cameras ? static_cast<void*>(cameras + 48) : nullptr);
}

bool evaluate_latewarp(ID3D12GraphicsCommandList* list, const WarpInputs& in) {
    const hooks::NgxApi* api = hooks::ngx();
    NVSDK_NGX_Parameter* p = g_lw.params;
    if (!api || !p || !g_lw.handle) return false;
    p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.HudlessColor", in.hudless);
    p->Set("Latewarp.UIColorAlpha", in.ui);
    p->Set("Depth", in.depth);
    p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.NoWarpMask", in.mask);
    p->Set("Output", in.out);
    set_subrect(p, "Latewarp.Output", in.w, in.h);
    set_subrect(p, "Latewarp.HudlessColor", in.w, in.h);
    set_subrect(p, "Latewarp.Depth", in.w, in.h);
    set_subrect(p, "Latewarp.UIColorAlpha", in.ui ? in.w : 0u, in.ui ? in.h : 0u);
    set_subrect(p, "Latewarp.NoWarpMask", in.mask ? in.w : 0u, in.mask ? in.h : 0u);
    set_subrect(p, "Latewarp.Backbuffer", 0u, 0u);
    set_subrect(p, "Latewarp.MV", 0u, 0u);
    bind_camera(p, in.matrix, in.route == WarpRoute::clean ? g_lw.fixed.cameras : nullptr);
    p->Set("Latewarp.DepthInverted", 0u);  // the stand-in depth is constant; a pure rotation does not depend on it
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", ++g_lw.frame_id);
    p->Set("Jitter.Offset.X", 0.0f);
    p->Set("Jitter.Offset.Y", 0.0f);
    const auto start = qpc_now();
    const int r = api->evaluate(list, g_lw.handle, p);
    const double elapsed = ms_since(start);
    if (elapsed >= 20.0) {
        struct SlowCalls { unsigned count = 0; double peak = 0.0; int64_t last = 0; };
        static SlowCalls by_mode[2];
        auto& slow = by_mode[g_overlay_mode];
        ++slow.count;
        slow.peak = std::max(slow.peak, elapsed);
        if (!slow.last || ms_since(slow.last) >= 2000.0) {
            logf(Log::warning, "Latewarp NGX EvaluateFeature: %u calls >= 20 ms, peak %.1f ms (%s, game entry point)",
                 slow.count, slow.peak, g_overlay_mode ? "own presentation" : "game frames");
            slow = {0, 0.0, qpc_now()};
        }
    }
    if (!NVSDK_NGX_SUCCEED(r)) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "evaluate failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) logf(Log::error, "Frame Warp %s", g_lw.status);
        g_lw.last_error = unsigned(r);
        if (in.route == WarpRoute::clean) {
            // The failed call could have recorded commands. Use a fresh list on the next picture.
            g_lw.fixed_failed = true;
            logf(Log::warning, "Fixed cameras failed, keeping late updates until Frame Warp is recreated");
        }
        return false;
    }
    if (g_lw.last_error) std::snprintf(g_lw.status, sizeof(g_lw.status), "running (%ux%u)", in.w, in.h);
    g_lw.last_error = 0;
    return true;
}

// v0.10.0 Phase 1: Owned HLSL Layer-1 O(1) Forward-Seeded 6-DoF Depth Warper (replaces NVIDIA Latewarp).
bool evaluate_custom_warp(ID3D12GraphicsCommandList* list, const WarpInputs& in, UINT srv_base, UINT uav_base,
                          float near_o, float far_o, bool use_depth) {
    if (!g_dev.pso_layer1_warp || !g_dev.cs_rs_warp || !in.hudless || !in.depth || !in.out || !in.matrix) return false;
    const DXGI_FORMAT color_fmt = typed_format(in.hudless->GetDesc().Format);
    const DXGI_FORMAT ui_fmt = in.ui ? typed_format(in.ui->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool use_seed = use_depth && in.seed_depth && g_dev.pso_clear_seed && g_dev.pso_layer1_seed && g_dev.cs_rs_seed;
    const uint32_t sw = (in.w + 1) / 2;
    const uint32_t sh = (in.h + 1) / 2;
    write_srv(srv_base + 0, in.hudless, color_fmt);
    write_srv(srv_base + 1, in.depth, kWarpDepthFormat);
    write_srv(srv_base + 2, in.ui, ui_fmt);
    write_srv(srv_base + 3, in.mask, in.mask ? kMaskFormat : DXGI_FORMAT_R8_UNORM);
    write_srv(srv_base + 4, use_seed ? in.seed_depth : nullptr, DXGI_FORMAT_R32_UINT);
    write_uav(uav_base + 0, in.out, kWarpFormat);
    if (use_seed) write_uav(uav_base + 1, in.seed_depth, DXGI_FORMAT_R32_UINT);

    const float n = std::max(near_o, 1e-4f);
    const float f = std::max(far_o, n * 2.0f);
    const float w_min = std::max(n * 1.5f, 1.5f);
    const float z_min_world = std::clamp((f / (f - n)) * (1.0f - n / w_min), 0.05f, 0.995f);
    const uint32_t flags = (in.ui ? 1u : 0u) | (in.mask ? 2u : 0u) | (use_depth ? 4u : 0u) | (use_seed ? 8u : 0u);
    struct CustomWarpConst {
        uint32_t w, h;
        float z_min_world;
        uint32_t flags;
        uint32_t seed_w, seed_h;
        uint32_t pad[2];
    } pc{in.w, in.h, z_min_world, flags, use_seed ? sw : 0u, use_seed ? sh : 0u, {0u, 0u}};

    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);

    if (use_seed) {
        // Pass 5a-1: Clear half-res target depth seed to 1.0f (0x3F800000u)
        struct { uint32_t w, h, val, pad; } cc{sw, sh, 0x3F800000u, 0u};
        list->SetComputeRootSignature(g_dev.cs_rs.Get());
        list->SetPipelineState(g_dev.pso_clear_seed.Get());
        list->SetComputeRoot32BitConstants(0, 4, &cc, 0);
        list->SetComputeRootDescriptorTable(2, gpu_at(uav_base + 1));
        list->Dispatch((sw + 15) / 16, (sh + 15) / 16, 1);

        D3D12_RESOURCE_BARRIER uavb{};
        uavb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavb.UAV.pResource = in.seed_depth;
        list->ResourceBarrier(1, &uavb);

        // Pass 5a-2: Half-res forward depth splat via InterlockedMin (O(1) independent of airspeed)
        list->SetComputeRootSignature(g_dev.cs_rs_seed.Get());
        list->SetPipelineState(g_dev.pso_layer1_seed.Get());
        list->SetComputeRoot32BitConstants(0, 8, &pc, 0);
        list->SetComputeRootConstantBufferView(1, in.matrix->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(2, gpu_at(srv_base + 1));
        list->SetComputeRootDescriptorTable(3, gpu_at(uav_base + 1));
        list->Dispatch((sw + 7) / 8, (sh + 7) / 8, 1);

        barrier(list, in.seed_depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    }

    // Pass 5b: Full-res O(1) guided inverse warp + 5-tap clamped Catmull-Rom
    list->SetComputeRootSignature(g_dev.cs_rs_warp.Get());
    list->SetPipelineState(g_dev.pso_layer1_warp.Get());
    list->SetComputeRoot32BitConstants(0, 8, &pc, 0);
    list->SetComputeRootConstantBufferView(1, in.matrix->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(2, gpu_at(srv_base));
    list->SetComputeRootDescriptorTable(3, gpu_at(uav_base + 0));
    list->Dispatch((in.w + 7) / 8, (in.h + 7) / 8, 1);

    if (use_seed) {
        barrier(list, in.seed_depth, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    std::snprintf(g_lw.status, sizeof(g_lw.status), "custom HLSL v0.10.2 (%ux%u)", in.w, in.h);
    g_lw.last_error = 0;
    return true;
}

// ----------------------------------------------------------------------------------------------------
// Device objects
// ----------------------------------------------------------------------------------------------------

void stop_presenter();

void teardown() {
    stop_presenter();
    g_rtss_fallback = false;
    camera::clear_batches();
    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    stop_latch();
    wait_idle();
    release_latewarp(true);
    {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        std::lock_guard<std::mutex> sets_lock(g_sets_mutex);
        g_frame = Frame{};
        for (auto& e : g_fg_hud) e = {};
        g_hud_latest = -1;
        g_pub.latest = g_pub.reading = g_pub.reading_prev = -1;
        g_pub.wanted_until = 0;
        ++g_pub.generation;
    }
    {
        std::lock_guard<std::mutex> lock(g_tags_mutex);
        g_tags_hudless = TagRing{};
        g_tags_draw = TagRing{};
        g_tags_depth = TagRing{};
        g_tags_motion = TagRing{};
        g_tags_ui = TagRing{};
        g_tags_alpha = TagRing{};
        g_sl_depth_qpc = 0;
        g_snapshot_depth_qpc = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        for (DepthEntry& e : g_depth) e = DepthEntry{};
        g_depth_latest = -1;
        g_depth_next = 0;
        g_depth_busy = 0;
        if (g_dev.depth_done) g_dev.depth_progress->Unmap(0, nullptr);
        g_dev.depth_done = nullptr;
        g_dev.depth_progress.Reset();
        g_dev.depth_marker_support = 0;
        g_fg.direct_camera = {};
        g_fg.prev_ok = g_fg.current_ok = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_grave_mutex);
        g_grave.clear();
    }
    g_dev.ready = false;
    for (Slot& s : g_dev.slots) {
        s.active = false;
        s.gate = {};
        if (s.matrix && s.matrix_ptr) s.matrix->Unmap(0, nullptr);
        s.matrix_ptr = nullptr;
        s.matrix.Reset();
        s.stats.Reset();
        s.readback.Reset();
        s.list.Reset();
        s.allocator.Reset();
        s.exec = nullptr;
        for (auto& h : s.held) h.Reset();
        s.fence_value = 0;
        s.stats_pending = false;
        s.probe_qpc = 0;
    }
    g_dev.pso_depth_copy.Reset();
    g_dev.pso_fg_hud.Reset();
    g_dev.pso_depth_convert.Reset();
    g_dev.pso_clear_seed.Reset();
    g_dev.pso_fill.Reset();
    g_dev.pso_coverage.Reset();
    g_dev.pso_mask.Reset();
    g_dev.pso_blit.Reset();
    g_dev.pso_compose.Reset();
    g_dev.pso_near_mask.Reset();
    g_dev.pso_cockpit_mask.Reset();
    g_dev.pso_exposure_fit.Reset();
    g_dev.pso_split_layers.Reset();
    g_dev.pso_clear_cockpit_depth.Reset();
    g_dev.pso_cockpit_env.Reset();
    g_dev.pso_layer1_seed.Reset();
    g_dev.pso_layer1_warp.Reset();
    g_dev.pso_character_mask.Reset();
    g_dev.exposure.Reset();
    g_dev.compose_format = DXGI_FORMAT_UNKNOWN;
    g_dev.blit_format = DXGI_FORMAT_UNKNOWN;
    g_dev.cs_rs.Reset();
    g_dev.cs_rs_split.Reset();
    g_dev.cs_rs_seed.Reset();
    g_dev.cs_rs_warp.Reset();
    g_dev.gfx_rs.Reset();
    g_dev.heap.Reset();
    g_dev.rtv_heap.Reset();
    g_dev.zeros.Reset();
    g_dev.fence.Reset();
    if (g_dev.fence_event) CloseHandle(g_dev.fence_event);
    g_dev.fence_event = nullptr;
    g_dev.fence_next = 0;
    g_dev.fence_queue = nullptr;
    g_dev.fence_failed = false;
    g_dev.removed = false;
    g_dev.next_slot = 0;
    g_dev.dev.Reset();
    g_dev.native = nullptr;
    g_dev.proxy = false;
}

bool init_device(ID3D12Device* native, char* why, size_t why_size) {
    if (g_dev.ready.load()) return true;
    ComPtr<ID3D12Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
        dev = g_ngx_device;
    }
    // v0.10.1 Phase 2: Standalone Custom HLSL + no_bridge initializes directly on the native D3D12 device
    // with ZERO DLSS / NGX / Streamline dependency.
    if (!dev && g_settings.warp_engine == 0 && g_settings.no_bridge_enable && native) {
        dev = native;
    }
    if (!dev) {
        std::snprintf(why, why_size, "waiting for the game's first DLSS frame (turn DLSS on)");
        return false;
    }
    static int64_t last_failure = 0;
    static char last_why[256] = "";
    if (ms_since(last_failure) < 5000.0) {
        std::snprintf(why, why_size, "%s (retrying)", last_why);
        return false;
    }
    if (!compile_shaders()) {
        std::snprintf(why, why_size, "shader compilation failed (see ReShade.log)");
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        last_failure = qpc_now();
        return false;
    }

    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    g_dev.native = native;
    g_dev.dev = dev;
    g_dev.proxy = dev.Get() != g_dev.native;
    const auto fail = [&](const char* what, HRESULT hr) {
        std::snprintf(why, why_size, "%s failed (0x%08X)", what, unsigned(hr));
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        logf(Log::error, "%s", why);
        last_failure = qpc_now();
        dev_lock.unlock();
        teardown();
        return false;
    };
    HRESULT hr;

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kHeapSize;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dev.heap)))) return fail("CreateDescriptorHeap", hr);
    g_dev.cpu0 = g_dev.heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.gpu0 = g_dev.heap->GetGPUDescriptorHandleForHeapStart();
    g_dev.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC rd{};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = kRtvs;
    if (FAILED(hr = dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_dev.rtv_heap)))) return fail("CreateDescriptorHeap (RTV)", hr);
    g_dev.rtv0 = g_dev.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    // Every table entry gets a null descriptor first.
    for (UINT i = 0; i < kHeapSize; ++i) {
        bool uav = false;
        if (i < kDepthBase) {
            uav = slot_descriptor_is_uav(i % kSlotDescriptors);
        } else if (i < kPresBase) {
            uav = (i - kDepthBase) % kDepthSetSize >= 4;
        } else {
            const UINT local = (i - kPresBase) % kPSlotDescriptors;
            uav = (local >= 18 && local < 22) || local >= 26;
        }
        if (uav)
            write_uav(i, nullptr, DXGI_FORMAT_R32_FLOAT);
        else
            write_srv(i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.coverage->GetBufferPointer(), g_blobs.coverage->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs))))
        return fail("CreateRootSignature (compute)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.split_layers->GetBufferPointer(), g_blobs.split_layers->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs_split))))
        return fail("CreateRootSignature (compute split)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.layer1_seed->GetBufferPointer(), g_blobs.layer1_seed->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs_seed))))
        return fail("CreateRootSignature (compute seed)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.layer1_warp->GetBufferPointer(), g_blobs.layer1_warp->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs_warp))))
        return fail("CreateRootSignature (compute warp)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.gfx_rs))))
        return fail("CreateRootSignature (graphics)", hr);
    const auto compute_pso = [&](ID3DBlob* cs, ComPtr<ID3D12PipelineState>& out, ID3D12RootSignature* rs = nullptr) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs ? rs : g_dev.cs_rs.Get();
        d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
    };
    if (FAILED(hr = compute_pso(g_blobs.depth_copy.Get(), g_dev.pso_depth_copy))) return fail("CreateComputePipelineState (depth)", hr);
    if (FAILED(hr = compute_pso(g_blobs.fg_hud.Get(), g_dev.pso_fg_hud)))
        logf(Log::warning, "DLSS-G HUD snapshot unavailable (0x%08X)", unsigned(hr));
    if (FAILED(hr = compute_pso(g_blobs.depth_convert.Get(), g_dev.pso_depth_convert)))
        return fail("CreateComputePipelineState (depth conversion)", hr);
    if (FAILED(hr = compute_pso(g_blobs.clear_seed.Get(), g_dev.pso_clear_seed)))
        return fail("CreateComputePipelineState (clear seed)", hr);
    if (FAILED(hr = compute_pso(g_blobs.fill.Get(), g_dev.pso_fill))) return fail("CreateComputePipelineState (fill)", hr);
    if (FAILED(hr = compute_pso(g_blobs.coverage.Get(), g_dev.pso_coverage))) return fail("CreateComputePipelineState (coverage)", hr);
    if (FAILED(hr = compute_pso(g_blobs.mask.Get(), g_dev.pso_mask))) return fail("CreateComputePipelineState (mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.near_mask.Get(), g_dev.pso_near_mask))) return fail("CreateComputePipelineState (near mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.cockpit_mask.Get(), g_dev.pso_cockpit_mask))) return fail("CreateComputePipelineState (cockpit mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.exposure_fit.Get(), g_dev.pso_exposure_fit))) return fail("CreateComputePipelineState (exposure fit)", hr);
    if (FAILED(hr = compute_pso(g_blobs.split_layers.Get(), g_dev.pso_split_layers, g_dev.cs_rs_split.Get()))) return fail("CreateComputePipelineState (split layers)", hr);
    if (FAILED(hr = compute_pso(g_blobs.clear_cockpit_depth.Get(), g_dev.pso_clear_cockpit_depth))) return fail("CreateComputePipelineState (clear cockpit depth)", hr);
    if (FAILED(hr = compute_pso(g_blobs.cockpit_env_update.Get(), g_dev.pso_cockpit_env))) return fail("CreateComputePipelineState (cockpit env)", hr);
    if (FAILED(hr = compute_pso(g_blobs.layer1_seed.Get(), g_dev.pso_layer1_seed, g_dev.cs_rs_seed.Get())))
        return fail("CreateComputePipelineState (layer1 seed)", hr);
    if (FAILED(hr = compute_pso(g_blobs.layer1_warp.Get(), g_dev.pso_layer1_warp, g_dev.cs_rs_warp.Get())))
        return fail("CreateComputePipelineState (layer1 warp)", hr);
    if (FAILED(hr = compute_pso(g_blobs.character_mask.Get(), g_dev.pso_character_mask)))
        return fail("CreateComputePipelineState (character mask)", hr);
    g_dev.exposure = make_texture(16, 16, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Reflex2Warp V8.4 spatial tint 16x16");

    for (Slot& s : g_dev.slots) {
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
            return fail("CreateCommandAllocator", hr);
        if (FAILED(hr = make_list(s.allocator.Get(), s.list, s.exec))) return fail("creating a command list", hr);
        s.exec->SetName(L"Reflex2Warp game frame or capture");
        s.matrix = make_buffer(512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                               L"Reflex2Warp matrix buffer");
        s.stats = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                              L"Reflex2Warp statistics");
        s.readback = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                                 L"Reflex2Warp statistics readback");
        if (!s.matrix || !s.stats || !s.readback) return fail("creating buffers", E_OUTOFMEMORY);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = s.matrix->Map(0, &none, &p)) || !p) return fail("mapping the matrix buffer", hr);
        s.matrix_ptr = static_cast<float*>(p);
        write_matrix(s.matrix_ptr, CamParams{}, 0, 0);
        s.fence_value = 0;
        s.active = false;
    }
    g_dev.zeros = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                              L"Reflex2Warp zeros");
    if (!g_dev.zeros) return fail("creating buffers", E_OUTOFMEMORY);
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = g_dev.zeros->Map(0, &none, &p)) || !p) return fail("mapping a buffer", hr);
        std::memset(p, 0, kStatsBytes);
        g_dev.zeros->Unmap(0, nullptr);
    }
    // The fence is signalled on the native present queue.
    if (FAILED(hr = g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dev.fence)))) return fail("CreateFence", hr);
    g_dev.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_dev.fence_next = 0;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) &&
        options.WriteBufferImmediateSupportFlags) {
        g_dev.depth_progress = make_buffer(sizeof(uint32_t) * (kDepthEntries + kFgHudSlots), D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp DLSS copy completion");
        void* ptr = nullptr;
        if (g_dev.depth_progress && SUCCEEDED(g_dev.depth_progress->Map(0, nullptr, &ptr))) {
            g_dev.depth_done = static_cast<const volatile uint32_t*>(ptr);
            g_dev.depth_marker_support = options.WriteBufferImmediateSupportFlags;
        }
    }
    if (!g_dev.depth_done) logf(Log::warning, "GPU completion markers unavailable, skipping DLSS depth and UI fallbacks during FG");
    g_dev.next_slot = 0;
    for (int i = 0; i < 2; ++i) {
        g_hud_frame[i] = ~0ull;
        g_hud_source[i] = 0;
    }
    g_hud_latest = -1;
    g_dev.ready = true;
    dev_lock.unlock();
    start_latch();
    logf(Log::info, "device objects created (%s device)", g_dev.proxy ? "ReShade proxy" : "native");
    return true;
}

// A full-screen pass with the blit's vertex shader and root signature, writing `count` render targets.
ComPtr<ID3D12PipelineState> make_gfx_pso(ID3DBlob* ps, const DXGI_FORMAT* formats, UINT count) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g_dev.gfx_rs.Get();
    d.VS = {g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    D3D12_RENDER_TARGET_BLEND_DESC rt{};
    rt.BlendEnable = FALSE;
    rt.LogicOpEnable = FALSE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_ZERO;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.StencilEnable = FALSE;
    d.DepthStencilState.StencilReadMask = 0xFF;
    d.DepthStencilState.StencilWriteMask = 0xFF;
    const D3D12_DEPTH_STENCILOP_DESC keep = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                             D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthStencilState.FrontFace = keep;
    d.DepthStencilState.BackFace = keep;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = count;
    for (UINT i = 0; i < count; ++i) {
        d.BlendState.RenderTarget[i] = rt;
        d.RTVFormats[i] = formats[i];
    }
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = g_dev.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) logf(Log::error, "CreateGraphicsPipelineState (format %d, %u targets) failed: 0x%08X", int(formats[0]), count, unsigned(hr));
    return pso;
}

ComPtr<ID3D12PipelineState> make_blit_pso(DXGI_FORMAT format) { return make_gfx_pso(g_blobs.blit_ps.Get(), &format, 1); }

// Puts together what Latewarp moves of a picture DLSS Frame Generation made (`format`) and its HUD layer.
DXGI_FORMAT ui_layer_format(DXGI_FORMAT bb_format) {
    const DXGI_FORMAT t = typed_format(bb_format);
    return (t == DXGI_FORMAT_R8G8B8A8_UNORM || t == DXGI_FORMAT_B8G8R8A8_UNORM)
        ? DXGI_FORMAT_R8G8B8A8_UNORM
        : kWarpFormat;
}

ComPtr<ID3D12PipelineState> make_compose_pso(DXGI_FORMAT format) {
    const DXGI_FORMAT formats[2] = {format, ui_layer_format(format)};
    return make_gfx_pso(g_blobs.compose_ps.Get(), formats, 2);
}

// The format can be a render target (textures that record_compose writes).
bool can_render(DXGI_FORMAT f) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{};
    s.Format = f;
    return g_dev.dev && SUCCEEDED(g_dev.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof(s))) &&
           (s.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

bool can_uav(DXGI_FORMAT f) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{};
    s.Format = f;
    return g_dev.dev && SUCCEEDED(g_dev.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof(s))) &&
           (s.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0;
}

bool ensure_blit_pso(DXGI_FORMAT format) {
    if (g_dev.pso_blit && g_dev.blit_format == format) return true;
    if (!wait_idle()) return false;
    g_dev.pso_blit = make_blit_pso(format);
    g_dev.blit_format = g_dev.pso_blit ? format : DXGI_FORMAT_UNKNOWN;
    return g_dev.pso_blit != nullptr;
}

// Textures that depend on the back buffer size and format (present thread).
bool ensure_frame(uint32_t w, uint32_t h, DXGI_FORMAT format) {
    Frame& f = g_frame;
    if (f.bb_copy && f.w == w && f.h == h && f.format == format) return true;
    if (!wait_idle()) return false;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    std::lock_guard<std::mutex> sets_lock(g_sets_mutex);
    bury(std::move(f.hud[0]));  // game command lists may still copy into these
    bury(std::move(f.hud[1]));
    for (auto& e : g_fg_hud) e.time = 0;
    f = Frame{};  // (the presenter holds references to what its frames in flight read)
    for (Slot& s : g_dev.slots) s.probe_qpc = 0;
    g_hud_latest = -1;
    g_pub.latest = g_pub.reading = g_pub.reading_prev = -1;
    ++g_pub.generation;
    const DXGI_FORMAT typed = typed_format(format);
    f.bb_copy = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp frame copy");
    f.hud[0] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp HUD-less 0");
    f.hud[1] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp HUD-less 1");
    if (!f.bb_copy || !f.hud[0] || !f.hud[1]) {
        f = Frame{};
        return false;
    }
    f.w = w;
    f.h = h;
    f.format = format;
    logf(Log::info, "frame textures created: %ux%u, back buffer format %d", w, h, int(format));
    return true;
}

// Allocated only when frame generation is used. A failed allocation falls back to whole-picture warp.
bool ensure_fg_snapshots() {
    Frame& f = g_frame;
    if (!f.fg_color) f.fg_color = make_texture(f.w, f.h, typed_format(f.format), D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp FG scene");
    if (!f.last_ui) f.last_ui = make_texture(f.w, f.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kAllSrv, L"Reflex2Warp FG HUD mask");
    if (!f.mask_count) f.mask_count = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp FG mask size");
    return f.fg_color && f.last_ui && f.mask_count;
}

// The textures of the warp in the game's frames.
bool ensure_inband_textures() {
    Frame& f = g_frame;
    if (f.ui && f.out && f.mask && f.depth && f.gen) return true;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const DXGI_FORMAT ui_fmt = ui_layer_format(f.format);
    f.ui = make_texture(f.w, f.h, ui_fmt, uav | rt, kAllSrv, L"Reflex2Warp UI layer");
    const DXGI_FORMAT typed = typed_format(f.format);
    f.gen = make_texture(f.w, f.h, typed, can_render(typed) ? rt : D3D12_RESOURCE_FLAG_NONE, kNpsr,
                         L"Reflex2Warp generated picture without the HUD");
    f.out = make_texture(f.w, f.h, kWarpFormat, uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Reflex2Warp output");
    f.mask = make_texture(f.w, f.h, kMaskFormat, uav, kAllSrv, L"Reflex2Warp weapon mask");
    f.depth = make_texture(f.w, f.h, kWarpDepthFormat, uav, kNpsr, L"Reflex2Warp depth");
    f.seed_depth = make_texture((f.w + 1) / 2, (f.h + 1) / 2, DXGI_FORMAT_R32_UINT, uav,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Reflex2Warp seed depth");
    return f.ui && f.out && f.mask && f.depth && f.seed_depth && f.gen;
}

// The sets handed to the presenter.
bool ensure_sets() {
    Frame& f = g_frame;
    if (f.sets[kSets - 1].color) return true;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const DXGI_FORMAT typed = typed_format(f.format);
    // (render targets too: record_compose writes the pictures DLSS Frame Generation made into them)
    const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_RESOURCE_FLAGS color_flags = (can_render(typed) ? rt : D3D12_RESOURCE_FLAG_NONE) |
                                             (can_uav(typed) ? uav : D3D12_RESOURCE_FLAG_NONE);
    const DXGI_FORMAT ui_fmt = ui_layer_format(f.format);
    const uint32_t dist_w = (f.w + 1) / 2;
    const uint32_t dist_h = (f.h + 1) / 2;
    Set made[kSets];
    for (Set& s : made) {
        s.color = make_texture(f.w, f.h, typed, color_flags, kNpsr, L"Reflex2Warp captured frame");
        s.ui = make_texture(f.w, f.h, ui_fmt, uav | rt, kAllSrv, L"Reflex2Warp captured UI layer");
        s.mask = make_texture(f.w, f.h, kMaskFormat, uav, kAllSrv, L"Reflex2Warp captured weapon mask");
        s.depth = make_texture(f.w, f.h, kWarpDepthFormat, uav, kNpsr, L"Reflex2Warp captured depth");
        s.cockpit = make_texture(f.w, f.h, DXGI_FORMAT_R8G8B8A8_UNORM, uav, kAllSrv, L"Reflex2Warp V8 cockpit layer");
        s.world_hud = make_texture(f.w, f.h, ui_fmt, uav, kAllSrv, L"Reflex2Warp V8 world HUD layer");
        s.cockpit_dist = make_texture(dist_w, dist_h, DXGI_FORMAT_R16_FLOAT, uav, kAllSrv, L"Reflex2Warp V9.3 cockpit dist");
        if (!s.color || !s.ui || !s.mask || !s.depth || !s.cockpit || !s.world_hud || !s.cockpit_dist) return false;
    }
    std::lock_guard<std::mutex> lock(g_sets_mutex);
    for (int i = 0; i < kSets; ++i) f.sets[i] = std::move(made[i]);
    g_pub.latest = g_pub.reading = g_pub.reading_prev = -1;
    ++g_pub.generation;
    return true;
}

// Records a copy of subresource 0 of `src` (in `state`) into `dst`, restoring both states.
void record_copy(ID3D12GraphicsCommandList* list, ID3D12Resource* src, D3D12_RESOURCE_STATES state, ID3D12Resource* dst,
                 const D3D12_BOX* box = nullptr, D3D12_RESOURCE_STATES dst_state = kNpsr) {
    const bool was_own = t_own_commands;
    t_own_commands = true;
    const bool readable = (state & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
    D3D12_RESOURCE_BARRIER b[2];
    UINT n = 0;
    if (!readable) b[n++] = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = transition(dst, dst_state, D3D12_RESOURCE_STATE_COPY_DEST);
    // A depth/stencil source can have a different state on its stencil plane.
    for (UINT i = 0; i < n; ++i) b[i].Transition.Subresource = 0;
    list->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, box);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    list->ResourceBarrier(n, b);
    t_own_commands = was_own;
}

ID3D12Resource* safe_qi_d3d12_resource(void* ptr) {
    if (!ptr) return nullptr;
    ID3D12Resource* r = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(ptr)->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&r))))
            return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return r;
}

// How a HUD-less texture maps onto the frame: all of it when it has the frame's size, else the area the game
// tagged when that has the frame's size (games may keep a texture larger than the screen, the picture in a part
// of it). The same format family and one sample. Its first subresource is copied. g_hud_mutex held.
struct HudCopy {
    bool ok = false;
    bool use_box = false;
    D3D12_BOX box{};
};
HudCopy hud_copy(ID3D12Resource* src, const uint32_t* extent) {
    HudCopy c;
    const D3D12_RESOURCE_DESC d = src->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || format_family(d.Format) != format_family(g_frame.format))
        return c;
    if (d.Width == g_frame.w && d.Height == g_frame.h) {
        c.ok = true;
        return c;
    }
    if (extent && extent[2] == g_frame.w && extent[3] == g_frame.h && uint64_t(extent[1]) + extent[2] <= d.Width &&
        uint64_t(extent[0]) + extent[3] <= d.Height) {
        c.ok = c.use_box = true;
        c.box = D3D12_BOX{extent[1], extent[0], 0, extent[1] + extent[2], extent[0] + extent[3], 1};
    }
    return c;
}

void note_ngx_list(ID3D12GraphicsCommandList* list) {
    if (!list) return;
    ComPtr<ID3D12Device> d;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    if (g_ngx_device.Get() == d.Get()) return;
    if (g_ngx_device) g_reset_requested = true;  // the game made a new device
    g_ngx_device = d;
}

// ----------------------------------------------------------------------------------------------------
// Per-frame decisions
// ----------------------------------------------------------------------------------------------------

bool is_foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

bool cursor_visible() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != nullptr;
}

bool key_pressed(int vk, bool& was_down) {
    if (vk <= 0 || vk > 255) return false;
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool pressed = down && !was_down;
    was_down = down;
    return pressed;
}

void handle_keys() {
    static bool toggle_down = false, calibrate_down = false;
    if (key_pressed(g_settings.toggle_key, toggle_down)) {
        g_settings.enabled = !g_settings.enabled;
        save_settings();
        logf(Log::info, "Frame Warp %s", g_settings.enabled ? "on" : "off");
    }
    if (key_pressed(g_settings.calibrate_key, calibrate_down)) g_warp.toggle_calibration();
}

const char* skip_reason(bool foreground) {
    const bool testing = g_settings.test_yaw != 0.0f;
    if (!g_settings.enabled) return "off (press the toggle key, F8 by default)";
    if (g_calibrating) return "paused while calibrating";
    if (!testing && !foreground) return "paused: the game is not the foreground window";
    if (!testing && g_settings.no_bridge_enable) {
        const auto nb = no_bridge::status();
        if (!nb.connected || !nb.active || !nb.cockpit || !nb.allow_overlay)
            return "paused: not in aircraft cockpit";
    }
    if (!testing && g_settings.skip_when_cursor && cursor_visible()) return "paused: mouse cursor visible (menu or ReShade overlay)";
    if (g_fg.on && !g_settings.fg_support) return "paused: DLSS Frame Generation is on (warping with it is off under Advanced)";
    if (g_settings.skip_when_no_dlss && !(g_settings.warp_engine == 0 && g_settings.no_bridge_enable) &&
        ms_since(hooks::g_info.dlss_qpc.load()) > 250.0)
        return "paused: no DLSS in this frame";
    if (!testing && !g_input.alive()) return "paused: mouse helper (reflex2warp_input.exe) is not running";
    return nullptr;
}

void publish(WarpStatus& st, uint64_t frame) {
    st.presents = frame;
    st.proxy_device = g_dev.proxy;
    st.latewarp_dll_loaded = g_latewarp_dll;
    std::snprintf(st.latewarp, sizeof(st.latewarp), "%s", g_lw.status);
    st.hud_coverage = g_last_coverage;
    st.hud_trusted = g_fg.on ? g_last_coverage <= g_settings.hud_max_coverage : frame >= g_hud_untrusted_until;
    st.big_ui = frame < g_big_ui_until;
    st.calibrating = g_calibrating;
    st.fg_on = g_fg.on;
    st.fg_steady = g_fg.cadence.size >= 2 && g_fg.cadence.place < g_fg.cadence.size;
    st.fg_size = g_fg.cadence.size;
    st.fg_stats = g_fg.window.last;
    if (g_calibrating) {
        int64_t x, y;
        g_input.read(x, y);
        st.calibration_counts = x - g_calib_x0;
    }
    std::snprintf(st.calibration_result, sizeof(st.calibration_result), "%s", g_calib_result);
    st.overlay_mode = g_overlay_mode;
    st.rtss_fallback = g_rtss_fallback.load();
    st.overlay_shown = g_pres_shown.load();
    st.game_fps = g_game_fps;
    st.picture_fps = g_picture_fps;
    st.presented_fps = g_pres_fps.load();
    st.presented = g_pres_presented.load();
    st.late_share = g_pres_late.load();
    st.shown_fps = g_pres_new_fps.load();
    st.gpu_wait_ms = g_pres_gpu_wait.load();
    st.gpu_wait_hi_ms = g_pres_gpu_wait_hi.load();
    st.gpu_work_ms = g_pres_gpu_work.load();
    st.queued_frames = g_pres_queued.load();
    st.turn_source = g_turn_source.load();
    if (g_overlay_mode && st.warping && !g_fg.on)
        st.movement_warped = !st.relative_depth && st.depth_source != DepthSource::none && movement_warped();
    st.show_delay_ms = float(qpc_ms(g_show_delay.load()));
    st.aim_delay_ms = float(qpc_ms(aim_delay()));
    {
        std::lock_guard<std::mutex> lock(g_pres_status_mutex);
        std::memcpy(st.overlay, g_pres_status, sizeof(st.overlay));
        std::memcpy(st.queue, g_pres_queue, sizeof(st.queue));
    }
    std::lock_guard<std::mutex> lock(g_status_mutex);
    g_status = st;

    // v0.9.7: Publish live status at ~4 Hz (or immediately on settings change) into Local\NuclearOptionWarpStatus_v1
    // so NuclearOptionWarpBridge's in-game ATW Settings UI displays live health/FPS/GPU metrics without ReShade.
    static int64_t s_last_shm_pub = 0;
    static uint32_t s_last_gen = 0;
    const uint32_t cur_gen = settings_generation();
    const int64_t now_pub = qpc_now();
    if (!s_last_shm_pub || cur_gen != s_last_gen || qpc_ms(now_pub - s_last_shm_pub) >= 250.0) {
        s_last_shm_pub = now_pub;
        s_last_gen = cur_gen;
        NoWarpStatusV1 ns{};
        ns.magic = NO_WARP_STATUS_MAGIC;
        ns.version = NO_WARP_STATUS_VERSION;
        uint32_t sflags = 0;
        if (g_settings.enabled) sflags |= NO_WARP_ST_ENABLED;
        if (st.warping) sflags |= NO_WARP_ST_WARPING;
        if (st.overlay_shown) sflags |= NO_WARP_ST_OVERLAY_SHOWN;
        if (st.latewarp_dll_loaded) sflags |= NO_WARP_ST_LATEWARP_DLL;
        if (hooks::g_info.ngx_hooked.load(std::memory_order_relaxed)) sflags |= NO_WARP_ST_NGX_HOOKED;
        if (g_input.alive()) sflags |= NO_WARP_ST_INPUT_ALIVE;
        if (st.fg_on) sflags |= NO_WARP_ST_FG_ON;
        if (g_settings.no_bridge_enable && no_bridge::has_recent_world_depth()) sflags |= NO_WARP_ST_FOUR_LAYER;
        if (g_settings.clean_warp > 0 && g_route_share[0].load(std::memory_order_relaxed) > 0.01f) sflags |= NO_WARP_ST_CLEAN_WARP;
        if (st.rtss_fallback) sflags |= NO_WARP_ST_RTSS_FALLBACK;
        if (g_settings.warp_engine == 0) sflags |= NO_WARP_ST_CUSTOM_WARP;
        if (g_settings.no_bridge_enable && no_bridge::has_recent_render_event()) sflags |= NO_WARP_ST_RENDER_HANDSHAKE;
#ifdef NO_ATW_STANDALONE
        sflags |= NO_WARP_ST_STANDALONE_HOST;
#endif
        ns.flags = sflags;
        ns.qpcTimestamp = now_pub;
        ns.qpcFrequency = qpc_freq();
        ns.gameFps = st.game_fps;
        ns.presentedFps = st.presented_fps;
        ns.refreshHz = st.refresh_hz;
        ns.gpuWorkMs = st.gpu_work_ms;
        ns.gpuWaitMs = st.gpu_wait_ms;
        ns.gpuWaitP90Ms = st.gpu_wait_hi_ms;
        ns.lateShare = st.late_share;
        ns.hudCoverage = st.hud_coverage;
        ns.cleanWarpShare = g_route_share[0].load(std::memory_order_relaxed);
        ns.presentFpsCap = g_settings.present_fps_cap;
        ns.cleanWarpMode = g_settings.clean_warp;
        ns.presentQueuedFrames = g_settings.present_queued_frames;
        ns.noBridgeTranslate = g_settings.no_bridge_translate ? 1 : 0;
        ns.hudPatterns = g_settings.hud_patterns ? 1 : 0;
        ns.configGeneration = cur_gen;
        ns.edgeBlur = g_settings.edge_blur;
        ns.latencyReduction = g_settings.latency_reduction;
        ns.noBridgeMaxHorizonMs = g_settings.no_bridge_max_horizon_ms;
        ns.noBridgeStrength = g_settings.no_bridge_strength;
        std::snprintf(ns.stateText, sizeof(ns.stateText), "%s", st.state);
        const std::string ini_u8 = settings_ini_path_utf8();
        std::snprintf(ns.iniPathUtf8, sizeof(ns.iniPathUtf8), "%s", ini_u8.c_str());
        no_bridge::publish_status(ns);
    }
}

// Hides the overlay (own presentation) until the next captured frame.
void hide_overlay(const char* reason) {
    {
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        g_pub.wanted_until = 0;
        g_pub.discard_through = g_pub.seq;
        std::snprintf(g_pub.hide_reason, sizeof(g_pub.hide_reason), "%s", reason);
    }
    if (g_pres_wake) SetEvent(g_pres_wake);
}

// ----------------------------------------------------------------------------------------------------
// Game-side recording (present thread): the finished frame, its HUD-less picture, HUD layer and mask
// ----------------------------------------------------------------------------------------------------

struct Prep {
    uint64_t frame = 0;
    ID3D12Resource* bb = nullptr;
    uint32_t w = 0, h = 0;
    Slot* slot = nullptr;
    int slot_index = -1;
    UINT base = 0;
    ID3D12GraphicsCommandList* L = nullptr;
    ID3D12Resource* hudless = nullptr;
    HudSource hud_source = HudSource::none;
    ComPtr<ID3D12Resource> sl_res;  // the Streamline HUD-less tag, copied at present
    int64_t fg_input_time = 0;
    uint32_t fg_input_index = 0;
    bool fg_input_matched = false, fg_input_paired = false;
    ComPtr<ID3D12Resource> hud_draw;  // rendered picture with UI, before interpolation
    int64_t scene_tag = 0;
    D3D12_RESOURCE_STATES sl_state = D3D12_RESOURCE_STATE_COMMON;
    bool sl_has_index = false, sl_stale = false;
    uint32_t sl_index = 0;
    HudCopy sl_copy;                // which part of it
    bool hud_measured = false, hud_used = false, masked = false;
    bool blend_ui = false;
    bool character_mask = false, character_motion = false;
    bool depth_pivot = false;
    TagEntry sl_ui;
    DXGI_FORMAT ui_format = DXGI_FORMAT_UNKNOWN;
    bool alpha_only = false;
    ComPtr<ID3D12Resource> depth_tex;  // DLSS depth copy (the game's depth values, top-left depth_w x depth_h)
    ComPtr<ID3D12Resource> flow;
    bool relative_depth = false;
    int64_t picture_period = 0, depth_time = 0, depth_shot = 0;
    uint32_t depth_w = 0, depth_h = 0;
    bool depth_inverted = true;
    TagEntry sl_depth;                 // the Streamline depth tag of this frame
    bool fg_depth_cached = false;      // frame generation: the warp's depth comes from the snapshot (g_frame.fg_depth)
    bool fg_depth_bridge = false;      // an interpolated picture still waiting for its second endpoint
    bool unmatched_snapshot() const { return fg_depth_cached && depth_match != 2 && !fg_depth_bridge; }
    int64_t paired_eval = 0;           // DLSS evaluation of this exact FG group
    bool by_index = false;             // the presented frame's Streamline index is known (Reflex marker)
    uint32_t present_index = 0;
    int hud_match = 0, depth_match = 0, cam_match = 0;  // 2: the presented frame's own, 1: the newest, 0: none
    camera::FrameCam cam;              // the game's camera of this frame (cam_match > 0)
    bool grouped_camera = false;       // same direct DLSS evaluation as the first picture of this FG group
    float orbit = 0.0f, near_o = 0.1f, far_o = 1000.0f;
    DepthSource depth_source = DepthSource::none;
    bool generated = false;  // a picture DLSS Frame Generation made (see FgState)
    float fg_t = 1.0f;       // where it lies from the frame before (0) to its own (1)
    ComPtr<ID3D12Resource> nb_cockpit_mask_res;  // V7: cockpitCamRender R32_FLOAT depth copy
    uint32_t nb_cockpit_mask_w = 0, nb_cockpit_mask_h = 0;
    ComPtr<ID3D12Resource> nb_pre_hud_res;       // V8: AfterRendering-1 World+Cockpit+Wings sRGB copy (before HUDUnifiedGlowPass)
    ComPtr<ID3D12Resource> nb_world_hdr_res;     // V8.2: Unoccluded outside world (UberPost sRGB R8G8B8A8 or fallback RGBA16F HDR)
    ComPtr<ID3D12Resource> nb_post_world_hud_res;// V8.1: AfterRendering+1 World+Cockpit+WorldMarkers sRGB copy (before AircraftHUD)
    ComPtr<ID3D12Resource> nb_world_depth_res;   // V8.3: mainCamera AfterRenderingTransparents R32_FLOAT unoccluded world depth
    uint32_t nb_world_depth_w = 0, nb_world_depth_h = 0;
    bool nb_world_is_sdr = false;
    bool nb_cockpit_mask_used = false;
    bool nb_four_layer = false;
    bool direct_sl_hudless = false;
    bool nb_world_depth_converted = false;
};

bool current_direct_camera(const Prep& p) {
    return p.cam.ngx && p.cam.qpc && (p.cam.present == p.frame || p.grouped_camera);
}

void pick_camera(Prep& p) {
    p.cam_match = camera::find(p.by_index, p.present_index, p.cam, p.frame);
    // v0.10.0 Phase 2: Standalone DLSS-free / Streamline-free camera & frame-ID resolution from no_bridge.
    // Uses Unity's deterministic render-thread NoAtwRenderEvent(Time.frameCount) handshake (exact match=2),
    // falling back to the newest populated 16-slot ring entry (match=1) if the render event has not fired yet.
    if (g_settings.no_bridge_enable && (!p.cam_match || !p.cam.has_index || (g_settings.warp_engine == 0 && no_bridge::has_recent_render_event()))) {
        uint32_t nb_frame = 0;
        int64_t nb_qpc = 0;
        bool exact_rt = no_bridge::latest_render_frame(nb_frame, nb_qpc) && ms_since(nb_qpc) <= 250.0;
        if (!exact_rt) {
            no_bridge::FrameRecord latest;
            if (no_bridge::find_latest_frame(latest) && latest.frame_index != 0) {
                nb_frame = latest.frame_index;
            }
        }
        camera::FrameCam nb_cam;
        if (nb_frame != 0 && no_bridge::evaluate_frame_cam(p.frame, nb_cam, nb_frame, /*from_ngx=*/false)) {
            p.cam = nb_cam;
            p.cam_match = exact_rt ? 2 : 1;
            if (exact_rt && !p.by_index) {
                p.by_index = true;
                p.present_index = nb_frame;
            }
            return;
        }
    }
    if (!g_fg.on || !p.by_index || p.cam_match == 2) return;
    if (g_fg.direct_camera.valid && p.present_index == g_fg.index && p.frame >= g_fg.direct_camera.present &&
        p.frame - g_fg.direct_camera.present < 8 && ms_since(g_fg.direct_camera.qpc) < 100.0) {
        p.cam = g_fg.direct_camera;
        p.cam_match = 1;
        p.grouped_camera = true;
    } else if (current_direct_camera(p) && g_fg.cadence.place == 0) {
        g_fg.direct_camera = p.cam;
    }
}

// ReShade.log, every 10 s while presented frames miss their own Streamline camera (and once at the start): a game
// whose frame tokens and present markers disagree, or whose constants stop arriving, leaves its camera unused
// between frames (gamepad turns are then not followed). Without Frame Generation, which shares cameras by design.
void note_camera_pairing(const Prep& p) {
    if (g_fg.on || !p.by_index || !hooks::g_info.sl_frame_tokens.load() || p.cam.ngx) return;
    static uint32_t frames = 0, own = 0, older = 0, newer = 0, untokened = 0, none = 0;
    static int32_t gap = 0;  // presented minus camera frame index, last seen
    static int64_t since = 0;
    static bool reported = false;
    if (!since) since = qpc_now();
    ++frames;
    if (p.cam_match == 2) {
        ++own;
    } else if (!p.cam_match) {
        ++none;
    } else if (!p.cam.has_index) {
        ++untokened;
    } else {
        gap = int32_t(p.present_index - p.cam.index);
        ++(gap > 0 ? older : newer);
    }
    const double ms = ms_since(since);
    if (ms < 10000.0) return;
    if (!reported || own < frames)
        logf(Log::info,
             "camera pairing (%.0f s): %u of %u presented frames had their own Streamline camera; the newest camera instead: %u older, "
             "%u newer (last gap %+d: the presented frame's index minus the camera's), %u without a frame token; no camera: %u; constants of other "
             "viewports ignored so far: %llu",
             ms / 1000.0, own, frames, older, newer, gap, untokened, none,
             static_cast<unsigned long long>(hooks::g_info.sl_other_viewport_constants.load()));
    reported = true;
    frames = own = older = newer = untokened = none = 0;
    gap = 0;
    since = qpc_now();
}

bool matches_relative_depth(const Prep& p, const DepthEntry& e) {
    if (!e.tex || !e.eval_qpc || e.camera_qpc || e.frame != p.frame || !e.w || !e.h || !p.w || !p.h) return false;
    const int64_t age = qpc_now() - e.eval_qpc;
    return age >= 0 && age <= qpc_freq() / 10 &&
           std::fabs(double(e.w) * p.h / (double(e.h) * p.w) - 1.0) <= 0.05;
}

// Called under g_depth_mutex. A newer evaluation can already be recorded before a
// present. Direct hosts have no Streamline token, so use the shared evaluation stamp.
// With frame generation and Reflex markers, every picture of group N shows game frame N: its depth is the
// evaluation recorded after frame N-1's PRESENT_START. A group of 4-8 pictures outlasts the next frame's
// evaluation, so `paired` keeps it for the whole group instead of the two presents after it.
int depth_copy_for(const Prep& p, bool* paired = nullptr) {
    if (paired) *paired = false;
    if (!p.cam_match && !p.cam.ngx && !g_fg.on) {
        // Capture can run after the next evaluation was recorded. Match the
        // local present number, never a future frame's depth or vectors.
        int best = -1;
        for (int i = 0; i < kDepthEntries; ++i) {
            const auto& e = g_depth[i];
            if (!matches_relative_depth(p, e)) continue;
            if (best < 0 || e.w > g_depth[best].w || (e.w == g_depth[best].w && e.eval_qpc > g_depth[best].eval_qpc)) best = i;
        }
        if (best >= 0 || !g_settings.weapon_mask) return best;
    }
    if (!p.cam.ngx) {
        if (!g_fg.on || !p.by_index) return g_depth_latest;
        const int64_t now = qpc_now();
        int best = -1;
        for (int i = 0; i < kDepthEntries; ++i) {
            const auto& e = g_depth[i];
            if (e.frame == ~0ull || !e.has_after || e.after_present + 1 != p.present_index ||
                e.eval_qpc > now || now - e.eval_qpc > qpc_freq() / 10) continue;
            // More than one after the same present: the main view, then the first (a game that records ahead
            // can evaluate the next frame before it presents this one).
            if (best < 0 || e.w > g_depth[best].w || (e.w == g_depth[best].w && e.eval_qpc < g_depth[best].eval_qpc)) best = i;
        }
        // A newer evaluation may already belong to a different game frame,
        // even if it was recorded only a single present ago.
        if (best < 0) return -1;
        if (paired) *paired = true;
        return best;
    }
    if (!current_direct_camera(p)) return -1;
    for (int i = 0; i < kDepthEntries; ++i)
        if (g_depth[i].camera_qpc == p.cam.qpc && g_depth[i].frame == p.cam.present) return i;
    return -1;
}

// A depth copy belongs to this picture: the evaluation of its own game frame (a direct camera's, or the FG
// group's, see depth_copy_for), else one from within the last two presents.
bool depth_current(const Prep& p, const DepthEntry& e, bool paired) {
    return e.frame != ~0ull && (p.grouped_camera || paired || e.frame + 2 >= p.frame);
}

// Super Resolution can supply a perfectly usable depth image without any camera
// matrices. For a perspective projection with a distant far plane, the ratio of
// subject to background depth does not depend on the unknown near plane. Use
// one consistent scale for both orbit and reprojection. Never publish a fake pose.
void prepare_relative_depth(Prep& p, Frame& f, const DepthEntry& e) {
    if (g_fg.on || p.cam_match || p.cam.ngx || !g_settings.use_depth || !p.depth_tex || !matches_relative_depth(p, e)) return;
    const int64_t dt = e.eval_qpc - f.relative_time;
    const uint64_t frames = p.frame - f.relative_frame;
    const bool same = f.relative_shot && !e.reset && e.inverted == f.relative_inverted && frames >= 1 && frames <= 3 &&
                      dt > 0 && dt <= qpc_freq() / 10;
    if (!same) {
        f.relative_shot = e.eval_qpc;
        f.depth_pivot = {};
    }
    f.relative_frame = p.frame;
    f.relative_time = e.eval_qpc;
    f.relative_inverted = e.inverted;
    p.depth_time = e.eval_qpc;
    p.depth_shot = f.relative_shot;
    p.relative_depth = true;
    if (same && e.has_flow && g_overlay_mode && g_settings.follow_game_camera) p.flow = e.flow;
    const int64_t nominal = g_game_fps > 5.0f ? int64_t(qpc_freq() / double(g_game_fps)) : 0;
    const int64_t measured = same ? dt / int64_t(frames) : qpc_freq() / 60;
    p.picture_period = std::clamp<int64_t>(nominal ? nominal : measured, qpc_freq() / 500, qpc_freq() / 10);
}

// 2: the tag of the presented frame (by frame index), 1: the newest recent one, 0: none. With `stale_ok`, else
// the newest one however old (out.stale): games may tag a texture once and keep drawing into it.
// (Without frame generation; see pick_fg_tag.)
int pick_tag(const TagRing& ring, uint64_t frame, bool by_index, uint32_t index, TagEntry& out, bool stale_ok = false) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int newest = -1, any = -1;
    for (int k = 0; k < kTagRing; ++k) {
        const int i = (ring.next + kTagRing - 1 - k) % kTagRing;  // newest first
        const TagEntry& e = ring.e[i];
        if (!e.res) continue;
        if (any < 0) any = i;
        if (e.present + 2 < frame) continue;
        if (by_index && e.has_index && e.index == index) {
            out = e;
            out.stale = false;
            return 2;
        }
        if (newest < 0) newest = i;
    }
    if (newest < 0 && stale_ok) newest = any;
    if (newest < 0) return 0;
    out = ring.e[newest];
    out.stale = newest == any && ring.e[newest].present + 2 < frame;
    return 1;
}

// With frame generation only the tag of the group's own game frame (by its index) is read, at the group's first
// picture: later the game may draw the next frame into the same texture. The game may also tag a frame a little after
// its Reflex present marker, so the next pictures (up to kFgLatePlaces) may still take it while no newer frame is
// tagged. A private snapshot has no such restriction. A legacy tag may only be read on the first picture,
// from the exact camera's batch. A real token takes precedence even if the legacy tag arrived later.
enum class FgTag { found, late, too_late, not_yet, newer_only, none };
FgTag pick_fg_tag(TagRing& ring, const Prep& p, uint32_t place, TagEntry& out, int64_t scene_tag = 0) {
    const uint32_t index = p.present_index;
    const uint64_t batch = p.by_index && p.cam_match == 2 && p.cam.has_index && p.cam.index == index &&
                           !p.cam.ngx && p.cam.orientation_ok && !place ? p.cam.tag_batch : 0;
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int match = -1, legacy = -1;
    bool newer = false, older = false;
    const double lifetime = (&ring == &g_tags_hudless || &ring == &g_tags_draw) ? kDifferenceLifetimeMs : 1000.0;
    for (int k = 0; k < kTagRing + kSlots; ++k) {
        const TagEntry& e = ring.e[k];
        if (!e.res || (scene_tag && e.scene_tag != scene_tag)) continue;
        if (!e.has_index) {
            if (batch && e.tag_batch == batch && !e.snapshot && e.state != D3D12_RESOURCE_STATES(~0u) &&
                ms_since(e.qpc) <= kDifferenceLifetimeMs && (legacy < 0 || e.qpc > ring.e[legacy].qpc)) legacy = k;
            continue;
        }
        if (ms_since(e.qpc) > lifetime) continue;
        const int32_t d = int32_t(e.index - index);
        if (d == 0) {
            if (match < 0 || e.qpc > ring.e[match].qpc) match = k;  // (tagged again: the newest)
        } else if (d > 0) {
            newer = true;
        } else {
            older = true;
        }
    }
    if (match < 0 && legacy >= 0) {
        out = ring.e[legacy];
        out.index = index;
        return FgTag::found;
    }
    if (match >= 0) {
        auto& e = ring.e[match];
        if (!e.snapshot && place != 0 && (place > kFgLatePlaces || newer)) return FgTag::too_late;
        if (e.snapshot) e.read_until = g_dev.fence_next + 1;
        out = e;
        out.stale = false;
        return place == 0 ? FgTag::found : FgTag::late;
    }
    return newer ? FgTag::newer_only : older ? FgTag::not_yet : FgTag::none;
}

void count_fg_tag(FgTag got, uint32_t place) {
    if (got == FgTag::late) ++g_fg.tag_late;
    if (place != 0) return;
    if (got == FgTag::found) ++g_fg.tag_first;
    else if (got == FgTag::not_yet) ++g_fg.tag_not_yet;
    else if (got == FgTag::newer_only) ++g_fg.tag_newer;
}

DXGI_FORMAT ui_view(DXGI_FORMAT fmt, bool alpha_only) {
    if (alpha_only) {
        if (fmt == DXGI_FORMAT_R8_TYPELESS) fmt = DXGI_FORMAT_R8_UNORM;
        if (fmt != DXGI_FORMAT_R8_UNORM && fmt != DXGI_FORMAT_R16_UNORM &&
            fmt != DXGI_FORMAT_R16_FLOAT && fmt != DXGI_FORMAT_R32_FLOAT) return DXGI_FORMAT_UNKNOWN;
    } else {
        if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
            fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) fmt = typed_format(fmt);
        if (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM &&
            fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && fmt != DXGI_FORMAT_R10G10B10A2_UNORM && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return DXGI_FORMAT_UNKNOWN;
    }
    return fmt;
}

// Use the tagged alpha channel as coverage only. The finished picture supplies
// the UI colour in the swap chain's encoding, including any post-processing.
bool pick_ui(Prep& p, TagRing& ring, bool alpha_only) {
    TagEntry tag;
    const FgTag got = pick_fg_tag(ring, p, g_fg.cadence.place, tag);
    if (got != FgTag::found && got != FgTag::late) return false;
    const D3D12_RESOURCE_DESC d = tag.res->GetDesc();
    const auto fmt = ui_view(d.Format, alpha_only);
    if (fmt == DXGI_FORMAT_UNKNOWN || d.Width != p.w || d.Height != p.h || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(tag.state & kNpsr) ||
        tag.extent[0] || tag.extent[1] || (tag.extent[2] && tag.extent[2] != p.w) || (tag.extent[3] && tag.extent[3] != p.h))
        return false;
    p.sl_ui = tag;
    p.ui_format = fmt;
    p.alpha_only = alpha_only;
    return true;
}

// Without a unique camera match the last present marker can precede the
// evaluated frame by one. Keep that bound separate from a confirmed index.
bool recent_fg_input(const Prep& p, int64_t time, uint32_t index, bool matched) {
    const uint32_t age = p.present_index - index;
    return time && p.by_index && age <= (matched ? 1u : 2u) && (!p.cam.reset || (matched && age == 0)) &&
           ms_since(time) <= 100.0;
}

void pick_fg_input(Prep& p) {
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    FgHudEntry* best = nullptr;
    for (int i = 0; i < kFgHudSlots; ++i) {
        auto& e = g_fg_hud[i];
        if (!recent_fg_input(p, e.time, e.index, e.matched) || !copy_written(kDepthEntries + i, e.ticket) ||
            (g_frame.color_ok && e.time <= g_frame.fg_input_time)) continue;
        if (!best || e.time > best->time) best = &e;
    }
    if (!best) return;
    best->read_until = g_dev.fence_next + 1;
    p.sl_res = best->scene;
    p.sl_copy.ok = true;
    p.sl_state = kNpsr;
    p.sl_ui.res = best->layer;
    p.sl_ui.state = kNpsr;
    p.ui_format = kFgLayerFormat;
    p.alpha_only = false;  // the snapshot always packs coverage into .a
    p.fg_input_paired = best->paired;
    p.fg_input_time = best->time;
    p.fg_input_index = best->index;
    p.fg_input_matched = best->matched;
}

// ReShade.log: which HUD-less picture keeps the HUD in place, or why none does (a few times, not every frame).
// verdict: 0 kept in place, 1 a large UI on screen (Frame Warp pauses), 2 not used (the HUD is warped).
void log_hud_measurement(HudSource source, float coverage, int verdict, uint64_t frame) {
    static HudSource last_source = HudSource::none;
    static int last_verdict = 0;
    static int64_t last_log = 0;
    static int logs = 0;
    if (source == last_source && verdict == last_verdict) return;
    if (logs >= 40 || (logs >= 6 && ms_since(last_log) < 10000.0)) return;
    last_source = source;
    last_verdict = verdict;
    last_log = qpc_now();
    ++logs;
    if (verdict == 0)
        logf(Log::info, "HUD: kept in place with the HUD-less picture from %s (%.1f%% of the screen counted as HUD, frame %llu)",
             hud_source_name(source), coverage * 100.0f, static_cast<unsigned long long>(frame));
    else if (verdict == 1)
        logf(Log::info,
             "HUD: %.1f%% of the screen differs from the HUD-less picture from %s (limit %.0f%%), which has kept the HUD in place "
             "before: a menu or another large UI, Frame Warp pauses (frame %llu)",
             coverage * 100.0f, hud_source_name(source), g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
    else
        logf(Log::info,
             "HUD: the HUD-less picture from %s differs from the finished frame in %.1f%% of the screen (limit %.0f%%): not used, the HUD "
             "is warped with the picture (frame %llu)",
             hud_source_name(source), coverage * 100.0f, g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
}

void store_tag(TagRing& ring, const SlTag& t) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    TagEntry& e = ring.e[ring.next];
    ring.next = (ring.next + 1) % kTagRing;
    e = {};
    e.res = t.resource;
    e.state = D3D12_RESOURCE_STATES(t.state);
    std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.has_index = t.has_index;
    e.index = t.index;
    e.tag_batch = t.tag_batch;
    e.present = g_presents.load();
    e.qpc = qpc_now();
}

bool saving_fg_tags() {
    return g_settings.fg_support && ms_since(hooks::g_info.fg_qpc.load()) < 1000.0;
}

// A volatile tag can be overwritten as soon as the tagging call returns.
// Copy only plane zero while it is valid. No dispatch or descriptor changes
// on the game's list. The group's first present converts this into its own snapshot.
bool snapshot_fg_tag(TagRing& ring, const SlTag& t, int64_t scene_tag = 0) {
    // Both colour snapshots may already be copy sources without being compute shader inputs.
    const bool color = t.type == 2;
    if (!t.has_index || !t.list || !saving_fg_tags() ||
        t.state == ~0u || (!color && !(t.state & kNpsr)) || t.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load() || g_dev.removed.load()) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(t.list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native)) return false;
    const auto d = t.resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        d.MipLevels != 1 || uint64_t(t.extent[1]) + t.extent[2] > d.Width || uint64_t(t.extent[0]) + t.extent[3] > d.Height)
        return false;
    auto format = d.Format;
    uint32_t width = uint32_t(d.Width), height = d.Height;
    HudCopy copy;
    if (color) {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        if (!g_frame.bb_copy) return false;
        copy = hud_copy(t.resource, t.extent);
        if (!copy.ok) return false;
        width = g_frame.w;
        height = g_frame.h;
        format = typed_format(g_frame.format);
    } else if (t.type == 0) {
        if (depth_srv_format(format) == DXGI_FORMAT_UNKNOWN) return false;
        if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) format = DXGI_FORMAT_R32G8X24_TYPELESS;
        if (format == DXGI_FORMAT_D24_UNORM_S8_UINT) format = DXGI_FORMAT_R24G8_TYPELESS;
        if (format == DXGI_FORMAT_D32_FLOAT) format = DXGI_FORMAT_R32_TYPELESS;
        if (format == DXGI_FORMAT_D16_UNORM) format = DXGI_FORMAT_R16_TYPELESS;
    } else if ((format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R32G32_FLOAT) ||
               t.extent[0] || t.extent[1]) return false;

    std::lock_guard<std::mutex> lock(g_tags_mutex);
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    TagEntry *slot = nullptr, *empty = nullptr;
    for (int k = kTagRing; k < kTagRing + kSlots; ++k) {
        auto& e = ring.e[k];
        if (!e.res) {
            if (!empty) empty = &e;
            continue;
        }
        // Repeated tags for a token share a slot, even when several are issued
        // before Present. Once selected, the group's source stays immutable.
        if (e.has_index && e.index == t.index && ms_since(e.qpc) < kDifferenceLifetimeMs) {
            if (e.scene_tag == scene_tag) {
                if (e.read_until) return true;
                slot = &e;
                break;
            }
            // A re-tagged scene supersedes its earlier unconsumed draw. A late
            // callback for the old tag must not displace the newer pair.
            if (scene_tag && e.scene_tag < scene_tag && !e.read_until) {
                slot = &e;
                break;
            }
        }
        if (e.read_until > done) continue;
        // After the capture, later presents use the group's own scene and mask.
        // Reuse completed full-resolution allocations before growing either ring.
        const bool consumed = color && e.read_until && int32_t(t.index - e.index) > 0;
        if (!consumed && e.has_index && int32_t(t.index - e.index) < 3 && ms_since(e.qpc) < kDifferenceLifetimeMs) continue;
        if (!slot || e.qpc < slot->qpc) slot = &e;
    }
    if (empty && (!slot || (!color && slot->index != t.index))) slot = empty;
    if (!slot) return false;
    auto& e = *slot;
    if (e.snapshot) {
        const auto old = e.res->GetDesc();
        if (old.Width != width || old.Height != height || old.Format != format) bury(std::move(e.res));
    } else e = {};
    if (!e.res) {
        e.res = make_texture(width, height, format, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                     scene_tag ? L"Reflex2Warp picture before interpolation" : color ? L"Reflex2Warp tagged scene" :
                                     t.type == 0 ? L"Reflex2Warp tagged depth" : L"Reflex2Warp tagged motion");
        if (!e.res) { e = {}; return false; }
    }
    record_copy(t.list, t.resource, D3D12_RESOURCE_STATES(t.state), e.res.Get(), copy.use_box ? &copy.box : nullptr);
    e.state = kNpsr;
    if (color) std::fill_n(e.extent, 4, 0u);  // the snapshot already contains only the tagged display area
    else std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.snapshot = e.has_index = true;
    e.index = t.index;
    e.present = g_presents.load();
    e.qpc = qpc_now();
    e.scene_tag = scene_tag;
    e.read_until = 0;
    if (&ring == &g_tags_hudless && g_settings.hud_patterns)
        t_hud_draw = {e.qpc, t.index};
    return true;
}

// How far in front of the camera it turns around (0: around itself).
float chosen_pivot() {
    switch (g_settings.pivot_mode) {
        case 0: return camera::pivot_estimate();
        case 2: return std::max(0.0f, g_settings.pivot_distance);
        default: return 0.0f;
    }
}

// The camera is a first-person one (it turns around itself).
bool first_person() {
    if (g_settings.no_bridge_enable && no_bridge::status().cockpit) return true;
    if (g_settings.pivot_mode == 1) return true;
    if (g_settings.pivot_mode == 2) return g_settings.pivot_distance < kThirdPersonPivot;
    int samples = 0;
    const float d = camera::pivot_estimate(&samples);
    return samples >= 5 && d < kThirdPersonPivot;
}

// Consume completed depth probes in submission order, even when their command
// allocators will not be reused for another few frames. Never wait for a probe.
void read_depth_probes(int oldest, uint64_t done) {
    auto& pivot = g_frame.depth_pivot;
    for (int i = 0; i < kSlots; ++i) {
        Slot& s = g_dev.slots[(oldest + i) % kSlots];
        if (!s.probe_qpc || !s.fence_value || s.fence_value > done) continue;
        void* ptr = nullptr;
        D3D12_RANGE range{4, kStatsBytes};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const float tracked = pivot.tracked(s.probe_shot, s.probe_qpc);
            const float z = subject_distance(static_cast<const float*>(ptr) + 1, s.probe_near, s.probe_far, tracked, s.probe_shoulders);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            pivot.observe(s.probe_shot, s.probe_qpc, z);
        }
        s.probe_qpc = 0;
    }
}

// A generated picture lies between two real poses. While the game's list for
// the second pose is pending, the first endpoint is usable on the present
// queue. Never borrow the next camera, or extend the snapshot's age/index.
bool bridge_depth(const Frame& f, const Prep& p, const DepthEntry& pending) {
    if (!p.generated || !p.by_index || p.depth_match || p.cam_match != 2 || p.cam.ngx || !p.cam.depth_ok ||
        !p.cam.has_index || p.cam.index != p.present_index || p.cam.reset || pending.reset ||
        !character_protection(g_settings) || !f.depth_ok || !f.character_ok || f.depth_source != DepthSource::dlss ||
        f.depth_index + 1 != p.present_index || !f.depth_eval || ms_since(f.depth_eval) > 100.0) return false;
    const auto& prev = f.depth_camera;
    if (!prev.has_index || prev.index != f.depth_index || prev.inverted != p.cam.inverted ||
        !(p.cam.vfov > 0 && std::fabs(prev.vfov - p.cam.vfov) < 0.02f && std::fabs(prev.aspect - p.cam.aspect) < 0.01f &&
          p.cam.near_dist > 0 && std::fabs(prev.near_dist - p.cam.near_dist) < 0.01f * p.cam.near_dist)) return false;
    const auto a = camera::pose_of(prev), b = camera::pose_of(p.cam);
    return a.pos_ok && b.pos_ok && b.t - a.t <= qpc_freq() / 10 && camera::continuous(a, b, p.orbit);
}

// Takes a free slot, resets its list and picks this frame's HUD-less picture, depth and camera.
bool begin_frame(Prep& p, WarpStatus& st) {
    const int slot_index = g_dev.next_slot;
    Slot& s = g_dev.slots[slot_index];
    if (!wait_fence(g_dev.fence.Get(), g_dev.fence_event, s.fence_value, 100)) {
        release_stale_fg_gates(qpc_now());
        std::snprintf(st.state, sizeof(st.state), "skipped a frame: GPU work has not completed");
        static int64_t last_timeout = 0;
        if (ms_since(last_timeout) > 1000.0) {
            last_timeout = qpc_now();
            logf(Log::warning, "present slot %d pending: fence %llu/%llu, device status 0x%08X", slot_index,
                 g_dev.fence->GetCompletedValue(), s.fence_value, unsigned(g_dev.native->GetDeviceRemovedReason()));
        }
        return false;
    }
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    g_dev.next_slot = (slot_index + 1) % kSlots;
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.active = false;
    }
    for (auto& r : s.held) r.Reset();
    read_depth_probes(slot_index, done);
    if (s.stats_pending) {
        void* ptr = nullptr;
        D3D12_RANGE range{0, 4};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const uint32_t n = *static_cast<const uint32_t*>(ptr);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            g_last_coverage = s.stats_pixels ? float(n) / float(s.stats_pixels) : 0.0f;
            const bool within = g_last_coverage <= g_settings.hud_max_coverage;
            if (g_fg.on) {
                if (!within) ++g_fg.rejected;
                if (s.stats_draw) {
                    if (!within) ++g_fg.rejected_draws;
                    if (!g_fg.logged_draw) {
                        logf(Log::info, "FG HUD: first paired draw before interpolation, frame %u, coverage %.2f%% (%s)",
                             s.stats_index, g_last_coverage * 100.0f, within ? "accepted" : "over limit");
                        g_fg.logged_draw = true;
                    }
                }
                if (s.stats_native && g_fg.by_index && g_fg.index - s.stats_index <= kSlots) {
                    g_fg.menu.observe(s.stats_index, !within);
                    g_big_ui_until = g_fg.menu.paused ? p.frame + 16 : 0;
                }
            } else {
                const int src = std::clamp(int(s.stats_source), 0, 3);
                if (within && g_last_coverage >= kRealHud) g_hud_proven[src] = true;
                const bool nb_cockpit = g_settings.no_bridge_enable && no_bridge::status().cockpit && no_bridge::status().hudless_ready;
                int verdict = 0;
                if (within) {
                    g_big_ui_until = 0;
                } else if (g_hud_proven[src] || nb_cockpit) {
                    verdict = 1;
                    // V6: Short 2-frame pause for transient MP HUD/flash spikes when URP bridge is active
                    // (avoids 400ms 8-frame blackouts and never triggers the 60-frame untrusted penalty).
                    g_big_ui_until = p.frame + (nb_cockpit ? 2 : 8);
                } else {
                    verdict = 2;
                    g_hud_untrusted_until = p.frame + 60;
                }
                log_hud_measurement(s.stats_source, g_last_coverage, verdict, p.frame);
            }
        }
        s.stats_pending = false;
    }
    if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr))) {
        std::snprintf(st.state, sizeof(st.state), "could not reset the command list");
        return false;
    }
    p.slot = &s;
    p.slot_index = slot_index;
    p.base = UINT(slot_index) * kSlotDescriptors;
    p.L = s.list.Get();
    p.generated = g_fg.cadence.generated();
    p.fg_t = g_fg.cadence.fraction();

    // The presented frame's Streamline index (its Reflex PRESENT_START marker), to find its own tags and camera:
    // a game that renders ahead of its present may already have tagged the next frame.
    p.by_index = g_fg.by_index;
    p.present_index = g_fg.index;
    pick_camera(p);
    note_camera_pairing(p);

    // This frame's HUD-less picture: the Streamline tag (valid until present: copied now), else a copy the
    // game's own command lists made before the HUD. A tag of this very frame wins; a copy made in this frame wins
    // over a tag from long ago (a game may tag its HUD-less texture once, see the log).
    Frame& f = g_frame;
    if (p.cam_match || p.cam.ngx || !g_settings.use_depth) f.relative_shot = 0;
    if (g_fg.on) {
        if (!p.by_index || !g_settings.hud_enable || !g_settings.hud_streamline ||
            (f.color_ok && (f.color_sdr != g_capture.sdr || ms_since(f.color_time) > kDifferenceLifetimeMs)) ||
            (f.fg_input_time && !recent_fg_input(p, f.fg_input_time, f.fg_input_index, f.fg_input_matched)))
            f.last_ui_ok = f.previous_ok = f.color_ok = false;
        else if (f.last_ui_ok && ms_since(f.mask_time) > kDifferenceLifetimeMs)
            f.last_ui_ok = f.previous_ok = false;
        if (g_settings.hud_enable && g_settings.hud_streamline && p.by_index && ensure_fg_snapshots()) {
            // This game frame's HUD-less picture and UI alpha, once per group (see pick_fg_tag).
            const uint32_t place = g_fg.cadence.place;
            const bool own_color = f.color_ok && f.color_index == p.present_index;
            if (own_color) p.scene_tag = f.scene_tag;
            if (!own_color) {
                TagEntry tag;
                const FgTag got = pick_fg_tag(g_tags_hudless, p, place, tag);
                count_fg_tag(got, place);
                if (got == FgTag::found || got == FgTag::late) {
                    p.sl_copy = hud_copy(tag.res.Get(), tag.extent);
                    if (p.sl_copy.ok) {
                        if (!tag.has_index) ++g_fg.depth.legacy_color;
                        if (tag.snapshot) {
                            ++g_fg.tag_copied;
                            p.scene_tag = tag.qpc;
                        }
                        p.sl_res = tag.res;
                        p.sl_state = tag.state;
                    }
                }
            }
            if (!own_color && !p.sl_res) pick_fg_input(p);
            const bool own = own_color || p.sl_res != nullptr;
            const bool own_mask = f.last_ui_ok && f.native_ui && f.mask_index == p.present_index;
            if (own && !own_mask && !p.sl_ui.res && !pick_ui(p, g_tags_alpha, true)) pick_ui(p, g_tags_ui, false);
            // Use a finished draw even if a generated picture arrived first. Do not
            // borrow colour from it: only the coverage computation may read it.
            if (p.scene_tag && g_settings.hud_patterns && !p.sl_ui.res && !own_mask &&
                (!f.last_ui_ok || f.mask_index != p.present_index || !f.draw_ui)) {
                TagEntry draw;
                const FgTag got = pick_fg_tag(g_tags_draw, p, place, draw, p.scene_tag);
                if ((got == FgTag::found || got == FgTag::late) && hud_copy(draw.res.Get(), nullptr).ok)
                    p.hud_draw = draw.res;
            }
            // Else the HUD-less picture of a frame before: the scene behind the HUD a frame or two earlier.
            if (own || (f.color_ok && uint32_t(p.present_index - f.color_index) <= kFgReuse)) {
                p.hudless = f.fg_color.Get();
                if (!p.sl_res && f.fg_input_time) {
                    p.fg_input_time = f.fg_input_time;
                    p.fg_input_index = f.fg_input_index;
                    p.fg_input_matched = f.fg_input_matched;
                }
                p.hud_source = p.fg_input_time ? HudSource::dlssg : HudSource::streamline;
                p.sl_has_index = !p.fg_input_time || p.fg_input_matched;
                p.sl_index = p.fg_input_time ? p.fg_input_index : own ? p.present_index : f.color_index;
                p.hud_match = p.sl_has_index && p.sl_index == p.present_index ? 2 : 1;
            }
        }
    } else {
        TagEntry tag;
        const int got = g_settings.hud_enable && g_settings.hud_streamline
                            ? pick_tag(g_tags_hudless, p.frame, p.by_index, p.present_index, tag, true)
                            : 0;
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        const int k = g_hud_latest.load();
        const bool have = g_settings.hud_enable && k >= 0 && g_hud_frame[k].load() == p.frame;
        int hud_k = -1;
        bool tag_wins = false;
        if (got) tag_wins = tag.stale ? !have : !(have && g_hud_source[k].load() >= int(HudSource::streamline));
        HudCopy copy;
        if (tag_wins) copy = hud_copy(tag.res.Get(), tag.extent);
        if (tag_wins && copy.ok) {
            p.sl_res = tag.res;
            p.sl_state = tag.state;
            p.sl_has_index = tag.has_index;
            p.sl_index = tag.index;
            p.sl_stale = tag.stale;
            p.sl_copy = copy;
            p.hud_match = got;
            hud_k = have ? k : ((k + 1) & 1);
            g_hud_frame[hud_k] = p.frame;
            g_hud_source[hud_k] = int(HudSource::streamline);
            g_hud_latest = hud_k;
            p.hud_source = HudSource::streamline;
        } else if (have) {
            hud_k = k;
            p.hud_source = HudSource(g_hud_source[k].load());
        } else if (g_settings.hud_enable && g_settings.no_bridge_enable) {
            void* bridge_ptr = nullptr;
            uint32_t bridge_state = 0;
            bool have_bridge_hud = no_bridge::hudless_resource(bridge_ptr, bridge_state);
            // V6.4: Prefer exact per-frame triple-buffered HUD-less RT pointer from the 16-slot ring buffer
            // matching p.cam.index (Unity Time.frameCount), preventing cross-frame paired_ui mask corruption.
            if (have_bridge_hud && p.cam_match && p.cam.has_index) {
                no_bridge::FrameRecord fr;
                if (no_bridge::find_frame(p.cam.index, fr) && fr.hudless_ptr != 0) {
                    bridge_ptr = reinterpret_cast<void*>(fr.hudless_ptr);
                }
            }
            if (have_bridge_hud && bridge_ptr) {
                ComPtr<ID3D12Resource> bridge_res;
                bridge_res.Attach(safe_qi_d3d12_resource(bridge_ptr));
                static void* logged_ptrs[16] = {};
                static int logged_count = 0;
                auto already_logged = [&](void* ptr) {
                    for (int i = 0; i < logged_count; ++i)
                        if (logged_ptrs[i] == ptr) return true;
                    if (logged_count < 16) logged_ptrs[logged_count++] = ptr;
                    return false;
                };
                if (bridge_res) {
                    no_bridge::set_hudless_resolved(reinterpret_cast<uint64_t>(bridge_res.Get()));
                    const HudCopy bcopy = hud_copy(bridge_res.Get(), nullptr);
                    if (!already_logged(bridge_ptr)) {
                        const D3D12_RESOURCE_DESC bd = bridge_res->GetDesc();
                        logf(Log::info, "no_bridge HUD-less: hptr=0x%llx qi=0x%llx %llux%u fmt=%u state=0x%X copy_ok=%d",
                             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(bridge_ptr)),
                             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(bridge_res.Get())),
                             static_cast<unsigned long long>(bd.Width), bd.Height, unsigned(bd.Format),
                             bridge_state, bcopy.ok ? 1 : 0);
                    }
                    if (bcopy.ok) {
                        const D3D12_RESOURCE_DESC bd = bridge_res->GetDesc();
                        p.sl_res = bridge_res;
                        p.sl_state = static_cast<D3D12_RESOURCE_STATES>(bridge_state);
                        p.sl_has_index = false;
                        p.sl_index = 0;
                        p.sl_stale = false;
                        p.sl_copy = bcopy;
                        p.hud_match = 2;
                        p.hud_source = HudSource::streamline;
                        const bool can_direct = !g_fg.on && !bcopy.use_box &&
                                                typed_format(bd.Format) == typed_format(f.format) &&
                                                !(bd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                        if (can_direct) {
                            p.direct_sl_hudless = true;
                            p.hudless = bridge_res.Get();
                        } else {
                            hud_k = have ? k : ((k + 1) & 1);
                            g_hud_frame[hud_k] = p.frame;
                            g_hud_source[hud_k] = int(HudSource::streamline);
                            g_hud_latest = hud_k;
                        }
                    }
                } else if (!already_logged(bridge_ptr)) {
                    logf(Log::info, "no_bridge HUD-less: hptr=0x%llx QI(ID3D12Resource) failed",
                         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(bridge_ptr)));
                }
            }
        }
        if (!p.direct_sl_hudless && hud_k >= 0) p.hudless = f.hud[hud_k].Get();
    }

    // V7: Resolve per-frame cockpitCamRender R32_FLOAT depth copy from the 16-slot ring buffer for pixel-exact cockpit locking.
    if (g_settings.no_bridge_enable && p.cam_match && p.cam.has_index) {
        no_bridge::FrameRecord fr;
        if (no_bridge::find_frame(p.cam.index, fr) && fr.cockpit_mask_ptr != 0) {
            void* mptr = reinterpret_cast<void*>(fr.cockpit_mask_ptr);
            ComPtr<ID3D12Resource> mres;
            mres.Attach(safe_qi_d3d12_resource(mptr));
            static void* logged_mptrs[16] = {};
            static int logged_mcount = 0;
            auto mask_logged = [&](void* ptr) {
                for (int i = 0; i < logged_mcount; ++i)
                    if (logged_mptrs[i] == ptr) return true;
                if (logged_mcount < 16) logged_mptrs[logged_mcount++] = ptr;
                return false;
            };
            if (mres) {
                const D3D12_RESOURCE_DESC md = mres->GetDesc();
                const bool ok_fmt = (md.Format == DXGI_FORMAT_R32_FLOAT || md.Format == DXGI_FORMAT_R32_TYPELESS) &&
                                    md.Width > 0 && md.Height > 0 && md.Width <= p.w && md.Height <= p.h &&
                                    md.SampleDesc.Count == 1 &&
                                    !(md.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                if (!mask_logged(mptr)) {
                    logf(Log::info, "no_bridge cockpit-mask: mptr=0x%llx qi=0x%llx %llux%u fmt=%u ok=%d",
                         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mptr)),
                         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mres.Get())),
                         static_cast<unsigned long long>(md.Width), md.Height, unsigned(md.Format), ok_fmt ? 1 : 0);
                }
                if (ok_fmt) {
                    p.nb_cockpit_mask_res = mres;
                    p.nb_cockpit_mask_w = uint32_t(md.Width);
                    p.nb_cockpit_mask_h = md.Height;
                }
            }
        }
        // V8: Resolve per-frame PreHudColor_RT (World+Cockpit, no HUD) and WorldPreCockpitHDR_RT (unoccluded world HDR).
        if (no_bridge::find_frame(p.cam.index, fr) && fr.pre_hud_ptr != 0 && fr.world_pre_cockpit_ptr != 0) {
            void* pptr = reinterpret_cast<void*>(fr.pre_hud_ptr);
            void* wptr = reinterpret_cast<void*>(fr.world_pre_cockpit_ptr);
            ComPtr<ID3D12Resource> pres, wres;
            pres.Attach(safe_qi_d3d12_resource(pptr));
            wres.Attach(safe_qi_d3d12_resource(wptr));
            static bool logged_v8_layers = false;
            if (pres && wres) {
                const D3D12_RESOURCE_DESC pd = pres->GetDesc();
                const D3D12_RESOURCE_DESC wd = wres->GetDesc();
                const bool ok_p = (typed_format(pd.Format) == DXGI_FORMAT_R8G8B8A8_UNORM) &&
                                  pd.Width == p.w && pd.Height == p.h && pd.SampleDesc.Count == 1 &&
                                  !(pd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                const DXGI_FORMAT wfmt = typed_format(wd.Format);
                const bool w_is_sdr = (wfmt == DXGI_FORMAT_R8G8B8A8_UNORM);
                const bool ok_w = (w_is_sdr || wfmt == DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                                  wd.Width == p.w && wd.Height == p.h && wd.SampleDesc.Count == 1 &&
                                  !(wd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                static bool logged_v8_sdr = false;
                if (!logged_v8_layers || (w_is_sdr && !logged_v8_sdr)) {
                    logged_v8_layers = true;
                    if (w_is_sdr) logged_v8_sdr = true;
                    logf(Log::info, "no_bridge V8.2 4-layer RTs: preHud=%llux%u fmt=%u ok=%d | world=%llux%u fmt=%u sdr=%d ok=%d",
                         static_cast<unsigned long long>(pd.Width), pd.Height, unsigned(pd.Format), ok_p ? 1 : 0,
                         static_cast<unsigned long long>(wd.Width), wd.Height, unsigned(wd.Format), w_is_sdr ? 1 : 0, ok_w ? 1 : 0);
                }
                if (ok_p && ok_w) {
                    p.nb_pre_hud_res = pres;
                    p.nb_world_hdr_res = wres;
                    p.nb_world_is_sdr = w_is_sdr;
                }
            }
        }
        // V8.1: Optional per-frame PostWorldHudColor_RT (AfterRendering+1: World+Cockpit+WorldMarkers, before AircraftHUD).
        if (no_bridge::find_frame(p.cam.index, fr) && fr.post_world_hud_ptr != 0) {
            void* pwptr = reinterpret_cast<void*>(fr.post_world_hud_ptr);
            ComPtr<ID3D12Resource> pwres;
            pwres.Attach(safe_qi_d3d12_resource(pwptr));
            static bool logged_v81_pwh = false;
            if (pwres) {
                const D3D12_RESOURCE_DESC pwd = pwres->GetDesc();
                const bool ok_pw = (typed_format(pwd.Format) == DXGI_FORMAT_R8G8B8A8_UNORM) &&
                                   pwd.Width == p.w && pwd.Height == p.h && pwd.SampleDesc.Count == 1 &&
                                   !(pwd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                if (!logged_v81_pwh) {
                    logged_v81_pwh = true;
                    logf(Log::info, "no_bridge V8.1 postWorldHud RT: %llux%u fmt=%u ok=%d",
                         static_cast<unsigned long long>(pwd.Width), pwd.Height, unsigned(pwd.Format), ok_pw ? 1 : 0);
                }
                if (ok_pw) p.nb_post_world_hud_res = pwres;
            }
        }
        // V8.3: Optional per-frame unoccluded mainCamera R32_FLOAT depth (for real terrain depth behind canopy bars).
        if (no_bridge::find_frame(p.cam.index, fr) && fr.world_depth_ptr != 0) {
            void* wdptr = reinterpret_cast<void*>(fr.world_depth_ptr);
            ComPtr<ID3D12Resource> wdres;
            wdres.Attach(safe_qi_d3d12_resource(wdptr));
            static bool logged_v83_wd = false;
            if (wdres) {
                const D3D12_RESOURCE_DESC wdd = wdres->GetDesc();
                const bool ok_wd = (wdd.Format == DXGI_FORMAT_R32_FLOAT || wdd.Format == DXGI_FORMAT_R32_TYPELESS) &&
                                   wdd.Width > 0 && wdd.Height > 0 && wdd.Width <= p.w && wdd.Height <= p.h &&
                                   wdd.SampleDesc.Count == 1 &&
                                   !(wdd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
                if (!logged_v83_wd) {
                    logged_v83_wd = true;
                    logf(Log::info, "no_bridge V8.3 worldDepth RT: %llux%u fmt=%u ok=%d",
                         static_cast<unsigned long long>(wdd.Width), wdd.Height, unsigned(wdd.Format), ok_wd ? 1 : 0);
                }
                if (ok_wd) {
                    p.nb_world_depth_res = wdres;
                    p.nb_world_depth_w = uint32_t(wdd.Width);
                    p.nb_world_depth_h = wdd.Height;
                }
            }
        }
    }

    // Depth: the Streamline depth tag, else the newest DLSS depth copy (also what the weapon mask uses). With frame
    // generation: the group's snapshot, else its game frame's tag, else the snapshot of a frame before.
    p.orbit = chosen_pivot();
    if (g_settings.use_depth && !p.cam.ngx && !g_fg.on) {
        p.depth_match = pick_tag(g_tags_depth, p.frame, p.by_index, p.present_index, p.sl_depth);
    } else if (g_settings.use_depth && !p.cam.ngx && p.by_index) {
        if (f.depth_ok && f.depth_source == DepthSource::dlss &&
            (uint32_t(p.present_index - f.depth_index) > 1 || ms_since(f.depth_eval) > 100.0))
            f.depth_ok = f.character_ok = false;
        if (f.depth_ok && f.depth_index == p.present_index) {
            p.fg_depth_cached = true;
            p.depth_match = 2;
            ++g_fg.depth.cached;
        } else {
            const FgTag got = pick_fg_tag(g_tags_depth, p, g_fg.cadence.place, p.sl_depth);
            if (got == FgTag::found || got == FgTag::late) {
                if (!p.sl_depth.has_index) ++g_fg.depth.legacy;
                p.depth_match = 2;
            } else {
                p.sl_depth = TagEntry{};
                if (f.depth_ok && f.depth_source != DepthSource::dlss && uint32_t(p.present_index - f.depth_index) <= kFgReuse) {
                    p.fg_depth_cached = true;
                    p.depth_match = 1;
                }
            }
        }
    }
    if (g_settings.weapon_mask || (g_settings.use_depth && !p.depth_match)) {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        bool paired = false;
        const int k = depth_copy_for(p, &paired);
        if (g_fg.on && k < 0) {
            ++g_fg.depth.unmatched;
        } else if (g_fg.on && !depth_written(k)) {
            ++g_fg.depth.pending;
            if (paired && bridge_depth(f, p, g_depth[k])) {
                p.fg_depth_cached = p.fg_depth_bridge = true;
                p.depth_match = 1;
                ++g_fg.depth.bridged;
            }
        } else if (k >= 0 && g_depth[k].tex && depth_current(p, g_depth[k], paired)) {
            // Reserve before releasing the lock. A skipped submission leaves
            // the entry pinned only until the next successful submission.
            g_depth[k].read_until = g_dev.fence_next + 1;
            p.depth_tex = g_depth[k].tex;
            p.depth_w = g_depth[k].w;
            p.depth_h = g_depth[k].h;
            p.depth_inverted = g_depth[k].inverted;
            prepare_relative_depth(p, f, g_depth[k]);
            // (ReShade.log: how far the evaluation is from the frame's own camera, to confirm the pairing)
            if (paired && !p.depth_match && p.cam_match == 2) {
                p.paired_eval = g_depth[k].eval_qpc;
                p.depth_match = 2;
                const float lag = float(qpc_ms(g_depth[k].eval_qpc - p.cam.qpc));
                auto& d = g_fg.depth;
                d.min_ms = d.frames ? std::min(d.min_ms, lag) : lag;
                d.max_ms = d.frames ? std::max(d.max_ms, lag) : lag;
                ++d.frames;
                if (!g_fg.logged_depth) {
                    logf(Log::info, "FG depth: GPU completed DLSS copy for frame %u, picture %u, age %.2f ms",
                         p.present_index, g_fg.cadence.place + 1, ms_since(p.paired_eval));
                    g_fg.logged_depth = true;
                }
            }
        }
    }
    st.depth_seen = p.depth_tex != nullptr || p.depth_match != 0;

    // The warp's projection: its near plane at the game's (not much closer than the pivot needs, for depth
    // precision), a range of a few thousand times that.
    if (current_direct_camera(p)) {
        p.depth_time = p.cam.qpc;
        p.depth_shot = p.cam.shot;
    }
    if (p.relative_depth && g_settings.pivot_mode == 0) p.orbit = 0.0f;
    if (p.depth_time && p.depth_tex && g_settings.pivot_mode == 0 &&
        character_protection(g_settings) && !first_person() && p.orbit < kThirdPersonPivot) {
        const float z = f.depth_pivot.get(p.depth_shot, p.depth_time);
        if (z >= kThirdPersonPivot) {
            p.orbit = z;
            p.depth_pivot = true;
        }
    }
    float near_o = p.cam_match && p.cam.depth_ok ? p.cam.near_dist : 0.1f;
    near_o = std::clamp(std::max(near_o, p.orbit * 0.02f), 1e-4f, 100.0f);
    p.near_o = near_o;
    p.far_o = std::max(near_o * 4000.0f, p.orbit * 200.0f);

    // ReShade.log: the first frames, and again now and then (what the HUD and depth handling use changes).
    static int logged = 0;
    static int64_t last_logged = 0;
    if ((logged < 3 || ms_since(last_logged) > 60000.0) && (p.hud_match || p.depth_match || p.hudless)) {
        ++logged;
        last_logged = qpc_now();
        const auto describe = [](int match, bool has, uint32_t index, char* out, size_t n) {
            if (!match)
                std::snprintf(out, n, "none");
            else if (has)
                std::snprintf(out, n, "frame %u (%s)", index, match == 2 ? "the presented one" : "newest");
            else
                std::snprintf(out, n, "newest (no frame token)");
        };
        char hud[96], depth[64], cam[64];
        describe(p.hud_match, p.sl_has_index, p.sl_index, hud, sizeof(hud));
        if (p.sl_stale) std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", tagged long ago");
        if (p.sl_copy.use_box)
            std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", area %ux%u at %u,%u", p.sl_copy.box.right - p.sl_copy.box.left,
                          p.sl_copy.box.bottom - p.sl_copy.box.top, p.sl_copy.box.left, p.sl_copy.box.top);
        if (p.fg_depth_cached)
            std::snprintf(depth, sizeof(depth), "frame %u (cached)", f.depth_index);
        else if (p.paired_eval)
            std::snprintf(depth, sizeof(depth), "frame %u (DLSS)", p.present_index);
        else if (p.depth_match == 2 && !p.sl_depth.has_index && p.sl_depth.tag_batch)
            std::snprintf(depth, sizeof(depth), "frame %u (camera batch)", p.present_index);
        else
            describe(p.depth_match, p.sl_depth.has_index, p.sl_depth.index, depth, sizeof(depth));
        describe(p.cam_match, p.cam.has_index, p.cam.index, cam, sizeof(cam));
        char presented[48] = "unknown (no Reflex marker)";
        if (p.by_index) std::snprintf(presented, sizeof(presented), "%u", p.present_index);
        logf(Log::info,
             "capture: presented frame %s; HUD-less picture: %s; Streamline HUD-less tag: %s; depth tag: %s; camera: %s; Reflex present markers "
             "not the game's, ignored: %llu of other swap chains, %llu on the add-on's threads",
             presented, p.hudless ? hud_source_name(p.hud_source) : "none", hud, depth, cam,
             static_cast<unsigned long long>(hooks::g_info.foreign_present_markers.load()),
             static_cast<unsigned long long>(hooks::g_info.own_thread_markers.load()));
    }
    return true;
}

// Consume a vector texture only while the matching depth can also be read. Do not transition a game texture
// with an unknown state or interpret a packed/biased vector format as floating point motion.
bool character_motion(const Prep& p, TagEntry& tag, uint32_t& width, uint32_t& height) {
    if (!p.cam.motion_ok || p.depth_source != DepthSource::streamline || p.depth_match != 2 || p.fg_depth_cached ||
        !p.by_index || !p.cam.has_index || p.cam.index != p.present_index) return false;
    if (g_fg.on) {
        const FgTag got = pick_fg_tag(g_tags_motion, p, g_fg.cadence.place, tag);
        if (got != FgTag::found && got != FgTag::late) return false;
    } else if (pick_tag(g_tags_motion, p.frame, true, p.present_index, tag) != 2) {
        return false;
    }
    const auto d = tag.res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(tag.state & kNpsr) ||
        (d.Format != DXGI_FORMAT_R16G16_FLOAT && d.Format != DXGI_FORMAT_R32G32_FLOAT) || tag.extent[0] || tag.extent[1])
        return false;
    const uint32_t w = tag.extent[2] ? tag.extent[2] : uint32_t(d.Width);
    const uint32_t h = tag.extent[3] ? tag.extent[3] : d.Height;
    if (w > d.Width || h > d.Height || !w || !h) return false;
    width = w;
    height = h;
    return true;
}

// Shared by ordinary and generated pictures. The presenter reuses this mask for each warp of the captured colour.
// The mask also limits how much character colour bleeds into the background during an orbit.
void record_character_mask(Prep& p, ID3D12Resource* depth, ID3D12Resource* mask) {
    const bool paired = p.cam_match == 2 || ((current_direct_camera(p) || p.relative_depth) && p.depth_source == DepthSource::dlss);
    if (!character_protection(g_settings) || !paired || p.depth_source == DepthSource::none || !(p.orbit >= kThirdPersonPivot)) return;
    Frame& f = g_frame;
    auto* L = p.L;
    p.masked = p.character_mask = true;
    const bool own_snapshot = g_fg.on && f.depth_ok && f.depth_index == p.present_index;
    if (p.fg_depth_cached && (own_snapshot || p.fg_depth_bridge) && f.character_ok) {
        record_copy(L, f.fg_character.Get(), kNpsr, mask, nullptr, kAllSrv);
        p.character_motion = f.character_motion;
        return;
    }

    struct {
        uint32_t w, h;
        float near_o, far_o, pivot, lin_a, lin_b;
        uint32_t radius, mv_w, mv_h;
        float scale[2], to_previous[16];
        uint32_t depth_pivot;
    } c{p.w, p.h, p.near_o, p.far_o, p.orbit, p.cam.lin_a, p.cam.lin_b, p.h >= 1080 ? 2u : 1u};
    static_assert(sizeof(c) == 29 * sizeof(uint32_t));
    c.depth_pivot = p.depth_pivot;
    TagEntry tag;
    p.character_motion = character_motion(p, tag, c.mv_w, c.mv_h);
    if (p.character_motion) {
        std::memcpy(c.scale, p.cam.mv_scale, sizeof(c.scale));
        std::memcpy(c.to_previous, p.cam.clip_to_prev, sizeof(c.to_previous));
        p.slot->held[5] = tag.res;
    }
    write_srv(p.base + kMaskSrv, depth, kWarpDepthFormat);
    write_srv(p.base + kMaskSrv + 1, p.character_motion ? tag.res.Get() : nullptr,
              p.character_motion ? tag.res->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT);
    L->SetPipelineState(g_dev.pso_character_mask.Get());
    L->SetComputeRoot32BitConstants(0, 29, &c, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + kMaskSrv));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kMaskUav));
    barrier(L, mask, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    barrier(L, mask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
    if (own_snapshot && p.depth_source == f.depth_source && (p.fg_depth_cached || p.sl_depth.res || p.paired_eval)) {
        if (!f.fg_character) f.fg_character = make_texture(p.w, p.h, kMaskFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                          L"Reflex2Warp FG character mask");
        if (f.fg_character) {
            record_copy(L, mask, kAllSrv, f.fg_character.Get());
            f.character_ok = true;
            f.character_motion = p.character_motion;
        }
    }
    static int64_t last_log = 0;
    if (ms_since(last_log) > 10000.0) {
        logf(Log::info, "third-person protection: frame %u, pivot %.2f, depth match %d, motion %ux%u, scale %g,%g, FG %d",
             p.present_index, p.orbit, p.depth_match, c.mv_w, c.mv_h, c.scale[0], c.scale[1], int(g_fg.on));
        last_log = qpc_now();
    }
}

// In a long group the estimated original may still be interpolated. Retain one adjacent
// difference mask so the GPU can reject a scene-wide mismatch without waiting for readback.
void prepare_fg_mask(Frame& f, uint32_t index, bool native) {
    if (!native && f.last_ui_ok && !f.native_ui && index == f.mask_index) return;  // late draw replaces an estimate
    f.previous_ok = false;
    if (native || !f.last_ui_ok || f.native_ui || index != f.mask_index + 1) return;
    if (!f.previous_ui)
        f.previous_ui = make_texture(f.w, f.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     kAllSrv, L"Reflex2Warp previous FG HUD mask");
    if (!f.previous_ui) return;
    f.last_ui.Swap(f.previous_ui);
    f.mask_slot ^= 1;
    f.previous_index = f.mask_index;
    f.previous_ok = true;
}

// Frame copy, HUD-less copy, the warp's depth (into `depth_target`), HUD layer (into `ui_target`) and no-warp
// mask (into `mask_target`). The back buffer goes from PRESENT to `bb_after`.
void record_common(Prep& p, ID3D12Resource* ui_target, ID3D12Resource* mask_target, ID3D12Resource* depth_target,
                   D3D12_RESOURCE_STATES bb_after, bool skip_mask = false, bool prefer_world_depth = false) {
    Frame& f = g_frame;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT base = p.base;
    const DXGI_FORMAT view_format = typed_format(f.format);
    const DXGI_FORMAT ui_fmt = ui_layer_format(f.format);

    // Descriptors of this slot (the GPU reads them when it runs the list).
    write_srv(base + kCovSrv + 0, p.hud_draw ? p.hud_draw.Get() : f.bb_copy.Get(), view_format);
    write_srv(base + kCovSrv + 1, p.hudless, view_format);  // (null when there is none)
    write_srv(base + kCovSrv + 2, p.sl_ui.res.Get(), p.sl_ui.res ? p.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_uav(base + kCovUav + 0, g_fg.on ? nullptr : ui_target, ui_fmt);
    write_uav_raw(base + kCovUav + 1, s.stats.Get(), kStatsBytes);
    if (p.depth_tex) write_srv(base + kMaskSrv + 0, p.depth_tex.Get(), kDepthCopyFormat);
    // The first-person passes bind the same table. Drop a previous capture's motion SRV when the slot is reused.
    write_srv(base + kMaskSrv + 1, nullptr, DXGI_FORMAT_R16G16_FLOAT);
    write_uav(base + kMaskUav + 0, mask_target, kMaskFormat);
    write_uav(base + kFillUav + 0, depth_target, kWarpDepthFormat);

    // 1. Copy of the finished frame.
    {
        D3D12_RESOURCE_BARRIER b[2] = {transition(p.bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(f.bb_copy.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_DEST)};
        L->ResourceBarrier(2, b);
        L->CopyResource(f.bb_copy.Get(), p.bb);
        D3D12_RESOURCE_BARRIER a[2] = {transition(p.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, bb_after),
                                       transition(f.bb_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kNpsr)};
        L->ResourceBarrier(2, a);
    }
    // 2. A Streamline HUD-less tag or its private, frame-indexed copy (zero-copy direct read for ring-buffered no_bridge RTs).
    if (p.sl_res) {
        if (p.direct_sl_hudless) {
            if ((p.sl_state & kNpsr) == 0) barrier(L, p.sl_res.Get(), p.sl_state, kNpsr);
        } else {
            record_copy(L, p.sl_res.Get(), p.sl_state, p.hudless, p.sl_copy.use_box ? &p.sl_copy.box : nullptr);
        }
        s.held[0] = p.sl_res;
        if (g_fg.on) {
            f.color_ok = true;
            f.color_sdr = g_capture.sdr;
            f.color_index = p.present_index;
            f.scene_tag = p.scene_tag;
            f.fg_input_time = p.fg_input_time;
            f.fg_input_index = p.fg_input_index;
            f.fg_input_matched = p.fg_input_matched;
        }
        ++g_captures[int(p.hud_source)];
    }

    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    const UINT gx = (p.w + 15) / 16, gy = (p.h + 15) / 16;

    // 3. The warp's depth: the game's depth turned into the warp's projection when the game's projection is
    //    known (Streamline camera constants), else the far plane everywhere (a turn around the camera itself
    //    does not depend on depth).
    if (p.fg_depth_cached) {
        record_copy(L, f.fg_depth.Get(), kNpsr, depth_target);
        p.depth_source = f.depth_source;
        p.near_o = f.depth_near;
        p.far_o = f.depth_far;
    } else {
        ID3D12Resource* src = nullptr;
        DXGI_FORMAT src_format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES src_state = kNpsr;
        uint32_t bx = 0, by = 0, ew = 0, eh = 0;
        const bool projection = g_settings.use_depth && p.cam_match && p.cam.depth_ok;
        float near_limit_d = 0.0f;
        if (prefer_world_depth && projection && !p.relative_depth && p.nb_world_depth_res && p.nb_world_depth_w && p.nb_world_depth_h) {
            // V9.2: Convert mainCamera's pure unoccluded world depth directly in one pass,
            // eliminating the redundant 25-tap kClearCockpitDepth pass completely!
            src = p.nb_world_depth_res.Get();
            src_format = DXGI_FORMAT_R32_FLOAT;
            src_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ew = p.nb_world_depth_w;
            eh = p.nb_world_depth_h;
            p.depth_source = DepthSource::streamline;
            p.nb_world_depth_converted = true;
            const float near_o = std::max(p.near_o, 1e-4f);
            const float far_o = std::max(p.far_o, near_o * 2.0f);
            near_limit_d = (1.5f > near_o) ? (far_o / (far_o - near_o) * (1.0f - near_o / 1.5f)) : 0.0f;
        }
        if (!src && projection && p.sl_depth.res) {
            const D3D12_RESOURCE_DESC dd = p.sl_depth.res->GetDesc();
            const DXGI_FORMAT sf = depth_srv_format(dd.Format);
            if (sf != DXGI_FORMAT_UNKNOWN && dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.SampleDesc.Count == 1 &&
                dd.DepthOrArraySize == 1 && !(dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && p.sl_depth.state != D3D12_RESOURCE_STATES(~0u)) {
                src = p.sl_depth.res.Get();
                src_format = sf;
                src_state = p.sl_depth.state;
                by = p.sl_depth.extent[0];
                bx = p.sl_depth.extent[1];
                ew = p.sl_depth.extent[2];
                eh = p.sl_depth.extent[3];
                if (!ew || !eh || uint64_t(bx) + ew > dd.Width || uint64_t(by) + eh > dd.Height) {
                    bx = by = 0;
                    ew = uint32_t(dd.Width);
                    eh = dd.Height;
                }
                p.depth_source = DepthSource::streamline;
            }
        }
        if (!src && (projection || p.relative_depth) && p.depth_tex && p.depth_w && p.depth_h) {
            src = p.depth_tex.Get();
            src_format = kDepthCopyFormat;
            src_state = kNpsr;
            ew = p.depth_w;
            eh = p.depth_h;
            p.depth_source = DepthSource::dlss;
        }
        if (src) {
            write_srv(base + kConvSrv, src, src_format);
            write_uav(base + kConvUav, depth_target, kWarpDepthFormat);
            const bool shoulders = p.relative_depth || p.cam.ue4;
            const bool probe = p.depth_shot && !p.grouped_camera &&
                               g_settings.pivot_mode == 0 && character_protection(g_settings) && !first_person() &&
                               (p.depth_pivot || p.orbit < kThirdPersonPivot) &&
                               p.w >= UINT(shoulders ? kShoulderColumns : kProbeColumns) && p.h >= kProbeRows;
            write_uav_raw(base + kConvUav + 1, probe ? s.stats.Get() : nullptr, kStatsBytes);
            if (probe) {
                s.probe_qpc = p.depth_time;
                s.probe_shot = p.depth_shot;
                s.probe_shoulders = shoulders;
                s.probe_near = p.near_o;
                s.probe_far = p.far_o;
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            struct {
                uint32_t w, h, bx, by, ew, eh;
                float lin_a, lin_b, near_o, far_o;
                uint32_t probe, shoulders;
                float near_limit_d;
                uint32_t pad[3];
            } c{p.w, p.h, bx, by, ew, eh, p.cam.lin_a, p.cam.lin_b, p.near_o, p.far_o,
                uint32_t(probe), uint32_t(shoulders), near_limit_d, {0, 0, 0}};
            if (p.relative_depth) {
                c.lin_a = p.depth_inverted ? 0.0f : 1.0f;
                c.lin_b = p.depth_inverted ? 0.1f : -0.1f;
            }
            const bool readable = (src_state & kNpsr) != 0;
            D3D12_RESOURCE_BARRIER b[2];
            UINT n = 0;
            // The converter samples mip zero of the depth plane. The game's stencil
            // plane can have a different state, even for a tag valid until Present.
            if (!readable) {
                b[n] = transition(src, src_state, kNpsr);
                b[n++].Transition.Subresource = 0;
            }
            b[n++] = transition(depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->ResourceBarrier(n, b);
            L->SetPipelineState(g_dev.pso_depth_convert.Get());
            L->SetComputeRoot32BitConstants(0, 16, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kConvSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kConvUav));
            L->Dispatch(gx, gy, 1);
            if (probe) {
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                L->CopyBufferRegion(s.readback.Get(), 4, s.stats.Get(), 4, kStatsBytes - 4);
            }
            n = 0;
            if (!readable) {
                b[n] = transition(src, kNpsr, src_state);
                b[n++].Transition.Subresource = 0;
            }
            b[n++] = transition(depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
            L->ResourceBarrier(n, b);
            const bool tagged = p.depth_source == DepthSource::streamline;
            if (p.nb_world_depth_converted) s.held[12] = p.nb_world_depth_res;
            else if (tagged) s.held[2] = p.sl_depth.res;
            else s.held[3] = p.depth_tex;
            // Convert once. Subsequent pictures of this group read only our
            // present-queue snapshot, even as the game renders the next frame.
            if (g_fg.on && (tagged || p.paired_eval)) {
                if (!f.fg_depth) f.fg_depth = make_texture(p.w, p.h, kWarpDepthFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                          L"Reflex2Warp FG depth");
                if (f.fg_depth) {
                    record_copy(L, depth_target, kNpsr, f.fg_depth.Get());
                    f.depth_near = p.near_o;
                    f.depth_far = p.far_o;
                    f.depth_ok = true;
                    f.character_ok = false;
                    f.depth_index = p.present_index;
                    f.depth_source = p.depth_source;
                    f.depth_eval = p.paired_eval;
                    f.depth_camera = p.cam;
                }
            }
        } else {
            p.depth_source = DepthSource::none;
            struct {
                uint32_t w, h;
                float value;
                uint32_t pad;
            } c{p.w, p.h, 1.0f, 0};
            L->SetPipelineState(g_dev.pso_fill.Get());
            L->SetComputeRoot32BitConstants(0, 4, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kFillUav));
            barrier(L, depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->Dispatch(gx, gy, 1);
            barrier(L, depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
        }
    }

    // 4. Native alpha, then an exact before/after pair, then a cadence estimate.
    // Never overwrite a mask made from the pair with an estimated original.
    const bool native = p.sl_ui.res != nullptr;
    const bool recent_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
    const bool estimate = (!f.last_ui_ok || f.mask_index != p.present_index) && g_fg.cadence.original();
    p.hud_measured = p.hudless && (!g_fg.on || native || (p.hud_match == 2 && (p.hud_draw || (!recent_native && estimate))));
    if (p.hud_measured) {
        if (g_fg.on) prepare_fg_mask(f, p.present_index, native);
        // Only a fresh DLSS-G pair has the normalized RGBA layout. A
        // separately tagged alpha texture can arrive during snapshot reuse.
        const bool native_layer = g_fg.on && native && p.sl_res && p.fg_input_time && g_capture.sdr &&
                                  view_format != DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (native_layer && !f.fg_layer)
            f.fg_layer = make_texture(p.w, p.h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      kAllSrv, L"Reflex2Warp FG translucent UI");
        const bool split = native_layer && f.fg_layer;
        ID3D12Resource* dest = split ? f.fg_layer.Get() : g_fg.on ? f.last_ui.Get() : ui_target;
        write_uav(base + kCovUav + 2, g_fg.on ? dest : nullptr, split ? kFgLayerFormat : kMaskFormat);
        s.held[4] = p.sl_ui.res;
        s.held[6] = p.hud_draw;
        if (s.probe_qpc) barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        L->CopyBufferRegion(s.stats.Get(), 0, g_dev.zeros.Get(), 0, sizeof(uint32_t));
        D3D12_RESOURCE_BARRIER b[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                       transition(dest, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        L->ResourceBarrier(2, b);
        // A local copy immediately before the HUD draw and this frame's SDR
        // back buffer share a background. An FG or stale tag is not such a pair.
        // Nuclear Option's URP AfterRendering-1 (event 999) HUD-less bridge is an exact
        // same-frame SDR copy right before HUDUnifiedGlowPass (event 1000) and Canvas UI:
        // using mode=4 (paired_ui) recovers exact translucent alpha for the ~10px green HUD
        // glow aura instead of baking a binary opaque frozen-sky cutout around every glyph.
        const bool nb_paired = g_settings.no_bridge_enable && no_bridge::status().hudless_ready &&
                               p.hud_source == HudSource::streamline;
        const bool paired = !g_fg.on && !native && g_capture.sdr &&
                            (nb_paired || (p.cam.ue4 && current_direct_camera(p) &&
                                           (p.hud_source == HudSource::pattern_final || p.hud_source == HudSource::pattern_backbuffer)));
        p.blend_ui = paired;
        const uint32_t mode = split ? 5u : native ? (p.alpha_only ? 3u : 2u) : g_fg.on ? 1u : paired ? 4u : 0u;
        struct {
            uint32_t w, h;
            float threshold;
            uint32_t radius, mode, pad[3];
        } c{p.w, p.h, std::max(0.001f, g_settings.hud_threshold), uint32_t(std::clamp(g_settings.hud_dilate, 0, 4)), mode, {0, 0, 0}};
        L->SetPipelineState(g_dev.pso_coverage.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kCovUav));
        L->Dispatch(gx, gy, 1);
        D3D12_RESOURCE_BARRIER a[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
        L->ResourceBarrier(2, a);
        L->CopyBufferRegion(s.readback.Get(), 0, s.stats.Get(), 0, sizeof(uint32_t));
        s.stats_pending = true;
        s.stats_pixels = p.w * p.h;
        s.stats_source = p.hud_source;
        s.stats_native = native;
        s.stats_draw = p.hud_draw != nullptr;
        s.stats_index = p.present_index;
        if (g_fg.on) {
            L->CopyBufferRegion(f.mask_count.Get(), f.mask_slot * sizeof(uint32_t), s.stats.Get(), 0, sizeof(uint32_t));
            barrier(L, f.mask_count.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            f.mask_index = p.present_index;
            f.last_ui_ok = true;
            f.native_ui = native;
            f.layer_valid = split;
            f.layer_paired = split && p.fg_input_paired;
            f.draw_ui = p.hud_draw != nullptr;
            ++(native ? g_fg.masks : g_fg.differences);
            if (p.hud_draw) ++g_fg.draws;
        }
    }
    // A short group can miss its original. Bridge just that gap if the new
    // scene is an exact match. Do not extend the life of a reused mask.
    if (g_fg.on) {
        const bool own_mask = f.last_ui_ok && f.mask_index == p.present_index;
        if (p.fg_input_time) {
            f.color_time = f.mask_time = p.fg_input_time;
        } else if (p.hud_match == 2) {
            f.color_time = qpc_now();
            if (own_mask) f.mask_time = f.color_time;
        }
        const bool reuse_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
        const bool reuse_difference = (p.generated || (g_overlay_mode && p.hud_match == 2)) && f.last_ui_ok && !f.native_ui &&
            (f.mask_index + 1 == p.present_index || (p.hud_match == 2 && uint32_t(p.present_index - f.mask_index) == kFgReuse));
        p.hud_used = p.hudless && (own_mask || reuse_native || reuse_difference);
        p.blend_ui = p.hud_used && f.layer_valid;
    } else {
        p.hud_used = p.hud_measured && p.frame >= g_hud_untrusted_until;
    }

    // 5 & 6. Weapon / cockpit / near / character masks — completely skipped in 4-layer mode (apply_mask is always false).
    if (skip_mask) {
        p.masked = false;
        return;
    }

    // 5. Weapon mask from the DLSS depth.
    p.masked = g_settings.weapon_mask && p.depth_tex != nullptr;
    if (p.masked) {
        struct {
            uint32_t w, h, bx, by, ew, eh;
            float threshold;
            uint32_t inverted;
        } c{p.w, p.h, 0, 0, p.depth_w, p.depth_h, g_settings.weapon_depth, p.depth_inverted ? 1u : 0u};
        L->SetPipelineState(g_dev.pso_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        s.held[1] = p.depth_tex;
    }

    // 6. First-person cameras: what is nearer than the limit (the hands, the weapon, cockpit dash) stays where it is,
    //    from the warp's own depth. (After chasmlol's reflex2-framewarp-reshade, MIT.)
    //    V7: In Nuclear Option cockpit, build a 2px-dilated pixel-exact mask from cockpitCamRender's depth copy
    //    so the cockpit interior stays bolted at 0 px while aircraft rotation interpolates the outside world at 120 Hz.
    const bool no_cockpit_active = g_settings.no_bridge_enable && no_bridge::status().cockpit;
    if (!p.masked && p.nb_cockpit_mask_res && g_dev.pso_cockpit_mask) {
        write_srv(base + kMaskSrv + 0, p.nb_cockpit_mask_res.Get(), DXGI_FORMAT_R32_FLOAT);
        struct {
            uint32_t w, h;
            float threshold;
            int32_t radius;
            uint32_t cp_w, cp_h, pad0, pad1;
        } c{p.w, p.h, 1e-5f, 2, p.nb_cockpit_mask_w, p.nb_cockpit_mask_h, 0, 0};
        L->SetPipelineState(g_dev.pso_cockpit_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        D3D12_RESOURCE_BARRIER b[2] = {
            transition(p.nb_cockpit_mask_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kAllSrv),
            transition(mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        L->ResourceBarrier(2, b);
        L->Dispatch(gx, gy, 1);
        D3D12_RESOURCE_BARRIER a[2] = {
            transition(p.nb_cockpit_mask_res.Get(), kAllSrv, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
        L->ResourceBarrier(2, a);
        s.held[8] = p.nb_cockpit_mask_res;
        p.masked = true;
        p.nb_cockpit_mask_used = true;
    }
    if (!p.masked && !p.relative_depth && !g_settings.weapon_mask && !no_cockpit_active &&
        g_settings.near_exclude > 0.0f && p.depth_source != DepthSource::none && first_person()) {
        write_srv(base + kMaskSrv + 0, depth_target, kWarpDepthFormat);
        struct {
            uint32_t w, h;
            float near_o, far_o, limit;
            uint32_t pad[3];
        } c{p.w, p.h, p.near_o, p.far_o, g_settings.near_exclude, {0, 0, 0}};
        L->SetPipelineState(g_dev.pso_near_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        p.masked = true;
    }
    if (!p.masked) record_character_mask(p, depth_target, mask_target);
}

// The frame's camera model: the mouse position it was rendered with, how the game's camera turns, and the
// projection its depth texture was written with (record_common).
CamParams make_cam(const Prep& p, WarpStatus& st) {
    CamParams c;
    c.no_snap = g_settings.no_bridge_enable ? no_bridge::capture_snapshot() : no_bridge::Snapshot{};
    int64_t rx = 0, ry = 0, rq = 0;
    // V7: Pull exact per-frame pose (aircraftRot, camRot, headPanDeg, headTiltDeg, flags, originEpoch, inputQpc,
    // renderQpc, viewSensitivity) from the 16-slot ring buffer matching Streamline's p.cam.index (Unity Time.frameCount).
    bool nb_ring_paired = false;
    if (g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.cockpit && p.cam_match && p.cam.has_index) {
        no_bridge::FrameRecord fr;
        if (no_bridge::find_frame(p.cam.index, fr)) {
            c.no_snap.frame_index = fr.frame_index;
            c.no_snap.input_qpc = fr.input_qpc;
            c.no_snap.render_qpc = fr.render_qpc;
            c.no_snap.origin_epoch = fr.origin_epoch;
            c.no_snap.head_pan_deg = fr.head_pan_deg;
            c.no_snap.head_tilt_deg = fr.head_tilt_deg;
            c.no_snap.cockpit = (fr.flags & NO_WARP_FLAG_COCKPIT) != 0;
            c.no_snap.head_moving = (fr.flags & NO_WARP_FLAG_HEAD_MOVING) != 0;
            c.no_snap.mouse_look = (fr.flags & NO_WARP_FLAG_MOUSE_LOOK) != 0;
            c.no_snap.allow_overlay = (fr.flags & NO_WARP_FLAG_ALLOW_OVERLAY) != 0;
            c.no_snap.trackir = (fr.flags & NO_WARP_FLAG_TRACKIR) != 0;
            std::memcpy(c.no_snap.aircraft_rot, fr.aircraft_rot, sizeof(c.no_snap.aircraft_rot));
            std::memcpy(c.no_snap.cam_rot, fr.cam_rot, sizeof(c.no_snap.cam_rot));
            if (fr.has_cam_pos) {
                std::memcpy(c.no_snap.cam_pos, fr.cam_pos, sizeof(c.no_snap.cam_pos));
                c.no_snap.has_cam_pos = true;
            }
            if (fr.has_head_local) {
                std::memcpy(c.no_snap.head_local_pos, fr.head_local_pos, sizeof(c.no_snap.head_local_pos));
                c.no_snap.has_head_local = true;
            }
            c.no_snap.has_ring_pose = (fr.render_qpc > 0);
            if (fr.view_sensitivity > 0.001f) c.no_snap.view_sensitivity = fr.view_sensitivity;
            const int64_t now_qpc = qpc_now();
            bool covered = false;
            if (fr.input_qpc > 0 && fr.input_qpc <= now_qpc && ms_since(fr.input_qpc) < 1000.0 &&
                camera::mouse_at(fr.input_qpc, rx, ry, &covered) && covered) {
                rq = fr.input_qpc;
                st.reference_from_markers = true;
                c.paired_input = true;
                nb_ring_paired = true;
                const double raw_ms = std::clamp(qpc_ms(now_qpc - fr.input_qpc), 0.0, 28.0);
                static bool s_delay_init = false;
                static double s_delay_ms = 0.0;
                if (!s_delay_init) {
                    s_delay_ms = raw_ms;
                    s_delay_init = true;
                    logf(Log::info, "no_bridge V8 ring pairing active (frame=%u, pipe=%.1f ms, cockpit_mask=%d, four_layer=%d)",
                         fr.frame_index, s_delay_ms, p.nb_cockpit_mask_used ? 1 : 0, p.nb_four_layer ? 1 : 0);
                } else {
                    s_delay_ms += (raw_ms - s_delay_ms) * 0.04;
                }
                g_nb_steady_delay.store(int64_t(s_delay_ms * double(qpc_freq()) / 1000.0), std::memory_order_relaxed);
            }
        }
    }
    c.cockpit_mask = p.nb_cockpit_mask_used;
    c.four_layer = p.nb_four_layer;
    // A later INPUT_SAMPLE for the same token can replace SIMULATION_START.
    // Use the exact counts that went with this camera's input time. When a
    // marker was unavailable, constants arrival is a conservative estimate.
    if (nb_ring_paired) {
        // Already paired with exact per-frame Rewired input QPC from no_bridge ring buffer.
    } else if (g_fg.on && g_settings.follow_game_camera && g_settings.use_markers && p.by_index && p.cam_match == 2 &&
        !p.cam.ngx && p.cam.has_index && p.cam.index == p.present_index && p.cam.orientation_ok && p.cam.input_qpc &&
        ms_since(p.cam.qpc) < 250.0) {
        rx = p.cam.input_x;
        ry = p.cam.input_y;
        rq = p.cam.input_qpc;
        st.reference_from_markers = p.cam.input_marker;
        c.paired_input = true;
    } else if (g_settings.use_markers && p.by_index && hooks::frame_ref(p.present_index, rx, ry, rq)) {
        st.reference_from_markers = true;
    } else if (g_settings.no_bridge_enable && p.cam_match == 2 && p.cam.qpc > 0 && ms_since(p.cam.qpc) < 250.0 &&
               camera::mouse_at(p.cam.qpc, rx, ry)) {
        rq = p.cam.qpc;
        st.reference_from_markers = true;
    } else {
        const uint64_t k = uint64_t(std::clamp(g_settings.presents_ago, 0, 8));
        const uint64_t i = p.frame >= k ? p.frame - k : 0;
        rx = g_hist_x[i % 32];
        ry = g_hist_y[i % 32];
        rq = g_hist_qpc[i % 32];
    }
    c.ref_x = rx;
    c.ref_y = ry;
    c.ref_qpc = rq;
    constexpr float d2r = 3.14159265358979f / 180.0f;
    // Degrees per count: measured from the game's camera unless set by hand (signed: see camera.h).
    float yaw = 0.0f, pitch = 0.0f;
    const char* source = "";
    if (g_settings.no_bridge_enable && c.no_snap.valid) {
        // V5.11: Bank-immune exact sensitivity auto-synced from Nuclear Option's effective PlayerSettings.viewSensitivity.
        // Telemetry verified: 1 count = 2.0 * viewSensitivity deg (e.g. 0.100 -> 0.200 deg/cnt, 0.025 -> 0.050 deg/cnt).
        // V6.6: Use clean PresentsAgo=0 ref_x/ref_y (zero double-counting, zero momentum, zero drift/infill accumulation),
        // paired with exact per-frame ring headTiltDeg/viewSensitivity, viewSmoothing=0, and 3x HUD-less RT.
        yaw = (c.no_snap.view_sensitivity > 0.001f) ? (2.0f * c.no_snap.view_sensitivity) : std::fabs(g_settings.sens_yaw);
        pitch = yaw * (g_settings.invert_y ? 1.0f : -1.0f);
        source = "no_bridge exact (auto from viewSensitivity)";
    } else {
        camera::sensitivity(yaw, pitch, &source);
        if (p.relative_depth && g_settings.sens_auto) source = "fallback value, no camera matrices";
    }
    c.yaw_per_count = yaw * d2r;
    c.pitch_per_count = pitch * d2r;
    st.sens_yaw = yaw;
    st.sens_pitch = pitch;
    std::snprintf(st.sens_source, sizeof(st.sens_source), "%s", source);
    c.max_angle = std::max(0.0f, g_settings.max_angle) * d2r;
    c.extra_yaw = g_settings.test_yaw * d2r;
    c.aspect = float(p.w) / float(std::max(1u, p.h));
    if (g_settings.auto_fov && p.cam_match && p.cam.vfov > 0.05f && p.cam.vfov < 3.0f) {
        c.vfov = p.cam.vfov;
    } else if (g_settings.auto_fov && c.no_snap.valid && c.no_snap.vfov > 0.05f && c.no_snap.vfov < 3.0f) {
        c.vfov = c.no_snap.vfov;
    } else {
        const float fov = std::clamp(g_settings.fov, 10.0f, 170.0f) * d2r;
        c.vfov = g_settings.fov_horizontal ? 2.0f * std::atan(std::tan(fov * 0.5f) / c.aspect) : fov;
    }
    // V5.12: Inside cockpit, Nuclear Option's Free Look applies Quaternion.Euler(tiltView, panView, 0) in cockpit-local axes
    // (positive tiltView = looking down, whereas view_forward positive pitch0 = looking up).
    // Passing -head_tilt_deg matches Unity's exact spherical cos(pitch) yaw-foreshortening and sin(pitch) camera roll
    // when looking steeply up or down, while remaining completely immune to aircraft pitch/bank!
    c.pitch0 = (g_settings.no_bridge_enable && c.no_snap.valid && c.no_snap.cockpit)
                   ? (-c.no_snap.head_tilt_deg * d2r)
                   : (p.cam_match && p.cam.orientation_ok ? p.cam.pitch : 0.0f);
    // Turning around a point in front of the camera moves near things differently from far ones: only
    // with the game's depth.
    c.orbit = p.depth_source != DepthSource::none ? p.orbit : 0.0f;
    c.character_mask = p.character_mask;
    c.depth_pivot = p.depth_pivot && c.character_mask;
    c.near_o = p.near_o;
    c.far_o = p.far_o;
    c.depth = p.depth_source != DepthSource::none;
    c.relative_depth = p.relative_depth && c.depth;
    c.picture_period = p.picture_period;
    c.hold_picture = c.relative_depth && p.depth_time == p.depth_shot;
    c.inverted_depth = p.depth_inverted;
    // Never substitute a full-screen raw mouse turn for one missing depth
    // image during a protected orbit. A sustained loss returns to mouse mode.
    const bool gap = !c.depth && !g_fg.on && !p.cam_match && !p.cam.ngx && character_protection(g_settings) &&
                     g_settings.pivot_mode == 0 && g_frame.relative_shot && p.frame > g_frame.relative_frame &&
                     p.frame - g_frame.relative_frame <= 2 &&
                     ms_since(g_frame.relative_time) <= 100.0 && g_frame.depth_pivot.get(g_frame.relative_shot, g_frame.relative_time) > 0;
    c.hold_picture |= gap;
    c.direct = p.cam.ngx || (!p.cam_match && !c.relative_depth && hooks::g_info.ngx_camera_qpc.load() > hooks::g_info.constants_qpc.load());
    c.ue4 = p.cam.ue4 && current_direct_camera(p);
    c.blend_ui = p.blend_ui && p.hud_used;
    // A missed direct evaluation (e.g. a temporary switch from RR to SR) has no base pose.
    // Do not use a future/previous camera as this frame's or fall back to a large raw turn.
    if ((p.cam_match == 2 || current_direct_camera(p)) &&
        p.cam.orientation_ok && ms_since(p.cam.qpc) < (c.direct ? 100.0 : 250.0)) c.base = camera::pose_of(p.cam);
    if (g_fg.on && !c.direct && character_protection(g_settings) && p.orbit >= kThirdPersonPivot &&
        (!c.depth || p.unmatched_snapshot())) c.missing_subject_depth = true;
    if (c.relative_depth) {
        const auto& probe = g_frame.depth_pivot;
        g_frame.protection.record(p.depth_shot, g_settings.pivot_mode == 0 && character_protection(g_settings),
                                  c.depth, c.character_mask, c.depth_pivot && probe.confirmed < probe.last);
        static int64_t last_relative_log = 0;
        if (!last_relative_log || ms_since(last_relative_log) > 5000.0) {
            last_relative_log = qpc_now();
            logf(Log::info, "DLSS without camera matrices: present %llu, depth %ux%u, reversed %d, motion grid %d, turn source %d, relative pivot %.3f, character mask %d",
                 (unsigned long long)p.frame, p.depth_w, p.depth_h, int(c.inverted_depth), int(p.flow != nullptr),
                 g_turn_source.load(), c.orbit, int(c.character_mask));
            g_frame.protection.report();
        }
    }
    if (gap) g_frame.protection.record(g_frame.relative_shot, true, false, false, false);
    if (c.direct) {
        if (g_fg.on && p.by_index && g_fg.cadence.size) c.base.present_step = g_fg.cadence.size;
        const auto& probe = g_frame.depth_pivot;
        const bool automatic = g_settings.pivot_mode == 0 && character_protection(g_settings) && !first_person();
        c.missing_subject_depth = automatic && !c.depth && probe.get(p.cam) >= kThirdPersonPivot;
        g_frame.protection.record(p.cam.shot, automatic,
                                  c.depth, c.character_mask, c.depth_pivot && probe.confirmed < probe.last);
        static int64_t last_log = 0;
        if (ms_since(last_log) >= 5000.0) {
            last_log = qpc_now();
            int samples = 0;
            camera::pivot_estimate(&samples);
            logf(Log::info, "%s: present %llu, camera %s, age %.1f ms, vertical FOV %.1f, depth %ux%u, near %.5f, pivot %.3f (%d samples), character mask %d, depth pivot %d",
                 p.cam.ue4 ? "UE4 camera" : "direct DLSS", (unsigned long long)p.frame, c.base.ok ? "current" : "unmatched", p.cam.qpc ? ms_since(p.cam.qpc) : -1.0,
                 c.vfov / d2r, c.depth ? p.depth_w : 0, c.depth ? p.depth_h : 0, c.base.scale, c.orbit, samples, int(c.character_mask), int(c.depth_pivot));
            g_frame.protection.report();
        }
    }
    st.vfov_deg = c.vfov / d2r;
    st.pitch_deg = c.pitch0 / d2r;
    st.aspect = c.aspect;
    st.pivot = c.orbit;
    st.depth_pivot = c.depth_pivot;
    st.depth_source = p.depth_source;
    st.hud_match = p.hud_match;
    if (g_fg.on && p.hud_used) {
        st.fg_native_ui = g_frame.native_ui;
        st.fg_paired_ui = g_frame.draw_ui;
        st.fg_reused_ui = g_frame.mask_index != p.present_index;
    }
    st.hud_stale = p.sl_stale;
    st.depth_match = p.depth_match;
    st.camera_match = p.cam_match;
    st.direct_camera = c.direct;
    st.ue4_camera = p.cam.ue4;
    st.direct_matched = c.direct && c.base.ok;
    st.relative_depth = c.relative_depth;
    st.character_mask = p.character_mask;
    st.character_motion = p.character_motion;
    return c;
}

// The camera model of a picture DLSS Frame Generation made: part of the way (t) from the game's frame before to its own.
CamParams lerp_cam(const CamParams& a, const CamParams& b, float t) {
    CamParams c = b;
    const auto mix = [t](int64_t x, int64_t y) { return x + int64_t(std::llround(double(y - x) * double(t))); };
    c.ref_x = mix(a.ref_x, b.ref_x);
    c.ref_y = mix(a.ref_y, b.ref_y);
    // Without the frame before's input (a camera recovered without its marker) the counts are unknown: 0.
    c.ref_qpc = a.ref_qpc && b.ref_qpc ? mix(a.ref_qpc, b.ref_qpc) : 0;
    c.pitch0 = a.pitch0 + (b.pitch0 - a.pitch0) * t;
    if (a.base.ok && b.base.ok)
        c.base = camera::lerp_pose(a.base, b.base, t, c.orbit);
    else
        c.base.ok = false;
    return c;
}

// Save the unmodified camera even when the final picture of a group never arrives.
void fg_camera(const Prep& p, CamParams& c) {
    c.grouped = g_fg.on;
    if (!g_fg.on || !p.by_index) return;
    if (p.depth_match == 2 && c.depth) ++g_fg.paired_depth;
    if (c.character_mask) ++g_fg.protected_pictures;
    if (!g_fg.current_ok || (!g_fg.current.base.ok && c.base.ok)) {
        g_fg.current = c;
        g_fg.current_ok = true;
        // Capture can pause while the game continues reporting cameras. Recover
        // only the immediately preceding token, never the latest unrelated pose.
        if ((!g_fg.prev_ok || !g_fg.prev.base.ok) && !c.direct && c.base.ok && p.cam_match == 2 &&
            g_settings.follow_game_camera && p.cam.has_index && p.cam.index == p.present_index) {
            camera::FrameCam old;
            if (camera::find(true, p.present_index - 1, old) == 2 && !old.ngx && old.qpc < p.cam.qpc &&
                !p.cam.reset && p.cam.qpc - old.qpc <= camera::sample_gap_limit(true) && std::fabs(old.vfov - p.cam.vfov) < 0.2f) {
                const auto pose = camera::pose_of(old);
                if (camera::continuous(pose, c.base, c.orbit) && c.base.t - pose.t <= camera::sample_gap_limit(true)) {
                    g_fg.prev = {};
                    g_fg.prev.base = pose;
                    g_fg.prev.pitch0 = old.pitch;
                    g_fg.prev.vfov = c.vfov;
                    if (g_settings.use_markers)
                        hooks::frame_ref(old.index, g_fg.prev.ref_x, g_fg.prev.ref_y, g_fg.prev.ref_qpc);
                    g_fg.prev_ok = true;
                    ++g_fg.recovered;
                }
            }
        }
    }
    // A later callback for the same token can repeat the constants or
    // recalibrate sensitivity. Pin the group, but keep per-picture masks,
    // tracking flags and depth, and never revive a missing or cut camera.
    const auto& real = g_fg.current;
    if (!c.direct && !real.direct && !p.cam.reset && p.cam_match == 2 && c.base.ok && real.base.ok &&
        c.base.has_index && real.base.has_index && c.base.index == p.present_index && real.base.index == p.present_index) {
        c.base = real.base;
        c.pitch0 = real.pitch0;
        c.paired_input = real.paired_input;
        c.ref_qpc = real.ref_qpc;
        c.ref_x = real.ref_x;
        c.ref_y = real.ref_y;
        c.yaw_per_count = real.yaw_per_count;
        c.pitch_per_count = real.pitch_per_count;
    }
    if (p.generated) {
        if (g_fg.prev_ok)
            c = lerp_cam(g_fg.prev, c, p.fg_t);
        else
            ++g_fg.unmatched;
    }
}

// With Frame Generation every picture turns to the newest input (fg_view). The game's own picture, the group's last,
// has its own camera and input. A generated one was drawn between the frame before and this one: both cameras must
// be known, continuous and a plausible interval apart, else it gets no warp until it has a reliable reference again.
// Still cache its depth, HUD and camera.
bool game_target(const Prep& p, const CamParams& c, GameTarget& target) {
    target = {};
    target.follow = g_settings.follow_game_camera && c.base.ok;
    target.move = target.follow && movement_warped() && p.depth_source != DepthSource::none &&
                  !p.unmatched_snapshot() && c.base.pos_ok && c.base.scale > 0.0f;
    if (!g_fg.on) {
        // One game frame of newer input, then the latency setting's share of the rest (see game_frame_horizon).
        target.horizon = game_frame_horizon();
        const float reach = g_settings.latency_reduction;
        target.reach = reach > 0.0f ? std::min(reach, 1.0f) : 0.0f;
        return true;
    }
    const auto& cadence = g_fg.cadence;
    auto& misses = g_fg.misses;
    const auto skip = [](uint64_t& reason) { ++reason; return false; };
    if (!p.by_index || cadence.size < 2 || cadence.place >= cadence.size) return skip(misses.cadence);
    if (!c.direct && p.cam_match == 2 && p.cam.reset) return skip(misses.cut);
    if (c.missing_subject_depth) return skip(misses.depth);
    if (!p.generated) {
        if (g_settings.follow_game_camera && !c.base.ok && (c.direct || p.cam.has_index)) return skip(misses.pose);
        if (target.follow && c.paired_input && !c.direct && c.ref_qpc == c.base.t)
            target.real = {c.ref_x, c.ref_y, c.ref_qpc};
        target.grouped = true;
        return true;
    }
    if (!g_fg.prev_ok || !g_fg.current_ok) return skip(misses.pose);
    const auto& a = g_fg.prev;
    const auto& b = g_fg.current;
    if (g_settings.follow_game_camera && (!a.base.ok || !b.base.ok || !c.base.ok) &&
        (a.base.ok || b.base.ok || c.direct || p.cam.has_index)) return skip(misses.pose);
    if (a.base.ok && b.base.ok && (!camera::continuous(a.base, b.base, b.orbit) ||
        std::fabs(a.vfov - b.vfov) > 0.2f)) return skip(misses.cut);
    const int64_t before = target.follow ? a.base.t : a.ref_qpc;
    const int64_t after = target.follow ? b.base.t : b.ref_qpc;
    const int64_t span = after - before;
    const bool adjacent = target.follow && !c.direct && p.cam_match == 2 &&
                          a.base.has_index && b.base.has_index && b.base.index == p.present_index &&
                          b.base.index == a.base.index + 1;
    if (before <= 0 || span < cadence.size || span > camera::sample_gap_limit(adjacent)) return skip(misses.interval);
    if (target.follow && b.paired_input && !c.direct && b.ref_qpc && b.ref_qpc == b.base.t) {
        target.real = {b.ref_x, b.ref_y, b.ref_qpc};
        camera::turn_between(c.base, b.base, target.real.yaw, target.real.pitch);
    }
    target.grouped = true;
    return true;
}

// The blit's root parameters: its constants, the warp's matrix buffer (the edge smear works out where the warp made
// pixels up with it) and its textures.
// For composition, the GPU checks each difference mask against the coverage limit.
void set_blit_params(ID3D12GraphicsCommandList* L, uint32_t view, uint32_t convert, uint32_t w, uint32_t h, ID3D12Resource* matrix,
                     D3D12_GPU_DESCRIPTOR_HANDLE table, bool hud_limit = true, uint32_t mask_slot = 0, bool previous = false,
                     bool protect_repeats = false, bool blend_ui = false, bool layer_paired = false, bool four_layer = false) {
    struct {
        uint32_t view, convert;
        float w, h, strength;
        uint32_t max_hud_pixels, slot, mask_flags;
    } c{view, convert, float(w), float(h), std::clamp(g_settings.edge_blur, 0.0f, 2.0f),
        hud_limit ? uint32_t(w * h * std::clamp(g_settings.hud_max_coverage, 0.0f, 1.0f)) : 0xFFFFFFFFu, mask_slot,
        uint32_t(previous) | (protect_repeats ? 2u : 0u) | (blend_ui ? 4u : 0u) | (layer_paired ? 8u : 0u) | (four_layer ? 16u : 0u)};
    L->SetGraphicsRoot32BitConstants(0, 8, &c, 0);
    L->SetGraphicsRootConstantBufferView(1, matrix->GetGPUVirtualAddress());
    L->SetGraphicsRootDescriptorTable(2, table);
}

// Extract each picture's UI and replace only the covered pixels with the cached scene.
// (Based on chasmlol's reflex2-framewarp-reshade, MIT.)
bool record_compose(Prep& p, ID3D12Resource* color_target, ID3D12Resource* ui_target, D3D12_RESOURCE_STATES color_rest) {
    Frame& f = g_frame;
    if (!p.hud_used || !color_target || !ui_target || !p.hudless || !f.last_ui || !f.mask_count) return false;
    if (!(color_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        !(ui_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return false;
    const DXGI_FORMAT typed = typed_format(f.format);
    if (g_dev.compose_format != typed) {
        g_dev.pso_compose = make_compose_pso(typed);
        g_dev.compose_format = typed;
    }
    if (!g_dev.pso_compose) return false;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT table = p.base + kComposeSrv;
    write_srv(table, f.bb_copy.Get(), typed);
    write_srv(table + 1, p.hudless, typed);
    write_srv(table + 2, p.blend_ui ? f.fg_layer.Get() : f.last_ui.Get(), p.blend_ui ? kFgLayerFormat : kMaskFormat);
    D3D12_SHADER_RESOURCE_VIEW_DESC count{};
    count.Format = DXGI_FORMAT_R32_UINT;
    count.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    count.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    count.Buffer.NumElements = 2;
    g_dev.dev->CreateShaderResourceView(f.mask_count.Get(), &count, cpu_at(table + 3));
    // Check continuity when accepting a group. Do not age out its fallback
    // halfway through the same uninterrupted sequence of generated pictures.
    const bool previous = f.previous_ok && p.hud_match == 2 && uint32_t(p.present_index - f.previous_index) <= kFgReuse;
    write_srv(table + 4, previous ? f.previous_ui.Get() : nullptr, kMaskFormat);
    const UINT r0 = UINT(kSlots + kPSlots) + UINT(p.slot_index) * 2;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv[2] = {rtv_at(r0), rtv_at(r0 + 1)};
    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rd.Format = typed;
    g_dev.dev->CreateRenderTargetView(color_target, &rd, rtv[0]);
    rd.Format = ui_layer_format(f.format);
    g_dev.dev->CreateRenderTargetView(ui_target, &rd, rtv[1]);
    {
        D3D12_RESOURCE_BARRIER b[] = {transition(color_target, color_rest, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(ui_target, kAllSrv, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(f.bb_copy.Get(), kNpsr, kAllSrv), transition(p.hudless, kNpsr, kAllSrv)};
        L->ResourceBarrier(4, b);
    }
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
    L->SetPipelineState(g_dev.pso_compose.Get());
    L->OMSetRenderTargets(2, rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp{0.0f, 0.0f, float(p.w), float(p.h), 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, LONG(p.w), LONG(p.h)};
    L->RSSetViewports(1, &vp);
    L->RSSetScissorRects(1, &sc);
    L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // The game's own UI alpha marks its UI, however much of the screen that is (a menu opening: it stays in place
    // until the menu check pauses Frame Warp). A difference mask that large compared the wrong pictures.
    set_blit_params(L, 0, 0, p.w, p.h, p.slot->matrix.Get(), gpu_at(table), !f.native_ui, f.mask_slot, previous,
                    g_overlay_mode, p.blend_ui, f.layer_paired);
    L->DrawInstanced(3, 1, 0, 0);
    {
        D3D12_RESOURCE_BARRIER a[] = {transition(color_target, D3D12_RESOURCE_STATE_RENDER_TARGET, color_rest),
                                      transition(ui_target, D3D12_RESOURCE_STATE_RENDER_TARGET, kAllSrv),
                                      transition(f.bb_copy.Get(), kAllSrv, kNpsr), transition(p.hudless, kAllSrv, kNpsr)};
        L->ResourceBarrier(4, a);
    }
    ++g_fg.composed;
    if (p.hud_source == HudSource::dlssg) ++g_fg.input_composed;
    if (p.blend_ui) ++(f.layer_paired ? g_fg.layer_paired : g_fg.layer_alpha);
    if (f.mask_index != p.present_index) ++g_fg.reused;
    return true;
}

struct OwnCommands {
    OwnCommands() { t_own_commands = true; }
    ~OwnCommands() { t_own_commands = false; }
};

// Estimate the rotation at the centre of a distant image. Never count a tiny
// change in the input matrix as evidence that a whole pixel moved on screen.
struct DirectTurns : TurnStats {
    View last;
    void record(const View& view, bool first, float focal, const CamParams* camera = nullptr) {
        ++count;
        // Subtract the curved path around a stationary subject before measuring travel.
        View travel = view;
        const bool measure = camera && camera->ue4 && camera->orbit >= kThirdPersonPivot;
        if (measure && view.valid) {
            add_orbit(*camera, view.yaw, view.pitch, 0, 0, travel.eye);
            for (float& x : travel.eye) x /= camera->orbit;
            peak_move = std::max(peak_move, std::hypot(travel.eye[0], travel.eye[1], travel.eye[2]));
        }
        if (!first) {
            ++extra;
            if (last.valid && view.valid &&
                std::hypot(view.yaw - last.yaw, view.pitch - last.pitch) * focal >= 0.25f) ++changed;
            if (last.valid && view.valid && measure &&
                std::hypot(travel.eye[0] - last.eye[0], travel.eye[1] - last.eye[1], travel.eye[2] - last.eye[2]) * focal >= 0.25f)
                ++moved;
        }
        if (view.valid) {
            const float angle = std::hypot(view.yaw, view.pitch);
            if (angle * focal >= 0.25f) ++active;
            peak = std::max(peak, angle * 57.2957795f);
            peak_px = std::max(peak_px, angle * focal);
        } else ++missing;
        last = travel;
    }

    void publish_turns(bool own) {
        if (!count) return;
        {
            std::lock_guard<std::mutex> lock(g_pres_status_mutex);
            (own ? g_own_turns : g_game_turns) = *this;
        }
        const View saved = last;
        *this = {};
        last = saved;
    }
};

float focal_pixels(const CamParams& c, uint32_t h) {
    return float(h) * 0.5f / std::tan(c.vfov * 0.5f);
}

void record_game_turn(const View& v, const CamParams& c, uint32_t h, uint64_t frame) {
    static DirectTurns turns;
    static int64_t start = 0, last_log = 0;
    static uint64_t next = 0;
    const int64_t now = qpc_now();
    if (frame != next || !start) {
        turns = {};
        start = now;
    }
    next = frame + 1;
    turns.record(v, true, focal_pixels(c, h));
    if (now - start < qpc_freq()) return;
    if (ms_since(last_log) >= 3000.0) {
        logf(Log::info, "direct DLSS in-game: %d/%d turns >= 0.25 px at submission, peak %.3f deg (~%.2f px), %d missing views",
             turns.active, turns.count, turns.peak, turns.peak_px, turns.missing);
        last_log = now;
    }
    turns.publish_turns(false);
    start = now;
}

// Hold the original for a short dropout after a usable DLSS-G pair. Never
// keep a game that supplies no UI data waiting for a mask indefinitely.
bool fg_hud_gap(const Prep& p) {
    return g_fg.on && !p.hud_used && g_settings.hud_enable && g_settings.hud_streamline &&
           g_frame.fg_input_time && ms_since(g_frame.fg_input_time) <= kDifferenceLifetimeMs;
}

// Warp in the game's frames: the frame is warped once and written back into the game's back buffer.
void warp_in_band_native(ID3D12CommandQueue* native_queue, void (*flush_fn)(void*), void* flush_ctx,
                         ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    if (!present_queue_ready(native_queue, st)) return;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    const uint32_t w = uint32_t(bbd.Width), h = bbd.Height;
    st.width = w;
    st.height = h;
    if (!ensure_frame(w, h, bbd.Format) || !ensure_inband_textures() || !ensure_blit_pso(bbd.Format)) {
        std::snprintf(st.state, sizeof(st.state), "could not create the frame textures (see ReShade.log)");
        return;
    }
    const int64_t t0 = qpc_now();
    OwnCommands own;
    Prep p;
    p.frame = frame;
    p.bb = bb;
    p.w = w;
    p.h = h;
    if (!begin_frame(p, st)) return;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    const bool use_custom_warp = (g_settings.warp_engine == 0) && g_dev.pso_layer1_warp && g_dev.cs_rs_warp;
    if (!use_custom_warp && !ensure_latewarp(L, w, h, &wait_idle)) {
        L->Close();
        std::snprintf(st.state, sizeof(st.state), "Frame Warp is not available: %s", g_lw.status);
        return;
    }
    Frame& f = g_frame;
    record_common(p, f.ui.Get(), f.mask.Get(), f.depth.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    CamParams cam = make_cam(p, st);
    fg_camera(p, cam);
    GameTarget target;
    const bool timed = game_target(p, cam, target);
    if (!timed) ++g_fg.untimed;
    if (target.grouped) target.earlier = fg_earlier(g_fg.cadence, g_fg.group_timing);
    const bool composed = g_fg.on && record_compose(p, f.gen.Get(), f.ui.Get(), kNpsr);
    if (g_fg.on && !composed) p.hud_used = cam.blend_ui = false;
    if (g_fg.on && g_settings.hud_enable && !p.hud_used) ++g_fg.bare;
    write_srv(p.base + kBlitSrv + 0, f.out.Get(), kWarpFormat);
    write_srv(p.base + kBlitSrv + 1, p.hud_used ? f.ui.Get() : nullptr, p.hud_used ? ui_layer_format(f.format) : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_srv(p.base + kBlitSrv + 2, p.masked ? f.mask.Get() : nullptr, kMaskFormat);
    write_srv(p.base + kBlitSrv + 12, nullptr, DXGI_FORMAT_R16_FLOAT);

    // Frame Warp.
    WarpInputs in;
    in.out = f.out.Get();
    in.hudless = composed ? f.gen.Get() : p.hud_used ? p.hudless : f.bb_copy.Get();
    in.ui = p.hud_used && !cam.blend_ui ? f.ui.Get() : nullptr;
    in.depth = f.depth.Get();
    in.mask = p.masked ? f.mask.Get() : nullptr;
    in.seed_depth = f.seed_depth.Get();
    in.matrix = s.matrix.Get();
    in.w = w;
    in.h = h;
    const bool big_ui = frame < g_big_ui_until;  // a menu or another large UI: the frame as the game drew it
    st.hud_guarded = !big_ui && fg_hud_gap(p);
    const bool can_warp = !big_ui && !st.hud_guarded && timed;
    View submitted;
    if (can_warp && !use_custom_warp) {
        const int64_t now = qpc_now();
        // (The aim moves on until the GPU runs the warp: never final when it is recorded.)
        in.route = select_route(cam, h, frame, now, false, [&] {
            int64_t x, y;
            g_input.read(x, y);
            submitted = game_view(now, cam, target, x, y);
            return submitted;
        });
    }
    const bool warped = can_warp && (use_custom_warp
        ? evaluate_custom_warp(L, in, p.base + kWarpSrv, p.base + kWarpUav, cam.near_o, cam.far_o, cam.depth)
        : evaluate_latewarp(L, in));
    st.movement_warped = warped && target.move;
    const bool clean = warped && in.route == WarpRoute::clean;

    // The warped picture into the back buffer.
    if (warped) {
        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);  // NGX replaced them
        L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        L->SetPipelineState(g_dev.pso_blit.Get());
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(UINT(p.slot_index));
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = f.format;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_dev.dev->CreateRenderTargetView(bb, &rd, rtv);
        L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
        L->RSSetViewports(1, &vp);
        L->RSSetScissorRects(1, &sc);
        L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        uint32_t view = uint32_t(g_settings.debug_view);
        if ((view == 1 && !p.hud_used) || (view == 2 && !p.masked)) view = 0;
        set_blit_params(L, view, 0, w, h, s.matrix.Get(), gpu_at(p.base + kBlitSrv), true, 0, false, false, cam.blend_ui);
        L->DrawInstanced(3, 1, 0, 0);
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (p.direct_sl_hudless && p.sl_res && (p.sl_state & kNpsr) == 0)
        barrier(L, p.sl_res.Get(), kNpsr, p.sl_state);
    barrier(L, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(L->Close())) {
        g_frame.depth_ok = g_frame.character_ok = false;
        s.stats_pending = false;
        s.probe_qpc = 0;
        std::snprintf(st.state, sizeof(st.state), "could not close the command list");
        return;
    }

    // Submit on the present queue, after anything the host still has queued. (The blit's edge smear reads the slot's
    // matrix buffer: after a clean pass it holds that pass's view and stays as it is.)
    if (flush_fn) flush_fn(flush_ctx);
    bool view_ok = clean;
    if (clean) {
        store_matrix(s.matrix_ptr, g_lw.fixed.matrix);
    } else if (warped) {
        int64_t x, y;
        g_input.read(x, y);
        const int64_t now = qpc_now();
        submitted = game_view(now, cam, target, x, y);
        view_ok = write_matrix_view(s.matrix_ptr, cam, submitted);
        if (view_ok && submitted.fg_mouse && !arm_fg_mouse(native_queue, s, cam, target, submitted)) ++g_fg_mouse_fallback;
    }
    ID3D12CommandList* lists[] = {s.exec};
    native_queue->ExecuteCommandLists(1, lists);
    if (!signal_present(native_queue, st)) return;
    if (warped) g_lw.routes.submitted(in.route, frame, qpc_now());
    if (warped && cam.direct && g_settings.follow_game_camera) record_game_turn(submitted, cam, h, frame);
    bool wake_latch = false;
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.fence_value = g_dev.fence_next;
        if (!target.grouped) {
            s.cam = cam;
            s.target = target;
            wake_latch = warped && !clean;
            s.active = wake_latch;
        }
    }
    if (wake_latch && g_latch_wake) SetEvent(g_latch_wake);

    st.record_ms = qpc_ms(qpc_now() - t0);
    PictureWarp picture;
    picture.submitted(cam, view_ok);
    st.warping = picture.counted;
    st.hud_source = p.hud_used ? p.hud_source : HudSource::none;
    if (g_fg.on && !big_ui) {
        g_fg.window.record(qpc_now(), g_fg.cadence, picture.counted, p.hud_used, p.fg_depth_bridge);
        st.fg_active = warped || !can_warp;  // failures and pauses always use their immediate message
    }
    if (warped && !picture.counted) {
        std::snprintf(st.state, sizeof(st.state), "showing the original picture while waiting for a valid camera");
    } else if (warped) {
        if (p.hud_used)
            std::snprintf(st.state, sizeof(st.state), "warping, HUD kept in place (%s)", hud_source_name(p.hud_source));
        else if (p.hud_measured)
            std::snprintf(st.state, sizeof(st.state), "warping everything: the HUD-less picture covered too much of the screen");
        else
            std::snprintf(st.state, sizeof(st.state), "warping everything (no HUD-less picture this frame)");
    } else if (big_ui) {
        std::snprintf(st.state, sizeof(st.state), "paused: a menu or another large UI covers %.0f%% of the screen", g_last_coverage * 100.0f);
    } else if (st.hud_guarded) {
        std::snprintf(st.state, sizeof(st.state), "showing the original picture while waiting for the DLSS-G UI mask");
    } else if (!timed) {
        std::snprintf(st.state, sizeof(st.state), "unwarped picture while waiting for matching frame generation timing");
    } else {
        std::snprintf(st.state, sizeof(st.state), "Frame Warp failed: %s", g_lw.status);
    }
}

// The capture can outlive the frame group. Withhold correction for this picture
// (including every repeat) when a normally available HUD source drops out.
// Games without a HUD-less source and users who disable it keep whole-frame warp.
bool protect_unmasked_picture(const Prep& p, CamParams& cam) {
    if (!cam.grouped || p.hud_used || !g_settings.hud_enable || !g_settings.hud_streamline) return false;
    // The first transient tag can precede the first FG evaluation. Give it one
    // short start-up window, without pausing games with permanently unusable tags.
    if (!p.hudless && ms_since(g_frame.color_time) > kDifferenceLifetimeMs &&
        (ms_since(g_fg.started) > kDifferenceLifetimeMs || ms_since(hooks::g_info.sl_hudless_qpc.load()) > kDifferenceLifetimeMs))
        return false;
    cam.refresh = {};
    cam.extra_yaw = 0;
    return true;
}

// A set is published only after its ready fence is issued. Copy into that
// set's own buffer, so accessing motion never waits for the next game frame.
void record_motion_samples(const Prep& p, Set& s) {
    s.has_flow = false;
    if (!p.flow || p.depth_source != DepthSource::dlss) return;
    if (!s.flow_readback) s.flow_readback = make_buffer(kFlowBytes, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp background motion readback");
    if (!s.flow_readback) return;
    p.slot->held[7] = p.flow;
    p.L->CopyBufferRegion(s.flow_readback.Get(), 0, p.flow.Get(), 0, kFlowBytes);
    s.has_flow = true;
}

View read_background(ID3D12Resource* data, const CamParams& c) {
    if (!data || !c.relative_depth || c.hold_picture) return {};
    void* ptr = nullptr;
    const D3D12_RANGE range{0, kFlowBytes}, no_write{};
    if (FAILED(data->Map(0, &range, &ptr))) return {};
    const View v = background_turn(c, static_cast<const FlowSample*>(ptr), c.inverted_depth);
    data->Unmap(0, &no_write);
    return v;
}

// Own presentation: the finished frame, HUD layer and mask go into a set for the presenter.
void capture_for_presenter_native(ID3D12CommandQueue* native_queue, void (*flush_fn)(void*), void* flush_ctx,
                                  ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    if (!present_queue_ready(native_queue, st)) return;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    const uint32_t w = uint32_t(bbd.Width), h = bbd.Height;
    st.width = w;
    st.height = h;
    if (!ensure_frame(w, h, bbd.Format) || !ensure_sets()) {
        hide_overlay("could not create the frame textures");
        std::snprintf(st.state, sizeof(st.state), "could not create the frame textures (see ReShade.log)");
        return;
    }
    const int64_t t0 = qpc_now();
    OwnCommands own;
    Prep p;
    p.frame = frame;
    p.bb = bb;
    p.w = w;
    p.h = h;
    if (!begin_frame(p, st)) return;
    Slot& s = *p.slot;

    // The set to write. The presenter shows the newest set the GPU has finished: that one and the one it shows
    // stay. Without a frame cap the game runs a few frames ahead of the GPU, so the sets the GPU has not finished
    // yet stay too, unless no other is left: then the newest of them gives way (that frame is dropped, the older
    // ones still arrive in order).
    int wi = -1;
    uint64_t wait_value = 0;
    {
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        Set* sets = g_frame.sets;
        const uint64_t done = g_dev.fence->GetCompletedValue();
        int newest_done = -1;
        for (int i = 0; i < kSets; ++i)
            if (sets[i].seq && done >= sets[i].ready && (newest_done < 0 || sets[i].seq > sets[newest_done].seq)) newest_done = i;
        int spare = -1, pending = -1;
        for (int i = 0; i < kSets; ++i) {
            if (i == g_pub.reading || i == g_pub.reading_prev || i == newest_done) continue;
            if (!sets[i].seq || done >= sets[i].ready) {
                if (spare < 0 || sets[i].seq < sets[spare].seq) spare = i;
            } else if (pending < 0 || sets[i].seq > sets[pending].seq) {
                pending = i;
            }
        }
        wi = spare >= 0 ? spare : pending;
        if (wi >= 0) {
            wait_value = sets[wi].last_read;
            sets[wi].seq = 0;  // the presenter leaves it alone while it is rewritten
        }
    }
    if (wi < 0) {  // (kSets > 2: not reached)
        p.L->Close();
        std::snprintf(st.state, sizeof(st.state), "no free frame set");
        return;
    }
    Set& W = g_frame.sets[wi];
    const DXGI_FORMAT typed_color = typed_format(g_frame.format);
    const DXGI_FORMAT ui_fmt = ui_layer_format(g_frame.format);
    const bool will_four_layer = !g_fg.on && p.hudless && (p.frame >= g_hud_untrusted_until) &&
        p.nb_cockpit_mask_res && p.nb_pre_hud_res && p.nb_world_hdr_res &&
        W.cockpit && W.world_hud && g_dev.pso_exposure_fit && g_dev.pso_split_layers &&
        g_dev.cs_rs_split && g_dev.exposure && can_uav(typed_color);
    record_common(p, W.ui.Get(), W.mask.Get(), W.depth.Get(), D3D12_RESOURCE_STATE_PRESENT,
                  /*skip_mask=*/will_four_layer, /*prefer_world_depth=*/will_four_layer);
    record_motion_samples(p, W);
    st.background_motion = W.has_flow;
    // V8.1: 4-Layer XR Split — build unoccluded Layer 1 (W.color), premultiplied Layer 2 (W.cockpit + AircraftHUD),
    // and premultiplied Layer 3 (W.world_hud = World Markers) directly on the GPU when all V8 cockpit RTs are present.
    if (!g_fg.on && p.hud_used && p.hudless && p.nb_cockpit_mask_res && p.nb_pre_hud_res && p.nb_world_hdr_res &&
        W.cockpit && W.world_hud && g_dev.pso_exposure_fit && g_dev.pso_split_layers && g_dev.cs_rs_split && g_dev.exposure && can_uav(typed_color)) {
        ID3D12GraphicsCommandList* L = p.L;
        const UINT base = p.base;
        const UINT gx = (p.w + 15) / 16, gy = (p.h + 15) / 16;
        const bool have_pwh = p.nb_post_world_hud_res != nullptr;
        const bool need_clear_cp_depth = !p.nb_world_depth_converted && g_dev.pso_clear_cockpit_depth && W.depth;
        const bool have_wd = need_clear_cp_depth && p.nb_world_depth_res != nullptr;
        write_srv(base + kSplitSrv + 0, p.nb_pre_hud_res.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + kSplitSrv + 1, p.nb_world_hdr_res.Get(),
                  p.nb_world_is_sdr ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT);
        write_srv(base + kSplitSrv + 2, p.nb_cockpit_mask_res.Get(), DXGI_FORMAT_R32_FLOAT);
        write_srv(base + kSplitSrv + 3, have_pwh ? p.nb_post_world_hud_res.Get() : p.hudless,
                  have_pwh ? DXGI_FORMAT_R8G8B8A8_UNORM : typed_color);
        write_srv(base + kSplitSrv + 4, p.hudless, typed_color);
        write_srv(base + kSplitSrv + 5, have_wd ? p.nb_world_depth_res.Get() : nullptr, DXGI_FORMAT_R32_FLOAT);
        write_uav(base + kSplitUav + 0, W.color.Get(), typed_color);
        write_uav(base + kSplitUav + 1, W.cockpit.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        write_uav(base + kSplitUav + 2, W.world_hud.Get(), ui_fmt);
        write_uav(base + kSplitUav + 3, g_dev.exposure.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        write_uav(base + kSplitUav + 4, W.cockpit_dist.Get(), DXGI_FORMAT_R16_FLOAT);

        D3D12_RESOURCE_BARRIER b0[9] = {
            transition(p.nb_pre_hud_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kNpsr),
            transition(p.nb_world_hdr_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kNpsr),
            transition(p.nb_cockpit_mask_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kNpsr),
            transition(W.color.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            transition(W.cockpit.Get(), kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            transition(W.world_hud.Get(), kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            transition(W.cockpit_dist.Get(), kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        UINT b0_n = 7;
        if (have_pwh) b0[b0_n++] = transition(p.nb_post_world_hud_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kNpsr);
        if (have_wd) b0[b0_n++] = transition(p.nb_world_depth_res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kNpsr);
        L->ResourceBarrier(b0_n, b0);

        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);
        L->SetComputeRootSignature(g_dev.cs_rs.Get());

        // Pass 1: 1-workgroup orientation, exposure & canopy tint fit (writes u3 = g_dev.exposure 16x16).
        D3D12_RESOURCE_BARRIER uavb{};
        uavb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavb.UAV.pResource = g_dev.exposure.Get();
        L->ResourceBarrier(1, &uavb);

        const uint32_t world_is_sdr = p.nb_world_is_sdr ? 1u : 0u;
        struct { uint32_t w, h, world_sdr, p1, cp_w, cp_h, p2, p3; } ec{
            p.w, p.h, world_is_sdr, 0, p.nb_cockpit_mask_w, p.nb_cockpit_mask_h, 0, 0};
        L->SetPipelineState(g_dev.pso_exposure_fit.Get());
        L->SetComputeRoot32BitConstants(0, 8, &ec, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kSplitSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kSplitUav));
        L->Dispatch(1, 1, 1);

        L->ResourceBarrier(1, &uavb);

        // Pass 2: Full-screen 3-layer split with 5-SRV / 5-UAV table (reads t0..t4 + u3, writes u0..u2 + half-res u4=W.cockpit_dist).
        const no_bridge::Snapshot cp_snap = no_bridge::capture_snapshot();
        const float cp_near = (cp_snap.valid && cp_snap.cockpit_near > 1e-4f) ? cp_snap.cockpit_near : 0.01f;
        const float cp_far = (cp_snap.valid && cp_snap.cockpit_far > cp_near * 2.0f) ? cp_snap.cockpit_far : 60.0f;
        struct {
            uint32_t w, h;
            float hud_thr, depth_thr;
            uint32_t world_sdr, cp_w, cp_h;
            float cp_near, cp_far;
            uint32_t pad[3];
        } sc{p.w, p.h, 0.008f, 1e-5f, world_is_sdr, p.nb_cockpit_mask_w, p.nb_cockpit_mask_h, cp_near, cp_far, {0, 0, 0}};
        L->SetComputeRootSignature(g_dev.cs_rs_split.Get());
        L->SetPipelineState(g_dev.pso_split_layers.Get());
        L->SetComputeRoot32BitConstants(0, 12, &sc, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kSplitSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kSplitUav));
        L->Dispatch(gx, gy, 1);

        // Pass 3 (Fallback only): Skipped completely when kDepthConvert already converted nb_world_depth_res directly!
        if (need_clear_cp_depth) {
            barrier(L, W.depth.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const float near_o = std::max(p.near_o, 1e-4f);
            const float far_o = std::max(p.far_o, near_o * 2.0f);
            const float near_limit_d = (1.5f > near_o) ? (far_o / (far_o - near_o) * (1.0f - near_o / 1.5f)) : 0.0f;
            const bool use_wd = have_wd && p.cam_match && p.cam.depth_ok && !p.relative_depth;
            struct {
                uint32_t w, h;
                float depth_thr, near_limit_d;
                float lin_a, lin_b, near_o, far_o;
                uint32_t has_world_depth, cp_w, cp_h, wd_w, wd_h, p0, p1, p2;
            } dc{p.w, p.h, 1e-5f, near_limit_d, p.cam.lin_a, p.cam.lin_b, near_o, far_o,
                 use_wd ? 1u : 0u, p.nb_cockpit_mask_w, p.nb_cockpit_mask_h,
                 p.nb_world_depth_w, p.nb_world_depth_h, 0, 0, 0};
            L->SetComputeRootSignature(g_dev.cs_rs.Get());
            L->SetPipelineState(g_dev.pso_clear_cockpit_depth.Get());
            L->SetComputeRoot32BitConstants(0, 16, &dc, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kSplitSrv + 2));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kFillUav));
            L->Dispatch(gx, gy, 1);
            barrier(L, W.depth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
        }

        D3D12_RESOURCE_BARRIER a0[9] = {
            transition(p.nb_pre_hud_res.Get(), kNpsr, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(p.nb_world_hdr_res.Get(), kNpsr, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(p.nb_cockpit_mask_res.Get(), kNpsr, D3D12_RESOURCE_STATE_RENDER_TARGET),
            transition(W.color.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr),
            transition(W.cockpit.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv),
            transition(W.world_hud.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv),
            transition(W.cockpit_dist.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
        UINT a0_n = 7;
        if (have_pwh) a0[a0_n++] = transition(p.nb_post_world_hud_res.Get(), kNpsr, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (have_wd) a0[a0_n++] = transition(p.nb_world_depth_res.Get(), kNpsr, D3D12_RESOURCE_STATE_RENDER_TARGET);
        L->ResourceBarrier(a0_n, a0);

        s.held[8] = p.nb_cockpit_mask_res;
        s.held[9] = p.nb_pre_hud_res;
        s.held[10] = p.nb_world_hdr_res;
        if (have_pwh) s.held[11] = p.nb_post_world_hud_res;
        if (have_wd) s.held[12] = p.nb_world_depth_res;
        p.nb_four_layer = true;
    } else if (!(g_fg.on && record_compose(p, W.color.Get(), W.ui.Get(), kNpsr))) {
        if (g_fg.on) p.hud_used = false;
        record_copy(p.L, p.hud_used ? p.hudless : g_frame.bb_copy.Get(), kNpsr, W.color.Get());
    }
    if (p.direct_sl_hudless && p.sl_res && (p.sl_state & kNpsr) == 0)
        barrier(p.L, p.sl_res.Get(), kNpsr, p.sl_state);
    if (FAILED(p.L->Close())) {
        g_frame.depth_ok = g_frame.character_ok = false;
        s.stats_pending = false;
        s.probe_qpc = 0;
        std::snprintf(st.state, sizeof(st.state), "could not close the command list");
        return;
    }
    CamParams cam = make_cam(p, st);
    fg_camera(p, cam);

    const bool keep_picture = protect_unmasked_picture(p, cam);
    st.hud_guarded = keep_picture;
    if (keep_picture) {
        ++g_fg.unwarped;
    } else if (cam.grouped) {
        if (g_settings.hud_enable && !p.hud_used) ++g_fg.bare;
        if (!game_target(p, cam, cam.refresh)) {
            cam.refresh = {};
            ++g_fg.untimed;
        }
        st.movement_warped = cam.refresh.move;
    }

    if (flush_fn) flush_fn(flush_ctx);
    // The presenter's GPU work may still read the set (short; normally long finished).
    if (wait_value) {
        ComPtr<ID3D12Fence> pres_fence;
        {
            std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
            if (g_pres.ready.load()) pres_fence = g_pres.fence;
        }
        if (pres_fence && pres_fence->GetCompletedValue() < wait_value && FAILED(native_queue->Wait(pres_fence.Get(), wait_value))) {
            g_frame.depth_ok = g_frame.character_ok = false;
            s.stats_pending = false;
            s.probe_qpc = 0;
            std::snprintf(st.state, sizeof(st.state), "could not wait for the presenter");
            return;
        }
    }
    ID3D12CommandList* lists[] = {s.exec};
    native_queue->ExecuteCommandLists(1, lists);
    if (!signal_present(native_queue, st)) return;
    const uint64_t value = g_dev.fence_next;
    s.fence_value = value;
    {
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        W.ready = value;
        W.submitted_qpc = qpc_now();
        W.cam = cam;
        W.hud = p.hud_used;
        W.masked = p.masked;
        W.four_layer = p.nb_four_layer;
        W.frame = frame;
        W.seq = ++g_pub.seq;
        g_pub.latest = wi;
        if (frame < g_big_ui_until) {  // (still captured and measured: shown again once the large UI is gone)
            g_pub.wanted_until = 0;
            g_pub.discard_through = g_pub.seq;
            std::snprintf(g_pub.hide_reason, sizeof(g_pub.hide_reason), "a menu or another large UI covers %.0f%% of the screen",
                          g_last_coverage * 100.0f);
        } else {
            g_pub.wanted_until = qpc_now() + qpc_freq();  // hidden after a second without frames
            g_pub.hide_reason[0] = 0;
        }
    }
    if (g_pres_wake) SetEvent(g_pres_wake);

    st.record_ms = qpc_ms(qpc_now() - t0);
    st.warping = g_pres_shown.load();
    st.hud_source = p.hud_used ? p.hud_source : HudSource::none;
    if (g_fg.on && frame >= g_big_ui_until)
        g_fg.window.record(qpc_now(), g_fg.cadence, cam.refresh.grouped, p.hud_used, p.fg_depth_bridge);

    // How many of the game's frames get shown: 5 s after the overlay appears, then every minute.
    static int64_t next_report = 0;
    if (!g_pres_shown.load()) {
        next_report = 0;
    } else if (!next_report) {
        next_report = qpc_now() + 5 * qpc_freq();
    } else if (qpc_now() >= next_report) {
        const no_bridge::Status nb = no_bridge::status();
        logf(Log::info,
             "own presentation: game %.0f fps, %.0f pictures/s received, %.0f used, %.0f warps/s submitted, %.0f%% of them late; the "
             "presenter's GPU work starts %.1f ms after it is submitted (90%%: %.1f ms) and takes %.2f ms; %d frame(s) queued ahead; "
             "no_bridge: eng=%s hs=%d active=%d cockpit=%d fl=%d wsdr=%d achud=%d head=%d ml=%d hud=%s cov=%.1f%% hptr=0x%llx hok=%d hst=0x%X w=%.1f deg/s v=%.1f m/s age=%.1f ms extraps=%llu",
             g_game_fps, g_picture_fps, g_pres_new_fps.load(), g_pres_fps.load(), g_pres_late.load() * 100.0f, g_pres_gpu_wait.load(),
             g_pres_gpu_wait_hi.load(), g_pres_gpu_work.load(), g_pres_queued.load(),
             (g_settings.warp_engine == 0) ? "hlsl" : "lw", no_bridge::has_recent_render_event() ? 1 : 0,
             nb.active ? 1 : 0, nb.cockpit ? 1 : 0, p.nb_four_layer ? 1 : 0, p.nb_world_is_sdr ? 1 : 0, p.nb_post_world_hud_res ? 1 : 0,
             nb.head_moving ? 1 : 0, nb.mouse_look ? 1 : 0, hud_source_name(st.hud_source), g_last_coverage * 100.0f,
             static_cast<unsigned long long>(nb.hudless_ptr), nb.hudless_ready ? 1 : 0, nb.hudless_state,
             nb.omega_deg_s, nb.speed_m_s, nb.age_ms,
             static_cast<unsigned long long>(nb.extrapolations));
        next_report = qpc_now() + 5 * qpc_freq();
    }
    const char* hud = keep_picture ? "showing this picture unwarped while waiting for HUD data"
                      : p.hud_used ? hud_source_name(p.hud_source)
                      : p.hud_measured ? "not kept in place: the HUD-less picture covered too much of the screen"
                                       : "not kept in place: no HUD-less picture this frame";
    if (frame < g_big_ui_until)
        std::snprintf(st.state, sizeof(st.state), "paused: a menu or another large UI covers %.0f%% of the screen", g_last_coverage * 100.0f);
    else if (g_pres_shown.load())
        std::snprintf(st.state, sizeof(st.state), "submitting %.0f warped frames/s (game %.0f fps); HUD: %s", g_pres_fps.load(), g_game_fps,
                      hud);
    else
        std::snprintf(st.state, sizeof(st.state), "frames captured; the overlay is not shown yet (see the presenter line)");
}

// ----------------------------------------------------------------------------------------------------
// Presenter thread: warps the newest captured frame for every display refresh and shows it.
// ----------------------------------------------------------------------------------------------------

void release_presenter() {
    wait_pres_idle();
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    g_pres.ready = false;
    for (PSlot& s : g_pres.slots) {
        s.active = false;
        if (s.matrix && s.matrix_ptr) s.matrix->Unmap(0, nullptr);
        s.matrix_ptr = nullptr;
        s.matrix.Reset();
        s.list.Reset();
        s.allocator.Reset();
        s.exec = nullptr;
        for (auto& h : s.held) h.Reset();
        s.fence_value = 0;
        s.target = 0;
        s.timed = false;
    }
    g_pres.ts_heap.Reset();
    g_pres.ts_readback.Reset();
    g_pres.ts_freq = 0;
    g_pres.low_latency = false;
    g_pres.out.Reset();
    g_pres.seed_depth.Reset();
    g_pres.out_w = g_pres.out_h = 0;
    g_pres.cockpit_env.Reset();
    g_pres.cockpit_env_dist.Reset();
    g_pres.cockpit_env_ready = false;
    g_pres.cockpit_env_seq = 0;
    g_pres.cockpit_env_last_qpc = 0;
    g_pres.cockpit_env_warm_frames = 0;
    g_pres.pso.Reset();
    g_pres.pso_format = DXGI_FORMAT_UNKNOWN;
    g_pres.fence.Reset();
    if (g_pres.fence_event) CloseHandle(g_pres.fence_event);
    g_pres.fence_event = nullptr;
    g_pres.fence_next = 0;
    g_pres.queue.Reset();
    g_pres.next = 0;
}

// Global-realtime GPU queues need the "increase scheduling priority" privilege, which only a process run as
// administrator has (disabled until enabled).
bool enable_priority_privilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_INC_BASE_PRIORITY_NAME, &tp.Privileges[0].Luid) != FALSE;
    if (ok) ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr) != FALSE && GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}

// NvAPI_D3D12_NotifyOutOfBandCommandQueue: the presenter's queue renders and presents outside the game's frame
// cadence (as DLSS Frame Generation's does), so the driver's Reflex pacing does not count its work and presents
// as the game's.
const char* notify_out_of_band(ID3D12CommandQueue* queue) {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    auto query = nvapi ? reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    auto notify = query ? reinterpret_cast<int (*)(ID3D12CommandQueue*, int)>(query(0x03D6E8CBu)) : nullptr;
    if (!notify) return "not available";
    if (notify(queue, 3 /* OUT_OF_BAND_RENDER_PRESENT */) == 0) return "on (render and present)";
    if (notify(queue, 0 /* OUT_OF_BAND_RENDER */) == 0) return "on (render)";
    return "refused by the driver";
}

// NvAPI_D3D12_SetCreateCommandQueueLowLatencyHint (a reserved call, R530+): the next command queue created on the
// device gets the driver's low-latency scheduling, as DLSS Frame Generation's queues do.
bool low_latency_hint(ID3D12Device* device) {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    auto query = nvapi ? reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    auto hint = query ? reinterpret_cast<int (*)(ID3D12Device*)>(query(0x548C224Fu)) : nullptr;
    if (!hint) return false;
    __try {
        return hint(device) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The display's refresh period (QPC ticks): the compositor's when it agrees with `seen` (the shortest gap between
// the presenter's frames lately; the compositor's clock can be another monitor's), else `seen`.
int64_t refresh_period(int64_t seen) {
    using Fn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const Fn fn = [] {
        HMODULE m = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return m ? reinterpret_cast<Fn>(GetProcAddress(m, "DwmGetCompositionTimingInfo")) : nullptr;
    }();
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    const int64_t dwm = fn && SUCCEEDED(fn(nullptr, &ti)) && ti.qpcRefreshPeriod < uint64_t(qpc_freq() / 20) ? int64_t(ti.qpcRefreshPeriod) : 0;
    if (dwm > 0 && (seen <= 0 || (dwm * 10 > seen * 7 && dwm * 10 < seen * 13))) return dwm;
    return seen > 0 ? seen : qpc_freq() / 60;
}

bool init_presenter(char* why, size_t why_size) {
    if (g_pres.ready.load()) return true;
    HRESULT hr;
    const auto fail = [&](const char* what, HRESULT code) {
        std::snprintf(why, why_size, "%s failed (0x%08X)", what, unsigned(code));
        release_presenter();
        return false;
    };
    // A native queue: ReShade leaves it and the overlay's swap chain alone. As high a priority as Windows allows,
    // and (optionally) NVIDIA's low-latency queue hint, so that its short frames get through while the game keeps
    // the GPU busy.
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool want_hint = g_settings.present_low_latency_queue;
    bool hinted = false;
    const auto create = [&](D3D12_COMMAND_QUEUE_PRIORITY level) {
        qd.Priority = level;
        hinted = want_hint && low_latency_hint(g_dev.native);
        HRESULT r = g_dev.native->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_pres.queue));
        if (FAILED(r) && hinted) {  // (a driver that cannot make it: a queue without it)
            hinted = false;
            r = g_dev.native->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_pres.queue));
        }
        return r;
    };
    const char* priority = "global realtime";
    hr = enable_priority_privilege() ? create(D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME) : E_ACCESSDENIED;
    if (FAILED(hr)) {
        priority = "high (realtime needs the game run as administrator)";
        hr = create(D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
    }
    if (FAILED(hr)) {
        priority = "normal";
        if (FAILED(hr = create(D3D12_COMMAND_QUEUE_PRIORITY_NORMAL))) return fail("CreateCommandQueue", hr);
    }
    g_pres.low_latency = want_hint;
    g_pres.queue->SetName(L"Reflex2Warp presenter queue");
    {
        const char* oob = g_settings.out_of_band_queue ? notify_out_of_band(g_pres.queue.Get()) : "off";
        char text[256];
        std::snprintf(text, sizeof(text), "GPU priority %s; NVIDIA low-latency queue: %s; NVIDIA out-of-band queue: %s", priority,
                      !want_hint ? "off" : hinted ? "on" : "not available", oob);
        {
            std::lock_guard<std::mutex> lock(g_pres_status_mutex);
            std::snprintf(g_pres_queue, sizeof(g_pres_queue), "%s", text);
        }
        logf(Log::info, "presenter queue: %s", text);
    }
    if (FAILED(hr = g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pres.fence)))) return fail("CreateFence", hr);
    g_pres.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        // (Measurements only: without them the presenter works the same.)
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = kPSlots * 2;
        g_pres.ts_freq = 0;
        if (SUCCEEDED(g_dev.dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&g_pres.ts_heap))))
            g_pres.ts_readback = make_buffer(kPSlots * 2 * sizeof(uint64_t), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp presenter timestamps");
        if (!g_pres.ts_heap || !g_pres.ts_readback || FAILED(g_pres.queue->GetTimestampFrequency(&g_pres.ts_freq)) || !g_pres.ts_freq ||
            FAILED(g_pres.queue->GetClockCalibration(&g_pres.cal_gpu, &g_pres.cal_cpu))) {
            g_pres.ts_heap.Reset();
            g_pres.ts_readback.Reset();
            g_pres.ts_freq = 0;
        }
    }
    for (PSlot& s : g_pres.slots) {
        if (FAILED(hr = g_dev.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
            return fail("CreateCommandAllocator", hr);
        if (FAILED(hr = make_list(s.allocator.Get(), s.list, s.exec))) return fail("creating a command list", hr);
        s.exec->SetName(L"Reflex2Warp own presentation");
        s.matrix = make_buffer(512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                               L"Reflex2Warp presenter matrix buffer");
        if (!s.matrix) return fail("creating a buffer", E_OUTOFMEMORY);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = s.matrix->Map(0, &none, &p)) || !p) return fail("mapping the matrix buffer", hr);
        s.matrix_ptr = static_cast<float*>(p);
        write_matrix(s.matrix_ptr, CamParams{}, 0, 0);
        s.fence_value = 0;
    }
    {
        // Values of an earlier presenter's fence mean nothing to this one.
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        for (Set& s : g_frame.sets) s.last_read = 0;
    }
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    g_pres.ready = true;
    return true;
}

// Waits for `handle` (or `ms`) while keeping the thread's window messages moving.
void wait_pumping(Overlay& overlay, HANDLE handle, DWORD ms) {
    const int64_t end = qpc_now() + int64_t(double(ms) * double(qpc_freq()) / 1000.0);
    for (;;) {
        overlay.pump();
        const int64_t now = qpc_now();
        if (now >= end) return;
        const DWORD left = DWORD(qpc_ms(end - now)) + 1;
        const DWORD r = handle ? MsgWaitForMultipleObjectsEx(1, &handle, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                               : MsgWaitForMultipleObjectsEx(0, nullptr, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 && handle) return;
        if (r == WAIT_TIMEOUT || r == WAIT_FAILED) return;
    }
}

// Pace the start of work, before selecting the camera and picture. Keep a deadline
// across frames so that recording time is not charged on top of the frame period.
struct PresenterPacing {
    int cap = 0;
    int64_t next = 0;
    int64_t interval = 0;

    bool configure(int fps, int64_t display_period) {
        fps = std::max(0, fps);
        const bool changed = cap != fps;
        if (changed) next = 0;
        cap = fps;
        interval = cap ? std::max<int64_t>(1, (qpc_freq() + cap / 2) / cap) : display_period;
        return changed;
    }

    int64_t begin(int64_t now, UINT latency) {
        if (cap) {
            // A long GPU stall or pause must not produce a burst of catch-up frames.
            if (!next || now - next > interval / 2) next = now;
            next += interval;
        }
        return now + int64_t(latency - 1) * interval;
    }
};

void sleep_until(int64_t due, HANDLE timer) {
    for (;;) {
        const int64_t now = qpc_now();
        if (now >= due || g_pres_stop.load()) return;
        const double ms = qpc_ms(due - now);
        if (ms > 0.7 && timer) {
            LARGE_INTEGER d;
            d.QuadPart = -int64_t(std::min(ms - 0.4, 16.0) * 10000.0);
            if (SetWaitableTimer(timer, &d, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, 22);
                continue;
            }
        }
        if (ms > 2.0) {
            Sleep(1);
        } else {
            YieldProcessor();
        }
    }
}

// What the presenter shows this refresh.
struct Shown {
    ComPtr<ID3D12Resource> color, ui, mask, depth, flow, cockpit, world_hud, cockpit_dist;
    ComPtr<ID3D12Resource> prev_color, prev_depth, prev_cockpit;  // V8.4: bracketing older frame (t_prev <= play_qpc)
    CamParams cam;
    CamParams prev_cam;
    uint64_t ready_fence = 0;
    bool hud = false, masked = false, four_layer = false, has_prev = false;
};

// Measurements over a while, then their quantiles.
template <int N = 512>
struct Samples {
    float v[N];
    int n = 0;
    void add(double x) {
        if (n < N) v[n++] = float(x);
    }
    float at(double q) {  // (0..1)
        if (!n) return 0.0f;
        const int k = std::min(n - 1, int(q * n));
        std::nth_element(v, v + k, v + n);
        return v[k];
    }
};

void presenter_loop(Overlay& overlay, HANDLE timer) {
    uint64_t sequence = 0;
    char why[256] = "";
    char last_error[256] = "";
    int64_t retry_after = 0, fps_start = qpc_now();
    PresenterPacing pacing;
    uint64_t fps_count = 0, new_count = 0;
    DirectTurns turns;
    int64_t last_turn_log = 0;
    int64_t period = refresh_period(0);  // the display's refresh period (QPC ticks; measured every second)
    Samples<> waits, works;            // the GPU work of the presenter's frames (see Pres::ts_heap)
    // Manual submits can be faster or slower than the display. Only use synchronized
    // frames to refine the display estimate, and use the target period for manual gaps.
    g_refresh_hz = float(qpc_freq()) / float(period);
    int64_t shown_prev = 0, gap_min = 0;
    uint64_t gaps = 0, late = 0;
    const auto reset_rates = [&] {
        overlay.take_feedback();
        fps_start = qpc_now();
        fps_count = new_count = gaps = late = 0;
        shown_prev = gap_min = 0;
    };
    int current = -1;
    int prev_idx = -1;
    PictureWarp current_warp;
    int64_t first_shown = 0;
    GroupRefresh group_refresh;
    uint64_t current_gen = ~0ull;
    // Frame generation, for ReShade.log every 10 s: how many refreshes each picture stayed on screen (stays[n], 4: more),
    // the pictures never shown, and the time from a picture's camera to its first refresh.
    uint64_t stays[5] = {}, stay_now = 0, skipped = 0, shown_seq = 0;
    Samples<2560> delays;
    int64_t fg_stats_start = qpc_now();
    int64_t next_sync_due = 0;
    const auto hide_presenter = [&](const char* reason) {
        if (overlay.shown()) logf(Log::info, "own presentation hidden: %s", reason);
        overlay.show(false);
        g_pres_shown = false;
        if (current >= 0 || prev_idx >= 0) {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (current_gen == g_pub.generation) {
                if (current >= 0) g_pub.discard_through = std::max(g_pub.discard_through, g_frame.sets[current].seq);
                g_pub.reading = -1;
                g_pub.reading_prev = -1;
            }
            current = -1;
            prev_idx = -1;
        }
        first_shown = 0;
        g_cam_delay = g_show_delay = g_steady_delay = 0;
        turns = {};
        reset_rates();
        pacing.next = 0;
        next_sync_due = 0;
        g_lw.routes = {};
        stay_now = shown_seq = 0;
        // V9.1: Keep the scanned 360x180 cockpit sphere across brief pauses (mouse cursor, map, alt-tab)
        // and only wipe it when genuinely leaving the cockpit / switching aircraft or recreating the queue.
        const bool keep_env = reason && (std::strstr(reason, "cursor") != nullptr ||
                                         std::strstr(reason, "foreground") != nullptr);
        if (!keep_env) {
            g_pres.cockpit_env_ready = false;
            g_pres.cockpit_env_warm_frames = 0;
        }
        g_pres.cockpit_env_seq = 0;
    };
    const auto error = [&](const char* text, double retry_ms) {
        set_pres_status("not shown: %s", text);
        if (std::strcmp(text, last_error) != 0) {
            logf(Log::warning, "own presentation: %s", text);
            std::snprintf(last_error, sizeof(last_error), "%s", text);
        }
        retry_after = qpc_now() + int64_t(retry_ms * double(qpc_freq()) / 1000.0);
        hide_presenter(text);
    };
    const auto fallback = [&](const char* reason) {
        hide_presenter(reason);
        logf(Log::warning, "own presentation: %s; RTSS compatibility: using the game's frames until the mode or device changes", reason);
        g_rtss_fallback = true;
    };

    while (!g_pres_stop.load()) {
        ++sequence;
        overlay.pump();
        if (qpc_ms(qpc_now() - fps_start) >= 1000.0) {
            const double ms = qpc_ms(qpc_now() - fps_start);
            const auto feedback = overlay.take_feedback();
            if (overlay.shown()) {
                g_composed_fps = feedback.available ? float(feedback.used * 1000.0 / ms) : -1.0f;
                g_skipped_fps = float(feedback.skipped * 1000.0 / ms);
            }
            if (turns.count) {
                if (ms_since(last_turn_log) >= 3000.0) {
                    if (turns.relative_pictures)
                        logf(Log::info, "DLSS background: %d pictures, %d motion grids, %d consistent estimates",
                             turns.relative_pictures, turns.sampled_pictures, turns.estimated_pictures);
                    logf(Log::info, "own presentation turns: %d of %d extra submissions changed >= 0.25 px, peak %.3f deg (~%.2f px), %d/%d missing views",
                         turns.changed, turns.extra, turns.peak, turns.peak_px, turns.missing, turns.count);
                    if (turns.moved || turns.peak_move > 0.0001f)
                        logf(Log::info, "UE4 travel: %d of %d repeats advanced, peak %.3f%% of orbit radius",
                             turns.moved, turns.extra, 100.0f * turns.peak_move);
                    if (feedback.available)
                        logf(Log::info, "Windows composition: %.1f distinct presents/s, %.1f skipped/s",
                             g_composed_fps.load(), g_skipped_fps.load());
                    last_turn_log = qpc_now();
                }
                turns.publish_turns(true);
            }
            // Opening ReShade can hide this window. Keep the last full, active
            // sample readable in Status, excluding time spent in a menu.
            if (overlay.shown()) {
                g_pres_fps = float(double(fps_count) * 1000.0 / ms);
                g_pres_new_fps = float(double(new_count) * 1000.0 / ms);
                g_pres_late = gaps ? float(double(late) / double(gaps)) : 0.0f;
            }
            period = refresh_period(pacing.cap ? 0 : gap_min);
            reset_rates();
            g_refresh_hz = float(qpc_freq()) / float(period);
            g_pres_gpu_wait = waits.at(0.5);
            g_pres_gpu_wait_hi = waits.at(0.9);
            g_pres_gpu_work = works.at(0.5);
            waits.n = works.n = 0;
            // The GPU's clock against QPC drifts a little: calibrated again every second.
            if (g_pres.ready.load() && g_pres.ts_freq) g_pres.queue->GetClockCalibration(&g_pres.cal_gpu, &g_pres.cal_cpu);
        }
        if (qpc_ms(qpc_now() - fg_stats_start) >= 10000.0) {
            const uint64_t pictures = stays[1] + stays[2] + stays[3] + stays[4];
            if (pictures && delays.n)
                logf(Log::info,
                     "own presentation with frame generation: pictures used for 1/2/3/4+ submissions = %llu/%llu/%llu/%llu, skipped "
                     "%llu; from a picture's camera to its first target %.1f ms (10%%: %.1f, 90%%: %.1f)",
                     (unsigned long long)stays[1], (unsigned long long)stays[2], (unsigned long long)stays[3],
                     (unsigned long long)stays[4], (unsigned long long)skipped, delays.at(0.5), delays.at(0.1), delays.at(0.9));
            std::fill_n(stays, 5, 0ull);
            skipped = 0;
            delays.n = 0;
            fg_stats_start = qpc_now();
        }

        // What the game's present thread published.
        HWND hwnd;
        uint32_t w, h;
        int fps_cap;
        DXGI_FORMAT format;
        DXGI_COLOR_SPACE_TYPE space;
        bool wanted, have_set;
        char hide[192];
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            hwnd = g_pub.hwnd;
            w = g_pub.w;
            h = g_pub.h;
            fps_cap = g_pub.fps_cap;
            format = g_pub.format;
            space = g_pub.space;
            wanted = g_pub.wanted_until && qpc_now() < g_pub.wanted_until;
            have_set = (g_pub.generation == current_gen && current >= 0) || g_pub.latest >= 0;
            std::memcpy(hide, g_pub.hide_reason, sizeof(hide));
        }
        // Quicker than the game's next frame: menus, other windows.
        const bool testing = g_settings.test_yaw != 0.0f;
        if (wanted && !testing && !is_foreground()) {
            wanted = false;
            std::snprintf(hide, sizeof(hide), "the game is not the foreground window");
        } else if (wanted && !testing && g_settings.skip_when_cursor && cursor_visible()) {
            wanted = false;
            std::snprintf(hide, sizeof(hide), "mouse cursor visible");
        } else if (wanted && !testing && g_settings.no_bridge_enable) {
            const auto nb = no_bridge::status();
            if (!nb.connected || !nb.active || !nb.cockpit || !nb.allow_overlay) {
                wanted = false;
                std::snprintf(hide, sizeof(hide), "not in aircraft cockpit (mode=%d)", nb.camera_mode);
            }
        }
        if (g_dev.removed.load()) break;
        if (!wanted || !have_set || !g_dev.ready.load()) {
            const char* reason = !wanted ? (hide[0] ? hide : "no game frames") : "waiting for the first captured frame";
            hide_presenter(reason);
            set_pres_status("hidden: %s%s", reason, overlay.composed() ? " (RTSS: Windows composition)" : "");
            wait_pumping(overlay, g_pres_wake, 8);
            continue;
        }
        if (qpc_now() < retry_after) {
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }
        if (g_pres.ready.load() && g_pres.low_latency != g_settings.present_low_latency_queue) {
            hide_presenter("presenter queue changed");
            wait_pres_idle();
            overlay.destroy();  // it holds a non-owning reference to the old queue
            release_presenter();
            continue;
        }
        if (!init_presenter(why, sizeof(why))) {
            error(why, 3000.0);
            continue;
        }
        Overlay::Config cfg;
        cfg.game = hwnd;
        cfg.queue = g_pres.queue.Get();  // (the factory: the system's, see Overlay)
        cfg.width = w;
        cfg.height = h;
        cfg.format = format;
        cfg.color_space = space;
        cfg.latency = UINT(std::clamp(g_settings.present_queued_frames, 1, 3));
        cfg.composition = overlay.composed() || Overlay::rtss_loaded();
        g_pres_queued = int(cfg.latency);
        if (!overlay.matches(cfg) && !wait_pres_idle()) continue;
        if (!overlay.ensure(cfg, why, sizeof(why))) {
            if (cfg.composition && IsWindow(hwnd)) {
                fallback(why);
                break;
            }
            error(why, 3000.0);
            continue;
        }
        last_error[0] = 0;
        if (!overlay.track()) {
            hide_presenter("the game window is minimised");
            set_pres_status("hidden: the game window is minimised");
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }

        if (pacing.configure(fps_cap, period)) {
            turns = {};
            reset_rates();
            next_sync_due = 0;
            logf(Log::info, "own presentation: manual cap %d fps (0 = refresh), compositor %.2f Hz", pacing.cap, g_refresh_hz.load());
        }
        const bool sync = pacing.cap == 0;
        // When a manual cap cleanly divides the DWM compositor refresh rate (e.g., 120 fps on a 240 Hz panel -> div=2),
        // phase-lock directly to every div-th DCompositionWaitForCompositorClock tick instead of a free-running
        // wall-clock sleep_until, which drifts against DWM scanout and causes 12.5ms <-> 4.17ms sawtooth judder.
        int dcomp_div = 0;
        if (!sync && !overlay.composed() && pacing.cap > 0) {
            const double hz = g_refresh_hz.load();
            if (hz > double(pacing.cap) * 1.5) {
                const int cand = int(std::lround(hz / double(pacing.cap)));
                if (cand >= 2 && cand <= 4 && std::fabs(hz / double(cand) - double(pacing.cap)) <= 2.5) {
                    dcomp_div = cand;
                }
            }
        }
        if (!sync && !dcomp_div && pacing.next) sleep_until(pacing.next, timer);
        if (g_pres_stop.load()) break;
        // A nonzero cap supplies its own clock. Do not impose a second, refresh-
        // based wait on top of it. Buffer ownership and GPU fences still apply.
        if (overlay.composed()) {
            const HRESULT r = overlay.wait_composition(sync);
            if (r == DXGI_STATUS_OCCLUDED) {
                hide_presenter("the display is not available");
                wait_pumping(overlay, g_pres_wake, 50);
                continue;
            }
            if (FAILED(r)) {
                std::snprintf(why, sizeof(why), "Windows composition wait failed (0x%08X)", unsigned(r));
                fallback(why);
                break;
            }
            if (g_pres_stop.load()) break;
        } else if (dcomp_div >= 2) {
            // V5.7: Hardware DXGI SyncInterval=dcomp_div (e.g. Present(2, 0) for 120 Hz on 240 Hz).
            // DWM holds every frame for exactly dcomp_div vblanks and paces overlay.waitable() in hardware,
            // eliminating the 12.5ms + 4.17ms software DComp phase-slip sawtooth completely.
            wait_pumping(overlay, overlay.waitable(), 100);
        } else if (sync) {
            // DirectComposition FLIP_DISCARD waitables can re-signal immediately over an
            // actively presenting game (VRR/V-Sync off), causing a 200-500 Hz spin-loop.
            // Gate on the DWM compositor clock AND enforce a hard minimum 1x refresh period.
            overlay.wait_compositor_clock(50);
            wait_pumping(overlay, overlay.waitable(), 100);
            const int64_t now_sync = qpc_now();
            if (next_sync_due && now_sync < next_sync_due) {
                sleep_until(next_sync_due, timer);
            }
            const int64_t after_wait = qpc_now();
            if (!next_sync_due || after_wait - next_sync_due > period / 2)
                next_sync_due = after_wait;
            next_sync_due += period;
        }
        const int64_t due = pacing.begin(qpc_now(), cfg.latency);

        // The newest captured frame the GPU has finished. (Without a frame cap the game runs ahead of the GPU: the
        // set it published last is usually still being rendered, the ones before it finish first.) With frame
        // generation, every picture in turn instead, at most one refresh behind (fg::next_picture): DLSS paces its
        // pictures, and the newest alone would leave one out whenever two finish within one refresh.
        const bool in_order = ms_since(hooks::g_info.fg_qpc.load()) < 1000.0;
        int64_t est_play_qpc = 0;
        if (g_settings.no_bridge_enable) {
            std::lock_guard<std::mutex> lock(g_nb_v7_mutex);
            est_play_qpc = g_nb_v7_ctrl.estimate_play_qpc(due, qpc_freq());
        }
        Shown shown;
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (g_pub.generation != current_gen) {
                g_lw.routes = {};
                current = -1;
                prev_idx = -1;
                current_gen = g_pub.generation;
                stay_now = shown_seq = 0;
                g_pres.cockpit_env_ready = false;
                g_pres.cockpit_env_seq = 0;
                g_pres.cockpit_env_warm_frames = 0;
            }
            const uint64_t done = g_dev.fence->GetCompletedValue();
            if (done == UINT64_MAX) break;
            uint64_t seqs[kSets];
            bool finished[kSets];
            for (int i = 0; i < kSets; ++i) {
                seqs[i] = g_frame.sets[i].seq;
                // V6.4: Strictly use GPU-completed sets so presenter scanout jitter is decoupled from Unity GPU load.
                finished[i] = done >= g_frame.sets[i].ready;
            }
            if (current >= 0 && seqs[current] <= g_pub.discard_through) current = -1;
            const int pick = fg::next_picture(seqs, finished, kSets, current >= 0 ? seqs[current] : g_pub.discard_through, in_order);
            if (pick >= 0) {
                const Set& s = g_frame.sets[pick];
                if (stay_now) {
                    ++stays[std::min<uint64_t>(stay_now, 4)];
                    if (shown_seq && s.seq > shown_seq + 1) skipped += s.seq - shown_seq - 1;
                }
                stay_now = 0;
                shown_seq = s.seq;
                current = pick;
                current_warp = {};
                first_shown = due;
                group_refresh = {};
                if (s.has_flow) shown.flow = s.flow_readback;
                note_shown(s.cam, due);
                if (in_order && s.cam.base.ok) delays.add(qpc_ms(due - s.cam.base.t));
            }
            // V8.3: Select best bracketing older set (newest completed set with render_qpc <= est_play_qpc,
            // falling back to oldest valid set < current) so leaving-edge pixels of Frame N are 100% covered.
            prev_idx = -1;
            if (current >= 0 && g_frame.sets[current].four_layer && g_frame.sets[current].cam.no_snap.valid &&
                g_frame.sets[current].cam.no_snap.cockpit && g_frame.w == w && g_frame.h == h) {
                const auto& cs = g_frame.sets[current].cam.no_snap;
                const int64_t max_span = qpc_freq() / 4;  // <= 250 ms
                int best_le = -1;
                int64_t best_le_qpc = 0;
                int best_old = -1;
                int64_t best_old_qpc = INT64_MAX;
                for (int i = 0; i < kSets; ++i) {
                    if (i == current || !finished[i] || seqs[i] <= g_pub.discard_through) continue;
                    const Set& cand = g_frame.sets[i];
                    if (!cand.four_layer || !cand.color || !cand.depth || !cand.cockpit || !cand.cam.no_snap.valid || !cand.cam.no_snap.cockpit) continue;
                    const auto& ps_snap = cand.cam.no_snap;
                    if (ps_snap.origin_epoch != cs.origin_epoch) continue;
                    if (ps_snap.render_qpc <= 0 || ps_snap.render_qpc >= cs.render_qpc) continue;
                    if (cs.render_qpc - ps_snap.render_qpc > max_span) continue;
                    if (no_bridge::quat_angle_rad(ps_snap.cam_rot, cs.cam_rot) > 0.75f) continue;  // < 43 deg (keeps two-frame occlusion fill active on fast whips)
                    if (est_play_qpc > 0 && ps_snap.render_qpc <= est_play_qpc) {
                        if (best_le < 0 || ps_snap.render_qpc > best_le_qpc) {
                            best_le = i;
                            best_le_qpc = ps_snap.render_qpc;
                        }
                    }
                    if (best_old < 0 || ps_snap.render_qpc < best_old_qpc) {
                        best_old = i;
                        best_old_qpc = ps_snap.render_qpc;
                    }
                }
                prev_idx = (best_le >= 0) ? best_le : best_old;
            }
            g_pub.reading = current;  // the capture side leaves it alone
            g_pub.reading_prev = prev_idx;
            if (current >= 0 && g_frame.sets[current].color && g_frame.w == w && g_frame.h == h) {
                const Set& s = g_frame.sets[current];
                shown.color = s.color;
                shown.ui = s.ui;
                shown.mask = s.mask;
                shown.depth = s.depth;
                shown.cockpit = s.cockpit;
                shown.world_hud = s.world_hud;
                shown.cockpit_dist = s.cockpit_dist;
                shown.cam = s.cam;
                shown.cam.first_shown = first_shown;
                shown.ready_fence = 0;
                shown.hud = s.hud;
                shown.masked = s.masked;
                shown.four_layer = s.four_layer;
                if (prev_idx >= 0 && g_frame.sets[prev_idx].color && g_frame.sets[prev_idx].depth && g_frame.sets[prev_idx].cockpit) {
                    const Set& sp = g_frame.sets[prev_idx];
                    shown.prev_color = sp.color;
                    shown.prev_depth = sp.depth;
                    shown.prev_cockpit = sp.cockpit;
                    shown.prev_cam = sp.cam;
                    shown.has_prev = true;
                }
            }
        }
        if (!shown.color || !shown.depth) continue;
        if (shown.flow) {
            group_refresh.end = read_background(shown.flow.Get(), shown.cam);
            group_refresh.sampled = true;
        }

        // A presenter slot the GPU has finished with.
        const int pi = g_pres.next;
        PSlot& ps = g_pres.slots[pi];
        if (!wait_fence(g_pres.fence.Get(), g_pres.fence_event, ps.fence_value, 100)) {
            if (g_pres.fence->GetCompletedValue() == UINT64_MAX) break;
            set_pres_status("waiting for the GPU");
            continue;
        }
        g_pres.next = (pi + 1) % kPSlots;
        {
            std::lock_guard<std::mutex> lock(ps.cam_mutex);
            ps.active = false;
        }
        // The slot's last frame: when the GPU started its work, and for how long it ran.
        if (ps.timed && g_pres.ts_readback && g_pres.ts_freq) {
            void* data = nullptr;
            const D3D12_RANGE range{SIZE_T(pi) * 16, SIZE_T(pi) * 16 + 16};
            if (SUCCEEDED(g_pres.ts_readback->Map(0, &range, &data)) && data) {
                uint64_t t[2];
                std::memcpy(t, static_cast<const uint8_t*>(data) + SIZE_T(pi) * 16, sizeof(t));
                const D3D12_RANGE none{0, 0};
                g_pres.ts_readback->Unmap(0, &none);
                if (t[0] && t[1] >= t[0]) {
                    const double to_qpc = double(qpc_freq()) / double(g_pres.ts_freq);
                    const double start = double(g_pres.cal_cpu) + (double(t[0]) - double(g_pres.cal_gpu)) * to_qpc;
                    waits.add(std::max(0.0, qpc_ms(int64_t(start) - ps.submitted)));
                    works.add(double(t[1] - t[0]) * 1000.0 / double(g_pres.ts_freq));
                }
            }
        }
        ps.timed = false;
        for (auto& r : ps.held) r.Reset();
        if (FAILED(ps.allocator->Reset()) || FAILED(ps.list->Reset(ps.allocator.Get(), nullptr))) {
            error("could not reset the command list", 1000.0);
            continue;
        }
        ID3D12GraphicsCommandList* L = ps.list.Get();
        if (g_pres.ts_heap) L->EndQuery(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2));
        const bool use_custom_warp = (g_settings.warp_engine == 0) && g_dev.pso_layer1_warp && g_dev.cs_rs_warp;
        if (!use_custom_warp && !ensure_latewarp(L, w, h, &wait_pres_idle)) {
            L->Close();
            char text[300];
            std::snprintf(text, sizeof(text), "Frame Warp is not available: %s", g_lw.status);
            error(text, 1000.0);
            continue;
        }
        if (!g_pres.out || g_pres.out_w != w || g_pres.out_h != h) {
            if (!wait_pres_idle()) {
                L->Close();
                continue;
            }
            g_pres.out = make_texture(w, h, kWarpFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      L"Reflex2Warp presenter output");
            g_pres.seed_depth = make_texture((w + 1) / 2, (h + 1) / 2, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Reflex2Warp presenter seed depth");
            g_pres.out_w = (g_pres.out && g_pres.seed_depth) ? w : 0;
            g_pres.out_h = (g_pres.out && g_pres.seed_depth) ? h : 0;
        }
        constexpr uint32_t kEnvW = 2048, kEnvH = 1024;
        if (!g_pres.cockpit_env || !g_pres.cockpit_env_dist) {
            g_pres.cockpit_env = make_texture(kEnvW, kEnvH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                              L"Reflex2Warp V9 cockpit env sphere");
            g_pres.cockpit_env_dist = make_texture(kEnvW, kEnvH, DXGI_FORMAT_R16_FLOAT,
                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                   L"Reflex2Warp V9.3 cockpit env dist");
            g_pres.cockpit_env_ready = false;
            g_pres.cockpit_env_seq = 0;
            g_pres.cockpit_env_last_qpc = 0;
            g_pres.cockpit_env_warm_frames = 0;
        }
        if (g_pres.pso_format != overlay.format() || !g_pres.pso) {
            g_pres.pso = make_blit_pso(overlay.format());
            g_pres.pso_format = g_pres.pso ? overlay.format() : DXGI_FORMAT_UNKNOWN;
        }
        ID3D12Resource* back = overlay.current_back_buffer();
        if (!g_pres.out || !g_pres.pso || !back) {
            L->Close();
            error("could not create the presenter's textures", 3000.0);
            continue;
        }

        // V8: In 4-layer mode, Layer 1 (shown.color) is 100% unoccluded outside world (no cockpit in it!),
        // so Latewarp runs with ZERO cockpit mask (zero canopy-bar shimmer!), while Layer 2 (cockpit) and
        // Layer 3 (world HUD) composite cleanly in blit_ps via analytical 3-DoF homographies!
        const bool use_four_layer = shown.four_layer && shown.cockpit && shown.world_hud;
        const bool use_prev_fill = use_four_layer && shown.has_prev && shown.prev_color && shown.prev_depth && shown.prev_cockpit;
        const bool use_curr_color = use_four_layer && shown.color != nullptr;
        const bool update_cockpit_env = use_four_layer && g_pres.cockpit_env && g_pres.cockpit_env_dist && g_dev.pso_cockpit_env &&
            shown.cam.no_snap.valid && shown.cam.no_snap.cockpit && shown.cam.no_snap.has_ring_pose &&
            shown.cam.vfov > 0.05f && shown.cam.vfov < 3.05f && shown.cam.aspect > 0.1f &&
            shown_seq != g_pres.cockpit_env_seq;
        const bool use_cockpit_env = use_four_layer && g_pres.cockpit_env && g_pres.cockpit_env_dist && (g_pres.cockpit_env_ready || update_cockpit_env);
        const bool apply_mask = !use_four_layer && shown.masked &&
            (!shown.cam.cockpit_mask ||
             (!shown.cam.no_snap.mouse_look && !shown.cam.no_snap.trackir && !shown.cam.no_snap.head_moving));
        const UINT base = kPresBase + UINT(pi) * kPSlotDescriptors;
        const DXGI_FORMAT ui_fmt = ui_layer_format(format);
        write_srv(base + 0, g_pres.out.Get(), kWarpFormat);
        write_srv(base + 1, shown.hud ? shown.ui.Get() : nullptr, shown.hud ? ui_fmt : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 2, apply_mask ? shown.mask.Get() : nullptr, apply_mask ? kMaskFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 5, use_four_layer ? shown.cockpit.Get() : nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 6, use_four_layer ? shown.world_hud.Get() : nullptr, use_four_layer ? ui_fmt : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 7, use_prev_fill ? shown.prev_color.Get() : nullptr, use_prev_fill ? typed_format(format) : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 8, use_prev_fill ? shown.prev_depth.Get() : nullptr, kWarpDepthFormat);
        write_srv(base + 9, use_prev_fill ? shown.prev_cockpit.Get() : nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 10, use_curr_color ? shown.color.Get() : nullptr, use_curr_color ? typed_format(format) : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 11, use_cockpit_env ? g_pres.cockpit_env.Get() : nullptr, use_cockpit_env ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 12, use_cockpit_env ? g_pres.cockpit_env_dist.Get() : nullptr, DXGI_FORMAT_R16_FLOAT);
        if (update_cockpit_env) {
            write_srv(base + 14, shown.cockpit.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 15, shown.cockpit_dist.Get(), DXGI_FORMAT_R16_FLOAT);
            write_uav(base + 18, g_pres.cockpit_env.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            write_uav(base + 19, g_pres.cockpit_env_dist.Get(), DXGI_FORMAT_R16_FLOAT);
        }

        WarpInputs in;
        in.out = g_pres.out.Get();
        in.hudless = shown.color.Get();
        in.ui = shown.hud && !shown.cam.blend_ui ? shown.ui.Get() : nullptr;
        in.depth = shown.depth.Get();
        in.mask = apply_mask ? shown.mask.Get() : nullptr;
        in.seed_depth = g_pres.seed_depth.Get();
        in.matrix = ps.matrix.Get();
        in.w = w;
        in.h = h;
        const int64_t aim_now = qpc_now();
        // Below 100% a picture without camera matrices, and a direct DLSS camera at 0%, are tied to the picture even
        // when the GPU runs late. With FG the last mouse sample is taken just before submission.
        const bool nb_v7_fixed = g_settings.no_bridge_enable && shown.cam.no_snap.valid &&
            shown.cam.no_snap.cockpit && shown.cam.no_snap.has_ring_pose &&
            (!shown.cam.grouped || g_settings.no_bridge_with_fg);
        const bool fixed_refresh = !shown.cam.grouped &&
            ((shown.cam.relative_depth && g_settings.latency_reduction < 1.0f) ||
             (shown.cam.direct && g_settings.follow_game_camera && g_settings.latency_reduction == 0.0f));
        View fixed_view;
        if (fixed_refresh) fixed_view = presenter_view(due, shown.cam, &group_refresh);
        View nb_sampled_view;
        bool have_nb_sampled = false;
        const CamParams* prev_cam_ptr = use_prev_fill ? &shown.prev_cam : nullptr;
        if (!use_custom_warp) {
            in.route = select_route(shown.cam, h, sequence, aim_now, fixed_refresh || nb_v7_fixed || (!shown.cam.grouped && presenter_aim_stable(due, aim_now)),
                                    [&] {
                                        if (fixed_refresh) return fixed_view;
                                        nb_sampled_view = presenter_view(std::max(aim_now, due), shown.cam);
                                        have_nb_sampled = true;
                                        return nb_sampled_view;
                                    },
                                    prev_cam_ptr, use_curr_color, use_cockpit_env);
        } else {
            in.route = WarpRoute::off;
        }
        const bool warp_ok = use_custom_warp
            ? evaluate_custom_warp(L, in, base + 22, base + 27, shown.cam.near_o, shown.cam.far_o, shown.cam.depth)
            : evaluate_latewarp(L, in);
        if (!warp_ok) {
            L->Close();
            if (in.route == WarpRoute::clean && g_lw.fixed_failed) continue;
            char text[300];
            std::snprintf(text, sizeof(text), "Frame Warp failed: %s", g_lw.status);
            error(text, 1000.0);
            continue;
        }

        // The warped picture into the overlay's back buffer.
        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);  // NGX replaced them
        // V9 / v0.9.7: Update the presenter-owned 360x180 cockpit sphere once per new Unity frame,
        // skipping redundant dispatches during steady forward flight (still refreshing at >= 5 Hz for live sun/MFDs)
        // and restricting non-reset dispatches to Frame N's spherical camera frustum bounding box (~80% fewer threads).
        if (update_cockpit_env) {
            const int64_t env_now = qpc_now();
            const uint32_t reset_env = (!g_pres.cockpit_env_ready ||
                (g_pres.cockpit_env_last_qpc > 0 && ms_since(g_pres.cockpit_env_last_qpc) > 60000.0)) ? 1u : 0u;
            if (reset_env) g_pres.cockpit_env_warm_frames = 0;

            float inv_ac[4], q_head_n[4], inv_head_n[4];
            no_bridge::quat_inv(shown.cam.no_snap.aircraft_rot, inv_ac);
            no_bridge::quat_mul(inv_ac, shown.cam.no_snap.cam_rot, q_head_n);
            no_bridge::quat_normalize(q_head_n);

            float head_pos[3] = {0.0f, 0.0f, 0.0f};
            if (shown.cam.no_snap.has_head_local) {
                head_pos[0] = shown.cam.no_snap.head_local_pos[0];
                head_pos[1] = shown.cam.no_snap.head_local_pos[1];
                head_pos[2] = shown.cam.no_snap.head_local_pos[2];
            }
            const float dpos_x = head_pos[0] - g_pres.cockpit_env_last_pos[0];
            const float dpos_y = head_pos[1] - g_pres.cockpit_env_last_pos[1];
            const float dpos_z = head_pos[2] - g_pres.cockpit_env_last_pos[2];
            const float dpos2 = dpos_x * dpos_x + dpos_y * dpos_y + dpos_z * dpos_z;
            const float dhead_rad = reset_env ? 1.0f : no_bridge::quat_angle_rad(q_head_n, g_pres.cockpit_env_last_q);
            const bool skip_steady_env = !reset_env && g_pres.cockpit_env_warm_frames >= 4 &&
                dhead_rad < 0.0035f && dpos2 < 2.25e-6f &&
                g_pres.cockpit_env_last_qpc > 0 && ms_since(g_pres.cockpit_env_last_qpc) < 200.0;

            if (skip_steady_env) {
                g_pres.cockpit_env_seq = shown_seq;
            } else {
                no_bridge::quat_inv(q_head_n, inv_head_n);
                const float tan_hy = std::tan(0.5f * shown.cam.vfov);
                const float tan_hx = tan_hy * shown.cam.aspect;
                const float ex[3] = {1.0f, 0.0f, 0.0f};
                const float ey[3] = {0.0f, 1.0f, 0.0f};
                const float ez[3] = {0.0f, 0.0f, 1.0f};
                const uint32_t dist_w = shown.cockpit_dist ? (w + 1) / 2 : 0u;
                const uint32_t dist_h = shown.cockpit_dist ? (h + 1) / 2 : 0u;

                uint32_t off_x = 0u, off_y = 0u, disp_w = kEnvW, disp_h = kEnvH;
                if (!reset_env) {
                    constexpr float kPiF = 3.14159265359f;
                    float fwd_ac[3];
                    no_bridge::quat_rotate_vec(q_head_n, ez, fwd_ac);
                    const float pos_mag = std::sqrt(head_pos[0] * head_pos[0] + head_pos[1] * head_pos[1] + head_pos[2] * head_pos[2]);
                    const float parallax_pad = shown.cam.no_snap.has_head_local ? std::asin(std::min(0.95f, pos_mag / 0.25f)) : 0.0f;
                    const float half_cone = std::atan(std::hypot(tan_hx, tan_hy)) + parallax_pad + 0.08f;
                    if (half_cone < 1.48f) {
                        const float el_c = std::asin(std::clamp(fwd_ac[1], -1.0f, 1.0f));
                        const float el_hi = std::min(0.5f * kPiF, el_c + half_cone);
                        const float el_lo = std::max(-0.5f * kPiF, el_c - half_cone);
                        const int y0 = std::clamp(int(std::floor((0.5f - el_hi / kPiF) * float(kEnvH))) - 2, 0, int(kEnvH) - 1);
                        const int y1 = std::clamp(int(std::ceil((0.5f - el_lo / kPiF) * float(kEnvH))) + 2, 1, int(kEnvH));
                        off_y = uint32_t(y0) & ~15u;
                        disp_h = std::min(kEnvH - off_y, uint32_t(std::max(16, y1 - int(off_y))));

                        const float max_abs_el = std::max(std::fabs(el_lo), std::fabs(el_hi));
                        if (max_abs_el < 0.5f * kPiF - 0.05f) {
                            const float sin_az = std::sin(half_cone) / std::max(0.05f, std::cos(max_abs_el));
                            if (sin_az < 0.985f) {
                                const float az_half = std::asin(sin_az) + 0.06f;
                                if (az_half < kPiF - 0.08f) {
                                    const float az_c = std::atan2(fwd_ac[0], fwd_ac[2]);
                                    float u0 = (az_c - az_half) / (2.0f * kPiF) + 0.5f;
                                    u0 -= std::floor(u0);
                                    const int x0 = int(std::floor(u0 * float(kEnvW))) - 2;
                                    const int span_x = int(std::ceil((2.0f * az_half / (2.0f * kPiF)) * float(kEnvW))) + 6;
                                    if (span_x > 0 && span_x + 16 < int(kEnvW)) {
                                        const int x0_wrap = ((x0 % int(kEnvW)) + int(kEnvW)) % int(kEnvW);
                                        off_x = uint32_t(x0_wrap);
                                        disp_w = std::min(kEnvW, uint32_t(span_x + 16));
                                    }
                                }
                            }
                        }
                    }
                }

                struct EnvConst {
                    uint32_t env_w, env_h, src_w, src_h;
                    float tan_hx, tan_hy;
                    uint32_t reset_env, offset_x;
                    float col_x[4];
                    float col_y[4];
                    float col_z[4];
                    float head_offset[4];
                    uint32_t dist_w, dist_h, offset_y, pad2;
                } ec{kEnvW, kEnvH, w, h, tan_hx, tan_hy, reset_env, off_x, {}, {}, {}, {}, dist_w, dist_h, off_y, 0u};
                no_bridge::quat_rotate_vec(inv_head_n, ex, ec.col_x);
                no_bridge::quat_rotate_vec(inv_head_n, ey, ec.col_y);
                no_bridge::quat_rotate_vec(inv_head_n, ez, ec.col_z);
                if (shown.cam.no_snap.has_head_local) {
                    ec.head_offset[0] = head_pos[0];
                    ec.head_offset[1] = head_pos[1];
                    ec.head_offset[2] = head_pos[2];
                    ec.head_offset[3] = 1.0f;
                }
                D3D12_RESOURCE_BARRIER eb0[2] = {
                    transition(g_pres.cockpit_env.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    transition(g_pres.cockpit_env_dist.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
                L->ResourceBarrier(2, eb0);
                L->SetComputeRootSignature(g_dev.cs_rs.Get());
                L->SetPipelineState(g_dev.pso_cockpit_env.Get());
                L->SetComputeRoot32BitConstants(0, 28, &ec, 0);
                L->SetComputeRootDescriptorTable(1, gpu_at(base + 14));
                L->SetComputeRootDescriptorTable(2, gpu_at(base + 18));
                L->Dispatch((disp_w + 15) / 16, (disp_h + 15) / 16, 1);
                D3D12_RESOURCE_BARRIER eb1[2] = {
                    transition(g_pres.cockpit_env.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                    transition(g_pres.cockpit_env_dist.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
                L->ResourceBarrier(2, eb1);
                g_pres.cockpit_env_ready = true;
                g_pres.cockpit_env_seq = shown_seq;
                g_pres.cockpit_env_last_qpc = env_now;
                if (g_pres.cockpit_env_warm_frames < 1000u) ++g_pres.cockpit_env_warm_frames;
                std::memcpy(g_pres.cockpit_env_last_q, q_head_n, sizeof(q_head_n));
                std::memcpy(g_pres.cockpit_env_last_pos, head_pos, sizeof(head_pos));
            }
        }
        L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        L->SetPipelineState(g_pres.pso.Get());
        {
            D3D12_RESOURCE_BARRIER b[5] = {
                transition(g_pres.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            UINT bn = 2;
            if (use_prev_fill) {
                b[bn++] = transition(shown.prev_color.Get(), kNpsr, kAllSrv);
                b[bn++] = transition(shown.prev_depth.Get(), kNpsr, kAllSrv);
            }
            if (use_curr_color) {
                b[bn++] = transition(shown.color.Get(), kNpsr, kAllSrv);
            }
            L->ResourceBarrier(bn, b);
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(UINT(kSlots + pi));
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = overlay.format();
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_dev.dev->CreateRenderTargetView(back, &rd, rtv);
        L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_RESOURCE_DESC td = back->GetDesc();
        const D3D12_VIEWPORT vp{0.0f, 0.0f, float(td.Width), float(td.Height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, LONG(td.Width), LONG(td.Height)};
        L->RSSetViewports(1, &vp);
        L->RSSetScissorRects(1, &sc);
        L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        uint32_t view = uint32_t(g_settings.debug_view);
        if ((view == 1 && !shown.hud) || (view == 2 && !shown.masked)) view = 0;
        set_blit_params(L, view, uint32_t(overlay.conversion()), w, h, ps.matrix.Get(), gpu_at(base),
                        true, 0, false, false, shown.cam.blend_ui, false, use_four_layer);
        L->DrawInstanced(3, 1, 0, 0);
        {
            D3D12_RESOURCE_BARRIER a[5] = {
                transition(g_pres.out.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transition(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT)};
            UINT an = 2;
            if (use_prev_fill) {
                a[an++] = transition(shown.prev_color.Get(), kAllSrv, kNpsr);
                a[an++] = transition(shown.prev_depth.Get(), kAllSrv, kNpsr);
            }
            if (use_curr_color) {
                a[an++] = transition(shown.color.Get(), kAllSrv, kNpsr);
            }
            L->ResourceBarrier(an, a);
        }
        if (g_pres.ts_heap) {
            L->EndQuery(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2 + 1));
            L->ResolveQueryData(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2), 2, g_pres.ts_readback.Get(), UINT64(pi) * 16);
        }
        if (FAILED(L->Close())) {
            error("could not close the command list", 1000.0);
            continue;
        }

        // (The blit's edge smear reads the slot's matrix buffer: after a clean pass it holds that pass's view.)
        bool view_ok = true;
#ifdef EVAL_HARNESS
        int64_t eval_sample_qpc = qpc_now();
        float eval_yaw_deg = 0.0f, eval_pitch_deg = 0.0f, eval_roll_deg = 0.0f;
#endif
        if (in.route == WarpRoute::clean) {
            store_matrix(ps.matrix_ptr, g_lw.fixed.matrix);
        } else if (fixed_refresh) {
            view_ok = write_matrix_view(ps.matrix_ptr, shown.cam, fixed_view, prev_cam_ptr, use_curr_color, use_cockpit_env);
#ifdef EVAL_HARNESS
            constexpr float kRadToDeg = 57.295779513f;
            eval_yaw_deg = (fixed_view.has_quat_pose ? fixed_view.rot_vec[1] : fixed_view.yaw) * kRadToDeg;
            eval_pitch_deg = (fixed_view.has_quat_pose ? fixed_view.rot_vec[0] : fixed_view.pitch) * kRadToDeg;
            eval_roll_deg = (fixed_view.has_quat_pose ? fixed_view.rot_vec[2] : 0.0f) * kRadToDeg;
#endif
        } else {
            // Sample once per refresh before Execute. Present can block until
            // after both the warp and its edge fill have read this buffer.
            const View v = (nb_v7_fixed && have_nb_sampled) ? nb_sampled_view : presenter_view(std::max(qpc_now(), due), shown.cam);
#ifdef EVAL_HARNESS
            eval_sample_qpc = qpc_now();
            constexpr float kRadToDeg = 57.295779513f;
            eval_yaw_deg = (v.has_quat_pose ? v.rot_vec[1] : v.yaw) * kRadToDeg;
            eval_pitch_deg = (v.has_quat_pose ? v.rot_vec[0] : v.pitch) * kRadToDeg;
            eval_roll_deg = (v.has_quat_pose ? v.rot_vec[2] : 0.0f) * kRadToDeg;
#endif
            view_ok = write_matrix_view(ps.matrix_ptr, shown.cam, v, prev_cam_ptr, use_curr_color, use_cockpit_env);
            if (view_ok && v.fg_mouse) ++g_fg_mouse_own;
        }
        ID3D12CommandList* lists[] = {ps.exec};
        ps.submitted = qpc_now();
        g_pres.queue->ExecuteCommandLists(1, lists);
        g_lw.routes.submitted(in.route, sequence, ps.submitted);
        ps.timed = g_pres.ts_heap != nullptr;
        const uint32_t present_sync = sync ? 1u : (dcomp_div >= 2 ? uint32_t(dcomp_div) : 0u);
        const HRESULT hr = overlay.present(due, present_sync);
#ifdef EVAL_HARNESS
        {
            const int64_t eval_present_qpc = qpc_now();
            int64_t eval_mx = 0, eval_my = 0;
            g_input.read(eval_mx, eval_my);
            const uint32_t eval_d3d_err = eval_hook::poll_d3d12_debug_errors(g_dev.native);
            eval_hook::publish_present(sequence, eval_present_qpc, eval_sample_qpc, eval_mx, eval_my,
                                       eval_yaw_deg, eval_pitch_deg, eval_roll_deg, eval_d3d_err);
        }
#endif
        const uint64_t value = ++g_pres.fence_next;
        if (FAILED(g_pres.queue->Signal(g_pres.fence.Get(), value))) {
            error("presenter fence signal failed", 0.0);
            break;
        }
        bool wake_pres_latch = false;
        {
            std::lock_guard<std::mutex> lock(ps.cam_mutex);
            ps.cam = shown.cam;
            ps.target = due;
            ps.fence_value = value;
            const bool nb_v7 = g_settings.no_bridge_enable && shown.cam.no_snap.valid &&
                               (shown.cam.no_snap.mouse_look || (shown.cam.no_snap.cockpit && shown.cam.no_snap.has_ring_pose));
            wake_pres_latch = !shown.cam.grouped && !fixed_refresh && in.route != WarpRoute::clean && !nb_v7;
            ps.active = wake_pres_latch;
        }
        if (wake_pres_latch && g_latch_wake) SetEvent(g_latch_wake);
        ps.held[0] = shown.color;
        ps.held[1] = shown.ui;
        ps.held[2] = shown.mask;
        ps.held[3] = shown.depth;
        ps.held[4] = shown.cockpit;
        ps.held[5] = shown.world_hud;
        ps.held[6] = shown.prev_color;
        ps.held[7] = shown.prev_depth;
        ps.held[8] = shown.prev_cockpit;
        ps.held[9] = shown.cockpit_dist;
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (current >= 0 && g_pub.generation == current_gen) g_frame.sets[current].last_read = value;
            if (prev_idx >= 0 && g_pub.generation == current_gen) g_frame.sets[prev_idx].last_read = value;
        }
        if (hr == S_FALSE) continue;  // RTSS started while this frame was being recorded
        if (hr == DXGI_STATUS_OCCLUDED) {
            hide_presenter("the display is not available");
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }
        if (FAILED(hr)) {
            char text[128];
            const HRESULT reason = g_dev.native->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                std::snprintf(text, sizeof(text), "Present failed (0x%08X), device removed (0x%08X)", unsigned(hr), unsigned(reason));
                error(text, 0.0);
                break;
            }
            std::snprintf(text, sizeof(text), "Present failed (0x%08X)", unsigned(hr));
            if (overlay.composed()) {
                fallback(text);
                break;
            }
            error(text, 3000.0);
            continue;
        }
        const int64_t last_present = qpc_now();
        if (!overlay.shown()) reset_rates();
        if (shown_prev) {
            const int64_t gap = last_present - shown_prev;
            if (sync && (!gap_min || gap < gap_min)) gap_min = gap;
            ++gaps;
            if (gap * 2 > pacing.interval * 3) ++late;
        }
        shown_prev = last_present;
        if (fixed_refresh) {
            if (!stay_now && shown.cam.relative_depth && g_settings.follow_game_camera) {
                ++turns.relative_pictures;
                turns.sampled_pictures += group_refresh.sampled;
                turns.estimated_pictures += group_refresh.end.valid;
            }
            turns.record(fixed_view, !stay_now, focal_pixels(shown.cam, h), &shown.cam);
        } else turns.last = {};
        ++fps_count;
        if (!stay_now) ++new_count;
        ++stay_now;
        ++g_pres_presented;
        current_warp.submitted(shown.cam, view_ok);
        if (!overlay.shown()) {
            overlay.show(true);
            logf(Log::info, "own presentation shown: %s", overlay.description());
        }
        g_pres_shown = true;
        set_pres_status("%.0f submissions/s, %s", g_pres_fps.load(), overlay.description());
    }
}

DWORD WINAPI presenter_main(void* module) {
    t_own_commands = true;
    // Reflex markers sent for the overlay's presents (a component hooking every swap chain's Present) are not the
    // game's: they would hide which game frame is on screen.
    hooks::ignore_markers_on_this_thread();
    // The game's threads keep the CPU busy when it runs without a frame cap: the presenter has to get its turn
    // right after every display refresh. Multimedia class "Games" (MMCSS), else time-critical priority.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    HANDLE mmcss = nullptr;
    if (avrt) {
        using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        DWORD task = 0;
        if (const auto set = reinterpret_cast<SetFn>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))) mmcss = set(L"Games", &task);
    }
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    {
        Overlay overlay;
        presenter_loop(overlay, timer);
        wait_pres_idle();
        overlay.destroy();
    }
    if (mmcss) {
        using RevertFn = BOOL(WINAPI*)(HANDLE);
        if (const auto revert = reinterpret_cast<RevertFn>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics"))) revert(mmcss);
    }
    if (avrt) FreeLibrary(avrt);
    release_presenter();
    g_pres_shown = false;
    g_pres_fps = 0.0f;
    g_composed_fps = -1.0f;
    g_skipped_fps = 0.0f;
    g_refresh_hz = 0.0f;
    set_pres_status("stopped");
    if (timer) CloseHandle(timer);
    if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

void start_presenter() {
    if (g_pres_thread) return;
    if (!g_pres_wake) g_pres_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_pres_stop = false;
    g_pres_thread = start_thread(presenter_main);
    if (g_pres_thread) logf(Log::info, "presenter thread started");
}

void stop_presenter() {
    if (!g_pres_thread) return;
    g_pres_stop = true;
    if (g_pres_wake) SetEvent(g_pres_wake);
    if (WaitForSingleObject(g_pres_thread, 5000) != WAIT_OBJECT_0) logf(Log::error, "the presenter thread did not stop in time");
    CloseHandle(g_pres_thread);
    g_pres_thread = nullptr;
}

// Only the game thread hands the Latewarp feature between the two presenters.
// Keep the preferred mode intact when composition fails, including across frames.
bool update_presentation_mode(bool want_own) {
    const bool own = want_own && !g_rtss_fallback.load();
    if (own != g_overlay_mode) {
        if (own) {
            if (!wait_idle()) return false;
        } else {
            stop_presenter();
            hide_overlay("own presentation is off");
        }
        g_turn_source = 0;
        g_fg.window = {};
        reset_routes();
        g_overlay_mode = own;
    }
    // The presenter can still set this flag until stop_presenter has joined it.
    if (!want_own) g_rtss_fallback = false;
    return own;
}

// The game's window, back buffer and colour space for the overlay.
void publish_target_native(HWND hwnd, DXGI_COLOR_SPACE_TYPE space, const D3D12_RESOURCE_DESC& bbd) {
    std::lock_guard<std::mutex> lock(g_sets_mutex);
    g_pub.hwnd = hwnd;
    g_pub.fps_cap = g_settings.present_fps_cap;
    g_pub.w = uint32_t(bbd.Width);
    g_pub.h = bbd.Height;
    g_pub.format = typed_format(bbd.Format);
    g_pub.space = space;
}
#ifndef NO_ATW_STANDALONE
void flush_reshade_queue(void* ctx) {
    static_cast<reshade::api::command_queue*>(ctx)->flush_immediate_command_list();
}
void warp_in_band(reshade::api::command_queue* queue, ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    warp_in_band_native(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()), &flush_reshade_queue, queue, bb, frame, st);
}
void capture_for_presenter(reshade::api::command_queue* queue, ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    capture_for_presenter_native(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()), &flush_reshade_queue, queue, bb, frame, st);
}
void publish_target(reshade::api::swapchain* swapchain, const D3D12_RESOURCE_DESC& bbd) {
    publish_target_native(static_cast<HWND>(swapchain->get_hwnd()), dxgi_space(swapchain->get_color_space(), bbd.Format), bbd);
}
#endif

// ReShade.log notes when the game's camera stops or starts turning with the mouse, and the pivot estimate.
void log_camera_changes() {
    static int last_follow = -2;
    static int64_t last_follow_log = 0;
    const int follow = camera::follows_mouse();
    if (follow != last_follow) {
        if (last_follow != -2 && ms_since(last_follow_log) > 2000.0) {
            logf(Log::info, "game camera: %s", follow < 0 ? "waiting for camera data or input" : camera::follow_reason());
            last_follow_log = qpc_now();
        }
        last_follow = follow;
    }
    static float last_pivot = -1.0f;
    static int64_t last_pivot_log = 0;
    int samples = 0;
    const float pivot = camera::pivot_estimate(&samples);
    if (samples >= 5 && ms_since(last_pivot_log) > 10000.0 && std::fabs(pivot - last_pivot) > 0.15f * std::max(0.05f, last_pivot)) {
        logf(Log::info, "camera pivot estimate: %.3f units in front of the camera (%d turns measured)", pivot, samples);
        last_pivot = pivot;
        last_pivot_log = qpc_now();
    }
}

}  // namespace

// ----------------------------------------------------------------------------------------------------
// Warp
// ----------------------------------------------------------------------------------------------------

uint64_t Warp::present_count() const { return g_presents.load(std::memory_order_relaxed); }

WarpStatus Warp::status() const {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    WarpStatus st = g_status;
    // The presenter's own lines change between game frames.
    st.frames_warped = g_frames_warped.load();
    st.overlay_shown = g_pres_shown.load();
    st.presented_fps = g_pres_fps.load();
    st.refresh_hz = g_refresh_hz.load();
    st.composed_fps = g_composed_fps.load();
    st.skipped_fps = g_skipped_fps.load();
    st.late_share = g_pres_late.load();
    st.shown_fps = g_pres_new_fps.load();
    st.gpu_wait_ms = g_pres_gpu_wait.load();
    st.gpu_wait_hi_ms = g_pres_gpu_wait_hi.load();
    st.gpu_work_ms = g_pres_gpu_work.load();
    st.queued_frames = g_pres_queued.load();
    st.turn_source = g_turn_source.load();
    for (int i = 0; i < kRoutes; ++i) st.route_share[i] = g_route_share[i].load();
    st.presented = g_pres_presented.load();
    std::lock_guard<std::mutex> pres_lock(g_pres_status_mutex);
    st.turns = st.overlay_mode ? g_own_turns : g_game_turns;
    std::memcpy(st.overlay, g_pres_status, sizeof(st.overlay));
    return st;
}

void Warp::toggle_calibration() {
    int64_t x, y;
    g_input.read(x, y);
    if (!g_calibrating) {
        g_calibrating = true;
        g_calib_x0 = x;
        std::snprintf(g_calib_result, sizeof(g_calib_result), "turn exactly 360 degrees in the game, then press the key again");
        return;
    }
    g_calibrating = false;
    const long long counts = std::llabs(x - g_calib_x0);
    if (counts < 200) {
        std::snprintf(g_calib_result, sizeof(g_calib_result), "too little mouse movement (%lld counts), try again", counts);
        return;
    }
    const float s = 360.0f / float(counts);
    g_settings.sens_yaw = s;
    g_settings.sens_pitch = s;
    g_settings.sens_auto = false;  // the turn by hand replaces the measurement
    save_settings();
    std::snprintf(g_calib_result, sizeof(g_calib_result), "%lld counts per turn = %.5f degrees per count (saved, set by hand)", counts, s);
    logf(Log::info, "calibration: %s", g_calib_result);
}

#ifndef NO_ATW_STANDALONE
void Warp::on_init_swapchain(reshade::api::swapchain*) {
    // The frame textures follow the new back buffers at the next present (ensure_frame).
}

void Warp::on_destroy_swapchain(reshade::api::swapchain*) {
    on_destroy_swapchain_native();
}

void Warp::on_destroy_device(reshade::api::device* device) {
    on_destroy_device_native(device ? reinterpret_cast<ID3D12Device*>(device->get_native()) : nullptr);
}

void Warp::on_init_command_list(reshade::api::command_list* cmd_list) {
    if (t_want_native_list && cmd_list) t_native_list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());
}
#endif

void Warp::on_destroy_swapchain_native() {
    hide_overlay("the game recreates its swap chain");
    camera::clear_batches();
    // Our lists that use the back buffers must finish before the game resizes or releases them.
    if (g_dev.ready.load()) wait_idle();
}

void Warp::on_destroy_device_native(ID3D12Device* device) {
    if (g_dev.ready.load() && device && device == g_dev.native) teardown();
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    g_ngx_device.Reset();
}

void Warp::shutdown_native() {
    teardown();
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    g_ngx_device.Reset();
}

bool Warp::is_own_command_thread() {
    return t_own_commands;
}

bool Warp::wants_capture(HudSource source) const {
    if (!g_settings.enabled || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_relaxed) || g_dev.removed.load()) return false;
    const int cur = g_hud_latest.load();
    return !(cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() > int(source));
}

bool Warp::capture_hudless(ID3D12GraphicsCommandList* list, ID3D12Resource* src, uint32_t state, HudSource source, const uint32_t* extent) {
    if (!list || !src || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_acquire) || g_dev.removed.load()) return false;
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    Frame& f = g_frame;
    if (!f.hud[0] || !f.hud[1]) return false;
    const uint64_t frame = g_presents.load();
    const int cur = g_hud_latest.load();
    const bool cur_this_frame = cur >= 0 && g_hud_frame[cur].load() == frame;
    if (cur_this_frame && g_hud_source[cur].load() > int(source)) return false;
    const HudCopy copy = hud_copy(src, extent);
    if (!copy.ok) return false;
    const int k = cur_this_frame ? cur : ((cur + 1) & 1);
    record_copy(list, src, D3D12_RESOURCE_STATES(state), f.hud[k].Get(), copy.use_box ? &copy.box : nullptr);
    g_hud_frame[k] = frame;
    g_hud_source[k] = int(source);
    g_hud_latest = k;
    ++g_captures[int(source)];
    return true;
}

void Warp::invalidate_capture(HudSource source) {
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    const int cur = g_hud_latest.load();
    if (cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() == int(source)) g_hud_frame[cur] = ~0ull;
}

bool Warp::capture_hud_draw(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state) {
    // The tracking record is thread-local. Never guess a token from another
    // thread's most recent Present, and never retain the game's resource.
    const HudDraw draw = t_hud_draw;
    t_hud_draw = {};
    if (!texture || !draw.blended || draw.target != reinterpret_cast<uint64_t>(texture) || ms_since(draw.tagged) > 100.0 ||
        !g_settings.enabled || !g_settings.hud_enable || !g_settings.hud_streamline || !g_settings.hud_patterns)
        return false;
    SlTag t;
    t.type = 2;
    t.list = list;
    t.resource = texture;
    t.state = state;
    t.has_index = true;
    t.index = draw.index;
    return snapshot_fg_tag(g_tags_draw, t, draw.tagged);
}

void Warp::on_sl_tag(const SlTag& t) {
    if (!t.resource || !g_settings.enabled) return;
    if (t.type == 2) {  // HUD-less colour
        t_hud_draw = {};
        if (!g_settings.hud_enable || !g_settings.hud_streamline) return;
        if (t.until_present) {
            // Still valid at present, maybe not yet drawn now: copied when the frame is captured.
            store_tag(g_tags_hudless, t);
        } else if (t.has_index && saving_fg_tags()) {
            // FG matches the game frame. Never substitute an unindexed copy if the ring is busy.
            snapshot_fg_tag(g_tags_hudless, t);
        } else if (t.state != ~0u) {
            // Ordinary capture only needs the picture for this Present.
            capture_hudless(t.list, t.resource, t.state, HudSource::streamline, t.extent);
        }
    } else if (t.type == 23 || t.type == 69) {
        if (t.until_present && (t.has_index || t.tag_batch) && g_settings.hud_enable && g_settings.hud_streamline)
            store_tag(t.type == 69 ? g_tags_alpha : g_tags_ui, t);
    } else if (t.type == 1) {  // motion vectors, only read together with this frame's depth
        if (!(t.has_index || (t.until_present && t.tag_batch)) || !character_protection(g_settings)) return;
        if (t.until_present) store_tag(g_tags_motion, t);
        else snapshot_fg_tag(g_tags_motion, t);
    } else if (t.type == 0) {
        if (!g_settings.use_depth) return;
        if (t.until_present) {
            store_tag(g_tags_depth, t);
            g_sl_depth_qpc = qpc_now();
        } else if (snapshot_fg_tag(g_tags_depth, t)) {
            g_snapshot_depth_qpc = qpc_now();
        }
    }
}

void Warp::on_fg_hud(ID3D12GraphicsCommandList* list, ID3D12Resource* scene, ID3D12Resource* ui, bool alpha_only,
                     uint32_t index, bool matched, ID3D12Resource* finished) {
    if (!list || !scene || !ui || scene == ui || !g_settings.enabled || !g_settings.fg_support ||
        !g_settings.hud_enable || !g_settings.hud_streamline || t_own_commands) return;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load() || g_dev.removed.load()) return;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12GraphicsCommandList2> marker;
    const auto type = list->GetType();
    if (!g_dev.pso_fg_hud || (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
        !(g_dev.depth_marker_support & (1u << unsigned(type))) ||
        FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native) ||
        FAILED(list->QueryInterface(IID_PPV_ARGS(&marker)))) {
        ++g_fg_hud_rejected;
        return;
    }
    const auto sd = scene->GetDesc(), ud = ui->GetDesc();
    const auto ui_fmt = ui_view(ud.Format, alpha_only);
    std::unique_lock<std::mutex> lock(g_hud_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        ++g_fg_hud_busy;
        return;
    }
    const auto fmt = typed_format(g_frame.format);
    const auto w = g_frame.w, h = g_frame.h;
    const auto valid = [w, h](const D3D12_RESOURCE_DESC& d) {
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == w && d.Height == h &&
               d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 && !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    };
    if (!valid(sd) || !valid(ud) || ui_fmt == DXGI_FORMAT_UNKNOWN || typed_format(sd.Format) != fmt ||
        sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        (fmt != DXGI_FORMAT_R10G10B10A2_UNORM && fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        ++g_fg_hud_rejected;
        return;
    }
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return;
    int k = -1;
    for (int i = 0; i < kFgHudSlots; ++i) {
        const auto& e = g_fg_hud[i];
        if (e.read_until > done || (e.ticket && !copy_written(kDepthEntries + i, e.ticket))) continue;
        if (k < 0 || e.time < g_fg_hud[k].time) k = i;
    }
    if (k < 0) {
        ++g_fg_hud_busy;
        return;
    }
    auto& e = g_fg_hud[k];
    if (!e.scene || !e.layer || e.scene->GetDesc().Format != fmt || !valid(e.scene->GetDesc())) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT caps{fmt};
        if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &caps, sizeof(caps))) ||
            !(caps.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
            ++g_fg_hud_rejected;
            return;
        }
        e = {};
        e.scene = make_texture(w, h, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp FG input scene");
        e.layer = make_texture(w, h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp FG input UI");
        if (!e.scene || !e.layer) {
            ++g_fg_hud_rejected;
            return;
        }
    }
    // The colour reference is optional. Keep only inputs in the same
    // encoding and at the same extent as this evaluation's HUD-less scene.
    bool paired = false;
    if (finished && finished != scene && finished != ui && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const auto fd = finished->GetDesc();
        paired = valid(fd) && typed_format(fd.Format) == fmt && fd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    }
    // NGX inputs are shader-readable here. Only bind them on this list,
    // after evaluation and before the caller restores its descriptor heaps.
    OwnCommands own;
    const UINT set = kFgHudBase + k * kDepthSetSize;
    write_srv(set, scene, fmt);
    write_srv(set + 1, ui, ui_fmt);
    write_srv(set + 2, paired ? finished : nullptr, fmt);
    write_uav(set + 4, e.scene.Get(), fmt);
    write_uav(set + 5, e.layer.Get(), kFgLayerFormat);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.cs_rs.Get());
    list->SetPipelineState(g_dev.pso_fg_hud.Get());
    const UINT constants[] = {w, h, UINT(alpha_only), UINT(paired)};
    list->SetComputeRoot32BitConstants(0, 4, constants, 0);
    list->SetComputeRootDescriptorTable(1, gpu_at(set));
    list->SetComputeRootDescriptorTable(2, gpu_at(set + 4));
    D3D12_RESOURCE_BARRIER b[] = {transition(e.scene.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                  transition(e.layer.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(2, b);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    for (auto& barrier : b) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(2, b);
    e.ticket = mark_copy(marker.Get(), kDepthEntries + k);
    e.paired = paired;
    e.read_until = 0;
    e.index = index;
    e.matched = matched;
    e.time = qpc_now();
    ++g_fg_hud_copies;
}

void Warp::on_dlss_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h,
                         bool inverted, int64_t camera_qpc, const DlssMotion& motion) {
    note_ngx_list(list);
    // v0.9.7: Skip redundant kDepthCopy dispatches on Unity's render list when 4-layer worldDepth is active
    // (kDepthConvert reads nb_world_depth_res directly and never touches g_depth[]).
    if (!g_fg.on && !g_settings.weapon_mask && no_bridge::has_recent_world_depth()) return;
    // The weapon mask reads it, and the warp when the game tags no depth for Streamline.
    const bool tagged = ms_since(g_sl_depth_qpc.load()) <= 1000.0 ||
                        (g_settings.fg_support && ms_since(g_snapshot_depth_qpc.load()) <= 1000.0);
    const bool wanted = g_settings.weapon_mask || (g_settings.use_depth && (camera_qpc || !tagged));
    if (!g_settings.enabled || !wanted || !list || !depth) return;
    std::shared_lock<std::shared_mutex> dev_lock(g_dev_lock, std::try_to_lock);
    if (!dev_lock.owns_lock() || !g_dev.ready.load(std::memory_order_acquire) || g_dev.removed.load()) return;
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    {
        ComPtr<ID3D12Device> d;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || d.Get() != g_dev.dev.Get()) return;
    }
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    const DXGI_FORMAT srv = depth_srv_format(dd.Format);
    if (srv == DXGI_FORMAT_UNKNOWN || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.SampleDesc.Count != 1 ||
        dd.DepthOrArraySize != 1 || (dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return;
    // A feature created before the hook may have neither creation dimensions
    // nor an evaluation subrect. Only infer a complete, uncropped texture.
    if (!w && !h && !bx && !by) {
        w = uint32_t(dd.Width);
        h = dd.Height;
    }
    if (!w || !h) return;
    if (uint64_t(bx) + w > dd.Width || uint64_t(by) + h > dd.Height) return;

    ComPtr<ID3D12GraphicsCommandList2> marker_list;
    if (g_dev.depth_marker_support & (1u << unsigned(type))) list->QueryInterface(IID_PPV_ARGS(&marker_list));
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    const int k = free_depth_slot(g_dev.fence->GetCompletedValue());
    if (k < 0) {
        ++g_depth_busy;
        return;
    }
    DepthEntry& e = g_depth[k];
    if (!e.tex || e.tex_w < w || e.tex_h < h) {
        bury(std::move(e.tex));
        bury(std::move(e.flow));
        e = DepthEntry{};
        e.tex = make_texture(uint32_t(dd.Width), dd.Height, kDepthCopyFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr,
                             L"Reflex2Warp depth copy");
        if (!e.tex) return;
        e.tex_w = uint32_t(dd.Width);
        e.tex_h = dd.Height;
    }
    // A marked copy owns a fixed descriptor block until its GPU ticket arrives.
    // Keep the legacy rotation separate on lists without immediate writes.
    static_assert(kDepthEntries < kDepthSets);
    const UINT block = marker_list ? UINT(k) : kDepthEntries + g_depth_set_next++ % (kDepthSets - kDepthEntries);
    const UINT set = kDepthBase + block * kDepthSetSize;
    write_srv(set + 0, depth, srv);
    write_uav(set + 4, e.tex.Get(), kDepthCopyFormat);
    struct {
        uint32_t w, h, bx, by, mw, mh, mx, my;
        float sx, sy;
    } c{w, h, bx, by};
    static_assert(sizeof(c) == 10 * sizeof(uint32_t));
    e.has_flow = false;
    e.reset = motion.reset;
    e.eval_qpc = qpc_now();
    DXGI_FORMAT mv_format = DXGI_FORMAT_R16G16_FLOAT;
    D3D12_RESOURCE_DESC md{};
    if (motion.texture && !camera_qpc && !motion.reset && w >= kFlowCols && h >= kFlowRows) {
        md = motion.texture->GetDesc();
        // DLSS SR takes floating-point vectors. The backing allocation can be typeless.
        const auto view_format = md.Format == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT :
                                 md.Format == DXGI_FORMAT_R32G32_TYPELESS ? DXGI_FORMAT_R32G32_FLOAT : md.Format;
        const UINT mw = motion.width ? motion.width : UINT(md.Width);
        const UINT mh = motion.height ? motion.height : md.Height;
        const auto scale_ok = [](float s, UINT extent) {
            return std::isfinite(s) && std::fabs(s) > 1e-8f && std::fabs(s) <= 4.0f * extent;
        };
        if (md.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && md.DepthOrArraySize == 1 && md.SampleDesc.Count == 1 &&
            !(md.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
            (view_format == DXGI_FORMAT_R16G16_FLOAT || view_format == DXGI_FORMAT_R32G32_FLOAT) &&
            mw >= kFlowCols && mh >= kFlowRows && uint64_t(motion.x) + mw <= md.Width && uint64_t(motion.y) + mh <= md.Height &&
            std::fabs((double(mw) * h) / (double(mh) * w) - 1.0) < 0.05 &&
            scale_ok(motion.scale_x, mw) && scale_ok(motion.scale_y, mh)) {
            if (!e.flow) e.flow = make_buffer(kFlowBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp DLSS motion samples");
            if (e.flow) {
                mv_format = view_format;
                e.has_flow = true;
                c.mw = mw;
                c.mh = mh;
                c.mx = motion.x;
                c.my = motion.y;
                c.sx = motion.scale_x / float(mw);
                c.sy = motion.scale_y / float(mh);
            }
        }
    }
    write_srv(set + 1, e.has_flow ? motion.texture : nullptr, mv_format);
    write_uav_raw(set + 5, e.has_flow ? e.flow.Get() : nullptr, kFlowBytes);

    t_own_commands = true;
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.cs_rs.Get());
    list->SetPipelineState(g_dev.pso_depth_copy.Get());
    list->SetComputeRoot32BitConstants(0, 10, &c, 0);
    list->SetComputeRootDescriptorTable(1, gpu_at(set + 0));
    list->SetComputeRootDescriptorTable(2, gpu_at(set + 4));
    if (e.has_flow) barrier(list, e.flow.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(list, e.tex.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    barrier(list, e.tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    if (e.has_flow) barrier(list, e.flow.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    e.ticket = marker_list ? mark_copy(marker_list.Get(), k) : 0;
    e.read_until = 0;
    t_own_commands = false;

    e.w = w;
    e.h = h;
    e.inverted = inverted;
    e.frame = g_presents.load();
    e.camera_qpc = camera_qpc;
    e.has_after = hooks::present_frame(e.after_present, true);
    g_depth_latest = k;
    // A reset often arrives on the first evaluation with no motion data. Log the
    // first usable grid as well, even when it comes just after the reset.
    static int64_t last_inputs = 0;  // under g_depth_mutex
    static bool logged_grid = false;
    if (!camera_qpc && !tagged && g_settings.use_depth &&
        (!last_inputs || (e.has_flow && !logged_grid) || ms_since(last_inputs) >= 15000.0)) {
        last_inputs = e.eval_qpc;
        logged_grid = e.has_flow;
        logf(Log::info, "DLSS depth %ux%u format %d, reversed %d, motion texture %ux%u format %d, region %ux%u, "
             "scale %.4f/%.4f, motion grid %d, reset %d",
             w, h, int(dd.Format), int(inverted), UINT(md.Width), md.Height, int(md.Format), c.mw, c.mh,
             motion.scale_x, motion.scale_y, int(e.has_flow), int(motion.reset));
    }
}

void Warp::on_present_native(ID3D12Device* native_dev, ID3D12CommandQueue* native_queue, ID3D12Resource* bb,
                             HWND hwnd, DXGI_COLOR_SPACE_TYPE space) {
    const uint64_t frame = g_presents.load();
    struct Advance {
        ~Advance() { g_presents.fetch_add(1); }
    } advance;
    if (!native_dev || !native_queue || !bb) return;

    hooks::poll();
    track_fg();
    dig(frame);
    {
        static int64_t s_last_ini_check = 0;
        const int64_t t_chk = qpc_now();
        if (!s_last_ini_check || qpc_ms(t_chk - s_last_ini_check) >= 250.0) {
            s_last_ini_check = t_chk;
            reload_settings_if_changed();
        }
    }
    if (frame % 120 == 0) g_latewarp_dll = GetModuleHandleW(L"nvngx_latewarp.dll") != nullptr;
    {
        const int64_t now = qpc_now();
        static int64_t start = now;
        static bool fg = g_fg.on;
        static unsigned frames = 0, pictures = 0;
        const double ms = qpc_ms(now - start);
        if (fg != g_fg.on || ms > 2000.0) {
            fg = g_fg.on;
            start = now;
            frames = pictures = 0;
            g_game_fps = g_picture_fps = 0;
        } else if (ms >= 1000.0) {
            g_game_fps = float(frames * 1000.0 / ms);
            g_picture_fps = float(pictures * 1000.0 / ms);
            start = now;
            frames = pictures = 0;
        }
        ++pictures;
        if (!fg || (g_fg.by_index && g_fg.cadence.place == 0)) ++frames;
    }

    int64_t mx = 0, my = 0;
    g_input.read(mx, my);
    g_hist_x[frame % 32] = mx;
    g_hist_y[frame % 32] = my;
    g_hist_qpc[frame % 32] = qpc_now();

    const bool foreground = is_foreground();
    if (foreground) handle_keys();
    log_camera_changes();

    WarpStatus st;
    if (g_reset_requested.exchange(false)) {
        logf(Log::info, "the game created a new device; recreating ATW objects");
        teardown();
    }
    if (g_dev.removed.load()) return;

    const bool overlay_mode = update_presentation_mode(g_settings.present_mode != 0);

    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    st.width = uint32_t(bbd.Width);
    st.height = bbd.Height;
    g_capture.sdr = (space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    if (overlay_mode) publish_target_native(hwnd, space, bbd);

    if (const char* skip = skip_reason(foreground)) {
        if (overlay_mode) hide_overlay(skip);
        std::snprintf(st.state, sizeof(st.state), "%s", skip);
        publish(st, frame);
        return;
    }
    if (bbd.SampleDesc.Count != 1 || !bbd.Width || !bbd.Height) {
        if (overlay_mode) hide_overlay("unsupported back buffer");
        std::snprintf(st.state, sizeof(st.state), "unsupported back buffer (multisampled)");
        publish(st, frame);
        return;
    }
    if (!init_device(native_dev, st.state, sizeof(st.state))) {
        if (overlay_mode) hide_overlay(st.state);
        publish(st, frame);
        return;
    }

    if (overlay_mode) {
        start_presenter();
        g_capture.frame = frame;
        g_capture.hwnd = hwnd;
        capture_for_presenter_native(native_queue, nullptr, nullptr, bb, frame, st);
        publish(st, frame);
        return;
    }

    warp_in_band_native(native_queue, nullptr, nullptr, bb, frame, st);
    publish(st, frame);
}

#ifndef NO_ATW_STANDALONE
void Warp::on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain) {
    const uint64_t frame = g_presents.load();
    struct Advance {
        ~Advance() { g_presents.fetch_add(1); }
    } advance;
    reshade::api::device* rdev = swapchain ? swapchain->get_device() : nullptr;
    if (!rdev || !queue || rdev->get_api() != reshade::api::device_api::d3d12) return;

    hooks::poll();
    track_fg();
    dig(frame);
    {
        static int64_t s_last_ini_check = 0;
        const int64_t t_chk = qpc_now();
        if (!s_last_ini_check || qpc_ms(t_chk - s_last_ini_check) >= 250.0) {
            s_last_ini_check = t_chk;
            reload_settings_if_changed();
        }
    }
    if (frame % 120 == 0) g_latewarp_dll = GetModuleHandleW(L"nvngx_latewarp.dll") != nullptr;
    {
        const int64_t now = qpc_now();
        // A burst of closely spaced generated presents skews averages of reciprocal intervals.
        static int64_t start = now;
        static bool fg = g_fg.on;
        static unsigned frames = 0, pictures = 0;
        const double ms = qpc_ms(now - start);
        if (fg != g_fg.on || ms > 2000.0) {
            fg = g_fg.on;
            start = now;
            frames = pictures = 0;
            g_game_fps = g_picture_fps = 0;
        } else if (ms >= 1000.0) {
            g_game_fps = float(frames * 1000.0 / ms);
            g_picture_fps = float(pictures * 1000.0 / ms);
            start = now;
            frames = pictures = 0;
        }
        ++pictures;
        if (!fg || (g_fg.by_index && g_fg.cadence.place == 0)) ++frames;
    }

    int64_t mx = 0, my = 0;
    g_input.read(mx, my);
    g_hist_x[frame % 32] = mx;
    g_hist_y[frame % 32] = my;
    g_hist_qpc[frame % 32] = qpc_now();

    const bool foreground = is_foreground();
    if (foreground) handle_keys();
    log_camera_changes();
    {
        // The measured sensitivity is kept for the next start (written at most every 10 seconds).
        // V6: Skip disk I/O on the present thread when no_bridge supplies exact live viewSensitivity.
        static int64_t last_save = 0;
        if (!(g_settings.no_bridge_enable && no_bridge::status().active) &&
            ms_since(last_save) > 10000.0 && camera::take_sensitivity_update()) {
            last_save = qpc_now();
            save_settings();
            const camera::Sensitivity m = camera::measured();
            logf(Log::info, "sensitivity measured from the game's camera: %.5f deg per count horizontally (%d stretches), %.5f vertically (%d, %s)",
                 std::fabs(m.yaw), m.yaw_samples, std::fabs(m.pitch), m.pitch_samples, m.pitch > 0.0f ? "inverted" : "not inverted");
        }
    }

    // A capture scheduled for reshade_present that never came: capture in this event from now on
    // (ReShade skips its part of the present while it is not initialised, for example).
    if (g_capture.pending) {
        g_capture.pending = false;
        if (++g_capture.missed >= 3 && !g_capture.in_present) {
            g_capture.in_present = true;
            g_capture.again = 0;
            logf(Log::warning, "ReShade's present event after its overlay does not arrive; capturing before ReShade's effects");
        }
    }
    if (g_capture.probe) {
        g_capture.probe = false;
        g_capture.again = 0;
    }

    WarpStatus st;
    if (g_reset_requested.exchange(false)) {
        logf(Log::info, "the game created a new device; recreating the add-on's objects");
        teardown();
    }
    if (g_dev.removed.load()) return;

    const bool overlay_mode = update_presentation_mode(g_settings.present_mode != 0);

    ID3D12Resource* bb = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
    if (!bb) return;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    st.width = uint32_t(bbd.Width);
    st.height = bbd.Height;
    g_capture.sdr = dxgi_space(swapchain->get_color_space(), bbd.Format) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (overlay_mode) publish_target(swapchain, bbd);

    if (const char* skip = skip_reason(foreground)) {
        if (overlay_mode) hide_overlay(skip);
        // Opening ReShade pauses capture. Keep the last view and mask sources visible in its panel.
        if (g_settings.enabled) {
            std::lock_guard<std::mutex> lock(g_status_mutex);
            st.pivot = g_status.pivot;
            st.depth_pivot = g_status.depth_pivot;
            st.movement_warped = g_status.movement_warped;
            st.direct_camera = g_status.direct_camera;
            st.ue4_camera = g_status.ue4_camera;
            st.direct_matched = g_status.direct_matched;
            st.relative_depth = g_status.relative_depth;
            st.background_motion = g_status.background_motion;
            if (g_settings.hud_enable && g_status.fg_on == g_fg.on && overlay_mode == g_status.overlay_mode) {
                st.hud_source = g_status.hud_source;
                st.hud_match = g_status.hud_match;
                st.hud_stale = g_status.hud_stale;
                st.fg_native_ui = g_status.fg_native_ui;
                st.fg_paired_ui = g_status.fg_paired_ui;
                st.fg_reused_ui = g_status.fg_reused_ui;
                st.hud_guarded = g_status.hud_guarded;
            }
            if (st.direct_camera || st.relative_depth || (g_fg.on && g_status.fg_on && g_status.camera_match)) {
                st.depth_source = g_status.depth_source;
                st.depth_seen = g_status.depth_seen;
                st.depth_match = g_status.depth_match;
                st.camera_match = g_status.camera_match;
                st.pitch_deg = g_status.pitch_deg;
                st.vfov_deg = g_status.vfov_deg;
                st.sens_yaw = g_status.sens_yaw;
                st.sens_pitch = g_status.sens_pitch;
                std::memcpy(st.sens_source, g_status.sens_source, sizeof(st.sens_source));
            }
            if (character_protection(g_settings)) {
                st.character_mask = g_status.character_mask;
                st.character_motion = g_status.character_motion;
            }
        }
        std::snprintf(st.state, sizeof(st.state), "%s", skip);
        publish(st, frame);
        return;
    }
    if (bbd.SampleDesc.Count != 1 || !bbd.Width || !bbd.Height) {
        if (overlay_mode) hide_overlay("unsupported back buffer");
        std::snprintf(st.state, sizeof(st.state), "unsupported back buffer (multisampled)");
        publish(st, frame);
        return;
    }
    if (!init_device(reinterpret_cast<ID3D12Device*>(rdev->get_native()), st.state, sizeof(st.state))) {
        if (overlay_mode) hide_overlay(st.state);
        publish(st, frame);
        return;
    }

    if (overlay_mode) {
        start_presenter();
        g_capture.frame = frame;
        g_capture.hwnd = static_cast<HWND>(swapchain->get_hwnd());
        if (g_capture.in_present) {
            capture_for_presenter(queue, bb, frame, st);
            publish(st, frame);
            g_capture.probe = true;
            return;
        }
        // Captured in reshade_present, after ReShade's effects and overlay are in the back buffer.
        g_capture.pending = true;
        return;
    }

    warp_in_band(queue, bb, frame, st);
    publish(st, frame);
}

void Warp::on_reshade_present(reshade::api::effect_runtime* runtime) {
    if (!runtime || static_cast<HWND>(runtime->get_hwnd()) != g_capture.hwnd) return;
    if (g_capture.probe) {
        // This frame was captured in the present event already.
        g_capture.probe = false;
        if (++g_capture.again >= 3) {
            g_capture.in_present = false;
            g_capture.missed = 0;
            logf(Log::info, "ReShade's present event after its overlay arrives again; capturing there");
        }
        return;
    }
    if (!g_capture.pending) return;
    g_capture.pending = false;
    g_capture.missed = 0;
    reshade::api::command_queue* queue = runtime->get_command_queue();
    auto* bb = reinterpret_cast<ID3D12Resource*>(runtime->get_current_back_buffer().handle);
    WarpStatus st;
    if (queue && bb && g_dev.ready.load()) {
        capture_for_presenter(queue, bb, g_capture.frame, st);
    } else {
        std::snprintf(st.state, sizeof(st.state), "no back buffer to capture");
    }
    publish(st, g_capture.frame);
}
#endif

}  // namespace r2w
