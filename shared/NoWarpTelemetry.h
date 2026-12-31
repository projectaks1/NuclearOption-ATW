#pragma once

#include <cstdint>
#include <cstddef>

// Shared memory object name for NuclearOptionWarpBridge <-> Reflex2Warp.
// Both sides use the exact 256-byte packed struct below with a lock-free seqlock:
//   Writer: seq = (oldSeq | 1), fence, write payload, fence, seq = oldSeq + 2
//   Reader: read s1 = seq; if (s1 & 1) retry; fence; copy struct; fence; read s2 = seq; if (s1 != s2) retry.
#define NO_WARP_SHM_NAME_W L"Local\\NuclearOptionWarpBridge_v1"
#define NO_WARP_SHM_NAME_A "Local\\NuclearOptionWarpBridge_v1"

static constexpr uint32_t NO_WARP_MAGIC = 0x4E4F5742u;   // "NOWB"
static constexpr uint32_t NO_WARP_VERSION = 1u;

static constexpr uint32_t NO_WARP_FLAG_ACTIVE         = 1u << 0;
static constexpr uint32_t NO_WARP_FLAG_COCKPIT        = 1u << 1;
static constexpr uint32_t NO_WARP_FLAG_HAS_RB         = 1u << 2;
static constexpr uint32_t NO_WARP_FLAG_HAS_VEL        = 1u << 3;
static constexpr uint32_t NO_WARP_FLAG_ORIGIN_SHIFTED = 1u << 4;
static constexpr uint32_t NO_WARP_FLAG_HEAD_MOVING    = 1u << 5;
static constexpr uint32_t NO_WARP_FLAG_MOUSE_LOOK     = 1u << 6;
static constexpr uint32_t NO_WARP_FLAG_ALLOW_OVERLAY  = 1u << 7;
static constexpr uint32_t NO_WARP_FLAG_TRACKIR        = 1u << 8;

#pragma pack(push, 1)
struct NoWarpTelemetryV1
{
    uint32_t seq;                // offset 0:   seqlock sequence (odd = writing, even = stable)
    uint32_t magic;              // offset 4:   NO_WARP_MAGIC ("NOWB")
    uint32_t version;            // offset 8:   NO_WARP_VERSION (1)
    uint32_t flags;              // offset 12:  NO_WARP_FLAG_* bitmask

    int64_t  qpcTimestamp;       // offset 16:  QueryPerformanceCounter value at capture
    int64_t  qpcFrequency;       // offset 24:  QueryPerformanceFrequency value

    uint32_t frameIndex;         // offset 32:  Unity Time.frameCount
    uint32_t originEpoch;        // offset 36:  increments on FloatingOrigin.ShiftRoots
    int32_t  cameraMode;         // offset 40:  (int)CameraStateManager.cameraMode
    float    deltaTime;          // offset 44:  Unity Time.unscaledDeltaTime

    // Unity world space (left-handed, Y-up, meters)
    float    camPos[3];          // offset 48:  mainCamera transform.position
    float    camRot[4];          // offset 60:  mainCamera transform.rotation (x, y, z, w)
    float    camRight[3];        // offset 76:  mainCamera transform.right
    float    camUp[3];           // offset 88:  mainCamera transform.up
    float    camForward[3];      // offset 100: mainCamera transform.forward

    float    fovDeg;             // offset 112: vertical FOV in degrees
    float    aspect;             // offset 116: camera aspect ratio
    float    nearClip;           // offset 120: near clip plane
    float    farClip;            // offset 124: far clip plane

    float    linearVel[3];       // offset 128: followingRB linear velocity or cameraVelocity (m/s)
    float    rbAngularVel[3];    // offset 140: followingRB angular velocity (world rad/s)
    float    camAngularVel[3];   // offset 152: finite-diff world angular velocity of mainCamera (rad/s)

    float    headPanDeg;         // offset 164: CameraStateManager.panView
    float    headTiltDeg;        // offset 168: CameraStateManager.tiltView
    float    lastOriginShift[3]; // offset 172: last FloatingOrigin.ShiftRoots shiftBy vector

    uint64_t hudlessTexPtr;      // offset 184: native ID3D12Resource* of URP AfterRendering HUD-less RT
    uint32_t hudlessFrame;       // offset 192: Unity Time.frameCount when hudlessTexPtr was blitted
    float    reserved[15];       // offset 196..255: zero-padded (60 bytes)
};
#pragma pack(pop)

