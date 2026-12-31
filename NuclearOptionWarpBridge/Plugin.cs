using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.InteropServices;
using BepInEx;
using BepInEx.Configuration;
using BepInEx.Logging;
using HarmonyLib;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEngine.Rendering.Universal;

namespace NuclearOptionWarpBridge
{
    [DefaultExecutionOrder(-9999)]
    [BepInPlugin("com.nuclearoption.warpbridge", "Nuclear Option Warp Bridge", "0.10.2")]
    public sealed class WarpBridgePlugin : BaseUnityPlugin
    {
        private const float MaxAngularVelRadPerSec = 4.5f;
        private const float MaxFiniteDiffDt = 0.25f;
        private const float MinFiniteDiffDt = 1e-4f;
        private const float HeadMoveThresholdDeg = 0.05f;
        private const float HeadOmegaDiffThresholdRad = 3.0f * Mathf.Deg2Rad;
        private const float StopSnapThresholdRadSqr = (0.5f * Mathf.Deg2Rad) * (0.5f * Mathf.Deg2Rad);
        private const float CamOmegaEmaAlpha = 0.82f;
        private const float CamCutAngleDeg = 45.0f;

        private static ManualLogSource _log;
#if EVAL_HARNESS
        private static Eval.EvalHarnessController _evalControllerStatic;
#endif
        private static uint _originEpoch;
        private static Vector3 _lastOriginShift;
        private static bool _originShiftedThisFrame;
        private static int _targetBaseFpsStatic;
        private static HudlessCapturePass _hudlessPassStatic;
        private static CockpitMaskCapturePass _cockpitMaskPassStatic;
        private static WorldDepthCapturePass _worldDepthPassStatic;
        private static PreHudCapturePass _preHudPassStatic;
        private static WorldPreCockpitCapturePass _worldPreCockpitPassStatic;
        private static WorldPostCapturePass _worldPostPassStatic;
        private static PostWorldHudCapturePass _postWorldHudPassStatic;
        private static AircraftHudCompositePass _aircraftHudPassStatic;
        private static HmdVisorCompositePass _hmdVisorPassStatic;
        private static HudSplitRenderPass _hudSplitPassStatic;
        private static Camera _mainCamStatic;
        private static Camera _cockpitCamStatic;
        private static Camera _hudOverlayCamStatic;
        private static volatile bool _inPlaneCockpitStatic;
        private static volatile bool _settingsUiOpenStatic;
        private static bool _loggedEnqueueErrStatic;
        private static bool _loggedCockpitMaskErrStatic;
        private static bool _fourLayerEnabledStatic = true;
        private static bool _splitVisorHmdStatic = true;
        private static bool _separateOwnAircraftStatic = true;
        private static bool _splitAircraftHudStatic = true;
        private static long _lastInputSampleQpcStatic;
        private static int _lastUpdateInputFrameStatic = -1;
        private static long _lastUpdateInputQpcStatic;
        private static float _viewSensScaleStatic = 1.0f;
        private static float _savedViewSensStatic = 0.1f;
        private static float _savedViewSmoothStatic = 0f;
        // V6.8: Nuclear Option computes panView += GetAxis("Pan View") * viewSensitivity * Time.unscaledDeltaTime,
        // so degrees-per-mouse-count scale with frame time (0.028 deg/cnt at 52 fps, 0.067 at 22 fps, 0.12 on an 82 ms hitch).
        // Reflex2Warp's linear count->angle model (calibrated at 30 fps) then over/under-rotates every infill and the next
        // real frame snaps back. Normalising to a fixed 30 fps reference makes free look framerate-independent.
        private static bool _fpsIndependentLookStatic = true;
        private const float LookReferenceDt = 1f / 30f;
        private ConfigEntry<bool> _fpsIndependentLook;
        private ConfigEntry<bool> _warpFlightHud;
        private ConfigEntry<bool> _reduceCanopyGlare;
        private ConfigEntry<bool> _fourLayerCompositor;
        private ConfigEntry<bool> _splitVisorHmd;
        private ConfigEntry<bool> _separateOwnAircraft;
        private ConfigEntry<bool> _splitAircraftHud;
        private int _lastCanopyTamedId = -1;

        private ConfigEntry<bool> _enabled;
        private ConfigEntry<bool> _verboseLogging;
        private ConfigEntry<bool> _hudlessFlipY;
        private ConfigEntry<float> _viewSensScale;
        private ConfigEntry<int> _targetBaseFps;
        private ConfigEntry<string> _menuHotkey;
        private ConfigEntry<bool> _showMenuButton;
        private ConfigEntry<bool> _showStatusHud;
        private ConfigEntry<string> _statusHudCorner;
        private ConfigEntry<bool> _firstRunHintShown;

        private AtwSettingsUi _settingsUi;
        private SharedMemoryWriter _writer;
        private Harmony _harmony;
        private HudlessCapturePass _hudlessPass;
        private CockpitMaskCapturePass _cockpitMaskPass;
        private WorldDepthCapturePass _worldDepthPass;
        private PreHudCapturePass _preHudPass;
        private WorldPreCockpitCapturePass _worldPreCockpitPass;
        private WorldPostCapturePass _worldPostPass;
        private PostWorldHudCapturePass _postWorldHudPass;
        private AircraftHudCompositePass _aircraftHudPass;
        private HmdVisorCompositePass _hmdVisorPass;
        private HudSplitRenderPass _hudSplitPass;

        // V8 / V8.1 / v0.9.7: Visor-locked PhysicalHMDCenter (Layer 31) & Aircraft-locked PhysicalHUDCenter (Layer 30) split
        // rendered via HudSplitRenderPass inside PhysicalHUDRoot.hudOverlayCamera's single cull & RenderGraph.
        private int _visorLayer = -1;
        private int _aircraftHudLayer = -1;
        private int _ownAirframeLayer = -1;
        private int _cockpitLayerIdx = 3;
        private int _hudLayerIdx = 9;
        private int _uiLayerIdx = 5;
        private RenderTexture _hmdVisorRt;
        private Transform _lastHmdCenter;
        private int _lastHmdChildCount = -1;
        private int _lastHmdLayerRefreshFrame = -1000;
        private bool _loggedVisorSplit;

        private RenderTexture _aircraftHudRt;
        private Transform _lastHudCenter;
        private int _lastHudChildCount = -1;
        private int _lastHudLayerRefreshFrame = -1000;
        private bool _loggedAircraftHudSplit;
        private int _hudRendererExcludedCamId = -1;
        private int _hudRendererExcludedMask;

        // Cached state to keep SyncHmdVisorSplit allocation-free and avoid redundant Camera.allCameras array allocations.
        private int _lastVisorSyncFrame = -1;
        private int _lastAllCamerasCount = -1;
        private int _lastAllCamsScanFrame = -1000;
        private Camera[] _tempCameras = new Camera[32];
        private Component _cachedWritePropsHudRoot;
        private Action<MaterialPropertyBlock> _cachedWritePropsDelegate;

        // V8.1 / v0.9.7: Own-aircraft render isolation with collider-aware persistent visual isolation.
        // Pure visual child meshes (no Collider, not UnitPart root) stay on Layer 29 persistently while attached in cockpit
        // (eliminating ~80-85% of per-frame native GameObject.layer mutations), while Collider/UnitPart roots restore after
        // cockpitCamRender every frame so FixedUpdate/Update physics raycasts see 100% vanilla layers.
        private struct CachedOwnRenderer
        {
            public Renderer Renderer;
            public GameObject Go;
            public int GoId;
            public UnitPart OwnerPart;
            public bool IsExteriorGlass;
            public bool NeedsPerFrameRestore;
        }
        private struct SavedGoLayer
        {
            public GameObject Go;
            public UnitPart OwnerPart;
            public int OrigLayer;
        }
        private readonly System.Collections.Generic.List<CachedOwnRenderer> _cachedOwnRenderers = new System.Collections.Generic.List<CachedOwnRenderer>(256);
        private readonly System.Collections.Generic.HashSet<int> _cachedOwnRendererIds = new System.Collections.Generic.HashSet<int>();
        private readonly System.Collections.Generic.List<Renderer> _tempRendererList = new System.Collections.Generic.List<Renderer>(128);
        private readonly System.Collections.Generic.Dictionary<int, bool> _exteriorGlassCache = new System.Collections.Generic.Dictionary<int, bool>(256);
        private readonly System.Collections.Generic.List<SavedGoLayer> _swappedOwnLayers = new System.Collections.Generic.List<SavedGoLayer>(64);
        private readonly System.Collections.Generic.HashSet<int> _swappedGoIds = new System.Collections.Generic.HashSet<int>();
        private readonly System.Collections.Generic.List<SavedGoLayer> _persistentOwnLayers = new System.Collections.Generic.List<SavedGoLayer>(256);
        private readonly System.Collections.Generic.Dictionary<int, int> _persistentOrigLayerByGoId = new System.Collections.Generic.Dictionary<int, int>(256);
        private Component _cachedOwnUnit;
        private int _cachedOwnId = -1;
        private int _cachedOwnRefreshFrame = -1000;
        private bool _ownAircraftIsolated;
        private Camera _isolatedCockpitCam;
        private float _savedCockpitNear = 0.01f;
        private float _savedCockpitFar = 5.0f;
        private bool _cockpitNearOverridden;
        private int _lastLoggedOwnIsoId = -1;
        private int _cockpitRendererMaskPatchedId = -1;
        private GameObject _suppressedPixelVignette;
        private int _lastLoggedUcavId = -1;
        private int _lastPublishedFrame = -1;
        private string _lastCockpitGateLog;
        private static MethodInfo _unitGetAllPartsMethod;
        private static FieldInfo _aircraftCockpitPartField;
        private static FieldInfo _aircraftExteriorRenderersField;
        private static FieldInfo _aircraftCanopiesField;
        private static FieldInfo _canopyFiringField;
        private static FieldInfo _canopyAttachedPartField;
        private static FieldInfo _aircraftWeaponMgrField;
        private static FieldInfo _wmHardpointSetsField;
        private static FieldInfo _hpsHardpointsField;
        private static FieldInfo _hpPartField;
        private static FieldInfo _hpPylonField;
        private static FieldInfo _hpPlugField;
        private static FieldInfo _hpSpawnedPrefabField;
        private static FieldInfo _hpTransformField;
        private static bool _ownAircraftReflectInit;

        // Cached static lookup for SceneSingleton<CameraStateManager>.i and private CameraCockpitState fields.
        private FieldInfo _csmSingletonField;
        private FieldInfo _cockpitPanField;
        private FieldInfo _cockpitTiltField;
        private Func<CameraCockpitState, float> _cockpitPanGetter;
        private Func<CameraCockpitState, float> _cockpitTiltGetter;
        private FieldInfo _cockpitPilotField;
        private FieldInfo _cockpitAircraftField;
        private FieldInfo _cockpitRbField;
        private FieldInfo _pilotDeadField;
        private FieldInfo _pilotCategoryField;
        private FieldInfo _flightHudPixelVignetteField;
        private Type _aircraftType;
        private FieldInfo _aircraftEjectedField;
        private FieldInfo _unitDisabledField;
        private PropertyInfo _gameStateProp;
        private Func<bool> _gameIsPausedGetter;
        private FieldInfo _camCtrlUiSingletonField;
        private FieldInfo _camCtrlUiIsOpenField;

        // Cached zero-allocation delegates/reflection for Free Look / virtual joystick / blocking UI.
        private static readonly object[] _freeLookArgs = { "Free Look" };
        private FieldInfo _playerInputField;
        private MethodInfo _getButtonMethod;
        private object _cachedPlayerInput;
        private Func<string, bool> _getButtonDelegate;
        private FieldInfo _flightHudSingletonField;
        private FieldInfo _vjoyPosField;
        private Func<bool> _mapMaximizedGetter;
        private Func<bool> _radialInUseGetter;
        private Func<bool> _leaderboardOpenGetter;
        private FieldInfo _headTrackerTypeField;

        private bool _hasPrevSample;
        private Quaternion _prevCamRot = Quaternion.identity;
        private Vector3 _smoothedCamOmega;
        private float _prevHeadPan;
        private float _prevHeadTilt;
        private long _prevQpc;
        private long _mouseLookGraceUntilQpc;
        private uint _prevOriginEpoch;
        private int _lastLoggedFrame = -1000;