static_assert(sizeof(NoWarpTelemetryV1) == 256, "NoWarpTelemetryV1 must be exactly 256 bytes");
static_assert(offsetof(NoWarpTelemetryV1, seq) == 0, "seq offset mismatch");
static_assert(offsetof(NoWarpTelemetryV1, qpcTimestamp) == 16, "qpcTimestamp offset mismatch");
static_assert(offsetof(NoWarpTelemetryV1, camPos) == 48, "camPos offset mismatch");
static_assert(offsetof(NoWarpTelemetryV1, linearVel) == 128, "linearVel offset mismatch");
static_assert(offsetof(NoWarpTelemetryV1, hudlessTexPtr) == 184, "hudlessTexPtr offset mismatch");
static_assert(offsetof(NoWarpTelemetryV1, reserved) == 196, "reserved offset mismatch");

// V8.1: Per-frame lock-free seqlock ring buffer keyed by Unity Time.frameCount (slot = frameIndex & 15).
// Matches Streamline's slSetConstants frame index (p.cam.index) so render-thread Present(N) and the async
// presenter retrieve exact per-frame aircraft quaternion, camera quaternion, camera world position (for 6-DoF
// low-altitude ground translation), cockpit-local head angles, originEpoch, and all 4-layer compositor RTs:
//   - hudlessTexPtr        : PostAircraftHud_RT   (AfterRendering+3, World+Cockpit+WorldMarkers+AircraftHUD, no Visor/Canvas)
//   - cockpitMaskTexPtr    : CockpitDepth_RT      (cockpitRenderer AfterRenderingOpaques, R32_SFloat, incl. own airframe/wings)
//   - preHudTexPtr         : PreHudColor_RT       (AfterRendering-1, World+Cockpit+Wings, no HUD)
//   - worldPreCockpitTexPtr: WorldPreCockpitHDR_RT(cockpitRenderer BeforeRenderingOpaques, 100% unoccluded mainCamera HDR)
//   - postWorldHudTexPtr   : PostWorldHudColor_RT (AfterRendering+1, World+Cockpit+WorldMarkers, no AircraftHUD/Visor/Canvas)
#define NO_WARP_RING_SHM_NAME_W L"Local\\NuclearOptionWarpBridge_Ring_v5"
#define NO_WARP_RING_SHM_NAME_A "Local\\NuclearOptionWarpBridge_Ring_v5"
static constexpr uint32_t NO_WARP_RING_SLOTS = 16u;
static constexpr uint32_t NO_WARP_RING_MASK  = NO_WARP_RING_SLOTS - 1u;

#pragma pack(push, 1)
struct NoWarpFrameSlotV1
{
    uint32_t seq;                   // offset 0:   per-slot seqlock (odd = writing, even = stable)
    uint32_t frameIndex;            // offset 4:   Unity Time.frameCount
    int64_t  inputQpc;              // offset 8:   QPC captured right after Rewired Update() for this frame
    int64_t  renderQpc;             // offset 16:  QPC at OnBeginCameraRendering for this frame
    float    headPanDeg;            // offset 24:  cockpit-local panView for this frame
    float    headTiltDeg;           // offset 28:  cockpit-local tiltView for this frame
    float    viewSens;              // offset 32:  effective scaled viewSensitivity for this frame
    uint32_t flags;                 // offset 36:  NO_WARP_FLAG_* bitmask for this frame
    uint64_t hudlessTexPtr;         // offset 40:  6x-ring URP AfterRendering+3 RT (World+Cockpit+WorldMarkers+AircraftHUD)
    float    aircraftRot[4];        // offset 48:  world-space cockpit/aircraft base quaternion (x, y, z, w)
    float    camRot[4];             // offset 64:  world-space mainCamera quaternion (x, y, z, w)
    uint64_t cockpitMaskTexPtr;     // offset 80:  6x-ring cockpitRenderer depth RT (R32_SFloat, cockpit+wings)
    uint32_t originEpoch;           // offset 88:  FloatingOrigin epoch for this frame
    uint32_t pad0;                  // offset 92:  alignment padding
    float    camPos[3];             // offset 96:  world-space mainCamera position (meters, same originEpoch)
    uint32_t pad1;                  // offset 108: alignment padding
    uint64_t preHudTexPtr;          // offset 112: 6x-ring URP AfterRendering-1 RT (World+Cockpit, no HUD)
    uint64_t worldPreCockpitTexPtr; // offset 120: 6x-ring cockpitRenderer BeforeRenderingOpaques HDR RT (unoccluded world)
    uint64_t postWorldHudTexPtr;    // offset 128: 6x-ring URP AfterRendering+1 RT (World+Cockpit+WorldMarkers, no AircraftHUD)
    uint64_t worldDepthTexPtr;      // offset 136: 6x-ring mainCamera AfterRenderingTransparents R32_SFloat depth RT (unoccluded outside world)
};
#pragma pack(pop)

static_assert(sizeof(NoWarpFrameSlotV1) == 144, "NoWarpFrameSlotV1 must be exactly 144 bytes");
static_assert(offsetof(NoWarpFrameSlotV1, frameIndex) == 4, "slot frameIndex offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, inputQpc) == 8, "slot inputQpc offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, headPanDeg) == 24, "slot headPanDeg offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, hudlessTexPtr) == 40, "slot hudlessTexPtr offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, aircraftRot) == 48, "slot aircraftRot offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, camRot) == 64, "slot camRot offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, cockpitMaskTexPtr) == 80, "slot cockpitMaskTexPtr offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, originEpoch) == 88, "slot originEpoch offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, camPos) == 96, "slot camPos offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, preHudTexPtr) == 112, "slot preHudTexPtr offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, worldPreCockpitTexPtr) == 120, "slot worldPreCockpitTexPtr offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, postWorldHudTexPtr) == 128, "slot postWorldHudTexPtr offset mismatch");
static_assert(offsetof(NoWarpFrameSlotV1, worldDepthTexPtr) == 136, "slot worldDepthTexPtr offset mismatch");

// v0.9.7: Live Reflex2Warp -> Unity status block (512 bytes, lock-free seqlock) so NuclearOptionWarpBridge's
// accessible in-game ATW Settings UI can show real-time health, FPS, GPU cost, and live config state without ReShade.
#define NO_WARP_STATUS_SHM_NAME_W L"Local\\NuclearOptionWarpStatus_v1"
#define NO_WARP_STATUS_MAGIC      0x53574F4Eu  // "NOWS"
#define NO_WARP_STATUS_VERSION    1u

#define NO_WARP_ST_ENABLED        (1u << 0)
#define NO_WARP_ST_WARPING        (1u << 1)
#define NO_WARP_ST_OVERLAY_SHOWN  (1u << 2)
#define NO_WARP_ST_LATEWARP_DLL   (1u << 3)
#define NO_WARP_ST_NGX_HOOKED     (1u << 4)
#define NO_WARP_ST_INPUT_ALIVE    (1u << 5)
#define NO_WARP_ST_FG_ON          (1u << 6)
#define NO_WARP_ST_FOUR_LAYER     (1u << 7)
#define NO_WARP_ST_CLEAN_WARP     (1u << 8)
#define NO_WARP_ST_RTSS_FALLBACK  (1u << 9)
#define NO_WARP_ST_CUSTOM_WARP    (1u << 10)  // v0.10.0: Owned O(1) Custom HLSL Layer-1 warper active (no Latewarp)
#define NO_WARP_ST_RENDER_HANDSHAKE (1u << 11) // v0.10.0: Deterministic Unity render-thread frame-ID handshake active
#define NO_WARP_ST_STANDALONE_HOST (1u << 12) // v0.10.2: Standalone BepInEx NoAtwNative.dll host (zero ReShade)

#pragma pack(push, 1)
struct NoWarpStatusV1 {
    uint32_t seq;                    // 0   seqlock: odd while writing, even when stable
    uint32_t magic;                  // 4   NO_WARP_STATUS_MAGIC
    uint32_t version;                // 8   NO_WARP_STATUS_VERSION
    uint32_t flags;                  // 12  NO_WARP_ST_* bitmask
    int64_t  qpcTimestamp;           // 16
    int64_t  qpcFrequency;           // 24
    float    gameFps;                // 32
    float    presentedFps;           // 36
    float    refreshHz;              // 40
    float    gpuWorkMs;              // 44
    float    gpuWaitMs;              // 48
    float    gpuWaitP90Ms;           // 52
    float    lateShare;              // 56  0..1
    float    hudCoverage;            // 60  0..1 (-1 if unknown)
    float    cleanWarpShare;         // 64  0..1 (-1 if unknown)
    int32_t  presentFpsCap;          // 68  0 = display refresh
    int32_t  cleanWarpMode;          // 72  0 = off, 1 = auto, 2 = prefer
    int32_t  presentQueuedFrames;    // 76  1..3
    int32_t  noBridgeTranslate;      // 80  0/1
    int32_t  hudPatterns;            // 84  0/1
    uint32_t configGeneration;       // 88  incremented on load/save/reload
    float    edgeBlur;               // 92  0..2
    float    latencyReduction;       // 96  0..1
    float    noBridgeMaxHorizonMs;   // 100 ms
    float    noBridgeStrength;       // 104 0..1.5
    uint32_t pad0;                   // 108
    char     stateText[96];          // 112 null-terminated UTF-8 status line
    char     iniPathUtf8[260];       // 208 null-terminated UTF-8 path to active Reflex2Warp.ini
    uint8_t  reserved[44];           // 468 -> 512 bytes exact
};
#pragma pack(pop)

static_assert(sizeof(NoWarpStatusV1) == 512, "NoWarpStatusV1 must be 512 bytes");
static_assert(offsetof(NoWarpStatusV1, stateText) == 112, "status stateText offset mismatch");
static_assert(offsetof(NoWarpStatusV1, iniPathUtf8) == 208, "status iniPathUtf8 offset mismatch");