        private void Awake()
        {
            _log = Logger;
            _enabled = Config.Bind("General", "Enabled", true, "Publish 6-DoF camera and aircraft pose telemetry to shared memory.");
            _verboseLogging = Config.Bind("General", "VerboseLogging", false, "Log periodic telemetry status messages to BepInEx/LogOutput.log.");
            _hudlessFlipY = Config.Bind("General", "HudlessFlipY", true, "Flip Y when capturing URP AfterRendering HUD-less color target.");
            _viewSensScale = Config.Bind("General", "ViewSensitivityScale", 1.0f, "In-memory multiplier on cockpit Free Look viewSensitivity (1.0 = game default; e.g. 0.25 if using 4x mouse DPI). Auto-synced to Reflex2Warp.");
            _viewSensScaleStatic = Mathf.Clamp(_viewSensScale.Value, 0.05f, 4.0f);
            _viewSensScale.SettingChanged += (_, __) => { _viewSensScaleStatic = Mathf.Clamp(_viewSensScale.Value, 0.05f, 4.0f); };
            _fpsIndependentLook = Config.Bind("General", "FramerateIndependentMouseLook", true, "Make cockpit Free Look turn a fixed angle per mouse count at any FPS (matches the capped-30 FPS feel). Required for stutter-free ATW at variable FPS. Note: gamepad/hat view panning becomes framerate-dependent while enabled.");
            _fpsIndependentLookStatic = _fpsIndependentLook.Value;
            _fpsIndependentLook.SettingChanged += (_, __) => { _fpsIndependentLookStatic = _fpsIndependentLook.Value; };
            _warpFlightHud = Config.Bind("General", "WarpFlightHud", true, "Capture HUD-less RT right after HUDUnifiedGlowPass (AfterRendering+1) so world-aligned flight HUD (pitch ladder, velocity vector, 3D HUD, target boxes) warps smoothly at 120 Hz with the world while corner Canvas UI (minimap, flares, capacitor, chat) stays 100% locked.");
            _reduceCanopyGlare = Config.Bind("General", "ReduceCanopyGlare", true, "Tame harsh specular sunlight reflections on transparent cockpit canopy glass so they do not shear/artifact when the outside world reprojects at 120 Hz.");
            _fourLayerCompositor = Config.Bind("General", "FourLayerCompositor", true, "V8: Capture unoccluded pre-cockpit outside world + pre-HUD cockpit + post-world-HUD layers so canopy bars have zero shimmer, HUD never shears over canopy bars, and 6-DoF sideways ground translation stays active during Free Look.");
            _splitVisorHmd = Config.Bind("General", "SplitVisorHmd", true, "V8: Separate camera-locked PhysicalHMDCenter (target designator & docked visor info) into the 0-DoF static UI layer so it never stutters during Free Look while world-locked HUD & target boxes warp at 120 Hz.");
            _separateOwnAircraft = Config.Bind("General", "SeparateOwnAircraft", true, "V8.1: Hide the player's entire own aircraft (canopy frames, dash bezels, emergency handles, fuselage, nose, wings, pylons) from mainCamera during cockpit rendering and draw it on cockpitRenderer into Layer 2, eliminating both cockpit ghosting/artifacts and wing 6-DoF stutter.");
            _splitAircraftHud = Config.Bind("General", "SplitAircraftHud", true, "V8.1: Separate aircraft-locked PhysicalHUDCenter (nose HUD text, gauges, arcs, compass, pitch ladder, undocked readouts) into Layer 2 (to_drawn_head) while keeping world-locked enemy markers & flight path marker in Layer 3 (to_drawn_hud).");
            _fourLayerEnabledStatic = _fourLayerCompositor.Value;
            _splitVisorHmdStatic = _splitVisorHmd.Value;
            _separateOwnAircraftStatic = _separateOwnAircraft.Value;
            _splitAircraftHudStatic = _splitAircraftHud.Value;
            _cockpitLayerIdx = LayerMask.NameToLayer("Cockpit");
            if (_cockpitLayerIdx < 0) _cockpitLayerIdx = 3;
            _hudLayerIdx = LayerMask.NameToLayer("HUD");
            if (_hudLayerIdx < 0) _hudLayerIdx = 9;
            _uiLayerIdx = LayerMask.NameToLayer("UI");
            if (_uiLayerIdx < 0) _uiLayerIdx = 5;
            _fourLayerCompositor.SettingChanged += (_, __) =>
            {
                _fourLayerEnabledStatic = _fourLayerCompositor.Value;
                if (!_fourLayerEnabledStatic) { EndOwnAircraftIsolation(restorePersistent: true); RestoreAircraftHudLayer(); }
                _hudlessPass?.SetWarpFlightHud(_warpFlightHud.Value, _fourLayerEnabledStatic && _splitAircraftHudStatic);
            };
            _splitVisorHmd.SettingChanged += (_, __) => { _splitVisorHmdStatic = _splitVisorHmd.Value; if (!_splitVisorHmdStatic) RestoreHmdCenterLayer(); };
            _separateOwnAircraft.SettingChanged += (_, __) => { _separateOwnAircraftStatic = _separateOwnAircraft.Value; if (!_separateOwnAircraftStatic) EndOwnAircraftIsolation(restorePersistent: true); };
            _splitAircraftHud.SettingChanged += (_, __) =>
            {
                _splitAircraftHudStatic = _splitAircraftHud.Value;
                if (!_splitAircraftHudStatic) RestoreAircraftHudLayer();
                _hudlessPass?.SetWarpFlightHud(_warpFlightHud.Value, _fourLayerEnabledStatic && _splitAircraftHudStatic);
            };
            _targetBaseFps = Config.Bind("Performance", "TargetBaseFps", 0, "Optional base render FPS cap (e.g. 60) to reserve GPU headroom for Async ATW. 0 = uncapped.");
            _targetBaseFpsStatic = _targetBaseFps.Value;
            _targetBaseFps.SettingChanged += (_, __) =>
            {
                _targetBaseFpsStatic = _targetBaseFps.Value;
                if (_targetBaseFpsStatic > 0) ApplyFrameCap();
                else Application.targetFrameRate = -1;
            };
            _menuHotkey = Config.Bind("UI", "MenuHotkey", "F9", "Hotkey to open/close the in-game ATW Settings & Preflight Health UI (F9, F8, Insert, End, or None).");
            _showMenuButton = Config.Bind("UI", "ShowMenuButton", true, "Show an unobtrusive 'ATW Settings [F9]' pill button at the top of the Main Menu and Pause Menu (always hidden while flying).");
            _showStatusHud = Config.Bind("UI", "ShowStatusHud", true, "Show a compact corner indicator in flight showing when ATW is actively warping frames, in Standby, or Off.");
            _statusHudCorner = Config.Bind("UI", "StatusHudCorner", "TopRight", "Corner for the live ATW status indicator (TopRight, TopLeft, BottomRight, BottomLeft).");
            _firstRunHintShown = Config.Bind("UI", "FirstRunHintShown", false, "Set to true automatically after the first-run ATW Settings banner is dismissed or opened.");
            _settingsUi = new AtwSettingsUi(new AtwSettingsUi.BridgeBindings
            {
                BridgeEnabled = _enabled,
                TargetBaseFps = _targetBaseFps,
                ViewSensScale = _viewSensScale,
                FpsIndependentLook = _fpsIndependentLook,
                ReduceCanopyGlare = _reduceCanopyGlare,
                MenuHotkey = _menuHotkey,
                ShowMenuButton = _showMenuButton,
                ShowStatusHud = _showStatusHud,
                StatusHudCorner = _statusHudCorner,
                FirstRunHintShown = _firstRunHintShown,
                SaveConfig = () => Config.Save(),
                OnOpenStateChanged = open => { _settingsUiOpenStatic = open; }
            }, _log);
            _hudlessPass = new HudlessCapturePass(msg => _log.LogInfo(msg), _warpFlightHud.Value, _fourLayerEnabledStatic && _splitAircraftHudStatic) { FlipY = _hudlessFlipY.Value };
            _hudlessPassStatic = _hudlessPass;
            _warpFlightHud.SettingChanged += (_, __) => { _hudlessPass?.SetWarpFlightHud(_warpFlightHud.Value, _fourLayerEnabledStatic && _splitAircraftHudStatic); };
            _reduceCanopyGlare.SettingChanged += (_, __) => { _lastCanopyTamedId = -1; };
            _cockpitMaskPass = new CockpitMaskCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value };
            _cockpitMaskPassStatic = _cockpitMaskPass;
            _worldDepthPass = new WorldDepthCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value };
            _worldDepthPassStatic = _worldDepthPass;
            _preHudPass = new PreHudCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value };
            _preHudPassStatic = _preHudPass;
            _worldPreCockpitPass = new WorldPreCockpitCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value };
            _worldPreCockpitPassStatic = _worldPreCockpitPass;
            _worldPostPass = new WorldPostCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value, FallbackHdrPass = _worldPreCockpitPass };
            _worldPostPassStatic = _worldPostPass;
            _postWorldHudPass = new PostWorldHudCapturePass(msg => _log.LogInfo(msg)) { FlipY = _hudlessFlipY.Value };
            _postWorldHudPassStatic = _postWorldHudPass;
            _aircraftHudPass = new AircraftHudCompositePass(msg => _log.LogInfo(msg));
            _aircraftHudPassStatic = _aircraftHudPass;
            _hmdVisorPass = new HmdVisorCompositePass(msg => _log.LogInfo(msg));
            _hmdVisorPassStatic = _hmdVisorPass;
            _hudSplitPass = new HudSplitRenderPass(msg => _log.LogInfo(msg));
            _hudSplitPassStatic = _hudSplitPass;
            _hudlessFlipY.SettingChanged += (_, __) =>
            {
                if (_hudlessPass != null) _hudlessPass.FlipY = _hudlessFlipY.Value;
                if (_cockpitMaskPass != null) _cockpitMaskPass.FlipY = _hudlessFlipY.Value;
                if (_worldDepthPass != null) _worldDepthPass.FlipY = _hudlessFlipY.Value;
                if (_preHudPass != null) _preHudPass.FlipY = _hudlessFlipY.Value;
                if (_worldPreCockpitPass != null) _worldPreCockpitPass.FlipY = _hudlessFlipY.Value;
                if (_worldPostPass != null) _worldPostPass.FlipY = _hudlessFlipY.Value;
                if (_postWorldHudPass != null) _postWorldHudPass.FlipY = _hudlessFlipY.Value;
            };

            _csmSingletonField = typeof(SceneSingleton<CameraStateManager>).GetField("i", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
            if (_csmSingletonField == null)
            {
                _log.LogError("Failed to resolve SceneSingleton<CameraStateManager>.i; WarpBridge disabled.");
                return;
            }

            _cockpitPanField = typeof(CameraCockpitState).GetField("panView", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            _cockpitTiltField = typeof(CameraCockpitState).GetField("tiltView", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            _cockpitPanGetter = CreateFieldGetter<CameraCockpitState, float>(_cockpitPanField);
            _cockpitTiltGetter = CreateFieldGetter<CameraCockpitState, float>(_cockpitTiltField);
            _cockpitPilotField = typeof(CameraCockpitState).GetField("pilot", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            _cockpitAircraftField = typeof(CameraCockpitState).GetField("aircraft", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            _cockpitRbField = typeof(CameraCockpitState).GetField("cockpitRB", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            if (_cockpitPilotField != null)
            {
                _pilotDeadField = _cockpitPilotField.FieldType.GetField("dead", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                _pilotCategoryField = _cockpitPilotField.FieldType.GetField("category", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            }

            const BindingFlags AnyFlags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
            _playerInputField = typeof(GameManager).GetField("playerInput", AnyFlags);
            if (_playerInputField != null)
            {
                _getButtonMethod = _playerInputField.FieldType.GetMethod("GetButton", AnyFlags, null, new[] { typeof(string) }, null);
            }
            _flightHudSingletonField = typeof(SceneSingleton<FlightHud>).GetField("i", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
            _vjoyPosField = typeof(FlightHud).GetField("virtualJoystickPos", AnyFlags);
            _flightHudPixelVignetteField = typeof(FlightHud).GetField("pixelVignette", AnyFlags);
            _gameStateProp = typeof(GameManager).GetProperty("gameState", AnyFlags);
            PropertyInfo pausedProp = typeof(GameplayUI).GetProperty("GameIsPaused", AnyFlags);
            if (pausedProp?.GetGetMethod(true) != null)
                _gameIsPausedGetter = (Func<bool>)Delegate.CreateDelegate(typeof(Func<bool>), pausedProp.GetGetMethod(true), false);
            _camCtrlUiSingletonField = typeof(SceneSingleton<CameraControlUI>).GetField("i", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
            _camCtrlUiIsOpenField = typeof(CameraControlUI).GetField("isOpen", AnyFlags);
            _aircraftType = typeof(CameraStateManager).Assembly.GetType("Aircraft");
            Type unitType = typeof(CameraStateManager).Assembly.GetType("Unit");
            if (_aircraftType != null) _aircraftEjectedField = _aircraftType.GetField("ejected", AnyFlags);
            if (unitType != null) _unitDisabledField = unitType.GetField("disabled", AnyFlags);
            PropertyInfo mapMaximizedProp = typeof(DynamicMap).GetProperty("mapMaximized", AnyFlags);
            if (mapMaximizedProp?.GetGetMethod(true) != null)
                _mapMaximizedGetter = (Func<bool>)Delegate.CreateDelegate(typeof(Func<bool>), mapMaximizedProp.GetGetMethod(true), false);
            MethodInfo radialInUseMethod = typeof(RadialMenuMain).GetMethod("IsInUse", AnyFlags, null, Type.EmptyTypes, null);
            if (radialInUseMethod != null)
                _radialInUseGetter = (Func<bool>)Delegate.CreateDelegate(typeof(Func<bool>), radialInUseMethod, false);
            MethodInfo leaderboardOpenMethod = typeof(NuclearOption.UI.LeaderboardMenu).GetMethod("IsOpen", AnyFlags, null, Type.EmptyTypes, null);
            if (leaderboardOpenMethod != null)
                _leaderboardOpenGetter = (Func<bool>)Delegate.CreateDelegate(typeof(Func<bool>), leaderboardOpenMethod, false);
            _headTrackerTypeField = typeof(PlayerSettings).GetField("headTrackerType", AnyFlags);

            _writer = new SharedMemoryWriter();
            if (!_writer.Open(out string error))
            {
                _log.LogError($"SharedMemoryWriter.Open failed: {error}");
                _writer.Dispose();
                _writer = null;
                return;
            }

            // v0.10.2 Phase 3: Auto-load standalone NoAtwNative.dll directly from BepInEx (zero ReShade required).
            // Automatically yields if legacy ReShade reflex2warp.addon64 is already loaded in the process.
            TryLoadStandaloneNativeRuntime();

            try
            {
                _harmony = Harmony.CreateAndPatchAll(typeof(FloatingOriginPatch), "com.nuclearoption.warpbridge");
                _harmony.PatchAll(typeof(LimitFrameRatePatch));
                _harmony.PatchAll(typeof(AddRenderPassesPatch));
                _harmony.PatchAll(typeof(CockpitInputSamplePatch));
                _harmony.PatchAll(typeof(CursorManagerSetVisiblePatch));
                _harmony.PatchAll(typeof(CursorManagerRefreshPatch));
                TryPatchNuclearDlssBuildScene();
            }
            catch (Exception ex)
            {
                _log.LogWarning($"Failed to apply Harmony patches: {ex.Message}");
            }

            RenderPipelineManager.beginCameraRendering += OnBeginCameraRendering;
            RenderPipelineManager.endCameraRendering += OnEndCameraRendering;
            ApplyFrameCap();
#if EVAL_HARNESS
            _evalControllerStatic = new Eval.EvalHarnessController(_harmony, _log, _writer.QpcFrequency);
#endif
            _log.LogInfo($"Nuclear Option Warp Bridge v0.10.2 (Phase 3: Standalone Zero-ReShade NoAtwNative.dll + O(1) HLSL Layer-1 ATW + Direct Render-Thread Handshake + 4-Layer 3D Cockpit Env) initialized. SHM={NoWarpConstants.SharedMemoryName}, Ring={NoWarpConstants.RingSharedMemoryName} ({NoWarpConstants.RingSlots}x{NoWarpConstants.ExpectedRingSlotSize}B), QPC={_writer.QpcFrequency} Hz, TargetBaseFps={_targetBaseFpsStatic}, HudlessFlipY={_hudlessFlipY.Value}, FpsIndepLook={_fpsIndependentLookStatic}, WarpFlightHud={_warpFlightHud.Value}, ReduceCanopyGlare={_reduceCanopyGlare.Value}, FourLayer={_fourLayerEnabledStatic}, SplitVisorHmd={_splitVisorHmdStatic}, SeparateOwnAircraft={_separateOwnAircraftStatic}, SplitAircraftHud={_splitAircraftHudStatic}.");
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr GetModuleHandleW(string lpModuleName);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibraryW(string lpLibFileName);

        [DllImport("kernel32.dll", CharSet = CharSet.Ansi, SetLastError = true)]
        private static extern IntPtr GetProcAddress(IntPtr hModule, string procName);

        [UnmanagedFunctionPointer(CallingConvention.StdCall, CharSet = CharSet.Unicode)]
        private delegate int NoAtwInitDelegate(string gameRootDir);

        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate void NoAtwShutdownDelegate();

        private static IntPtr _nativeModuleHandle = IntPtr.Zero;
        private static NoAtwShutdownDelegate _nativeShutdownFn;

        private void TryLoadStandaloneNativeRuntime()
        {
            try
            {
                if (GetModuleHandleW("reflex2warp.addon64") != IntPtr.Zero)
                {
                    _log.LogInfo("v0.10.2 Native loader: ReShade add-on reflex2warp.addon64 already loaded; running in ReShade compatibility mode.");
                    return;
                }

                string gameRoot = Directory.GetParent(Application.dataPath)?.FullName ?? Directory.GetCurrentDirectory();
                string asmDir = Path.GetDirectoryName(typeof(WarpBridgePlugin).Assembly.Location) ?? string.Empty;
                string[] candidates =
                {
                    Path.Combine(asmDir, "NoAtwNative.dll"),
                    Path.Combine(gameRoot, "BepInEx", "plugins", "NuclearOptionWarpBridge", "NoAtwNative.dll"),
                    Path.Combine(gameRoot, "NoAtwNative.dll")
                };

                string dllPath = null;
                foreach (string c in candidates)
                {
                    if (!string.IsNullOrEmpty(c) && File.Exists(c))
                    {
                        dllPath = c;
                        break;
                    }
                }

                if (string.IsNullOrEmpty(dllPath))
                {
                    _log.LogWarning("v0.10.2 Native loader: NoAtwNative.dll not found next to NuclearOptionWarpBridge.dll or in game root.");
                    return;
                }

                IntPtr mod = GetModuleHandleW("NoAtwNative.dll");
                if (mod == IntPtr.Zero)
                {
                    mod = LoadLibraryW(dllPath);
                }
                if (mod == IntPtr.Zero)
                {
                    int err = Marshal.GetLastWin32Error();
                    _log.LogError($"v0.10.2 Native loader: LoadLibraryW('{dllPath}') failed (Win32 error {err}).");
                    return;
                }

                _nativeModuleHandle = mod;
                IntPtr initPtr = GetProcAddress(mod, "NoAtwInit");
                IntPtr shutPtr = GetProcAddress(mod, "NoAtwShutdown");
                if (shutPtr != IntPtr.Zero)
                    _nativeShutdownFn = (NoAtwShutdownDelegate)Marshal.GetDelegateForFunctionPointer(shutPtr, typeof(NoAtwShutdownDelegate));

                if (initPtr == IntPtr.Zero)
                {
                    _log.LogError($"v0.10.2 Native loader: NoAtwInit export missing in '{dllPath}'.");
                    return;
                }

                var initFn = (NoAtwInitDelegate)Marshal.GetDelegateForFunctionPointer(initPtr, typeof(NoAtwInitDelegate));
                int ok = initFn(gameRoot);
                if (ok != 0)
                    _log.LogInfo($"v0.10.2 Standalone native ATW runtime initialized: '{dllPath}' (zero ReShade, zero DLSS/NGX).");
                else
                    _log.LogWarning($"v0.10.2 NoAtwInit returned 0 for '{dllPath}' — check NoAtwNative.log in game folder.");
            }
            catch (Exception ex)
            {
                _log.LogError($"v0.10.2 Native loader exception: {ex}");
            }
        }

        private static Func<TTarget, TField> CreateFieldGetter<TTarget, TField>(FieldInfo field) where TTarget : class
        {
            if (field == null || field.FieldType != typeof(TField)) return null;
            try
            {
                var dm = new DynamicMethod($"Get_{typeof(TTarget).Name}_{field.Name}", typeof(TField), new[] { typeof(TTarget) }, typeof(TTarget), true);
                ILGenerator il = dm.GetILGenerator();
                il.Emit(OpCodes.Ldarg_0);
                il.Emit(OpCodes.Ldfld, field);
                il.Emit(OpCodes.Ret);
                return (Func<TTarget, TField>)dm.CreateDelegate(typeof(Func<TTarget, TField>));
            }
            catch
            {
                return null;
            }
        }

        private void Start()
        {
            if (!_dlssPatched)
                TryPatchNuclearDlssBuildScene();
        }

        private static FieldInfo _dlssWorldColorFrameField;
        private static FieldInfo _dlssCockpitFrameField;
        private static bool _dlssPatched;
        private static bool _dlssChecked;

        private void TryPatchNuclearDlssBuildScene()
        {
            if (_dlssPatched || _dlssChecked || _harmony == null) return;
            _dlssChecked = true;
            try
            {
                Type dlssType = null;
                foreach (Assembly asm in AppDomain.CurrentDomain.GetAssemblies())
                {
                    if (asm.GetName().Name.IndexOf("NuclearOptionDLSS", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        dlssType = asm.GetType("NuclearDLSS", false);
                        if (dlssType != null) break;
                    }
                }
                if (dlssType == null) return;
                const BindingFlags AnyFlags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                MethodInfo buildScene = dlssType.GetMethod("BuildScene", AnyFlags);
                _dlssWorldColorFrameField = dlssType.GetField("worldColorFrame", AnyFlags);
                _dlssCockpitFrameField = dlssType.GetField("cockpitFrame", AnyFlags);
                if (buildScene == null || _dlssWorldColorFrameField == null || _dlssCockpitFrameField == null)
                    return;

                MethodInfo transpiler = typeof(WarpBridgePlugin).GetMethod(nameof(NuclearDlssBuildSceneTranspiler), BindingFlags.Static | BindingFlags.NonPublic);
                _harmony.Patch(buildScene, transpiler: new HarmonyMethod(transpiler));
                _dlssPatched = true;
                _log?.LogInfo("V9.6 Patched NuclearDLSS.BuildScene to preserve Stage 0 Main Camera worldColor on non-cockpit cameras (fixes black screen / stale cockpit on menus & external cam).");
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"V9.6 TryPatchNuclearDlssBuildScene failed: {ex.Message}");
            }
        }

        private static bool ShouldPreserveSavedWorldColor(object dlssSelf, int frame)
        {
            if (dlssSelf == null || _dlssWorldColorFrameField == null || _dlssCockpitFrameField == null)
                return false;
            int wcf = (int)_dlssWorldColorFrameField.GetValue(dlssSelf);
            int cpf = (int)_dlssCockpitFrameField.GetValue(dlssSelf);
            return wcf == frame && cpf != frame;
        }

        private static IEnumerable<CodeInstruction> NuclearDlssBuildSceneTranspiler(IEnumerable<CodeInstruction> instructions)
        {
            var list = new List<CodeInstruction>(instructions);
            MethodInfo helper = typeof(WarpBridgePlugin).GetMethod(nameof(ShouldPreserveSavedWorldColor), BindingFlags.Static | BindingFlags.NonPublic);
            bool patched = false;

            // Locate in NuclearDLSS.BuildScene:
            //   ldloc.2; brtrue(.s) skipLabel; ... ldarg.0; ldarg.1; callvirt RTHandle::get_nameID(); ldloc.0; ldfld NuclearDLSS::color; ... callvirt CommandBuffer::Blit(...)
            // When Main Camera Stage 0 already copied the rendered 3D scene into NuclearDLSS.color (worldColorFrame == frame)
            // and cockpitRenderer did not run (cockpitFrame != frame — menus, Aircraft Selection, Change Cam / external cam),
            // skip overwriting NuclearDLSS.color with postProcessingRenderer's blank/pooled overlay RT!
            for (int i = 0; i < list.Count; i++)
            {
                if (list[i].opcode == OpCodes.Ldfld &&
                    list[i].operand is FieldInfo fi &&
                    fi.Name == "color" &&
                    fi.DeclaringType != null &&
                    fi.DeclaringType.Name == "NuclearDLSS")
                {
                    bool hasBlitAfter = false;
                    for (int j = i + 1; j < list.Count && j <= i + 8; j++)
                    {
                        if (list[j].opcode == OpCodes.Callvirt &&
                            list[j].operand is MethodInfo mi &&
                            mi.Name == "Blit")
                        {
                            hasBlitAfter = true;
                            break;
                        }
                    }
                    if (!hasBlitAfter) continue;

                    // Look backwards for `ldloc.2; brtrue(.s) skipLabel`
                    for (int k = i - 1; k >= 1 && k >= i - 18; k--)
                    {
                        if ((list[k].opcode == OpCodes.Brtrue_S || list[k].opcode == OpCodes.Brtrue) &&
                            list[k].operand is Label skipLabel &&
                            list[k - 1].opcode == OpCodes.Ldloc_2)
                        {
                            var inject = new[]
                            {
                                new CodeInstruction(OpCodes.Ldloc_0),
                                new CodeInstruction(OpCodes.Ldloc_1),
                                new CodeInstruction(OpCodes.Call, helper),
                                new CodeInstruction(OpCodes.Brtrue, skipLabel)
                            };
                            list.InsertRange(k + 1, inject);
                            patched = true;
                            break;
                        }
                    }
                    if (patched) break;
                }
            }

            if (!patched)
                _log?.LogWarning("V9.6 NuclearDlssBuildSceneTranspiler: target Blit pattern not found; leaving BuildScene unmodified.");

            return list;
        }

        private static void ApplyFrameCap()
        {
            if (_targetBaseFpsStatic > 0)
            {
                QualitySettings.vSyncCount = 0;
                Application.targetFrameRate = _targetBaseFpsStatic;
            }
        }

        private bool IsGameplaySessionState()
        {
            if (_gameStateProp == null) return true;
            try
            {
                int gs = Convert.ToInt32(_gameStateProp.GetValue(null, null));
                return gs == 1 || gs == 2; // SinglePlayer = 1, Multiplayer = 2
            }
            catch { return true; }
        }

        private bool IsUiBlocking()
        {
            if (_settingsUiOpenStatic || Cursor.visible || !GameManager.flightControlsEnabled)
                return true;
            try
            {
                if (_gameIsPausedGetter != null && _gameIsPausedGetter()) return true;
                if (_mapMaximizedGetter != null && _mapMaximizedGetter()) return true;
                if (_radialInUseGetter != null && _radialInUseGetter()) return true;
                if (_leaderboardOpenGetter != null && _leaderboardOpenGetter()) return true;
                if (_camCtrlUiSingletonField != null && _camCtrlUiIsOpenField != null)
                {
                    object ccui = _camCtrlUiSingletonField.GetValue(null);
                    if (ccui != null && (bool)_camCtrlUiIsOpenField.GetValue(ccui)) return true;
                }
            }
            catch { }
            return false;
        }

        private bool EvaluateInLiveCockpit(CameraStateManager csm, out Component followAc, out Rigidbody rb, out bool isMechanicalPilot)
        {
            followAc = null;
            rb = null;
            isMechanicalPilot = false;
            if (csm == null || !IsGameplaySessionState()) return false;
            if ((int)CameraStateManager.cameraMode != (int)CameraMode.cockpit) return false;
            if (csm.cockpitState == null || csm.currentState != csm.cockpitState) return false;

            if (_cockpitAircraftField != null)
            {
                try { followAc = _cockpitAircraftField.GetValue(csm.cockpitState) as Component; } catch { }
            }
            if (followAc == null && _followingUnitField != null)
                followAc = _followingUnitField.GetValue(csm) as Component;
            if (followAc == null || (_aircraftType != null && !_aircraftType.IsInstanceOfType(followAc)))
                return false;

            try
            {
                if (_unitDisabledField != null && (bool)_unitDisabledField.GetValue(followAc)) return false;
                if (_aircraftEjectedField != null && (bool)_aircraftEjectedField.GetValue(followAc)) return false;
            }
            catch { }

            if (_cockpitPilotField != null)
            {
                object pilotObj = _cockpitPilotField.GetValue(csm.cockpitState);
                if (pilotObj != null)
                {
                    if (_pilotDeadField != null && (bool)_pilotDeadField.GetValue(pilotObj))
                        return false;
                    if (_pilotCategoryField != null)
                    {
                        try { isMechanicalPilot = Convert.ToInt32(_pilotCategoryField.GetValue(pilotObj)) == 1; } catch { }
                    }
                }
            }

            rb = csm.followingRB;
            if (rb == null && _cockpitRbField != null)
            {
                try { rb = _cockpitRbField.GetValue(csm.cockpitState) as Rigidbody; } catch { }
            }
            return rb != null;
        }

        private void RestorePixelVignetteIfSuppressed()
        {
            if (_suppressedPixelVignette != null)
            {
                try { _suppressedPixelVignette.SetActive(true); } catch { }
                _suppressedPixelVignette = null;
            }
        }

        private unsafe void PublishInactive(int camMode = -1)
        {
            _inPlaneCockpitStatic = false;
            _mainCamStatic = null;
            _cockpitCamStatic = null;
            _hudOverlayCamStatic = null;
            _hasPrevSample = false;
            _smoothedCamOmega = Vector3.zero;
            if (_ownAircraftIsolated || _persistentOwnLayers.Count > 0) EndOwnAircraftIsolation(restorePersistent: true);
            if (_hudSplitPass != null)
            {
                _hudSplitPass.AircraftHudTarget = null;
                _hudSplitPass.AircraftHudLayerMask = 0;
                _hudSplitPass.VisorTarget = null;
                _hudSplitPass.VisorLayerMask = 0;
            }
            if (_hmdVisorPass != null) _hmdVisorPass.VisorTexture = null;
            if (_aircraftHudPass != null) _aircraftHudPass.HudTexture = null;
            RestorePixelVignetteIfSuppressed();
            if (_writer == null || !_writer.IsOpen) return;
            SharedMemoryWriter.QueryPerformanceCounter(out long qpcNow);
            NoWarpTelemetryV1 pkt = default;
            pkt.Magic = NoWarpConstants.Magic;
            pkt.Version = NoWarpConstants.Version;
            pkt.Flags = 0u; // Strictly inactive + AllowOverlay=0 so reflex2warp hides overlay immediately!
            pkt.QpcTimestamp = qpcNow;
            pkt.QpcFrequency = _writer.QpcFrequency;
            pkt.FrameIndex = unchecked((uint)Time.frameCount);
            pkt.OriginEpoch = _originEpoch;
            pkt.CameraMode = camMode;
            pkt.DeltaTime = Time.unscaledDeltaTime;
            _writer.Write(ref pkt);
            _lastPublishedFrame = Time.frameCount;
        }

        private void Update()
        {
            // Safety fallback: ensure own-aircraft layers are always restored before physics/gameplay if cockpitCam skipped a frame.
            if (_ownAircraftIsolated)
                EndOwnAircraftIsolation();

            // V6.2: Execution order -9999 runs immediately after Rewired InputManager (-10000) polls raw mouse input,
            // before variable MP Update/AI/network scripts and LateUpdate run.
            SharedMemoryWriter.QueryPerformanceCounter(out long q);
            _lastUpdateInputQpcStatic = q;
            _lastUpdateInputFrameStatic = Time.frameCount;

            if (_targetBaseFpsStatic > 0 && Application.targetFrameRate != _targetBaseFpsStatic)
            {
                ApplyFrameCap();
            }

            if (_settingsUi != null)
            {
                bool paused = false;
                try { paused = _gameIsPausedGetter != null && _gameIsPausedGetter(); } catch { }
                _settingsUi.Update(_inPlaneCockpitStatic, paused);
                _settingsUiOpenStatic = _settingsUi.IsOpen;
            }
#if EVAL_HARNESS
            _evalControllerStatic?.OnUpdate(_inPlaneCockpitStatic);
#endif
        }

        private void OnGUI()
        {
            if (_settingsUi == null) return;
            bool paused = false;
            try { paused = _gameIsPausedGetter != null && _gameIsPausedGetter(); } catch { }
            _settingsUi.OnGUI(_inPlaneCockpitStatic, paused);
        }

        private void LateUpdate()
        {
            if (_settingsUiOpenStatic)
            {
                if (!Cursor.visible) Cursor.visible = true;
                if (Cursor.lockState != CursorLockMode.None) Cursor.lockState = CursorLockMode.None;
            }
            if (_writer == null || !_writer.IsOpen) return;
            if (!_enabled.Value || !IsGameplaySessionState())
            {
                PublishInactive(-1);
                return;
            }
            CameraStateManager csm = _csmSingletonField != null ? _csmSingletonField.GetValue(null) as CameraStateManager : null;
            if (csm == null || csm.mainCamera == null || !csm.mainCamera.enabled || !csm.mainCamera.gameObject.activeInHierarchy)
            {
                PublishInactive(-1);
                return;
            }
            if (EvaluateInLiveCockpit(csm, out _, out _, out _))
            {
                // Set active before HmdVisorLateSync (+10000) and HUDOverlayCamera (depth -2) run this frame.
                _inPlaneCockpitStatic = true;
            }
            else
            {
                PublishInactive((int)CameraStateManager.cameraMode);
            }
        }

        private void OnDestroy()
        {
            try
            {
                _nativeShutdownFn?.Invoke();
                _nativeShutdownFn = null;
            }
            catch { }
            _inPlaneCockpitStatic = false;
            _settingsUiOpenStatic = false;
            if (_settingsUi != null)
            {
                _settingsUi.Dispose();
                _settingsUi = null;
            }
            RestorePixelVignetteIfSuppressed();
            RenderPipelineManager.beginCameraRendering -= OnBeginCameraRendering;
            RenderPipelineManager.endCameraRendering -= OnEndCameraRendering;
            EndOwnAircraftIsolation(restorePersistent: true);

            if (_harmony != null)
            {
                _harmony.UnpatchSelf();
                _harmony = null;
            }

            _hudlessPassStatic = null;
            _cockpitMaskPassStatic = null;
            _worldDepthPassStatic = null;
            _preHudPassStatic = null;
            _worldPreCockpitPassStatic = null;
            _worldPostPassStatic = null;
            _postWorldHudPassStatic = null;
            _aircraftHudPassStatic = null;
            _hmdVisorPassStatic = null;
            _hudSplitPassStatic = null;
            _mainCamStatic = null;
            _cockpitCamStatic = null;
            _hudOverlayCamStatic = null;
            RestoreHmdCenterLayer();
            RestoreAircraftHudLayer();
            if (_hmdVisorRt != null)
            {
                _hmdVisorRt.Release();
                UnityEngine.Object.Destroy(_hmdVisorRt);
                _hmdVisorRt = null;
            }
            if (_aircraftHudRt != null)
            {
                _aircraftHudRt.Release();
                UnityEngine.Object.Destroy(_aircraftHudRt);
                _aircraftHudRt = null;
            }
            if (_hudSplitPass != null)
            {
                _hudSplitPass.Dispose();
                _hudSplitPass = null;
            }
            if (_hudlessPass != null)
            {
                _hudlessPass.Dispose();
                _hudlessPass = null;
            }
            if (_cockpitMaskPass != null)
            {
                _cockpitMaskPass.Dispose();
                _cockpitMaskPass = null;
            }
            if (_worldDepthPass != null)
            {
                _worldDepthPass.Dispose();
                _worldDepthPass = null;
            }
            if (_preHudPass != null)
            {
                _preHudPass.Dispose();
                _preHudPass = null;
            }
            if (_worldPreCockpitPass != null)
            {
                _worldPreCockpitPass.Dispose();
                _worldPreCockpitPass = null;
            }
            if (_worldPostPass != null)
            {
                _worldPostPass.Dispose();
                _worldPostPass = null;
            }
            if (_postWorldHudPass != null)
            {
                _postWorldHudPass.Dispose();
                _postWorldHudPass = null;
            }
            if (_aircraftHudPass != null)
            {
                _aircraftHudPass.Dispose();
                _aircraftHudPass = null;
            }
            if (_hmdVisorPass != null)
            {
                _hmdVisorPass.Dispose();
                _hmdVisorPass = null;
            }

            if (_writer != null)
            {
                _writer.Dispose();
                _writer = null;
            }
#if EVAL_HARNESS
            _evalControllerStatic?.Dispose();
            _evalControllerStatic = null;
#endif
        }

        private void OnEndCameraRendering(ScriptableRenderContext context, Camera camera)
        {
            if (_ownAircraftIsolated && camera != null && ReferenceEquals(camera, _isolatedCockpitCam))
            {
                EndOwnAircraftIsolation();
            }
#if EVAL_HARNESS
            uint endFrame = unchecked((uint)Time.frameCount);
            _evalControllerStatic?.OnEndCameraRendering(
                camera,
                _inPlaneCockpitStatic,
                _preHudPassStatic?.GetRtForFrame(endFrame),
                _worldPostPassStatic?.GetRtForFrame(endFrame),
                _postWorldHudPassStatic?.GetRtForFrame(endFrame),
                _hudlessPassStatic?.GetRtForFrame(endFrame));
#endif
        }

        private unsafe void OnBeginCameraRendering(ScriptableRenderContext context, Camera camera)
        {
            if (_writer == null || !_writer.IsOpen || !_enabled.Value || camera == null)
                return;

            if (!IsGameplaySessionState())
            {
                if (_inPlaneCockpitStatic || _lastPublishedFrame != Time.frameCount)
                    PublishInactive(-1);
                return;
            }

            // v0.9.7: Sync HMD visor split (Layer 31) & Aircraft HUD split (Layer 30) right before HUDOverlayCamera culls,
            // rendering all three HUD layers inside HUDOverlayCamera's single Cull & RenderGraph (0 extra URP Cameras!).
            if (_inPlaneCockpitStatic && (_splitVisorHmdStatic || (_fourLayerEnabledStatic && _splitAircraftHudStatic)))
            {
                SyncHmdVisorSplit(camera);
            }

            CameraStateManager csm = _csmSingletonField.GetValue(null) as CameraStateManager;
            if (csm == null)
            {
                if (_inPlaneCockpitStatic || _lastPublishedFrame != Time.frameCount)
                    PublishInactive(-1);
                return;
            }

            Camera mainCam = csm.mainCamera;
            if (mainCam == null || camera != mainCam)
                return;
#if EVAL_HARNESS
            _evalControllerStatic?.OnBeginMainCamera(mainCam, _lastInputSampleQpcStatic, _inPlaneCockpitStatic);
#endif

            int camModeInt = (int)CameraStateManager.cameraMode;
            if (!EvaluateInLiveCockpit(csm, out Component followAc, out Rigidbody rb, out bool isMechanicalPilot))
            {
                if (_lastCockpitGateLog != $"OUT:{camModeInt}")
                {
                    _lastCockpitGateLog = $"OUT:{camModeInt}";
                    _log?.LogInfo($"V9.6 Bridge inactive (not in live cockpit, camMode={camModeInt})");
                }
                PublishInactive(camModeInt);
                return;
            }

            string activeMsg = $"IN:{followAc.name}:mech={isMechanicalPilot}";
            if (_lastCockpitGateLog != activeMsg)
            {
                _lastCockpitGateLog = activeMsg;
                _log?.LogInfo($"V9.6 Bridge ACTIVE in cockpit: aircraft='{followAc.name}' mechanical={isMechanicalPilot} cockpitCam={(csm.cockpitCamRender != null && csm.cockpitCamRender.enabled)}");
            }

            // V9.6: Q-4D Hammerhead (UCAV1 / Mechanical pilot) enables FlightHud.pixelVignette, a full-screen
            // Canvas overlay that covers 99.8% of pixels after HudlessCapturePass and trips Reflex2Warp's big-UI
            // menu detector. Suppress it while ATW is active in the UCAV cockpit (restored cleanly on exit).
            if (isMechanicalPilot && _flightHudSingletonField != null && _flightHudPixelVignetteField != null)
            {
                try
                {
                    object hud = _flightHudSingletonField.GetValue(null);
                    GameObject pv = hud != null ? _flightHudPixelVignetteField.GetValue(hud) as GameObject : null;
                    if (pv != null && pv.activeSelf)
                    {
                        pv.SetActive(false);
                        _suppressedPixelVignette = pv;
                        int aid = followAc.GetInstanceID();
                        if (_lastLoggedUcavId != aid)
                        {
                            _lastLoggedUcavId = aid;
                            _log?.LogInfo($"v0.9.7 Q-4D/UCAV mechanical cockpit detected ('{followAc.name}'): suppressed FlightHud.pixelVignette & matched cockpitCam nearClipPlane={mainCam.nearClipPlane:F2}m.");
                        }
                    }
                }
                catch { }
            }
            else if (!isMechanicalPilot && _suppressedPixelVignette != null)
            {
                RestorePixelVignetteIfSuppressed();
            }

            _inPlaneCockpitStatic = true;
            _mainCamStatic = mainCam;
            _cockpitCamStatic = (csm.cockpitCamRender != null && csm.cockpitCamRender.enabled) ? csm.cockpitCamRender : null;

            // V8.1 / v0.9.7: Hide player's entire own aircraft from mainCamera and draw it on cockpitCamRender.
            // On uncrewed UCAVs (Q-4D Hammerhead, mechanical pilot), match cockpitCam.nearClipPlane to mainCam.nearClipPlane
            // (0.20m) so the exterior nose cone around the sensor stays clipped identically to vanilla while wings, fuselage,
            // and weapons (>= 0.20m) isolate cleanly into Layer 2 without 6-DoF WorldDepth tearing or stutter!
            if (_fourLayerEnabledStatic && _separateOwnAircraftStatic && _cockpitCamStatic != null)
            {
                BeginOwnAircraftIsolation(mainCam, _cockpitCamStatic, csm, isMechanicalPilot);
            }
            else if (_ownAircraftIsolated || _persistentOwnLayers.Count > 0)
            {
                EndOwnAircraftIsolation(restorePersistent: true);
            }

            // V7.2 / V9.1: Tame harsh specular sunlight reflections on transparent canopy glass meshes once per aircraft spawn.
            if (_reduceCanopyGlare != null && _reduceCanopyGlare.Value && !isMechanicalPilot)
            {
                int tameId = followAc.GetInstanceID();
                if (tameId != -1 && tameId != _lastCanopyTamedId)
                {
                    int tamedCount = TameCanopyGlassReflections(csm, followAc.transform);
                    if (tamedCount > 0 || _cachedOwnRenderers.Count > 0)
                        _lastCanopyTamedId = tameId;
                }
            }

            SharedMemoryWriter.QueryPerformanceCounter(out long qpcNow);
            Transform camTransform = mainCam.transform;
            Vector3 pos = camTransform.position;
            Quaternion rot = camTransform.rotation;
            Vector3 right = camTransform.right;
            Vector3 up = camTransform.up;
            Vector3 forward = camTransform.forward;

            uint originEpoch = _originEpoch;
            bool originShifted = _originShiftedThisFrame || (originEpoch != _prevOriginEpoch);
            _originShiftedThisFrame = false;

            float headPan = csm.panView;
            float headTilt = csm.tiltView;
            bool pilotDead = false;
            if (csm.cockpitState != null && csm.currentState == csm.cockpitState)
            {
                if (_cockpitPanGetter != null) headPan = _cockpitPanGetter(csm.cockpitState);
                else if (_cockpitPanField != null) headPan = (float)_cockpitPanField.GetValue(csm.cockpitState);
                if (_cockpitTiltGetter != null) headTilt = _cockpitTiltGetter(csm.cockpitState);
                else if (_cockpitTiltField != null) headTilt = (float)_cockpitTiltField.GetValue(csm.cockpitState);
            }
            bool panTiltChanged = _hasPrevSample &&
                                  (Mathf.Abs(headPan - _prevHeadPan) > HeadMoveThresholdDeg ||
                                   Mathf.Abs(headTilt - _prevHeadTilt) > HeadMoveThresholdDeg);

            bool freeLookHeld = false;
            try
            {
                if (_playerInputField != null && _getButtonMethod != null)
                {
                    object pi = _playerInputField.GetValue(null);
                    if (pi != null)
                    {
                        if (!ReferenceEquals(pi, _cachedPlayerInput))
                        {
                            _cachedPlayerInput = pi;
                            _getButtonDelegate = (Func<string, bool>)Delegate.CreateDelegate(typeof(Func<string, bool>), pi, _getButtonMethod, false);
                        }
                        if (_getButtonDelegate != null)
                            freeLookHeld = _getButtonDelegate("Free Look");
                        else
                            freeLookHeld = (bool)_getButtonMethod.Invoke(pi, _freeLookArgs);
                    }
                }
            }
            catch { freeLookHeld = false; }

            bool vjoyEnabled = PlayerSettings.virtualJoystickEnabled;
            bool vjoyHudActive = false;
            try
            {
                if (_flightHudSingletonField != null)
                {
                    object hud = _flightHudSingletonField.GetValue(null);
                    if (hud != null && _vjoyPosField != null)
                    {
                        Component vjoyComp = _vjoyPosField.GetValue(hud) as Component;
                        if (vjoyComp != null && vjoyComp.gameObject != null)
                            vjoyHudActive = vjoyComp.gameObject.activeInHierarchy;
                    }
                }
            }
            catch { vjoyHudActive = false; }

            bool uiBlocking = IsUiBlocking();

            uint flags = NoWarpConstants.FlagActive | NoWarpConstants.FlagCockpit;
            if (originShifted)
                flags |= NoWarpConstants.FlagOriginShifted;

            Vector3 linearVel = rb.linearVelocity;
            Vector3 rbAngularVel = rb.angularVelocity;
            flags |= NoWarpConstants.FlagHasRb | NoWarpConstants.FlagHasVel;

            // Finite-difference world-space angular velocity of mainCamera (rad/s) with crisp stop/reversal snapping.
            Vector3 rawCamOmega = Vector3.zero;
            Vector3 camAngularVel = Vector3.zero;
            if (_hasPrevSample && !originShifted)
            {
                double dt = (double)(qpcNow - _prevQpc) / (double)_writer.QpcFrequency;
                if (dt >= MinFiniteDiffDt && dt <= MaxFiniteDiffDt)
                {
                    // Delta in world frame: curr = deltaWorld * prev => deltaWorld = curr * Inverse(prev)
                    Quaternion dq = rot * Quaternion.Inverse(_prevCamRot);
                    if (dq.w < 0f)
                    {
                        dq.x = -dq.x;
                        dq.y = -dq.y;
                        dq.z = -dq.z;
                        dq.w = -dq.w;
                    }

                    dq.ToAngleAxis(out float angleDeg, out Vector3 axis);
                    if (angleDeg > 180f)
                        angleDeg -= 360f;

                    if (Mathf.Abs(angleDeg) > CamCutAngleDeg)
                    {
                        // Reset filter across sudden camera cuts / view switches.
                        _smoothedCamOmega = Vector3.zero;
                    }
                    else
                    {
                        float axisSqr = axis.sqrMagnitude;
                        if (axisSqr > 1e-6f && !float.IsNaN(angleDeg) && !float.IsInfinity(angleDeg))
                        {
                            float omegaRad = (angleDeg * Mathf.Deg2Rad) / (float)dt;
                            if (Mathf.Abs(omegaRad) > MaxAngularVelRadPerSec)
                                omegaRad = Mathf.Sign(omegaRad) * MaxAngularVelRadPerSec;
                            rawCamOmega = axis.normalized * omegaRad;
                        }
                        // Zero stop-overshoot & zero reversal lag for crisp free-look pans.
                        if (rawCamOmega.sqrMagnitude < StopSnapThresholdRadSqr ||
                            Vector3.Dot(rawCamOmega, _smoothedCamOmega) < 0f)
                        {
                            _smoothedCamOmega = rawCamOmega;
                        }
                        else
                        {
                            _smoothedCamOmega = Vector3.Lerp(_smoothedCamOmega, rawCamOmega, CamOmegaEmaAlpha);
                        }
                        camAngularVel = _smoothedCamOmega;
                    }
                }
                else
                {
                    _smoothedCamOmega = Vector3.zero;
                }
            }
            else
            {
                _smoothedCamOmega = Vector3.zero;
            }

            // Kinematic free-look detector: catches mouse look, TrackIR, hat switch, and camera-relative pans.
            bool kinematicHead = rb != null && (rawCamOmega - rbAngularVel).sqrMagnitude > HeadOmegaDiffThresholdRad * HeadOmegaDiffThresholdRad;
            bool headMoving = vjoyEnabled
                ? (freeLookHeld || csm.freeCam || panTiltChanged)
                : (freeLookHeld || csm.freeCam || panTiltChanged || kinematicHead);

            bool mouseLookActive;
            if (uiBlocking)
            {
                mouseLookActive = false;
                _mouseLookGraceUntilQpc = 0;
            }
            else if (csm.freeCam || camModeInt == (int)CameraMode.free || camModeInt == (int)CameraMode.orbit)
            {
                mouseLookActive = true;
            }
            else if (vjoyEnabled)
            {
                if (freeLookHeld || panTiltChanged)
                {
                    // V6: Frame-rate-adaptive grace window (min 30ms, up to 75ms at 15-25 FPS MP) so low MP FPS
                    // never expires the grace window mid-frame while still releasing cleanly on center spring-back.
                    double graceSec = Mathf.Clamp(Time.unscaledDeltaTime * 1.15f, 0.03f, 0.075f);
                    _mouseLookGraceUntilQpc = qpcNow + (long)(_writer.QpcFrequency * graceSec);
                }
                else if (vjoyHudActive)
                {
                    _mouseLookGraceUntilQpc = 0;
                }
                mouseLookActive = freeLookHeld || (qpcNow <= _mouseLookGraceUntilQpc);
            }
            else
            {
                mouseLookActive = CameraStateManager.enableMouseLook || headMoving;
            }

            if (headMoving)
                flags |= NoWarpConstants.FlagHeadMoving;
            if (mouseLookActive)
                flags |= NoWarpConstants.FlagMouseLook;
            // V6: Only allow the DirectComposition ATW overlay while genuinely inside a live aircraft cockpit
            // with flight controls enabled and no blocking UI (hides immediately on death/ejection, chat, menus, map).
            bool allowOverlay = (camModeInt == (int)CameraMode.cockpit) && (rb != null) && !pilotDead && !uiBlocking;
            if (allowOverlay)
                flags |= NoWarpConstants.FlagAllowOverlay;
            if (PlayerSettings.useTrackIR && _headTrackerTypeField != null)
            {
                try
                {
                    if (Convert.ToInt32(_headTrackerTypeField.GetValue(null)) != 0)
                        flags |= NoWarpConstants.FlagTrackIr;
                }
                catch { }
            }

            _prevCamRot = rot;
            _prevHeadPan = headPan;
            _prevHeadTilt = headTilt;
            _prevQpc = qpcNow;
            _prevOriginEpoch = originEpoch;
            _hasPrevSample = true;

            NoWarpTelemetryV1 pkt = default;
            pkt.Magic = NoWarpConstants.Magic;
            pkt.Version = NoWarpConstants.Version;
            pkt.Flags = flags;
            pkt.QpcTimestamp = qpcNow;
            pkt.QpcFrequency = _writer.QpcFrequency;
            pkt.FrameIndex = unchecked((uint)Time.frameCount);
            pkt.OriginEpoch = originEpoch;
            pkt.CameraMode = camModeInt;
            pkt.DeltaTime = Time.unscaledDeltaTime;

            pkt.CamPos[0] = pos.x; pkt.CamPos[1] = pos.y; pkt.CamPos[2] = pos.z;
            pkt.CamRot[0] = rot.x; pkt.CamRot[1] = rot.y; pkt.CamRot[2] = rot.z; pkt.CamRot[3] = rot.w;
            pkt.CamRight[0] = right.x; pkt.CamRight[1] = right.y; pkt.CamRight[2] = right.z;
            pkt.CamUp[0] = up.x; pkt.CamUp[1] = up.y; pkt.CamUp[2] = up.z;
            pkt.CamForward[0] = forward.x; pkt.CamForward[1] = forward.y; pkt.CamForward[2] = forward.z;

            pkt.FovDeg = mainCam.fieldOfView;
            pkt.Aspect = mainCam.aspect;
            pkt.NearClip = mainCam.nearClipPlane;
            pkt.FarClip = mainCam.farClipPlane;

            pkt.LinearVel[0] = linearVel.x; pkt.LinearVel[1] = linearVel.y; pkt.LinearVel[2] = linearVel.z;
            pkt.RbAngularVel[0] = rbAngularVel.x; pkt.RbAngularVel[1] = rbAngularVel.y; pkt.RbAngularVel[2] = rbAngularVel.z;
            pkt.CamAngularVel[0] = camAngularVel.x; pkt.CamAngularVel[1] = camAngularVel.y; pkt.CamAngularVel[2] = camAngularVel.z;

            pkt.HeadPanDeg = headPan;
            pkt.HeadTiltDeg = headTilt;
            pkt.LastOriginShift[0] = _lastOriginShift.x;
            pkt.LastOriginShift[1] = _lastOriginShift.y;
            pkt.LastOriginShift[2] = _lastOriginShift.z;
            uint curFrame = unchecked((uint)Time.frameCount);
            bool hudFresh = _hudlessPass != null && _hudlessPass.NativePtr != 0 && (curFrame - _hudlessPass.LastCapturedFrame) <= 2u;
            pkt.HudlessTexPtr = hudFresh ? _hudlessPass.NativePtr : 0UL;
            pkt.HudlessFrame = hudFresh ? _hudlessPass.LastCapturedFrame : 0U;
            // reserved[0] = effective viewSensitivity (scaled), reserved[1] = viewSmoothing (0 during cockpit update), reserved[2..3] = inputSampleQpc (int64)
            float effViewSens = PlayerSettings.viewSensitivity * _viewSensScaleStatic;
            long inQpc = (_lastUpdateInputFrameStatic == Time.frameCount && _lastUpdateInputQpcStatic > 0)
                ? _lastUpdateInputQpcStatic
                : _lastInputSampleQpcStatic;
            pkt.Reserved[0] = effViewSens;
            pkt.Reserved[1] = 0f;
            *(long*)(&pkt.Reserved[2]) = inQpc;

            // V7: Exact world-space aircraft/cockpit base rotation (excluding pilot head pan/tilt).
            Quaternion aircraftRot = rot;
            bool hasHeadLocal = false;
            Vector3 headLocalPos = Vector3.zero;
            if (camModeInt == (int)CameraMode.cockpit)
            {
                if (csm.cameraPivot != null)
                {
                    aircraftRot = csm.cameraPivot.rotation;
                    Vector3 rel = Quaternion.Inverse(Quaternion.Normalize(aircraftRot)) * (pos - csm.cameraPivot.position);
                    if (rel.sqrMagnitude <= 0.64f) // sanity cap: <= 0.8m from seat pivot
                    {
                        headLocalPos = rel;
                        hasHeadLocal = true;
                    }
                }
                else
                {
                    aircraftRot = rot * Quaternion.Inverse(Quaternion.Euler(headTilt, headPan, 0f));
                }
            }
            // Ensure unit quaternions for clean SLERP.
            aircraftRot = Quaternion.Normalize(aircraftRot);
            Quaternion camRotNorm = Quaternion.Normalize(rot);

            // V9.3: Publish aircraft-local head offset (meters from cameraPivot) + active cockpitCam clip planes
            // for 3D depth-reprojected cockpit_env parallax correction.
            float cpNear = (_cockpitCamStatic != null && _cockpitCamStatic.nearClipPlane > 1e-4f) ? _cockpitCamStatic.nearClipPlane : 0.01f;
            float cpFar = (_cockpitCamStatic != null && _cockpitCamStatic.farClipPlane > cpNear * 2f) ? _cockpitCamStatic.farClipPlane : 60.0f;
            pkt.Reserved[4] = headLocalPos.x;
            pkt.Reserved[5] = headLocalPos.y;
            pkt.Reserved[6] = headLocalPos.z;
            pkt.Reserved[7] = cpNear;
            pkt.Reserved[8] = cpFar;

            NoWarpFrameSlotV1 ringSlot = default;
            ringSlot.FrameIndex = curFrame;
            ringSlot.InputQpc = inQpc;
            ringSlot.RenderQpc = qpcNow;
            ringSlot.HeadPanDeg = headPan;
            ringSlot.HeadTiltDeg = headTilt;
            ringSlot.ViewSens = effViewSens;
            ringSlot.Flags = flags;
            // Predict this frame's ring-buffered HUD-less RT pointer (allocated in EnsureTarget before RecordRenderGraph).
            ulong frameHudPtr = _hudlessPass != null ? _hudlessPass.GetPtrForFrame(curFrame) : 0UL;
            ringSlot.HudlessTexPtr = frameHudPtr != 0 ? frameHudPtr : pkt.HudlessTexPtr;
            ringSlot.AircraftRot[0] = aircraftRot.x;
            ringSlot.AircraftRot[1] = aircraftRot.y;
            ringSlot.AircraftRot[2] = aircraftRot.z;
            ringSlot.AircraftRot[3] = aircraftRot.w;
            ringSlot.CamRot[0] = camRotNorm.x;
            ringSlot.CamRot[1] = camRotNorm.y;
            ringSlot.CamRot[2] = camRotNorm.z;
            ringSlot.CamRot[3] = camRotNorm.w;
            bool maskFresh = _cockpitMaskPass != null && _cockpitMaskPass.NativePtr != 0 && (curFrame - _cockpitMaskPass.LastCapturedFrame) <= 2u;
            ulong frameMaskPtr = (_cockpitMaskPass != null && _cockpitCamStatic != null) ? _cockpitMaskPass.GetPtrForFrame(curFrame) : 0UL;
            ringSlot.CockpitMaskTexPtr = frameMaskPtr != 0 ? frameMaskPtr : (maskFresh ? _cockpitMaskPass.NativePtr : 0UL);
            ringSlot.OriginEpoch = originEpoch;
            if (hasHeadLocal)
            {
                short hx = (short)Mathf.Clamp(Mathf.RoundToInt(headLocalPos.x * 10000f), -32767, 32767);
                short hy = (short)Mathf.Clamp(Mathf.RoundToInt(headLocalPos.y * 10000f), -32767, 32767);
                short hz = (short)Mathf.Clamp(Mathf.RoundToInt(headLocalPos.z * 10000f), -32767, 32767);
                ringSlot.Pad0 = ((uint)(ushort)hx) | (((uint)(ushort)hy) << 16);
                ringSlot.Pad1 = ((uint)(ushort)hz) | 0x484C0000u; // "HL" marker
            }
            else
            {
                ringSlot.Pad0 = 0u;
                ringSlot.Pad1 = 0u;
            }
            ringSlot.CamPos[0] = pos.x;
            ringSlot.CamPos[1] = pos.y;
            ringSlot.CamPos[2] = pos.z;
            if (_fourLayerEnabledStatic && camModeInt == (int)CameraMode.cockpit)
            {
                bool preHudFresh = _preHudPass != null && _preHudPass.NativePtr != 0 && (curFrame - _preHudPass.LastCapturedFrame) <= 2u;
                ulong framePreHudPtr = _preHudPass != null ? _preHudPass.GetPtrForFrame(curFrame) : 0UL;
                ringSlot.PreHudTexPtr = framePreHudPtr != 0 ? framePreHudPtr : (preHudFresh ? _preHudPass.NativePtr : 0UL);

                bool worldPostFresh = _worldPostPass != null && _worldPostPass.NativePtr != 0 && (curFrame - _worldPostPass.LastCapturedFrame) <= 2u;
                ulong frameWorldPostPtr = (_worldPostPass != null && _cockpitCamStatic != null) ? _worldPostPass.GetPtrForFrame(curFrame) : 0UL;
                if (frameWorldPostPtr != 0 && worldPostFresh)
                {
                    ringSlot.WorldPreCockpitTexPtr = frameWorldPostPtr;
                }
                else
                {
                    bool worldHdrFresh = _worldPreCockpitPass != null && _worldPreCockpitPass.NativePtr != 0 && (curFrame - _worldPreCockpitPass.LastCapturedFrame) <= 2u;
                    ulong frameWorldHdrPtr = (_worldPreCockpitPass != null && _cockpitCamStatic != null) ? _worldPreCockpitPass.GetPtrForFrame(curFrame) : 0UL;
                    ringSlot.WorldPreCockpitTexPtr = frameWorldHdrPtr != 0 ? frameWorldHdrPtr : (worldHdrFresh ? _worldPreCockpitPass.NativePtr : 0UL);
                }

                if (_splitAircraftHudStatic && _postWorldHudPass != null)
                {
                    bool pwhFresh = _postWorldHudPass.NativePtr != 0 && (curFrame - _postWorldHudPass.LastCapturedFrame) <= 2u;
                    ulong framePwhPtr = _postWorldHudPass.GetPtrForFrame(curFrame);
                    ringSlot.PostWorldHudTexPtr = framePwhPtr != 0 ? framePwhPtr : (pwhFresh ? _postWorldHudPass.NativePtr : 0UL);
                }
                else
                {
                    ringSlot.PostWorldHudTexPtr = 0UL;
                }

                bool wdFresh = _worldDepthPass != null && _worldDepthPass.NativePtr != 0 && (curFrame - _worldDepthPass.LastCapturedFrame) <= 2u;
                ulong frameWdPtr = (_worldDepthPass != null && _cockpitCamStatic != null) ? _worldDepthPass.GetPtrForFrame(curFrame) : 0UL;
                ringSlot.WorldDepthTexPtr = frameWdPtr != 0 ? frameWdPtr : (wdFresh ? _worldDepthPass.NativePtr : 0UL);
            }
            else
            {
                ringSlot.PreHudTexPtr = 0UL;
                ringSlot.WorldPreCockpitTexPtr = 0UL;
                ringSlot.PostWorldHudTexPtr = 0UL;
                ringSlot.WorldDepthTexPtr = 0UL;
            }
            _writer.WriteRingSlot(ref ringSlot);
#if EVAL_HARNESS
            if (_evalControllerStatic != null)
            {
                Eval.NoAtwV097ExtV1 v097Ext = default;
                v097Ext.AircraftRot[0] = aircraftRot.x;
                v097Ext.AircraftRot[1] = aircraftRot.y;
                v097Ext.AircraftRot[2] = aircraftRot.z;
                v097Ext.AircraftRot[3] = aircraftRot.w;
                v097Ext.CamRot[0] = camRotNorm.x;
                v097Ext.CamRot[1] = camRotNorm.y;
                v097Ext.CamRot[2] = camRotNorm.z;
                v097Ext.CamRot[3] = camRotNorm.w;
                v097Ext.HeadLocalPos[0] = headLocalPos.x;
                v097Ext.HeadLocalPos[1] = headLocalPos.y;
                v097Ext.HeadLocalPos[2] = headLocalPos.z;
                v097Ext.HasHeadLocal = hasHeadLocal ? 1u : 0u;
                v097Ext.HeadPanDeg = headPan;
                v097Ext.HeadTiltDeg = headTilt;
                v097Ext.CockpitNear = cpNear;
                v097Ext.CockpitFar = cpFar;
                v097Ext.FovDeg = mainCam.fieldOfView;
                v097Ext.Aspect = mainCam.aspect;
                uint vf = 0u;
                if (mouseLookActive) vf |= 1u << 0;
                if (headMoving) vf |= 1u << 1;
                if ((flags & NoWarpConstants.FlagTrackIr) != 0) vf |= 1u << 2;
                if (_fourLayerEnabledStatic) vf |= 1u << 4;
                v097Ext.V097Flags = vf;
                v097Ext.OriginEpoch = originEpoch;
                v097Ext.CamPos[0] = pos.x;
                v097Ext.CamPos[1] = pos.y;
                v097Ext.CamPos[2] = pos.z;
                _evalControllerStatic.SetV097FrameMeta(in v097Ext);
            }
#endif

            _writer.Write(ref pkt);
            _lastPublishedFrame = Time.frameCount;

            if (_verboseLogging.Value && (Time.frameCount - _lastLoggedFrame) >= 300)
            {
                _lastLoggedFrame = Time.frameCount;
                _log.LogInfo($"Telemetry f={pkt.FrameIndex} mode={camModeInt} flags=0x{flags:X} head={headMoving} ml={mouseLookActive} vjoy={vjoyEnabled} epoch={originEpoch} v=({linearVel.x:F1},{linearVel.y:F1},{linearVel.z:F1}) w_rb=({rbAngularVel.x:F2},{rbAngularVel.y:F2},{rbAngularVel.z:F2}) w_cam=({camAngularVel.x:F2},{camAngularVel.y:F2},{camAngularVel.z:F2})");
            }
        }

        private static bool _physHudReflectionInit;
        private static FieldInfo _physHudSingletonField;
        private static PropertyInfo _physHudOverlayCamProp;
        private static PropertyInfo _physHudHmdCenterProp;
        private static PropertyInfo _physHudCenterProp;
        private static PropertyInfo _physHudCenterCtrlProp;
        private static PropertyInfo _physHudFlightPathProp;
        private static PropertyInfo _physHudRtProp;
        private static PropertyInfo _physHudGlowMatProp;
        private static MethodInfo _physHudWritePropsMethod;
        private static FieldInfo _appMgrSingletonField;
        private static FieldInfo _appMgrAppsField;
        private static FieldInfo _appMgrDockProgressField;
        private static FieldInfo _appMgrDockableAppsField;
        private static FieldInfo _dockableEntryAppField;
        private static Type _bombingStateType;
        private static FieldInfo _bombingCcipPipperField;
        private static FieldInfo _bombingCcipFallLineField;
        private bool _lastDockAppsInVisor;
        private int _lastDockAppsCount = -1;
        private bool _loggedDockAppsSplit;

        private static void EnsurePhysicalHudReflection()
        {
            if (_physHudReflectionInit) return;
            _physHudReflectionInit = true;
            try
            {
                Assembly asm = typeof(CameraStateManager).Assembly;
                Type phrType = null;
                Type appMgrType = null;
                Type hudCenterType = null;
                foreach (Type t in asm.GetTypes())
                {
                    if (t.Name == "PhysicalHUDRoot") phrType = t;
                    else if (t.Name == "PhysicalHUDAppManager") appMgrType = t;
                    else if (t.Name == "PhysicalHUDCenter") hudCenterType = t;
                    else if (t.Name == "PhysicalHUDBombingState") _bombingStateType = t;
                }
                const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                if (phrType != null)
                {
                    Type baseT = phrType.BaseType;
                    while (baseT != null && _physHudSingletonField == null)
                    {
                        _physHudSingletonField = baseT.GetField("i", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
                        baseT = baseT.BaseType;
                    }
                    _physHudOverlayCamProp = phrType.GetProperty("HUDOverlayCamera", Any);
                    _physHudHmdCenterProp = phrType.GetProperty("HMDCenter", Any);
                    _physHudCenterProp = phrType.GetProperty("HUDCenter", Any);
                    _physHudCenterCtrlProp = phrType.GetProperty("HUDCenterController", Any);
                    _physHudRtProp = phrType.GetProperty("HUDRenderTexture", Any);
                    _physHudGlowMatProp = phrType.GetProperty("UnifiedGlowMaterial", Any);
                    _physHudWritePropsMethod = phrType.GetMethod("WriteCompositeProperties", Any, null, new[] { typeof(MaterialPropertyBlock) }, null);
                }
                if (hudCenterType != null)
                {
                    _physHudFlightPathProp = hudCenterType.GetProperty("FlightPathMarker", Any);
                }
                if (_bombingStateType != null)
                {
                    _bombingCcipPipperField = _bombingStateType.GetField("ccipPipper", Any);
                    _bombingCcipFallLineField = _bombingStateType.GetField("ccipFallLine", Any);
                }
                if (appMgrType != null)
                {
                    Type baseA = appMgrType.BaseType;
                    while (baseA != null && _appMgrSingletonField == null)
                    {
                        _appMgrSingletonField = baseA.GetField("i", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
                        baseA = baseA.BaseType;
                    }
                    _appMgrAppsField = appMgrType.GetField("apps", Any);
                    _appMgrDockProgressField = appMgrType.GetField("dockProgress", Any);
                    _appMgrDockableAppsField = appMgrType.GetField("dockableApps", Any);
                }
            }
            catch { }
        }

        private int FindUnusedLayerExcluding(int exclA, int exclB, int fallback)
        {
            for (int l = 31; l >= 20; l--)
            {
                if (l == exclA || l == exclB) continue;
                if (string.IsNullOrEmpty(LayerMask.LayerToName(l)))
                    return l;
            }
            return fallback;
        }

        private int FindUnusedVisorLayer()
        {
            if (_visorLayer >= 0) return _visorLayer;
            _visorLayer = FindUnusedLayerExcluding(_aircraftHudLayer, _ownAirframeLayer, 31);
            return _visorLayer;
        }

        private int FindUnusedAircraftHudLayer()
        {
            if (_aircraftHudLayer >= 0) return _aircraftHudLayer;
            int v = FindUnusedVisorLayer();
            _aircraftHudLayer = FindUnusedLayerExcluding(v, _ownAirframeLayer, 30);
            return _aircraftHudLayer;
        }

        private int FindUnusedOwnAirframeLayer()
        {
            if (_ownAirframeLayer >= 0) return _ownAirframeLayer;
            int v = FindUnusedVisorLayer();
            int a = FindUnusedAircraftHudLayer();
            _ownAirframeLayer = FindUnusedLayerExcluding(v, a, 29);
            return _ownAirframeLayer;
        }

        private void EnsureRendererExcludesLayers(Camera cam, int excludeMask, string tag)
        {
            try
            {
                if (cam == null || excludeMask == 0) return;
                int camId = cam.GetInstanceID();
                if (_hudRendererExcludedCamId == camId && _hudRendererExcludedMask == excludeMask)
                    return;
                var uacd = cam.GetUniversalAdditionalCameraData();
                ScriptableRenderer sr = uacd != null ? uacd.scriptableRenderer : null;
                if (sr == null) return;
                string rinfo = sr.GetType().Name;
                var flags = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic;
                foreach (FieldInfo fi in sr.GetType().GetFields(flags))
                {
                    if (fi.Name.IndexOf("DrawOpaque", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("DrawTransparent", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_RenderOpaque", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_RenderTransparent", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_DepthPrepass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_DepthNormalPrepass", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        object passObj = fi.GetValue(sr);
                        if (passObj != null)
                        {
                            FieldInfo fsField = passObj.GetType().GetField("m_FilteringSettings", flags);
                            if (fsField != null)
                            {
                                object boxedFs = fsField.GetValue(passObj);
                                if (boxedFs is FilteringSettings fs)
                                {
                                    int lm = fs.layerMask;
                                    if ((lm & excludeMask) != 0)
                                    {
                                        fs.layerMask = lm & ~excludeMask;
                                        fsField.SetValue(passObj, fs);
                                        rinfo += $" {fi.Name}.lm=0x{fs.layerMask:X}";
                                    }
                                }
                            }
                        }
                    }
                }
                _hudRendererExcludedCamId = camId;
                _hudRendererExcludedMask = excludeMask;
                _log?.LogInfo($"{tag} excluded split HUD mask 0x{excludeMask:X} from built-in passes: {rinfo}");
            }
            catch (Exception ex) { _log?.LogWarning($"{tag} renderer mask exclude err: {ex.Message}"); }
        }

        private void EnsureRendererIncludesLayer(Camera cam, int layer, string tag)
        {
            try
            {
                if (cam == null) return;
                var uacd = cam.GetUniversalAdditionalCameraData();
                ScriptableRenderer sr = uacd != null ? uacd.scriptableRenderer : null;
                if (sr == null) return;
                string rinfo = sr.GetType().Name;
                var flags = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic;
                foreach (FieldInfo fi in sr.GetType().GetFields(flags))
                {
                    if (fi.Name.IndexOf("DrawOpaque", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("DrawTransparent", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_RenderOpaque", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        fi.Name.IndexOf("m_RenderTransparent", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        object passObj = fi.GetValue(sr);
                        if (passObj != null)
                        {
                            FieldInfo fsField = passObj.GetType().GetField("m_FilteringSettings", flags);
                            if (fsField != null)
                            {
                                object boxedFs = fsField.GetValue(passObj);
                                if (boxedFs is FilteringSettings fs)
                                {
                                    int lm = fs.layerMask;
                                    rinfo += $" {fi.Name}.lm=0x{lm:X}";
                                    if ((lm & (1 << layer)) == 0)
                                    {
                                        fs.layerMask = lm | (1 << layer);
                                        fsField.SetValue(passObj, fs);
                                        rinfo += $"(added L{layer})";
                                    }
                                }
                            }
                        }
                    }
                }
                _log?.LogInfo($"{tag} renderer masks (L{layer}): {rinfo}");
            }
            catch (Exception ex) { _log?.LogWarning($"{tag} renderer mask inspect err: {ex.Message}"); }
        }

        private static void SetLayerRecursive(Transform t, int layer)
        {
            if (t == null) return;
            t.gameObject.layer = layer;
            int cc = t.childCount;
            for (int i = 0; i < cc; i++)
                SetLayerRecursive(t.GetChild(i), layer);
        }

        private void ApplyAllAppsLayer(int layer)
        {
            try
            {
                if (_appMgrSingletonField == null || _appMgrAppsField == null) return;
                object appMgr = _appMgrSingletonField.GetValue(null);
                if (appMgr == null) return;
                var arr = _appMgrAppsField.GetValue(appMgr) as Array;
                if (arr == null) return;
                for (int i = 0; i < arr.Length; i++)
                {
                    Component c = arr.GetValue(i) as Component;
                    if (c != null)
                        SetLayerRecursive(c.transform, layer);
                }
            }
            catch { }
        }

        private void ApplyDockableAppsLayer(int layer, out int count)
        {
            count = 0;
            try
            {
                if (_appMgrSingletonField == null || _appMgrDockableAppsField == null) return;
                object appMgr = _appMgrSingletonField.GetValue(null);
                if (appMgr == null) return;
                var list = _appMgrDockableAppsField.GetValue(appMgr) as System.Collections.IList;
                if (list == null) return;
                count = list.Count;
                for (int i = 0; i < count; i++)
                {
                    object entry = list[i];
                    if (entry == null) continue;
                    if (_dockableEntryAppField == null)
                        _dockableEntryAppField = entry.GetType().GetField("app", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance);
                    if (_dockableEntryAppField == null) continue;
                    Component appComp = _dockableEntryAppField.GetValue(entry) as Component;
                    if (appComp != null)
                        SetLayerRecursive(appComp.transform, layer);
                }
            }
            catch { }
        }

        private void RestoreHmdCenterLayer()
        {
            try
            {
                if (_lastHmdCenter != null)
                    SetLayerRecursive(_lastHmdCenter, _hudLayerIdx);
                ApplyDockableAppsLayer(_splitAircraftHudStatic && _fourLayerEnabledStatic ? FindUnusedAircraftHudLayer() : _hudLayerIdx, out _);
            }
            catch { }
            _lastHmdCenter = null;
            _lastHmdChildCount = -1;
            _lastDockAppsInVisor = false;
            _lastDockAppsCount = -1;
            if (_hudSplitPass != null)
            {
                _hudSplitPass.VisorTarget = null;
                _hudSplitPass.VisorLayerMask = 0;
            }
            if (_hmdVisorPass != null) _hmdVisorPass.VisorTexture = null;
        }

        private void RestoreAircraftHudLayer()
        {
            try
            {
                if (_lastHudCenter != null)
                    SetLayerRecursive(_lastHudCenter, _hudLayerIdx);
                ApplyAllAppsLayer(_hudLayerIdx);
            }
            catch { }
            _lastHudCenter = null;
            _lastHudChildCount = -1;
            _lastDockAppsCount = -1;
            if (_hudSplitPass != null)
            {
                _hudSplitPass.AircraftHudTarget = null;
                _hudSplitPass.AircraftHudLayerMask = 0;
            }
            if (_aircraftHudPass != null) _aircraftHudPass.HudTexture = null;
        }

        private void KeepWorldLockedHudChildrenOnLayer9(Component hudRoot, Transform hudCenter)
        {
            try
            {
                // Keep FlightPathMarker (velocity vector) on Layer 9 (world-locked).
                if (_physHudCenterCtrlProp != null && _physHudFlightPathProp != null)
                {
                    object ctrl = _physHudCenterCtrlProp.GetValue(hudRoot, null);
                    if (ctrl != null)
                    {
                        Transform fpm = _physHudFlightPathProp.GetValue(ctrl, null) as Transform;
                        if (fpm != null)
                            SetLayerRecursive(fpm, _hudLayerIdx);
                    }
                }
                // Keep CCIP bomb impact pipper/fall line on Layer 9 (world-locked ground impact).
                if (_bombingStateType != null && hudCenter != null)
                {
                    Component bombState = hudCenter.GetComponentInChildren(_bombingStateType, true);
                    if (bombState != null)
                    {
                        if (_bombingCcipPipperField != null)
                        {
                            Component pip = _bombingCcipPipperField.GetValue(bombState) as Component;
                            if (pip != null) SetLayerRecursive(pip.transform, _hudLayerIdx);
                        }
                        if (_bombingCcipFallLineField != null)
                        {
                            Component fl = _bombingCcipFallLineField.GetValue(bombState) as Component;
                            if (fl != null) SetLayerRecursive(fl.transform, _hudLayerIdx);
                        }
                    }
                }
            }
            catch { }
        }

        private void ClearSplitHudTargets()
        {
            _hudOverlayCamStatic = null;
            if (_hudSplitPass != null)
            {
                _hudSplitPass.AircraftHudTarget = null;
                _hudSplitPass.AircraftHudLayerMask = 0;
                _hudSplitPass.VisorTarget = null;
                _hudSplitPass.VisorLayerMask = 0;
            }
            if (_hmdVisorPass != null) _hmdVisorPass.VisorTexture = null;
            if (_aircraftHudPass != null) _aircraftHudPass.HudTexture = null;
        }

        private void SyncHmdVisorSplit(Camera activeCamera)
        {
            try
            {
                if (!_inPlaneCockpitStatic)
                {
                    ClearSplitHudTargets();
                    return;
                }
                EnsurePhysicalHudReflection();
                if (_physHudSingletonField == null || _physHudOverlayCamProp == null)
                    return;

                Component hudRoot = _physHudSingletonField.GetValue(null) as Component;
                if (hudRoot == null || !hudRoot.gameObject.activeInHierarchy)
                {
                    ClearSplitHudTargets();
                    return;
                }

                Camera hudCam = _physHudOverlayCamProp.GetValue(hudRoot, null) as Camera;
                if (hudCam == null || !hudCam.enabled)
                {
                    ClearSplitHudTargets();
                    return;
                }

                if (activeCamera != null && !ReferenceEquals(activeCamera, hudCam))
                    return;

                int curFrame = Time.frameCount;
                if (_lastVisorSyncFrame == curFrame)
                    return;
                _lastVisorSyncFrame = curFrame;
                _hudOverlayCamStatic = hudCam;

                bool doVisor = _splitVisorHmdStatic && _physHudHmdCenterProp != null;
                bool doAcHud = _fourLayerEnabledStatic && _splitAircraftHudStatic && (_physHudCenterCtrlProp != null || _physHudCenterProp != null);

                int vLayer = FindUnusedVisorLayer();
                int acLayer = FindUnusedAircraftHudLayer();
                int vBit = 1 << vLayer;
                int acBit = 1 << acLayer;
                int splitMask = (doVisor ? vBit : 0) | (doAcHud ? acBit : 0);

                // Exclude Layers 30 & 31 from all OTHER cameras without allocating Camera.allCameras[] arrays.
                int camCount = Camera.allCamerasCount;
                if (camCount != _lastAllCamerasCount || (curFrame - _lastAllCamsScanFrame) >= 180)
                {
                    _lastAllCamerasCount = camCount;
                    _lastAllCamsScanFrame = curFrame;
                    if (_tempCameras.Length < camCount)
                        _tempCameras = new Camera[Math.Max(camCount + 8, _tempCameras.Length * 2)];
                    int fetched = Camera.GetAllCameras(_tempCameras);
                    for (int i = 0; i < fetched; i++)
                    {
                        Camera c = _tempCameras[i];
                        _tempCameras[i] = null;
                        if (c == null || ReferenceEquals(c, hudCam)) continue;
                        if ((c.cullingMask & (vBit | acBit)) != 0)
                            c.cullingMask &= ~(vBit | acBit);
                    }
                }

                // v0.9.7: Permanently exclude Layers 30 & 31 from UniversalRenderer's built-in DrawObjectsPass filtering
                // so HUD_UnifiedCore_RT still receives ONLY Layer 9, while hudCam.cullingMask INCLUDES splitMask so one
                // single ScriptableRenderContext.Cull on hudCam feeds both Layer 9 and HudSplitRenderPass (Layers 30 & 31)!
                EnsureRendererExcludesLayers(hudCam, vBit | acBit, "v0.9.7 HudSplit");
                int wantHudCull = (hudCam.cullingMask & ~(vBit | acBit)) | (1 << _hudLayerIdx) | splitMask;
                if (hudCam.cullingMask != wantHudCull)
                    hudCam.cullingMask = wantHudCull;

                RenderTexture refRt = _physHudRtProp != null ? _physHudRtProp.GetValue(hudRoot, null) as RenderTexture : null;
                int w = (refRt != null && refRt.width > 0) ? refRt.width : Screen.width;
                int h = (refRt != null && refRt.height > 0) ? refRt.height : Screen.height;
                RenderTextureFormat fmt = SystemInfo.SupportsRenderTextureFormat(RenderTextureFormat.ARGBHalf)
                    ? RenderTextureFormat.ARGBHalf
                    : RenderTextureFormat.ARGB32;
                Material glowMat = _physHudGlowMatProp != null ? _physHudGlowMatProp.GetValue(hudRoot, null) as Material : null;
                Action<MaterialPropertyBlock> writeProps = null;
                if (_physHudWritePropsMethod != null)
                {
                    if (!ReferenceEquals(_cachedWritePropsHudRoot, hudRoot) || _cachedWritePropsDelegate == null)
                    {
                        _cachedWritePropsHudRoot = hudRoot;
                        try
                        {
                            _cachedWritePropsDelegate = (Action<MaterialPropertyBlock>)Delegate.CreateDelegate(
                                typeof(Action<MaterialPropertyBlock>), hudRoot, _physHudWritePropsMethod);
                        }
                        catch
                        {
                            object hrObj = hudRoot;
                            _cachedWritePropsDelegate = mpb => _physHudWritePropsMethod.Invoke(hrObj, new object[] { mpb });
                        }
                    }
                    writeProps = _cachedWritePropsDelegate;
                }

                bool refreshedHudCenter = false;
                if (doAcHud)
                {
                    Component hudCtrl = _physHudCenterCtrlProp != null ? _physHudCenterCtrlProp.GetValue(hudRoot, null) as Component : null;
                    Transform hudCenter = hudCtrl != null ? hudCtrl.transform : (_physHudCenterProp != null ? _physHudCenterProp.GetValue(hudRoot, null) as Transform : null);
                    if (hudCenter != null)
                    {
                        if (!ReferenceEquals(hudCenter, _lastHudCenter) ||
                            hudCenter.childCount != _lastHudChildCount ||
                            (curFrame - _lastHudLayerRefreshFrame) >= 180)
                        {
                            SetLayerRecursive(hudCenter, acLayer);
                            ApplyAllAppsLayer(acLayer);
                            KeepWorldLockedHudChildrenOnLayer9(hudRoot, hudCenter);
                            _lastHudCenter = hudCenter;
                            _lastHudChildCount = hudCenter.childCount;
                            _lastHudLayerRefreshFrame = curFrame;
                            refreshedHudCenter = true;
                        }

                        if (_aircraftHudRt == null || !_aircraftHudRt.IsCreated() || _aircraftHudRt.width != w || _aircraftHudRt.height != h)
                        {
                            if (_aircraftHudRt != null)
                            {
                                _aircraftHudRt.Release();
                                UnityEngine.Object.Destroy(_aircraftHudRt);
                            }
                            _aircraftHudRt = new RenderTexture(w, h, 0, fmt)
                            {
                                name = "NoWarpAircraftHudRT",
                                hideFlags = HideFlags.HideAndDontSave,
                                filterMode = FilterMode.Bilinear,
                                wrapMode = TextureWrapMode.Clamp,
                                autoGenerateMips = false
                            };
                            _aircraftHudRt.Create();
                        }

                        if (!_loggedAircraftHudSplit)
                        {
                            _loggedAircraftHudSplit = true;
                            _log?.LogInfo($"v0.9.7 Single-Cull Aircraft HUD Split active: layer={acLayer} hudCenter='{hudCenter.name}' rt={w}x{h} (0 extra URP cameras)");
                        }

                        if (_hudSplitPass != null)
                        {
                            _hudSplitPass.AircraftHudTarget = _aircraftHudRt;
                            _hudSplitPass.AircraftHudLayerMask = acBit;
                        }
                        if (_aircraftHudPass != null)
                        {
                            _aircraftHudPass.HudTexture = _aircraftHudRt;
                            _aircraftHudPass.CompositeMaterial = glowMat;
                            _aircraftHudPass.WriteProps = writeProps;
                        }
                    }
                    else
                    {
                        if (_hudSplitPass != null) { _hudSplitPass.AircraftHudTarget = null; _hudSplitPass.AircraftHudLayerMask = 0; }
                        if (_aircraftHudPass != null) _aircraftHudPass.HudTexture = null;
                    }
                }
                else
                {
                    if (_hudSplitPass != null) { _hudSplitPass.AircraftHudTarget = null; _hudSplitPass.AircraftHudLayerMask = 0; }
                    if (_aircraftHudPass != null) _aircraftHudPass.HudTexture = null;
                }

                if (doVisor)
                {
                    Transform hmdCenter = _physHudHmdCenterProp.GetValue(hudRoot, null) as Transform;
                    if (hmdCenter != null)
                    {
                        if (!ReferenceEquals(hmdCenter, _lastHmdCenter) ||
                            hmdCenter.childCount != _lastHmdChildCount ||
                            (curFrame - _lastHmdLayerRefreshFrame) >= 180)
                        {
                            SetLayerRecursive(hmdCenter, vLayer);
                            _lastHmdCenter = hmdCenter;
                            _lastHmdChildCount = hmdCenter.childCount;
                            _lastHmdLayerRefreshFrame = curFrame;
                        }

                        if (_appMgrSingletonField != null && _appMgrDockProgressField != null && _appMgrDockableAppsField != null)
                        {
                            object appMgr = _appMgrSingletonField.GetValue(null);
                            if (appMgr != null)
                            {
                                float dockProg = (float)_appMgrDockProgressField.GetValue(appMgr);
                                bool wantVisor = dockProg >= 0.5f;
                                var list = _appMgrDockableAppsField.GetValue(appMgr) as System.Collections.IList;
                                int curCount = list != null ? list.Count : 0;
                                if (refreshedHudCenter || wantVisor != _lastDockAppsInVisor || curCount != _lastDockAppsCount)
                                {
                                    int undockedLayer = doAcHud ? acLayer : _hudLayerIdx;
                                    ApplyDockableAppsLayer(wantVisor ? vLayer : undockedLayer, out int moved);
                                    _lastDockAppsInVisor = wantVisor;
                                    _lastDockAppsCount = moved;
                                    if (wantVisor && moved > 0 && !_loggedDockAppsSplit)
                                    {
                                        _loggedDockAppsSplit = true;
                                        _log?.LogInfo($"V8 Dockable HMD Apps routed to VisorLayer={vLayer} (undocked=L{undockedLayer}): count={moved} dockProgress={dockProg:F2}");
                                    }
                                }
                            }
                        }

                        if (_hmdVisorRt == null || !_hmdVisorRt.IsCreated() || _hmdVisorRt.width != w || _hmdVisorRt.height != h)
                        {
                            if (_hmdVisorRt != null)
                            {
                                _hmdVisorRt.Release();
                                UnityEngine.Object.Destroy(_hmdVisorRt);
                            }
                            _hmdVisorRt = new RenderTexture(w, h, 0, fmt)
                            {
                                name = "NoWarpHmdVisorRT",
                                hideFlags = HideFlags.HideAndDontSave,
                                filterMode = FilterMode.Bilinear,
                                wrapMode = TextureWrapMode.Clamp,
                                autoGenerateMips = false
                            };
                            _hmdVisorRt.Create();
                        }

                        if (!_loggedVisorSplit)
                        {
                            _loggedVisorSplit = true;
                            _log?.LogInfo($"v0.9.7 Single-Cull HMD Visor Split active: layer={vLayer} hmdCenter='{hmdCenter.name}' rt={w}x{h} (0 extra URP cameras)");
                        }

                        if (_hudSplitPass != null)
                        {
                            _hudSplitPass.VisorTarget = _hmdVisorRt;
                            _hudSplitPass.VisorLayerMask = vBit;
                        }
                        if (_hmdVisorPass != null)
                        {
                            _hmdVisorPass.VisorTexture = _hmdVisorRt;
                            _hmdVisorPass.CompositeMaterial = glowMat;
                            _hmdVisorPass.WriteProps = writeProps;
                        }
                    }
                    else
                    {
                        if (_hudSplitPass != null) { _hudSplitPass.VisorTarget = null; _hudSplitPass.VisorLayerMask = 0; }
                        if (_hmdVisorPass != null) _hmdVisorPass.VisorTexture = null;
                    }
                }
                else
                {
                    if (_hudSplitPass != null) { _hudSplitPass.VisorTarget = null; _hudSplitPass.VisorLayerMask = 0; }
                    if (_hmdVisorPass != null) _hmdVisorPass.VisorTexture = null;
                }
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"v0.9.7 SyncHmdVisorSplit failed: {ex.Message}");
            }
        }

        private static void EnsureOwnAircraftReflection(Type aircraftType)
        {
            if (_ownAircraftReflectInit) return;
            _ownAircraftReflectInit = true;
            try
            {
                const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                if (aircraftType != null)
                {
                    _unitGetAllPartsMethod = aircraftType.GetMethod("GetAllParts", Any, null, Type.EmptyTypes, null);
                    _aircraftCockpitPartField = aircraftType.GetField("cockpit", Any);
                    _aircraftExteriorRenderersField = aircraftType.GetField("exteriorRenderers", Any);
                    _aircraftCanopiesField = aircraftType.GetField("canopies", Any);
                    _aircraftWeaponMgrField = aircraftType.GetField("weaponManager", Any);
                    if (_aircraftCockpitRenderersField == null || _aircraftCockpitRenderersField.DeclaringType != aircraftType)
                        _aircraftCockpitRenderersField = aircraftType.GetField("cockpitRenderers", Any);
                }
                if (_aircraftCanopiesField != null && _aircraftCanopiesField.FieldType.IsArray)
                {
                    Type ct = _aircraftCanopiesField.FieldType.GetElementType();
                    if (ct != null)
                    {
                        _canopyFiringField = ct.GetField("firing", Any);
                        _canopyAttachedPartField = ct.GetField("attachedPart", Any);
                    }
                }
                if (_aircraftWeaponMgrField != null)
                {
                    Type wmt = _aircraftWeaponMgrField.FieldType;
                    _wmHardpointSetsField = wmt.GetField("hardpointSets", Any);
                    if (_wmHardpointSetsField != null && _wmHardpointSetsField.FieldType.IsArray)
                    {
                        Type hpst = _wmHardpointSetsField.FieldType.GetElementType();
                        if (hpst != null)
                        {
                            _hpsHardpointsField = hpst.GetField("hardpoints", Any);
                            if (_hpsHardpointsField != null && _hpsHardpointsField.FieldType.IsGenericType)
                            {
                                Type hpt = _hpsHardpointsField.FieldType.GetGenericArguments()[0];
                                _hpPartField = hpt.GetField("part", Any);
                                _hpPylonField = hpt.GetField("Pylon", Any);
                                _hpPlugField = hpt.GetField("Plug", Any);
                                _hpSpawnedPrefabField = hpt.GetField("spawnedPrefab", Any);
                                _hpTransformField = hpt.GetField("transform", Any);
                            }
                        }
                    }
                }
            }
            catch { }
        }

        private void AddOwnRenderer(Renderer r, UnitPart ownerPart)
        {
            if (r == null) return;
            if (!(r is MeshRenderer || r is SkinnedMeshRenderer)) return;
            if (ownerPart == null)
                ownerPart = r.GetComponentInParent<UnitPart>();
            if (ownerPart != null && ownerPart.IsDetached()) return;
            int id = r.GetInstanceID();
            if (_cachedOwnRendererIds.Add(id))
            {
                if (!_exteriorGlassCache.TryGetValue(id, out bool isExtGlass))
                {
                    isExtGlass = IsExteriorTransparentGlass(r);
                    _exteriorGlassCache[id] = isExtGlass;
                }
                GameObject go = r.gameObject;
                bool needsRestore = go.GetComponent<Collider>() != null ||
                                    (ownerPart != null && ReferenceEquals(go, ownerPart.gameObject));
                _cachedOwnRenderers.Add(new CachedOwnRenderer
                {
                    Renderer = r,
                    Go = go,
                    GoId = go.GetInstanceID(),
                    OwnerPart = ownerPart,
                    IsExteriorGlass = isExtGlass,
                    NeedsPerFrameRestore = needsRestore
                });
            }
        }

        private void AddOwnHierarchy(Transform t, UnitPart ownerPart)
        {
            if (t == null) return;
            _tempRendererList.Clear();
            t.GetComponentsInChildren(true, _tempRendererList);
            int count = _tempRendererList.Count;
            for (int i = 0; i < count; i++)
                AddOwnRenderer(_tempRendererList[i], ownerPart);
            _tempRendererList.Clear();
        }

        private void RefreshOwnAircraftRenderers(Component unit, Transform fallbackRoot)
        {
            _cachedOwnRenderers.Clear();
            _cachedOwnRendererIds.Clear();

            // 1. Unit root transform (center fuselage / root children).
            if (unit != null) AddOwnHierarchy(unit.transform, null);
            else if (fallbackRoot != null) AddOwnHierarchy(fallbackRoot, null);

            if (unit == null) return;

            EnsureOwnAircraftReflection(unit.GetType());

            // 2. ALL attached UnitParts via Unit.GetAllParts() — in Nuclear Option, cockpit, wings, fuselage sections,
            //    tail, control surfaces, gear, and pylons are separate root rigidbody GameObjects in partLookup!
            try
            {
                if (_unitGetAllPartsMethod != null)
                {
                    var parts = _unitGetAllPartsMethod.Invoke(unit, null) as System.Collections.IList;
                    if (parts != null)
                    {
                        for (int i = 0; i < parts.Count; i++)
                        {
                            UnitPart part = parts[i] as UnitPart;
                            if (part == null || part.IsDetached()) continue;
                            AddOwnHierarchy(part.transform, part);
                        }
                    }
                }
            }
            catch { }

            // 3. Aircraft-specific arrays: cockpit UnitPart, cockpitRenderers, exteriorRenderers, canopies (not jettisoned),
            //    and weaponManager hardpoints (pylons, plugs, weapon racks, and mounted unfired missiles/bombs).
            try
            {
                if (_aircraftCockpitPartField != null && _aircraftCockpitPartField.DeclaringType.IsAssignableFrom(unit.GetType()))
                {
                    UnitPart cp = _aircraftCockpitPartField.GetValue(unit) as UnitPart;
                    if (cp != null && !cp.IsDetached())
                        AddOwnHierarchy(cp.transform, cp);
                }
                if (_aircraftCockpitRenderersField != null && _aircraftCockpitRenderersField.DeclaringType.IsAssignableFrom(unit.GetType()))
                {
                    var crends = _aircraftCockpitRenderersField.GetValue(unit) as Renderer[];
                    if (crends != null)
                    {
                        for (int i = 0; i < crends.Length; i++)
                            AddOwnRenderer(crends[i], null);
                    }
                }
                if (_aircraftExteriorRenderersField != null && _aircraftExteriorRenderersField.DeclaringType.IsAssignableFrom(unit.GetType()))
                {
                    var erends = _aircraftExteriorRenderersField.GetValue(unit) as Renderer[];
                    if (erends != null)
                    {
                        for (int i = 0; i < erends.Length; i++)
                            AddOwnRenderer(erends[i], null);
                    }
                }
                if (_aircraftCanopiesField != null && _aircraftCanopiesField.DeclaringType.IsAssignableFrom(unit.GetType()))
                {
                    var canopies = _aircraftCanopiesField.GetValue(unit) as Array;
                    if (canopies != null)
                    {
                        for (int i = 0; i < canopies.Length; i++)
                        {
                            Component can = canopies.GetValue(i) as Component;
                            if (can == null) continue;
                            bool firing = _canopyFiringField != null && (bool)_canopyFiringField.GetValue(can);
                            if (firing) continue;
                            UnitPart ap = _canopyAttachedPartField != null ? _canopyAttachedPartField.GetValue(can) as UnitPart : null;
                            if (ap != null && ap.IsDetached()) continue;
                            AddOwnHierarchy(can.transform, ap);
                        }
                    }
                }
                if (_aircraftWeaponMgrField != null && _wmHardpointSetsField != null && _hpsHardpointsField != null &&
                    _aircraftWeaponMgrField.DeclaringType.IsAssignableFrom(unit.GetType()))
                {
                    object wm = _aircraftWeaponMgrField.GetValue(unit);
                    var sets = wm != null ? _wmHardpointSetsField.GetValue(wm) as Array : null;
                    if (sets != null)
                    {
                        for (int s = 0; s < sets.Length; s++)
                        {
                            object hps = sets.GetValue(s);
                            if (hps == null) continue;
                            var hlist = _hpsHardpointsField.GetValue(hps) as System.Collections.IList;
                            if (hlist == null) continue;
                            for (int h = 0; h < hlist.Count; h++)
                            {
                                object hp = hlist[h];
                                if (hp == null) continue;
                                UnitPart hpPart = _hpPartField != null ? _hpPartField.GetValue(hp) as UnitPart : null;
                                if (hpPart != null && hpPart.IsDetached()) continue;
                                if (_hpPylonField != null) AddOwnRenderer(_hpPylonField.GetValue(hp) as Renderer, hpPart);
                                if (_hpPlugField != null) AddOwnRenderer(_hpPlugField.GetValue(hp) as Renderer, hpPart);
                                if (_hpTransformField != null) AddOwnHierarchy(_hpTransformField.GetValue(hp) as Transform, hpPart);
                                if (_hpSpawnedPrefabField != null)
                                {
                                    GameObject sp = _hpSpawnedPrefabField.GetValue(hp) as GameObject;
                                    if (sp != null) AddOwnHierarchy(sp.transform, hpPart);
                                }
                            }
                        }
                    }
                }
            }
            catch { }
        }

        private void BeginOwnAircraftIsolation(Camera mainCam, Camera cockpitCam, CameraStateManager csm, bool isMechanicalPilot = false)
        {
            try
            {
                if (_ownAircraftIsolated)
                    EndOwnAircraftIsolation(restorePersistent: false);

                Component unit = _followingUnitField != null ? _followingUnitField.GetValue(csm) as Component : null;
                Transform fallbackRoot = unit != null ? unit.transform : (csm.followingRB != null ? csm.followingRB.transform.root : null);
                if (unit == null && fallbackRoot == null) return;

                int uid = unit != null ? unit.GetInstanceID() : fallbackRoot.GetInstanceID();
                bool unitChanged = uid != _cachedOwnId || !ReferenceEquals(unit, _cachedOwnUnit);
                if (unitChanged)
                {
                    ReleasePersistentOwnLayers();
                    _exteriorGlassCache.Clear();
                }
                if (unitChanged || (Time.frameCount - _cachedOwnRefreshFrame) >= 180)
                {
                    RefreshOwnAircraftRenderers(unit, fallbackRoot);
                    _cachedOwnUnit = unit;
                    _cachedOwnId = uid;
                    _cachedOwnRefreshFrame = Time.frameCount;
                }

                int airLayer = FindUnusedOwnAirframeLayer();
                int airBit = 1 << airLayer;

                // Exclude own-airframe layer from mainCamera; include it in cockpitCam.
                if ((mainCam.cullingMask & airBit) != 0)
                    mainCam.cullingMask &= ~airBit;
                if ((cockpitCam.cullingMask & airBit) == 0)
                    cockpitCam.cullingMask |= airBit;

                int cockCamId = cockpitCam.GetInstanceID();
                if (_cockpitRendererMaskPatchedId != cockCamId)
                {
                    _cockpitRendererMaskPatchedId = cockCamId;
                    EnsureRendererIncludesLayer(cockpitCam, airLayer, "V8.1 CockpitAirframe");
                }

                // Immediately return any newly-detached battle-damage parts in _persistentOwnLayers back to their vanilla layer.
                for (int i = _persistentOwnLayers.Count - 1; i >= 0; i--)
                {
                    SavedGoLayer p = _persistentOwnLayers[i];
                    if (p.Go == null || (p.OwnerPart != null && p.OwnerPart.IsDetached()))
                    {
                        if (p.Go != null) p.Go.layer = p.OrigLayer;
                        if (p.Go != null) _persistentOrigLayerByGoId.Remove(p.Go.GetInstanceID());
                        _persistentOwnLayers.RemoveAt(i);
                    }
                }

                // Expand cockpitCamRender farClipPlane (default 5m -> 60m) so full wings/tail/nose/ordnance draw on cockpitCamRender.
                // v0.9.7: On uncrewed UCAVs (isMechanicalPilot), match cockpitCam.nearClipPlane to mainCam.nearClipPlane (0.20m)
                // so the exterior nose cone (< 0.20m) stays clipped while wings & fuselage (>= 0.20m) isolate cleanly!
                _savedCockpitNear = cockpitCam.nearClipPlane;
                _savedCockpitFar = cockpitCam.farClipPlane;
                _cockpitNearOverridden = false;
                if (isMechanicalPilot && mainCam.nearClipPlane > cockpitCam.nearClipPlane)
                {
                    cockpitCam.nearClipPlane = mainCam.nearClipPlane;
                    _cockpitNearOverridden = true;
                }
                if (cockpitCam.farClipPlane < 60.0f)
                    cockpitCam.farClipPlane = 60.0f;

                _swappedOwnLayers.Clear();
                _swappedGoIds.Clear();
                int vLayer = _visorLayer;
                int acLayer = _aircraftHudLayer;
                for (int i = 0; i < _cachedOwnRenderers.Count; i++)
                {
                    CachedOwnRenderer entry = _cachedOwnRenderers[i];
                    Renderer r = entry.Renderer;
                    if (r == null || !r.enabled) continue;
                    if (entry.OwnerPart != null && entry.OwnerPart.IsDetached()) continue;
                    GameObject go = entry.Go;
                    if (go == null || !go.activeInHierarchy) continue;
                    if (entry.IsExteriorGlass) continue;

                    int curLayer = go.layer;
                    if (curLayer == airLayer)
                        continue; // Already persistently isolated!
                    if (curLayer == _cockpitLayerIdx || curLayer == _hudLayerIdx || curLayer == _uiLayerIdx ||
                        curLayer == vLayer || curLayer == acLayer)
                        continue;

                    if (entry.NeedsPerFrameRestore)
                    {
                        if (_swappedGoIds.Add(entry.GoId))
                        {
                            _swappedOwnLayers.Add(new SavedGoLayer { Go = go, OwnerPart = entry.OwnerPart, OrigLayer = curLayer });
                            go.layer = airLayer;
                        }
                    }
                    else
                    {
                        if (!_persistentOrigLayerByGoId.ContainsKey(entry.GoId))
                        {
                            _persistentOrigLayerByGoId[entry.GoId] = curLayer;
                            _persistentOwnLayers.Add(new SavedGoLayer { Go = go, OwnerPart = entry.OwnerPart, OrigLayer = curLayer });
                        }
                        go.layer = airLayer;
                    }
                }

                _ownAircraftIsolated = true;
                _isolatedCockpitCam = cockpitCam;

                if (_lastLoggedOwnIsoId != uid)
                {
                    _lastLoggedOwnIsoId = uid;
                    string uname = unit != null ? unit.name : (fallbackRoot != null ? fallbackRoot.name : "null");
                    _log?.LogInfo($"v0.9.7 OwnAircraft isolation active: unit='{uname}' mech={isMechanicalPilot} layer={airLayer} persistentVisual={_persistentOwnLayers.Count} perFrameCollider={_swappedOwnLayers.Count}/{_cachedOwnRenderers.Count} near={_savedCockpitNear:F2}->{cockpitCam.nearClipPlane:F2} far={_savedCockpitFar:F1}->{cockpitCam.farClipPlane:F1}");
                }
            }
            catch (Exception ex)
            {
                EndOwnAircraftIsolation(restorePersistent: true);
                _log?.LogWarning($"v0.9.7 BeginOwnAircraftIsolation failed: {ex.Message}");
            }
        }

        private void ReleasePersistentOwnLayers()
        {
            try
            {
                for (int i = 0; i < _persistentOwnLayers.Count; i++)
                {
                    SavedGoLayer entry = _persistentOwnLayers[i];
                    if (entry.Go != null)
                        entry.Go.layer = entry.OrigLayer;
                }
            }
            catch { }
            _persistentOwnLayers.Clear();
            _persistentOrigLayerByGoId.Clear();
        }

        private void EndOwnAircraftIsolation(bool restorePersistent = false)
        {
            try
            {
                for (int i = 0; i < _swappedOwnLayers.Count; i++)
                {
                    SavedGoLayer entry = _swappedOwnLayers[i];
                    if (entry.Go != null)
                        entry.Go.layer = entry.OrigLayer;
                }
            }
            catch { }
            _swappedOwnLayers.Clear();
            _swappedGoIds.Clear();
            if (restorePersistent && _persistentOwnLayers.Count > 0)
            {
                ReleasePersistentOwnLayers();
            }
            if (_isolatedCockpitCam != null)
            {
                try
                {
                    if (_cockpitNearOverridden)
                        _isolatedCockpitCam.nearClipPlane = _savedCockpitNear;
                    _isolatedCockpitCam.farClipPlane = _savedCockpitFar;
                }
                catch { }
                _cockpitNearOverridden = false;
                _isolatedCockpitCam = null;
            }
            _ownAircraftIsolated = false;
        }

        private static readonly FieldInfo _followingUnitField =
            typeof(CameraStateManager).GetField("followingUnit", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
        private static FieldInfo _aircraftCockpitRenderersField;
        private static FieldInfo _canopyGlassRenderersField;

        private static bool IsExteriorTransparentGlass(Renderer r)
        {
            if (r == null) return false;
            string rname = r.name ?? "";
            bool isInteriorName =
                rname.IndexOf("_int", StringComparison.OrdinalIgnoreCase) >= 0 ||
                rname.IndexOf("interior", StringComparison.OrdinalIgnoreCase) >= 0;
            if (isInteriorName) return false;
            Material[] mats = r.sharedMaterials;
            if (mats == null || mats.Length == 0) return false;
            bool anyTransparentGlass = false;
            for (int i = 0; i < mats.Length; i++)
            {
                Material m = mats[i];
                if (m == null) continue;
                string mname = m.name ?? "";
                string sname = m.shader != null ? (m.shader.name ?? "") : "";
                if (sname.IndexOf("canopy_int", StringComparison.OrdinalIgnoreCase) >= 0 ||
                    mname.IndexOf("_int", StringComparison.OrdinalIgnoreCase) >= 0)
                    return false;
                bool isExtGlassShader =
                    sname.Equals("Shader Graphs/glass", StringComparison.OrdinalIgnoreCase) ||
                    (m.renderQueue >= 2500 &&
                     (sname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                      mname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                      rname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0));
                if (isExtGlassShader)
                    anyTransparentGlass = true;
                else
                    return false;
            }
            return anyTransparentGlass;
        }

        private int TameCanopyGlassReflections(CameraStateManager csm, Transform root)
        {
            int tamed = 0;
            try
            {
                var candidates = new System.Collections.Generic.HashSet<Renderer>();
                var canopyGlassSet = new System.Collections.Generic.HashSet<Renderer>();

                // 0. V9.1: Include ALL renderers across Unit.GetAllParts() / cached own-aircraft parts!
                //    In Nuclear Option, multi-part aircraft (e.g. UH-90 Ibis UtilityHelo1, AttackHelo1, QuadVTOL1)
                //    keep cockpit & canopy glass on separate root UnitPart GameObjects outside followingRB.transform.root.
                for (int i = 0; i < _cachedOwnRenderers.Count; i++)
                {
                    Renderer cr = _cachedOwnRenderers[i].Renderer;
                    if (cr != null) candidates.Add(cr);
                }

                Component followingUnit = (_followingUnitField != null && csm != null) ? _followingUnitField.GetValue(csm) as Component : null;
                if (followingUnit != null)
                {
                    EnsureOwnAircraftReflection(followingUnit.GetType());
                    try
                    {
                        if (_unitGetAllPartsMethod != null)
                        {
                            var parts = _unitGetAllPartsMethod.Invoke(followingUnit, null) as System.Collections.IList;
                            if (parts != null)
                            {
                                for (int i = 0; i < parts.Count; i++)
                                {
                                    UnitPart part = parts[i] as UnitPart;
                                    if (part == null || part.IsDetached()) continue;
                                    Renderer[] pr = part.GetComponentsInChildren<Renderer>(true);
                                    for (int k = 0; k < pr.Length; k++)
                                        if (pr[k] != null) candidates.Add(pr[k]);
                                    MonoBehaviour[] pmbs = part.GetComponentsInChildren<MonoBehaviour>(true);
                                    for (int k = 0; k < pmbs.Length; k++)
                                    {
                                        MonoBehaviour mb = pmbs[k];
                                        if (mb == null || mb.GetType().Name != "Canopy") continue;
                                        if (_canopyGlassRenderersField == null)
                                            _canopyGlassRenderersField = mb.GetType().GetField("glassRenderers", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                                        var arr = _canopyGlassRenderersField != null ? _canopyGlassRenderersField.GetValue(mb) as Renderer[] : null;
                                        if (arr != null)
                                        {
                                            for (int j = 0; j < arr.Length; j++)
                                            {
                                                if (arr[j] != null) { candidates.Add(arr[j]); canopyGlassSet.Add(arr[j]); }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    catch { }

                    try
                    {
                        if (_aircraftCanopiesField != null && _aircraftCanopiesField.DeclaringType.IsAssignableFrom(followingUnit.GetType()))
                        {
                            var canopies = _aircraftCanopiesField.GetValue(followingUnit) as Array;
                            if (canopies != null)
                            {
                                for (int i = 0; i < canopies.Length; i++)
                                {
                                    Component can = canopies.GetValue(i) as Component;
                                    if (can == null) continue;
                                    if (_canopyGlassRenderersField == null)
                                        _canopyGlassRenderersField = can.GetType().GetField("glassRenderers", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                                    var garr = _canopyGlassRenderersField != null ? _canopyGlassRenderersField.GetValue(can) as Renderer[] : null;
                                    if (garr != null)
                                    {
                                        for (int j = 0; j < garr.Length; j++)
                                        {
                                            if (garr[j] != null) { candidates.Add(garr[j]); canopyGlassSet.Add(garr[j]); }
                                        }
                                    }
                                    Renderer[] cr = can.GetComponentsInChildren<Renderer>(true);
                                    for (int j = 0; j < cr.Length; j++)
                                        if (cr[j] != null) candidates.Add(cr[j]);
                                }
                            }
                        }
                    }
                    catch { }
                }

                // 1. Exact source: Canopy.glassRenderers on every Canopy component under root.
                if (root != null)
                {
                    MonoBehaviour[] mbs = root.GetComponentsInChildren<MonoBehaviour>(true);
                    for (int i = 0; i < mbs.Length; i++)
                    {
                        MonoBehaviour mb = mbs[i];
                        if (mb == null) continue;
                        Type t = mb.GetType();
                        if (t.Name == "Canopy")
                        {
                            if (_canopyGlassRenderersField == null)
                                _canopyGlassRenderersField = t.GetField("glassRenderers", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                            if (_canopyGlassRenderersField != null)
                            {
                                var arr = _canopyGlassRenderersField.GetValue(mb) as Renderer[];
                                if (arr != null)
                                {
                                    for (int j = 0; j < arr.Length; j++)
                                    {
                                        if (arr[j] != null)
                                        {
                                            candidates.Add(arr[j]);
                                            canopyGlassSet.Add(arr[j]);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // 2. Also inspect Aircraft.cockpitRenderers (for fixed windscreen panes / 1st-person glass).
                if (followingUnit != null)
                {
                    Type ut = followingUnit.GetType();
                    if (_aircraftCockpitRenderersField == null || _aircraftCockpitRenderersField.DeclaringType != ut)
                        _aircraftCockpitRenderersField = ut.GetField("cockpitRenderers", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                    if (_aircraftCockpitRenderersField != null)
                    {
                        var arr = _aircraftCockpitRenderersField.GetValue(followingUnit) as Renderer[];
                        if (arr != null)
                        {
                            for (int i = 0; i < arr.Length; i++)
                                if (arr[i] != null) candidates.Add(arr[i]);
                        }
                    }
                }

                // 3. Fallback: scan hierarchy under root for any remaining glass/canopy renderers.
                if (root != null)
                {
                    Renderer[] all = root.GetComponentsInChildren<Renderer>(true);
                    for (int i = 0; i < all.Length; i++)
                        if (all[i] != null) candidates.Add(all[i]);
                }

                int diagLogged = 0;
                foreach (Renderer r in candidates)
                {
                    if (r == null) continue;
                    string rname = r.name ?? "";
                    bool fromCanopyField = canopyGlassSet.Contains(r);
                    Material[] mats = r.materials;
                    if (mats == null) continue;
                    for (int j = 0; j < mats.Length; j++)
                    {
                        Material m = mats[j];
                        if (m == null) continue;
                        string mname = m.name ?? "";
                        string sname = m.shader != null ? (m.shader.name ?? "") : "";

                        // Never touch HUD glass, MFD screens, dials, gauges, or emissive lights.
                        bool isInstrument =
                            rname.IndexOf("hud", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            rname.IndexOf("mfd", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            rname.IndexOf("screen", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            mname.IndexOf("hud", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            mname.IndexOf("mfd", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            mname.IndexOf("screen", StringComparison.OrdinalIgnoreCase) >= 0;
                        if (isInstrument && !fromCanopyField) continue;

                        bool isCanopyShader =
                            sname.IndexOf("canopy_int", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            sname.Equals("Shader Graphs/glass", StringComparison.OrdinalIgnoreCase);

                        bool nameHint =
                            rname.IndexOf("canopy", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            rname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            rname.IndexOf("windshield", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            rname.IndexOf("windscreen", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            mname.IndexOf("canopy", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            mname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            sname.IndexOf("glass", StringComparison.OrdinalIgnoreCase) >= 0 ||
                            sname.IndexOf("canopy", StringComparison.OrdinalIgnoreCase) >= 0;

                        bool isGlass = fromCanopyField || isCanopyShader || (m.renderQueue >= 2500 && nameHint);
                        if (!isGlass) continue;

                        if (diagLogged < 4 && m.shader != null)
                        {
                            diagLogged++;
                            var sb = new System.Text.StringBuilder();
                            int pCount = m.shader.GetPropertyCount();
                            for (int p = 0; p < pCount && p < 32; p++)
                            {
                                if (p > 0) sb.Append(',');
                                sb.Append(m.shader.GetPropertyName(p));
                            }
                            _log?.LogInfo($"V9.1 Canopy glass props: r='{rname}' m='{mname}' s='{sname}' q={m.renderQueue} fromCanopy={fromCanopyField} props=[{sb}]");
                        }

                        // Exact Nuclear Option canopy_int Shader Graph properties (sunlight transmission + glare multiplier + ambient haze).
                        // Keep _Cracked_Amount untouched so canopy battle damage still renders cleanly.
                        if (m.HasProperty("_Transmission_Strength")) m.SetFloat("_Transmission_Strength", 0f);
                        if (m.HasProperty("_Strength_Mult")) m.SetFloat("_Strength_Mult", 0f);
                        if (m.HasProperty("_Ambient_Contribution")) m.SetFloat("_Ambient_Contribution", 0f);
                        if (m.HasProperty("_Smoothness")) m.SetFloat("_Smoothness", 0f);
                        if (m.HasProperty("_Glossiness")) m.SetFloat("_Glossiness", 0f);
                        if (m.HasProperty("_Metallic")) m.SetFloat("_Metallic", 0f);
                        if (m.HasProperty("_SpecularHighlights")) m.SetFloat("_SpecularHighlights", 0f);
                        if (m.HasProperty("_EnvironmentReflections")) m.SetFloat("_EnvironmentReflections", 0f);
                        if (m.HasProperty("_SpecularIntensity")) m.SetFloat("_SpecularIntensity", 0f);
                        if (m.HasProperty("_ReflectionStrength")) m.SetFloat("_ReflectionStrength", 0f);
                        if (m.HasProperty("_ReflectionIntensity")) m.SetFloat("_ReflectionIntensity", 0f);
                        if (m.HasProperty("_Reflectivity")) m.SetFloat("_Reflectivity", 0f);
                        if (m.HasProperty("_FresnelStrength")) m.SetFloat("_FresnelStrength", 0f);
                        if (m.HasProperty("_Glare")) m.SetFloat("_Glare", 0f);
                        if (m.HasProperty("_SpecColor")) m.SetColor("_SpecColor", Color.black);
                        if (m.HasProperty("_ReflectionColor")) m.SetColor("_ReflectionColor", Color.black);
                        if (m.HasProperty("_ReflectColor")) m.SetColor("_ReflectColor", Color.black);
                        if (m.shader != null)
                        {
                            int pCount = m.shader.GetPropertyCount();
                            for (int p = 0; p < pCount; p++)
                            {
                                string pn = m.shader.GetPropertyName(p);
                                if (string.IsNullOrEmpty(pn)) continue;
                                bool isReflProp =
                                    pn.IndexOf("spec", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                    pn.IndexOf("refl", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                    pn.IndexOf("gloss", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                    pn.IndexOf("smooth", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                    pn.IndexOf("glare", StringComparison.OrdinalIgnoreCase) >= 0 ||
                                    pn.IndexOf("fresnel", StringComparison.OrdinalIgnoreCase) >= 0;
                                if (!isReflProp) continue;
                                var pt = m.shader.GetPropertyType(p);
                                if (pt == UnityEngine.Rendering.ShaderPropertyType.Float || pt == UnityEngine.Rendering.ShaderPropertyType.Range)
                                    m.SetFloat(pn, 0f);
                                else if (pt == UnityEngine.Rendering.ShaderPropertyType.Color)
                                    m.SetColor(pn, Color.black);
                            }
                        }
                        m.EnableKeyword("_SPECULARHIGHLIGHTS_OFF");
                        m.EnableKeyword("_ENVIRONMENTREFLECTIONS_OFF");
                        m.EnableKeyword("_GLOSSYREFLECTIONS_OFF");
                        tamed++;
                        if (tamed <= 6)
                            _log?.LogInfo($"V9.1 Canopy glare tamed: renderer='{rname}' mat='{mname}' shader='{sname}' queue={m.renderQueue} fromCanopy={fromCanopyField}");
                    }
                }
                if (tamed == 0)
                    _log?.LogInfo($"V9.1 Canopy glare check: no matching glass materials found on {(root != null ? root.name : "null")} (candidates={candidates.Count}, canopyGlass={canopyGlassSet.Count})");
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"V9.1 TameCanopyGlassReflections failed: {ex.Message}");
            }
            return tamed;
        }

        [HarmonyPatch(typeof(FloatingOrigin), "ShiftRoots")]
        private static class FloatingOriginPatch
        {
            private static void Postfix(Vector3 shiftBy)
            {
                _originEpoch++;
                _lastOriginShift = shiftBy;
                _originShiftedThisFrame = true;
#if EVAL_HARNESS
                _evalControllerStatic?.OnOriginShifted(shiftBy);
#endif
            }
        }

        [HarmonyPatch(typeof(GameManager), "LimitFrameRate")]
        private static class LimitFrameRatePatch
        {
            private static void Postfix()
            {
                if (_targetBaseFpsStatic > 0)
                    ApplyFrameCap();
            }
        }

        [HarmonyPatch(typeof(CameraCockpitState), "UpdateState")]
        private static class CockpitInputSamplePatch
        {
            private static void Prefix()
            {
                SharedMemoryWriter.QueryPerformanceCounter(out long q);
                _lastInputSampleQpcStatic = q;
                _savedViewSensStatic = PlayerSettings.viewSensitivity;
                _savedViewSmoothStatic = PlayerSettings.viewSmoothing;
                float fpsComp = 1f;
                if (_fpsIndependentLookStatic)
                {
                    // Exact inverse of the game's unscaledDeltaTime factor (no clamping beyond sanity, so hitches stay linear too).
                    float udt = Mathf.Clamp(Time.unscaledDeltaTime, 0.001f, 0.25f);
                    fpsComp = LookReferenceDt / udt;
                }
                PlayerSettings.viewSensitivity = _savedViewSensStatic * _viewSensScaleStatic * fpsComp;
                // V6.2: Zero viewSmoothing in-memory during cockpit update so Unity's rendered camera
                // tracks raw mouse counts with 0-frame lag instead of holding Latewarp edge inpainting across frames.
                PlayerSettings.viewSmoothing = 0f;
            }

            private static void Postfix()
            {
                PlayerSettings.viewSensitivity = _savedViewSensStatic;
                PlayerSettings.viewSmoothing = _savedViewSmoothStatic;
            }
        }

        [HarmonyPatch(typeof(ScriptableRenderer), "AddRenderPasses")]
        private static class AddRenderPassesPatch
        {
            private static void Postfix(ScriptableRenderer __instance, ref RenderingData renderingData)
            {
                if (__instance == null || !_inPlaneCockpitStatic)
                    return;
                Camera cam = renderingData.cameraData.camera;
                if (cam == null)
                    return;

                // v0.9.7: Enqueue single-cull HudSplitRenderPass directly onto PhysicalHUDRoot.hudOverlayCamera (targetTexture != null).
                if (_hudOverlayCamStatic != null && ReferenceEquals(cam, _hudOverlayCamStatic))
                {
                    HudSplitRenderPass splitPass = _hudSplitPassStatic;
                    if (splitPass != null && (splitPass.AircraftHudTarget != null || splitPass.VisorTarget != null))
                    {
                        try
                        {
                            __instance.EnqueuePass(splitPass);
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedEnqueueErrStatic)
                            {
                                _loggedEnqueueErrStatic = true;
                                _log?.LogWarning($"HudSplitRenderPass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }
                    return;
                }

                if (cam.cameraType != CameraType.Game || cam.orthographic || cam.targetTexture != null)
                    return;

                // V8.3: Capture mainCamera's 100% unoccluded outside-world depth at native camera render resolution
                // (e.g. 1706x1066 under DLSS Quality, avoiding 2.25x redundant upscaling and VRAM!).
                if (_fourLayerEnabledStatic && _mainCamStatic != null && _cockpitCamStatic != null && ReferenceEquals(cam, _mainCamStatic))
                {
                    WorldDepthCapturePass wdPass = _worldDepthPassStatic;
                    if (wdPass != null)
                    {
                        try
                        {
                            int dw = renderingData.cameraData.cameraTargetDescriptor.width;
                            int dh = renderingData.cameraData.cameraTargetDescriptor.height;
                            if (dw <= 0 || dh <= 0) { dw = Screen.width; dh = Screen.height; }
                            wdPass.EnsureTarget(dw, dh);
                            __instance.EnqueuePass(wdPass);
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedCockpitMaskErrStatic)
                            {
                                _loggedCockpitMaskErrStatic = true;
                                _log?.LogWarning($"WorldDepthCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }
                }

                // V7/V8: Capture cockpitCamRender's opaque cockpit depth mask at camera render resolution, and only
                // capture fallback pre-cockpit world HDR when DLSS world output is unavailable (saves 197 MB VRAM + blit!).
                if (_cockpitCamStatic != null && ReferenceEquals(cam, _cockpitCamStatic))
                {
                    WorldPreCockpitCapturePass worldPass = _fourLayerEnabledStatic ? _worldPreCockpitPassStatic : null;
                    if (worldPass != null)
                    {
                        try
                        {
                            if (WorldPostCapturePass.IsDlssWorldOutputAvailable())
                            {
                                worldPass.ReleaseTargets();
                            }
                            else
                            {
                                worldPass.EnsureTarget(Screen.width, Screen.height);
                                __instance.EnqueuePass(worldPass);
                            }
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedCockpitMaskErrStatic)
                            {
                                _loggedCockpitMaskErrStatic = true;
                                _log?.LogWarning($"WorldPreCockpitCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }

                    CockpitMaskCapturePass maskPass = _cockpitMaskPassStatic;
                    if (maskPass != null)
                    {
                        try
                        {
                            int mw = renderingData.cameraData.cameraTargetDescriptor.width;
                            int mh = renderingData.cameraData.cameraTargetDescriptor.height;
                            if (mw <= 0 || mh <= 0) { mw = Screen.width; mh = Screen.height; }
                            maskPass.EnsureTarget(mw, mh);
                            __instance.EnqueuePass(maskPass);
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedCockpitMaskErrStatic)
                            {
                                _loggedCockpitMaskErrStatic = true;
                                _log?.LogWarning($"CockpitMaskCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }
                }

#if EVAL_HARNESS
                {
                    uint evalFrame = unchecked((uint)Time.frameCount);
                    _evalControllerStatic?.OnAddRenderPasses(__instance, ref renderingData, _mainCamStatic, _cockpitCamStatic, _worldDepthPassStatic?.GetRtForFrame(evalFrame), _cockpitMaskPassStatic?.GetRtForFrame(evalFrame));
                }
#endif
                if (!renderingData.cameraData.resolveFinalTarget)
                    return;

                // V8: PreHudCapturePass at AfterRendering-1 (999: exact World+Cockpit+Wings before HUDUnifiedGlowPass).
                PreHudCapturePass preHud = _fourLayerEnabledStatic ? _preHudPassStatic : null;
                if (preHud != null)
                {
                    try
                    {
                        preHud.EnsureTarget(Screen.width, Screen.height);
                        __instance.EnqueuePass(preHud);
                    }
                    catch (Exception ex)
                    {
                        if (!_loggedEnqueueErrStatic)
                        {
                            _loggedEnqueueErrStatic = true;
                            _log?.LogWarning($"PreHudCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                        }
                    }
                }

                // V8.2: WorldPostCapturePass at AfterRendering-1 (999: exact UberPost + _InternalLut applied to
                // NuclearDLSS's native 2560x1600 unoccluded outside-world HDR).
                WorldPostCapturePass worldPost = (_fourLayerEnabledStatic && _cockpitCamStatic != null) ? _worldPostPassStatic : null;
                if (worldPost != null)
                {
                    try
                    {
                        worldPost.EnsureTarget(Screen.width, Screen.height);
                        __instance.EnqueuePass(worldPost);
                    }
                    catch (Exception ex)
                    {
                        if (!_loggedEnqueueErrStatic)
                        {
                            _loggedEnqueueErrStatic = true;
                            _log?.LogWarning($"WorldPostCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                        }
                    }
                }

                // V8.1: PostWorldHudCapturePass at AfterRendering+1 (1001: World+Cockpit+WorldMarkers, no AircraftHUD)
                // followed by AircraftHudCompositePass at AfterRendering+2 (1002: draws Layer 30 Aircraft Nose HUD).
                if (_fourLayerEnabledStatic && _splitAircraftHudStatic)
                {
                    PostWorldHudCapturePass pwhPass = _postWorldHudPassStatic;
                    if (pwhPass != null)
                    {
                        try
                        {
                            pwhPass.EnsureTarget(Screen.width, Screen.height);
                            __instance.EnqueuePass(pwhPass);
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedEnqueueErrStatic)
                            {
                                _loggedEnqueueErrStatic = true;
                                _log?.LogWarning($"PostWorldHudCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }

                    AircraftHudCompositePass acHudPass = _aircraftHudPassStatic;
                    if (acHudPass != null && acHudPass.HudTexture != null)
                    {
                        try
                        {
                            __instance.EnqueuePass(acHudPass);
                        }
                        catch (Exception ex)
                        {
                            if (!_loggedEnqueueErrStatic)
                            {
                                _loggedEnqueueErrStatic = true;
                                _log?.LogWarning($"AircraftHudCompositePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                            }
                        }
                    }
                }

                // HudlessCapturePass at AfterRendering+3 (1003 when split, 1001 when not: World+Cockpit+WorldMarkers+AircraftHUD).
                HudlessCapturePass pass = _hudlessPassStatic;
                if (pass != null)
                {
                    try
                    {
                        pass.EnsureTarget(Screen.width, Screen.height);
                        __instance.EnqueuePass(pass);
                    }
                    catch (Exception ex)
                    {
                        if (!_loggedEnqueueErrStatic)
                        {
                            _loggedEnqueueErrStatic = true;
                            _log?.LogWarning($"HudlessCapturePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                        }
                    }
                }

                // V8 / V8.1: Composite camera-locked PhysicalHMDCenter at AfterRendering+4 (strictly AFTER HudlessCapturePass)
                // so reflex2warp's paired-UI extractor puts it into Layer 4 (0-DoF static UI).
                HmdVisorCompositePass visorPass = _splitVisorHmdStatic ? _hmdVisorPassStatic : null;
                if (visorPass != null && visorPass.VisorTexture != null)
                {
                    try
                    {
                        __instance.EnqueuePass(visorPass);
                    }
                    catch (Exception ex)
                    {
                        if (!_loggedEnqueueErrStatic)
                        {
                            _loggedEnqueueErrStatic = true;
                            _log?.LogWarning($"HmdVisorCompositePass AddRenderPasses failed on {cam.name}: {ex.Message}");
                        }
                    }
                }
            }
        }

        [HarmonyPatch(typeof(CursorManager), "set_Visible")]
        private static class CursorManagerSetVisiblePatch
        {
            private static void Prefix(ref bool value)
            {
                if (_settingsUiOpenStatic)
                    value = true;
            }
        }

        [HarmonyPatch(typeof(CursorManager), "Refresh")]
        private static class CursorManagerRefreshPatch
        {
            private static void Postfix()
            {
                if (_settingsUiOpenStatic)
                {
                    Cursor.visible = true;
                    Cursor.lockState = CursorLockMode.None;
                }
            }
        }
    }
}
