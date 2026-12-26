using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using BepInEx.Configuration;
using BepInEx.Logging;
using UnityEngine;
using UnityEngine.Rendering;

namespace NuclearOptionWarpBridge
{
    /// <summary>
    /// Accessible, DPI-scaled in-game Settings & Preflight Health UI for Nuclear Option ATW.
    /// Designed so unfamiliar players can configure, troubleshoot, and tune ATW entirely in-game
    /// (via F9 or the unobtrusive menu pill) without ever opening ReShade's developer menu.
    /// </summary>
    internal sealed class AtwSettingsUi : IDisposable
    {
        [DllImport("user32.dll")]
        private static extern short GetAsyncKeyState(int vKey);

        private const int VkEscape = 0x1B;
        private const int VkF8 = 0x77;
        private const int VkF9 = 0x78;
        private const int VkInsert = 0x2D;
        private const int VkEnd = 0x23;

        internal sealed class BridgeBindings
        {
            public ConfigEntry<bool> BridgeEnabled;
            public ConfigEntry<int> TargetBaseFps;
            public ConfigEntry<float> ViewSensScale;
            public ConfigEntry<bool> FpsIndependentLook;
            public ConfigEntry<bool> ReduceCanopyGlare;
            public ConfigEntry<bool> FourLayerCompositor;
            public ConfigEntry<bool> SeparateOwnAircraft;
            public ConfigEntry<bool> SplitAircraftHud;
            public ConfigEntry<bool> SplitVisorHmd;
            public ConfigEntry<bool> WarpFlightHud;
            public ConfigEntry<string> MenuHotkey;
            public ConfigEntry<bool> ShowMenuButton;
            public ConfigEntry<bool> FirstRunHintShown;
            public Action SaveConfig;
        }

        private readonly BridgeBindings _cfg;
        private readonly ManualLogSource _log;
        private readonly StatusMemoryReader _statusReader = new StatusMemoryReader();

        private bool _isOpen;
        private int _activeTab; // 0 = Easy Setup, 1 = Advanced, 2 = Live Status & Help
        private Vector2 _scrollPos;
        private Rect _windowRect = new Rect(0, 0, 740, 650);
        private bool _windowInitialized;
        private float _lastScale = -1f;
        private int _lastScreenW;
        private int _lastScreenH;

        private bool _hotkeyWasDown;
        private bool _escWasDown;

        // First-run welcome banner (dismissed permanently once acknowledged or menu opened)
        private float _firstRunBannerUntil = -1f;
        private string _toastText;
        private float _toastUntil;

        // Live status & INI mirror
        private AtwLiveStatus _liveStatus;
        private float _nextPollTime;
        private uint _lastSyncedConfigGen;
        private bool _iniLoaded;
        private string _resolvedIniPath;

        // Cached editable Reflex2Warp.ini fields
        private bool _r2wEnabled = true;
        private int _r2wPresentFpsCap;
        private int _r2wCleanWarp = 1;
        private int _r2wQueuedFrames = 1;
        private bool _r2wTranslate = true;
        private float _r2wEdgeBlur = 1.0f;
        private float _r2wLatencyReduction = 1.0f;
        private float _r2wMaxHorizonMs = 34.0f;
        private float _r2wStrength = 1.0f;
        private bool _iniWritePending;
        private float _iniWriteAtTime;

        // NuclearOptionDLSS live reflection (for Preflight Health Check + one-click DLSS FG disable)
        private bool _dlssReflectInit;
        private FieldInfo _dlssSelfField;
        private FieldInfo _dlssFgField;
        private FieldInfo _dlssMfgField;
        private PropertyInfo _dlssActiveQualityProp;
        private PropertyInfo _dlssHasDlssProp;
        private FieldInfo _dlssDisabledField;

        // Disk file health checks (cached once on open / every 5 s)
        private float _nextDiskCheckTime;
        private bool _diskHasAddon;
        private bool _diskHasInputHelper;
        private bool _diskHasLatewarpDll;
        private bool _diskHasReshade;
        private string _gameRootDir;

        // Cached IMGUI textures & styles
        private bool _stylesInit;
        private Texture2D _texBgDark;
        private Texture2D _texCard;
        private Texture2D _texCardBorder;
        private Texture2D _texBtn;
        private Texture2D _texBtnHover;
        private Texture2D _texBtnActive;
        private Texture2D _texBtnGreen;
        private Texture2D _texBtnAmber;
        private Texture2D _texBtnRed;
        private Texture2D _texPill;
        private Texture2D _texPillHover;
        private Texture2D _texBannerOk;
        private Texture2D _texBannerWarn;
        private Texture2D _texBannerErr;
        private Texture2D _texSliderBg;
        private Texture2D _texSliderThumb;

        private GUIStyle _winStyle;
        private GUIStyle _cardStyle;
        private GUIStyle _titleStyle;
        private GUIStyle _subtitleStyle;
        private GUIStyle _sectionStyle;
        private GUIStyle _labelStyle;
        private GUIStyle _mutedStyle;
        private GUIStyle _boldLabelStyle;
        private GUIStyle _btnStyle;
        private GUIStyle _btnActiveStyle;
        private GUIStyle _btnGreenStyle;
        private GUIStyle _btnAmberStyle;
        private GUIStyle _btnRedStyle;
        private GUIStyle _tabStyle;
        private GUIStyle _tabActiveStyle;
        private GUIStyle _pillStyle;
        private GUIStyle _bannerOkStyle;
        private GUIStyle _bannerWarnStyle;
        private GUIStyle _bannerErrStyle;
        private GUIStyle _badgeStyle;
        private GUIStyle _sliderStyle;
        private GUIStyle _sliderThumbStyle;

        public bool IsOpen => _isOpen;

        public AtwSettingsUi(BridgeBindings bindings, ManualLogSource log)
        {
            _cfg = bindings;
            _log = log;
            _gameRootDir = ResolveGameRoot();
            _resolvedIniPath = FindReflex2WarpIniPath();
            LoadIniValues();
            if (!_cfg.FirstRunHintShown.Value)
                _firstRunBannerUntil = Time.realtimeSinceStartup + 14f;
        }

        public void Update(bool inLiveCockpit, bool isPaused)
        {
            float now = Time.realtimeSinceStartup;

            // 1. Poll hotkey (edge-triggered, works regardless of Unity Input System / Rewired)
            if (Application.isFocused)
            {
                int vk = ParseHotkeyVk(_cfg.MenuHotkey.Value);
                bool down = vk > 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
                if (down && !_hotkeyWasDown)
                {
                    SetOpen(!_isOpen);
                }
                _hotkeyWasDown = down;

                bool escDown = (GetAsyncKeyState(VkEscape) & 0x8000) != 0;
                if (_isOpen && escDown && !_escWasDown)
                {
                    SetOpen(false);
                }
                _escWasDown = escDown;
            }
            else
            {
                _hotkeyWasDown = false;
                _escWasDown = false;
            }

            // 2. Keep cursor visible & unlocked while ATW Settings panel is open
            if (_isOpen)
            {
                if (!Cursor.visible) Cursor.visible = true;
                if (Cursor.lockState != CursorLockMode.None) Cursor.lockState = CursorLockMode.None;
            }

            // 3. Flush debounced Reflex2Warp.ini writes cleanly
            if (_iniWritePending && now >= _iniWriteAtTime)
            {
                _iniWritePending = false;
                WriteIniValues();
            }

            // 4. Poll live status from reflex2warp.addon64 when open or when menu pill is visible
            bool needPoll = _isOpen || (_cfg.ShowMenuButton.Value && (!inLiveCockpit || isPaused));
            if (needPoll && now >= _nextPollTime)
            {
                _nextPollTime = now + (_isOpen ? 0.25f : 1.0f);
                if (_statusReader.TryRead(out AtwLiveStatus st))
                {
                    _liveStatus = st;
                    if (!string.IsNullOrEmpty(st.IniPath) && File.Exists(st.IniPath))
                        _resolvedIniPath = st.IniPath;

                    // Sync live INI values when reflex2warp changed them externally (e.g. user pressed F7)
                    if (st.Fresh && st.ConfigGeneration != 0 && st.ConfigGeneration != _lastSyncedConfigGen && !_iniWritePending)
                    {
                        _lastSyncedConfigGen = st.ConfigGeneration;
                        _r2wEnabled = st.Enabled;
                        _r2wPresentFpsCap = st.PresentFpsCap;
                        _r2wCleanWarp = Mathf.Clamp(st.CleanWarpMode, 0, 2);
                        _r2wQueuedFrames = Mathf.Clamp(st.PresentQueuedFrames, 1, 3);
                        _r2wTranslate = st.NoBridgeTranslate;
                        _r2wEdgeBlur = Mathf.Clamp(st.EdgeBlur, 0f, 2f);
                        _r2wLatencyReduction = Mathf.Clamp01(st.LatencyReduction);
                        _r2wMaxHorizonMs = Mathf.Clamp(st.NoBridgeMaxHorizonMs, 0f, 80f);
                        _r2wStrength = Mathf.Clamp(st.NoBridgeStrength, 0f, 1.5f);
                        _iniLoaded = true;
                    }
                }
                else
                {
                    _liveStatus.Connected = false;
                    _liveStatus.Fresh = false;
                }
            }

            if (_isOpen && now >= _nextDiskCheckTime)
            {
                _nextDiskCheckTime = now + 5.0f;
                RefreshDiskChecks();
            }
        }

        public void SetOpen(bool open)
        {
            if (_isOpen == open) return;
            _isOpen = open;
            if (open)
            {
                if (!_cfg.FirstRunHintShown.Value)
                {
                    _cfg.FirstRunHintShown.Value = true;
                    _firstRunBannerUntil = -1f;
                }
                if (!_iniLoaded) LoadIniValues();
                RefreshDiskChecks();
                _nextPollTime = 0f;
                Cursor.visible = true;
                Cursor.lockState = CursorLockMode.None;
            }
            else
            {
                if (_iniWritePending)
                {
                    _iniWritePending = false;
                    WriteIniValues();
                }
                try { CursorManager.Refresh(); } catch { }
            }
        }

        public void OnGUI(bool inLiveCockpit, bool isPaused)
        {
            bool showPill = !_isOpen && _cfg.ShowMenuButton.Value && (!inLiveCockpit || isPaused);
            bool showFirstRun = !_isOpen && _firstRunBannerUntil > 0f && Time.realtimeSinceStartup < _firstRunBannerUntil;
            bool showToast = !_isOpen && !string.IsNullOrEmpty(_toastText) && Time.realtimeSinceStartup < _toastUntil;

            // Zero cost when actively flying in cockpit with menu closed!
            if (!_isOpen && !showPill && !showFirstRun && !showToast)
                return;

            EnsureStyles();

            float scale = Mathf.Clamp(Screen.height / 1080f, 0.78f, 2.0f);
            float virtW = Screen.width / scale;
            float virtH = Screen.height / scale;

            if (!_windowInitialized || Math.Abs(scale - _lastScale) > 0.01f || Screen.width != _lastScreenW || Screen.height != _lastScreenH)
            {
                _lastScale = scale;
                _lastScreenW = Screen.width;
                _lastScreenH = Screen.height;
                float w = Mathf.Min(760f, virtW - 40f);
                float h = Mathf.Min(680f, virtH - 40f);
                _windowRect = new Rect((virtW - w) * 0.5f, (virtH - h) * 0.5f, w, h);
                _windowInitialized = true;
            }

            Matrix4x4 prevMatrix = GUI.matrix;
            GUI.matrix = Matrix4x4.Scale(new Vector3(scale, scale, 1f));
            try
            {
                if (showPill)
                    DrawMenuPill(virtW);

                if (showFirstRun)
                    DrawFirstRunToast(virtW, virtH);
                else if (showToast)
                    DrawQuickToast(virtW, virtH, _toastText);

                if (_isOpen)
                {
                    _windowRect.width = Mathf.Min(760f, virtW - 32f);
                    _windowRect.height = Mathf.Min(680f, virtH - 32f);
                    _windowRect = GUI.Window(987654, _windowRect, DrawMainWindow, GUIContent.none, _winStyle);
                    _windowRect.x = Mathf.Clamp(_windowRect.x, 8f, Mathf.Max(8f, virtW - _windowRect.width - 8f));
                    _windowRect.y = Mathf.Clamp(_windowRect.y, 8f, Mathf.Max(8f, virtH - _windowRect.height - 8f));
                }
            }
            finally
            {
                GUI.matrix = prevMatrix;
            }
        }

        private void DrawMenuPill(float virtW)
        {
            string hk = HotkeyDisplayName(_cfg.MenuHotkey.Value);
            GetHealthSummary(out bool hasErr, out bool hasWarn, out _);

            string dotColor = hasErr ? "#EF4444" : (hasWarn ? "#F59E0B" : (_r2wEnabled ? "#22C55E" : "#94A3B8"));
            string label = hasErr
                ? $"<color={dotColor}>●</color>  ATW Setup Needed  [{hk}]"
                : (hasWarn
                    ? $"<color={dotColor}>●</color>  ATW Check Settings  [{hk}]"
                    : (_r2wEnabled
                        ? $"<color={dotColor}>●</color>  ATW Settings  [{hk}]"
                        : $"<color={dotColor}>●</color>  ATW Off  [{hk}]"));

            float pw = 235f;
            float ph = 30f;
            Rect r = new Rect((virtW - pw) * 0.5f, 10f, pw, ph);
            if (GUI.Button(r, label, _pillStyle))
            {
                SetOpen(true);
            }
        }

        private void DrawFirstRunToast(float virtW, float virtH)
        {
            string hk = HotkeyDisplayName(_cfg.MenuHotkey.Value);
            float w = 520f;
            float h = 56f;
            Rect r = new Rect((virtW - w) * 0.5f, virtH - h - 22f, w, h);
            GUI.Box(r, GUIContent.none, _bannerOkStyle);
            GUILayout.BeginArea(new Rect(r.x + 14f, r.y + 8f, r.width - 28f, r.height - 16f));
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("<b>Nuclear Option ATW v0.9.7 Ready</b>", _labelStyle);
            GUILayout.Label($"Press <b>{hk}</b> anytime (or click <b>ATW Settings</b> in menus) to tune smoothness & controls.", _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();
            if (GUILayout.Button("Open", _btnActiveStyle, GUILayout.Width(68f), GUILayout.Height(32f)))
            {
                SetOpen(true);
            }
            if (GUILayout.Button("OK", _btnStyle, GUILayout.Width(44f), GUILayout.Height(32f)))
            {
                _cfg.FirstRunHintShown.Value = true;
                _firstRunBannerUntil = -1f;
            }
            GUILayout.EndHorizontal();
            GUILayout.EndArea();
        }

        private void DrawQuickToast(float virtW, float virtH, string msg)
        {
            float w = 420f;
            float h = 36f;
            Rect r = new Rect((virtW - w) * 0.5f, virtH - h - 22f, w, h);
            GUI.Box(r, msg, _bannerOkStyle);
        }

        private void DrawMainWindow(int id)
        {
            // Drag handle along top header bar
            GUI.DragWindow(new Rect(0f, 0f, _windowRect.width - 110f, 44f));

            GUILayout.BeginVertical();

            // --- HEADER ---
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("Nuclear Option ATW  <color=#60A5FA>v0.9.7</color>", _titleStyle);
            GUILayout.Label("6-DoF Cockpit Asynchronous Timewarp  •  No ReShade menu needed", _subtitleStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();

            DrawLiveStatusBadge();
            GUILayout.Space(8f);
            if (GUILayout.Button("Close  [Esc]", _btnStyle, GUILayout.Width(96f), GUILayout.Height(32f)))
            {
                SetOpen(false);
            }
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            // --- PREFLIGHT HEALTH CHECK BANNER ---
            DrawPreflightBanner();

            GUILayout.Space(8f);

            // --- TABS ---
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Easy Setup", _activeTab == 0 ? _tabActiveStyle : _tabStyle, GUILayout.Height(32f))) _activeTab = 0;
            GUILayout.Space(6f);
            if (GUILayout.Button("Advanced Tuning", _activeTab == 1 ? _tabActiveStyle : _tabStyle, GUILayout.Height(32f))) _activeTab = 1;
            GUILayout.Space(6f);
            if (GUILayout.Button("Live Status & Help", _activeTab == 2 ? _tabActiveStyle : _tabStyle, GUILayout.Height(32f))) _activeTab = 2;
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            // --- SCROLLABLE CONTENT ---
            _scrollPos = GUILayout.BeginScrollView(_scrollPos, GUILayout.ExpandHeight(true));
            if (_activeTab == 0)
                DrawEasySetupTab();
            else if (_activeTab == 1)
                DrawAdvancedTab();
            else
                DrawStatusHelpTab();
            GUILayout.EndScrollView();

            // --- FOOTER ---
            GUILayout.Space(6f);
            GUILayout.BeginHorizontal();
            string hk = HotkeyDisplayName(_cfg.MenuHotkey.Value);
            string footerMsg = (!string.IsNullOrEmpty(_toastText) && Time.realtimeSinceStartup < _toastUntil)
                ? $"<color=#4ADE80>✓ {_toastText}</color>"
                : $"Hotkeys: <b>{hk}</b> Settings Menu  •  <b>F7</b> Toggle ATW On/Off  •  Changes apply live automatically";
            GUILayout.Label(footerMsg, _mutedStyle);
            GUILayout.EndHorizontal();

            GUILayout.EndVertical();
        }

        private void DrawLiveStatusBadge()
        {
            string badgeText;
            GUIStyle style = _badgeStyle;
            if (!_liveStatus.Connected || !_liveStatus.Fresh)
            {
                badgeText = "<color=#F59E0B>● Add-on Not Detected</color>";
            }
            else if (!_liveStatus.Enabled)
            {
                badgeText = "<color=#94A3B8>● ATW Off (F7)</color>";
            }
            else if (_liveStatus.OverlayShown && _liveStatus.PresentedFps > 1f)
            {
                badgeText = $"<color=#4ADE80>● Active {_liveStatus.PresentedFps:F0} Hz</color>";
            }
            else
            {
                badgeText = "<color=#38BDF8>● Ready (Enter Cockpit)</color>";
            }
            GUILayout.Label(badgeText, style, GUILayout.Height(32f));
        }

        private void DrawPreflightBanner()
        {
            bool isDx12 = SystemInfo.graphicsDeviceType == GraphicsDeviceType.Direct3D12;
            bool isExclusiveFs = Screen.fullScreenMode == FullScreenMode.ExclusiveFullScreen;
            GetDlssState(out bool dlssFound, out bool dlssSrActive, out bool dlssFgOn, out string dlssSrName);
            bool addonConnected = _liveStatus.Connected && _liveStatus.Fresh;
            bool latewarpOk = addonConnected ? _liveStatus.LatewarpDllLoaded : _diskHasLatewarpDll;
            bool rtssConflict = addonConnected && _liveStatus.RtssFallback;

            if (isDx12 && !isExclusiveFs && (!dlssFound || dlssSrActive) && !dlssFgOn && addonConnected && latewarpOk && !rtssConflict)
            {
                string refreshStr = _liveStatus.RefreshHz > 1f ? $"{_liveStatus.RefreshHz:F0} Hz display" : $"{Screen.width}×{Screen.height}";
                GUILayout.BeginVertical(_bannerOkStyle);
                GUILayout.Label($"<color=#4ADE80><b>✓ Preflight Ready:</b></color> DirectX 12  •  Borderless  •  DLSS {dlssSrName}  •  Reflex 2 Active  •  {refreshStr}", _labelStyle);
                GUILayout.EndVertical();
                return;
            }

            GUIStyle bannerStyle = (!isDx12 || !latewarpOk || !addonConnected) ? _bannerErrStyle : _bannerWarnStyle;
            GUILayout.BeginVertical(bannerStyle);
            GUILayout.Label("<b>Setup Check — Action Recommended:</b>", _boldLabelStyle);

            if (!isDx12)
            {
                GUILayout.Label($"<color=#F87171>• Wrong Graphics API ({SystemInfo.graphicsDeviceType}):</color> ATW requires DirectX 12. In Steam, choose <b>Play Nuclear Option (DirectX 12)</b> or add <b>-force-d3d12</b> to launch options.", _labelStyle);
            }

            if (isExclusiveFs)
            {
                GUILayout.BeginHorizontal();
                GUILayout.Label("<color=#FBBF24>• Exclusive Fullscreen:</color> Blocks ATW smooth presentation. Use Borderless Windowed.", _labelStyle);
                if (GUILayout.Button("Switch to Borderless", _btnAmberStyle, GUILayout.Width(160f), GUILayout.Height(24f)))
                {
                    Screen.fullScreenMode = FullScreenMode.FullScreenWindow;
                    ShowToast("Switched to Borderless Windowed!");
                }
                GUILayout.EndHorizontal();
            }

            if (dlssFound && dlssFgOn)
            {
                GUILayout.BeginHorizontal();
                GUILayout.Label("<color=#FBBF24>• DLSS Frame Generation is ON:</color> Disables 4-layer cockpit ATW and adds ~60 ms input lag.", _labelStyle);
                if (GUILayout.Button("Disable DLSS FG", _btnAmberStyle, GUILayout.Width(140f), GUILayout.Height(24f)))
                {
                    if (TryDisableDlssFg())
                        ShowToast("DLSS Frame Generation disabled! 4-layer ATW ready.");
                }
                GUILayout.EndHorizontal();
            }

            if (dlssFound && !dlssSrActive)
            {
                GUILayout.Label("<color=#FBBF24>• DLSS Super Resolution is Off:</color> Enable <b>DLSS Quality</b> or <b>DLAA</b> in Graphics Settings so Reflex 2 can initialize.", _labelStyle);
            }

            if (!addonConnected)
            {
                if (!_diskHasReshade)
                    GUILayout.Label("<color=#F87171>• ReShade not detected:</color> Install ReShade 6.9+ (<b>with full add-on support</b>) for DirectX 12.", _labelStyle);
                else if (!_diskHasAddon)
                    GUILayout.Label("<color=#F87171>• reflex2warp.addon64 missing:</color> Extract reflex2warp.addon64 & reflex2warp_input.exe next to NuclearOption.exe.", _labelStyle);
                else
                    GUILayout.Label("<color=#FBBF24>• ReShade add-on not connected:</color> Ensure you installed ReShade <b>with full add-on support</b> (if using NOMM, set ReShade AddonPath or copy .addon64 next to NuclearOption.exe).", _labelStyle);
            }

            if (!latewarpOk)
            {
                GUILayout.Label("<color=#F87171>• nvngx_latewarp.dll missing:</color> Copy nvngx_latewarp.dll into BepInEx\\plugins\\NuclearOptionDLSS\\Runtime\\.", _labelStyle);
            }

            if (rtssConflict)
            {
                GUILayout.Label("<color=#FBBF24>• RTSS / Overlay conflict detected:</color> Disable RivaTuner (RTSS) for NuclearOption.exe for smooth independent ATW presentation.", _labelStyle);
            }

            GUILayout.EndVertical();
        }

        private void DrawEasySetupTab()
        {
            // --- ONE-CLICK PRESETS ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Quick Presets  <color=#94A3B8>(one-click setup for your display & controls)</color>", _sectionStyle);
            GUILayout.Space(4f);
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Smooth 120 Hz\n<size=11><color=#CBD5E1>Recommended / Laptops</color></size>", _btnStyle, GUILayout.Height(46f)))
            {
                ApplyPreset(fpsCap: 120, baseCap: 0, fpsIndepMouse: true, glare: true, translate: true, cleanWarp: 1, "Applied Smooth 120 Hz preset");
            }
            GUILayout.Space(6f);
            if (GUILayout.Button("Monitor Refresh\n<size=11><color=#CBD5E1>Max Hz (144–240 Hz)</color></size>", _btnStyle, GUILayout.Height(46f)))
            {
                ApplyPreset(fpsCap: 0, baseCap: 0, fpsIndepMouse: true, glare: true, translate: true, cleanWarp: 1, "Applied Monitor Refresh preset");
            }
            GUILayout.Space(6f);
            if (GUILayout.Button("GPU Headroom\n<size=11><color=#CBD5E1>60 Base → 120 Hz ATW</color></size>", _btnStyle, GUILayout.Height(46f)))
            {
                ApplyPreset(fpsCap: 120, baseCap: 60, fpsIndepMouse: true, glare: true, translate: true, cleanWarp: 1, "Applied GPU Headroom preset (60 → 120 Hz)");
            }
            GUILayout.Space(6f);
            if (GUILayout.Button("Gamepad / HOTAS\n<size=11><color=#CBD5E1>Stick / Hat Free Look</color></size>", _btnStyle, GUILayout.Height(46f)))
            {
                ApplyPreset(fpsCap: 120, baseCap: 0, fpsIndepMouse: false, glare: true, translate: true, cleanWarp: 1, "Applied Gamepad / HOTAS preset");
            }
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // --- CORE SMOOTHNESS CONTROLS ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Smoothness & Performance", _sectionStyle);
            GUILayout.Space(6f);

            // Master ATW Toggle
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("Asynchronous Timewarp (ATW)", _boldLabelStyle);
            GUILayout.Label("Master switch for high-refresh cockpit reprojection. Also toggles anytime with <b>F7</b>.", _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();
            bool wantOn = _r2wEnabled && _cfg.BridgeEnabled.Value;
            if (GUILayout.Button(wantOn ? "ON" : "OFF", wantOn ? _btnGreenStyle : _btnRedStyle, GUILayout.Width(110f), GUILayout.Height(34f)))
            {
                bool next = !wantOn;
                _r2wEnabled = next;
                _cfg.BridgeEnabled.Value = next;
                QueueIniWrite();
                _cfg.SaveConfig?.Invoke();
                ShowToast(next ? "ATW Enabled" : "ATW Disabled");
            }
            GUILayout.EndHorizontal();

            GUILayout.Space(10f);

            // Target Output Smoothness (PresentFpsCap)
            GUILayout.Label("Target ATW Output Refresh Rate", _boldLabelStyle);
            GUILayout.Label("How fast your cockpit view refreshes. Use <b>120 Hz</b> on 240 Hz monitors/laptops for clean 1/2-refresh pacing at half GPU cost.", _mutedStyle);
            GUILayout.Space(4f);
            GUILayout.BeginHorizontal();
            DrawChoiceButton("Monitor Refresh", _r2wPresentFpsCap == 0, () => { _r2wPresentFpsCap = 0; QueueIniWrite(); ShowToast("ATW output set to Monitor Refresh"); });
            GUILayout.Space(5f);
            DrawChoiceButton("120 Hz  (Rec.)", _r2wPresentFpsCap == 120, () => { _r2wPresentFpsCap = 120; QueueIniWrite(); ShowToast("ATW output capped to 120 Hz"); });
            GUILayout.Space(5f);
            DrawChoiceButton("90 Hz", _r2wPresentFpsCap == 90, () => { _r2wPresentFpsCap = 90; QueueIniWrite(); ShowToast("ATW output capped to 90 Hz"); });
            GUILayout.Space(5f);
            DrawChoiceButton("60 Hz", _r2wPresentFpsCap == 60, () => { _r2wPresentFpsCap = 60; QueueIniWrite(); ShowToast("ATW output capped to 60 Hz"); });
            GUILayout.EndHorizontal();

            GUILayout.Space(10f);

            // Base Game FPS Cap (TargetBaseFps)
            GUILayout.Label("Base Game FPS Cap  <color=#94A3B8>(Optional GPU Headroom)</color>", _boldLabelStyle);
            GUILayout.Label("Leave <b>Uncapped</b> for maximum base FPS. If your GPU stays at 99% and ATW stutters, capping base FPS to 60 reserves headroom for smooth 120 Hz output.", _mutedStyle);
            GUILayout.Space(4f);
            int curBase = _cfg.TargetBaseFps.Value;
            GUILayout.BeginHorizontal();
            DrawChoiceButton("Uncapped", curBase == 0, () => { _cfg.TargetBaseFps.Value = 0; _cfg.SaveConfig?.Invoke(); ShowToast("Base game FPS uncapped"); });
            GUILayout.Space(5f);
            DrawChoiceButton("60 FPS", curBase == 60, () => { _cfg.TargetBaseFps.Value = 60; _cfg.SaveConfig?.Invoke(); ShowToast("Base game capped to 60 FPS"); });
            GUILayout.Space(5f);
            DrawChoiceButton("45 FPS", curBase == 45, () => { _cfg.TargetBaseFps.Value = 45; _cfg.SaveConfig?.Invoke(); ShowToast("Base game capped to 45 FPS"); });
            GUILayout.Space(5f);
            DrawChoiceButton("30 FPS", curBase == 30, () => { _cfg.TargetBaseFps.Value = 30; _cfg.SaveConfig?.Invoke(); ShowToast("Base game capped to 30 FPS"); });
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // --- COCKPIT LOOK & COMFORT ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Cockpit Free Look & Visual Comfort", _sectionStyle);
            GUILayout.Space(6f);

            GUILayout.Label("How do you look around the cockpit?", _boldLabelStyle);
            GUILayout.Label("Mouse mode keeps Free Look angle-per-count identical at any FPS so ATW never snaps during heavy multiplayer frame drops.", _mutedStyle);
            GUILayout.Space(4f);
            bool mouseMode = _cfg.FpsIndependentLook.Value;
            GUILayout.BeginHorizontal();
            DrawChoiceButton("Mouse / TrackIR  (Recommended)", mouseMode, () => { _cfg.FpsIndependentLook.Value = true; _cfg.SaveConfig?.Invoke(); ShowToast("Free Look optimized for Mouse / TrackIR"); });
            GUILayout.Space(6f);
            DrawChoiceButton("Gamepad Stick / HOTAS Hat", !mouseMode, () => { _cfg.FpsIndependentLook.Value = false; _cfg.SaveConfig?.Invoke(); ShowToast("Free Look optimized for Gamepad / HOTAS Hat"); });
            GUILayout.EndHorizontal();

            GUILayout.Space(10f);

            // Sensitivity multiplier slider
            GUILayout.BeginHorizontal();
            GUILayout.Label($"Mouse Free-Look Sensitivity Scale:  <b>{_cfg.ViewSensScale.Value:F2}×</b>", _boldLabelStyle);
            GUILayout.FlexibleSpace();
            if (GUILayout.Button("Reset 1.0×", _btnStyle, GUILayout.Width(86f), GUILayout.Height(22f)))
            {
                _cfg.ViewSensScale.Value = 1.0f;
                _cfg.SaveConfig?.Invoke();
                ShowToast("Sensitivity scale reset to 1.00×");
            }
            GUILayout.EndHorizontal();
            GUILayout.Label("Auto-synced to ATW. Keep at 1.0× for vanilla feel, or lower (e.g. 0.25×) if you run very high mouse DPI.", _mutedStyle);
            float newSens = GUILayout.HorizontalSlider(_cfg.ViewSensScale.Value, 0.15f, 2.0f, _sliderStyle, _sliderThumbStyle);
            newSens = Mathf.Round(newSens * 20f) / 20f;
            if (Math.Abs(newSens - _cfg.ViewSensScale.Value) > 0.001f)
            {
                _cfg.ViewSensScale.Value = newSens;
            }

            GUILayout.Space(10f);

            DrawToggleRow(
                "Reduce Canopy Sun Glare",
                "Tames harsh sunlight reflections on canopy glass so they don't shear or shimmer during 120 Hz reprojection.",
                _cfg.ReduceCanopyGlare.Value,
                v => { _cfg.ReduceCanopyGlare.Value = v; _cfg.SaveConfig?.Invoke(); });

            GUILayout.Space(6f);

            DrawToggleRow(
                "6-DoF Ground & Flight Motion",
                "Reprojects forward & sideways ground movement alongside aircraft rotation for smoother low-altitude flying.",
                _r2wTranslate,
                v => { _r2wTranslate = v; QueueIniWrite(); });

            GUILayout.EndVertical();
        }

        private void DrawAdvancedTab()
        {
            // --- 4-LAYER COMPOSITOR ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("4-Layer Cockpit Compositor  <color=#94A3B8>(NuclearOptionWarpBridge)</color>", _sectionStyle);
            GUILayout.Space(6f);

            DrawToggleRow(
                "4-Layer Cockpit Compositor",
                "Separates world (6-DoF), cockpit/nose HUD (3-DoF head), world markers (3-DoF), and static visor/corner UI (0-DoF).",
                _cfg.FourLayerCompositor.Value,
                v => { _cfg.FourLayerCompositor.Value = v; _cfg.SaveConfig?.Invoke(); });
            GUILayout.Space(5f);

            DrawToggleRow(
                "Own-Aircraft Airframe Isolation",
                "Draws your wings, fuselage, canopy frames, and mounted weapons in Layer 2 so they never ghost or stutter against terrain.",
                _cfg.SeparateOwnAircraft.Value,
                v => { _cfg.SeparateOwnAircraft.Value = v; _cfg.SaveConfig?.Invoke(); });
            GUILayout.Space(5f);

            DrawToggleRow(
                "Split Aircraft Nose HUD (Compass & Pitch Ladder)",
                "Keeps nose-locked HUD gauges locked to your aircraft while world-locked target boxes warp with the outside world.",
                _cfg.SplitAircraftHud.Value,
                v => { _cfg.SplitAircraftHud.Value = v; _cfg.SaveConfig?.Invoke(); });
            GUILayout.Space(5f);

            DrawToggleRow(
                "Split Visor HMD Symbology (0-DoF Lock)",
                "Pins helmet visor target designator & docked speed/altitude readouts cleanly to your visor without stutter.",
                _cfg.SplitVisorHmd.Value,
                v => { _cfg.SplitVisorHmd.Value = v; _cfg.SaveConfig?.Invoke(); });
            GUILayout.Space(5f);

            DrawToggleRow(
                "Warp World-Locked Flight HUD & Target Boxes",
                "Keeps 3D enemy markers and velocity vector smoothly aligned to the outside world at full ATW refresh rate.",
                _cfg.WarpFlightHud.Value,
                v => { _cfg.WarpFlightHud.Value = v; _cfg.SaveConfig?.Invoke(); });
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // --- REFLEX 2 FRAME WARP TUNING ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Frame Warp Tuning  <color=#94A3B8>(Reflex2Warp.ini — applied live)</color>", _sectionStyle);
            GUILayout.Space(6f);

            GUILayout.Label("Clean Warp (Small-Turn Optimization)", _boldLabelStyle);
            GUILayout.Label("Uses NVIDIA's faster fixed-camera gather kernel on small turns to reduce edge shimmer and save presenter GPU time.", _mutedStyle);
            GUILayout.Space(4f);
            GUILayout.BeginHorizontal();
            DrawChoiceButton("Off", _r2wCleanWarp == 0, () => { _r2wCleanWarp = 0; QueueIniWrite(); });
            GUILayout.Space(5f);
            DrawChoiceButton("Auto  (Recommended)", _r2wCleanWarp == 1, () => { _r2wCleanWarp = 1; QueueIniWrite(); });
            GUILayout.Space(5f);
            DrawChoiceButton("Prefer Small Turns", _r2wCleanWarp == 2, () => { _r2wCleanWarp = 2; QueueIniWrite(); });
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            GUILayout.Label($"Free-Look Latency Reduction:  <b>{Mathf.RoundToInt(_r2wLatencyReduction * 100f)}%</b>", _boldLabelStyle);
            GUILayout.Label("100% aims directly at latest raw mouse input (lowest latency). Lower values reduce uncovered screen-edge infill on rapid whips.", _mutedStyle);
            float newLat = Mathf.Round(GUILayout.HorizontalSlider(_r2wLatencyReduction, 0f, 1f, _sliderStyle, _sliderThumbStyle) * 20f) / 20f;
            if (Math.Abs(newLat - _r2wLatencyReduction) > 0.001f) { _r2wLatencyReduction = newLat; QueueIniWrite(); }

            GUILayout.Space(8f);

            GUILayout.Label($"Screen-Edge Softening (Edge Blur):  <b>{_r2wEdgeBlur:F1}</b>", _boldLabelStyle);
            GUILayout.Label("Softly mirrors and blends newly exposed screen borders during fast Free Look turns (0 = off, 1.0 = default).", _mutedStyle);
            float newBlur = Mathf.Round(GUILayout.HorizontalSlider(_r2wEdgeBlur, 0f, 2f, _sliderStyle, _sliderThumbStyle) * 10f) / 10f;
            if (Math.Abs(newBlur - _r2wEdgeBlur) > 0.001f) { _r2wEdgeBlur = newBlur; QueueIniWrite(); }

            GUILayout.Space(8f);

            GUILayout.Label("Presenter Frames Queued Ahead", _boldLabelStyle);
            GUILayout.Label("1 gives the lowest latency. Try 2 if heavy GPU load causes presenter pacing hitches.", _mutedStyle);
            GUILayout.Space(4f);
            GUILayout.BeginHorizontal();
            DrawChoiceButton("1  (Lowest Lag)", _r2wQueuedFrames == 1, () => { _r2wQueuedFrames = 1; QueueIniWrite(); });
            GUILayout.Space(5f);
            DrawChoiceButton("2  (Balanced)", _r2wQueuedFrames == 2, () => { _r2wQueuedFrames = 2; QueueIniWrite(); });
            GUILayout.Space(5f);
            DrawChoiceButton("3  (Max Buffer)", _r2wQueuedFrames == 3, () => { _r2wQueuedFrames = 3; QueueIniWrite(); });
            GUILayout.EndHorizontal();

            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // --- INTERFACE & RESET ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Menu Access & Reset", _sectionStyle);
            GUILayout.Space(6f);

            DrawToggleRow(
                "Show 'ATW Settings' Button in Pause & Main Menus",
                "Displays a compact pill at top-center while in menus (always hidden while flying in the cockpit).",
                _cfg.ShowMenuButton.Value,
                v => { _cfg.ShowMenuButton.Value = v; _cfg.SaveConfig?.Invoke(); });

            GUILayout.Space(8f);

            GUILayout.Label("ATW Menu Hotkey", _boldLabelStyle);
            string curHk = (_cfg.MenuHotkey.Value ?? "F9").Trim().ToUpperInvariant();
            GUILayout.BeginHorizontal();
            DrawChoiceButton("F9  (Default)", curHk == "F9", () => { _cfg.MenuHotkey.Value = "F9"; _cfg.SaveConfig?.Invoke(); ShowToast("Menu hotkey set to F9"); });
            GUILayout.Space(5f);
            DrawChoiceButton("Insert", curHk == "INSERT", () => { _cfg.MenuHotkey.Value = "Insert"; _cfg.SaveConfig?.Invoke(); ShowToast("Menu hotkey set to Insert"); });
            GUILayout.Space(5f);
            DrawChoiceButton("End", curHk == "END", () => { _cfg.MenuHotkey.Value = "End"; _cfg.SaveConfig?.Invoke(); ShowToast("Menu hotkey set to End"); });
            GUILayout.Space(5f);
            DrawChoiceButton("F8", curHk == "F8", () => { _cfg.MenuHotkey.Value = "F8"; _cfg.SaveConfig?.Invoke(); ShowToast("Menu hotkey set to F8"); });
            GUILayout.EndHorizontal();

            GUILayout.Space(12f);

            GUILayout.BeginHorizontal();
            GUILayout.FlexibleSpace();
            if (GUILayout.Button("Reset All Settings to Recommended Defaults", _btnRedStyle, GUILayout.Width(310f), GUILayout.Height(32f)))
            {
                ResetToDefaults();
            }
            GUILayout.FlexibleSpace();
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();
        }

        private void DrawStatusHelpTab()
        {
            // --- LIVE TELEMETRY ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Live ATW Telemetry", _sectionStyle);
            GUILayout.Space(6f);

            if (_liveStatus.Connected && _liveStatus.Fresh)
            {
                DrawMetricRow("Status", string.IsNullOrEmpty(_liveStatus.StateText) ? "Ready" : _liveStatus.StateText);
                DrawMetricRow("Base Game FPS", $"{_liveStatus.GameFps:F1} FPS");
                DrawMetricRow("ATW Output Rate", _liveStatus.PresentedFps > 0.5f ? $"{_liveStatus.PresentedFps:F1} Hz  (Monitor: {_liveStatus.RefreshHz:F0} Hz)" : $"Idle  (Monitor: {_liveStatus.RefreshHz:F0} Hz)");
                DrawMetricRow("Presenter GPU Time", _liveStatus.GpuWorkMs > 0f ? $"{_liveStatus.GpuWorkMs:F2} ms work  •  {_liveStatus.GpuWaitMs:F1} ms wait (p90: {_liveStatus.GpuWaitP90Ms:F1} ms)" : "Measured in cockpit");
                DrawMetricRow("Late Frames", $"{_liveStatus.LateShare * 100f:F1}%");
                DrawMetricRow("HUD Mask Coverage", _liveStatus.HudCoverage >= 0f ? $"{_liveStatus.HudCoverage * 100f:F1}%" : "Waiting for cockpit");
                DrawMetricRow("Pipeline Components",
                    $"Reflex 2 DLL: {YesNoTag(_liveStatus.LatewarpDllLoaded)}   •   " +
                    $"NGX Hook: {YesNoTag(_liveStatus.NgxHooked)}   •   " +
                    $"Mouse Helper: {YesNoTag(_liveStatus.InputHelperAlive)}   •   " +
                    $"4-Layer: {YesNoTag(_liveStatus.FourLayerActive)}");
            }
            else
            {
                GUILayout.Label("<color=#FBBF24>Waiting for reflex2warp.addon64 status stream...</color>", _boldLabelStyle);
                GUILayout.Label("If this stays disconnected on DirectX 12, verify ReShade 6.9+ (with full add-on support) is installed and reflex2warp.addon64 is in ReShade's AddonPath.", _mutedStyle);
            }
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // --- QUICK GUIDE ---
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Quick Guide & Hotkeys", _sectionStyle);
            GUILayout.Space(4f);
            string hk = HotkeyDisplayName(_cfg.MenuHotkey.Value);
            GUILayout.Label($"• <b>{hk}</b> — Open or close this ATW Settings menu anytime (menus or mid-flight).", _labelStyle);
            GUILayout.Label("• <b>F7</b> — Instantly toggle Asynchronous Timewarp On / Off mid-flight to compare.", _labelStyle);
            GUILayout.Label("• <b>Cockpit-Only Activation:</b> ATW activates automatically when you enter an aircraft cockpit and pauses cleanly in menus, maps, hangars, and external cameras.", _labelStyle);
            GUILayout.Label("• <b>DLSS Setting:</b> Keep DLSS Super Resolution on <b>Quality</b> or <b>DLAA</b> and DLSS Frame Generation <b>Off</b>.", _labelStyle);
            GUILayout.Space(6f);
            GUILayout.Label($"<color=#94A3B8>Active INI: {(_resolvedIniPath ?? "not found")}</color>", _mutedStyle);
            GUILayout.Space(8f);

            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Copy Diagnostic Report to Clipboard", _btnActiveStyle, GUILayout.Height(32f)))
            {
                GUIUtility.systemCopyBuffer = BuildDiagnosticReport();
                ShowToast("Diagnostic report copied to clipboard!");
            }
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();
        }

        private void DrawChoiceButton(string text, bool selected, Action onClick)
        {
            if (GUILayout.Button(text, selected ? _btnActiveStyle : _btnStyle, GUILayout.Height(30f)))
            {
                onClick?.Invoke();
            }
        }

        private void DrawToggleRow(string title, string description, bool value, Action<bool> onChanged)
        {
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label(title, _boldLabelStyle);
            GUILayout.Label(description, _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();
            if (GUILayout.Button(value ? "ON" : "OFF", value ? _btnGreenStyle : _btnStyle, GUILayout.Width(76f), GUILayout.Height(28f)))
            {
                onChanged?.Invoke(!value);
            }
            GUILayout.EndHorizontal();
        }

        private void DrawMetricRow(string label, string value)
        {
            GUILayout.BeginHorizontal();
            GUILayout.Label(label, _mutedStyle, GUILayout.Width(170f));
            GUILayout.Label(value, _labelStyle);
            GUILayout.EndHorizontal();
        }

        private static string YesNoTag(bool ok) => ok ? "<color=#4ADE80>OK</color>" : "<color=#F87171>NO</color>";

        private void ApplyPreset(int fpsCap, int baseCap, bool fpsIndepMouse, bool glare, bool translate, int cleanWarp, string message)
        {
            _r2wEnabled = true;
            _r2wPresentFpsCap = fpsCap;
            _r2wTranslate = translate;
            _r2wCleanWarp = cleanWarp;
            _r2wEdgeBlur = 1.0f;
            _r2wLatencyReduction = 1.0f;
            _r2wQueuedFrames = 1;
            QueueIniWrite(immediate: true);

            _cfg.BridgeEnabled.Value = true;
            _cfg.TargetBaseFps.Value = baseCap;
            _cfg.FpsIndependentLook.Value = fpsIndepMouse;
            _cfg.ReduceCanopyGlare.Value = glare;
            _cfg.FourLayerCompositor.Value = true;
            _cfg.SeparateOwnAircraft.Value = true;
            _cfg.SplitAircraftHud.Value = true;
            _cfg.SplitVisorHmd.Value = true;
            _cfg.WarpFlightHud.Value = true;
            _cfg.SaveConfig?.Invoke();
            ShowToast(message);
        }

        private void ResetToDefaults()
        {
            _r2wEnabled = true;
            _r2wPresentFpsCap = 0;
            _r2wCleanWarp = 1;
            _r2wQueuedFrames = 1;
            _r2wTranslate = true;
            _r2wEdgeBlur = 1.0f;
            _r2wLatencyReduction = 1.0f;
            _r2wMaxHorizonMs = 34.0f;
            _r2wStrength = 1.0f;
            QueueIniWrite(immediate: true);

            _cfg.BridgeEnabled.Value = true;
            _cfg.TargetBaseFps.Value = 0;
            _cfg.ViewSensScale.Value = 1.0f;
            _cfg.FpsIndependentLook.Value = true;
            _cfg.ReduceCanopyGlare.Value = true;
            _cfg.FourLayerCompositor.Value = true;
            _cfg.SeparateOwnAircraft.Value = true;
            _cfg.SplitAircraftHud.Value = true;
            _cfg.SplitVisorHmd.Value = true;
            _cfg.WarpFlightHud.Value = true;
            _cfg.MenuHotkey.Value = "F9";
            _cfg.ShowMenuButton.Value = true;
            _cfg.SaveConfig?.Invoke();
            ShowToast("All ATW settings reset to recommended defaults");
        }

        private void ShowToast(string msg)
        {
            _toastText = msg;
            _toastUntil = Time.realtimeSinceStartup + 3.5f;
        }

        private void GetHealthSummary(out bool hasErr, out bool hasWarn, out string note)
        {
            bool isDx12 = SystemInfo.graphicsDeviceType == GraphicsDeviceType.Direct3D12;
            bool isExclusiveFs = Screen.fullScreenMode == FullScreenMode.ExclusiveFullScreen;
            GetDlssState(out bool dlssFound, out bool dlssSrActive, out bool dlssFgOn, out _);
            bool connected = _liveStatus.Connected && _liveStatus.Fresh;
            bool latewarpOk = connected ? _liveStatus.LatewarpDllLoaded : _diskHasLatewarpDll;

            hasErr = !isDx12 || (!connected && !_diskHasAddon) || !latewarpOk;
            hasWarn = isExclusiveFs || dlssFgOn || (dlssFound && !dlssSrActive) || !connected || (connected && _liveStatus.RtssFallback);
            note = hasErr ? "error" : (hasWarn ? "warn" : "ok");
        }

        private void EnsureDlssReflection()
        {
            if (_dlssReflectInit) return;
            _dlssReflectInit = true;
            try
            {
                const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                foreach (Assembly asm in AppDomain.CurrentDomain.GetAssemblies())
                {
                    Type t = asm.GetType("NuclearDLSS", false);
                    if (t != null)
                    {
                        _dlssSelfField = t.GetField("self", Any);
                        _dlssFgField = t.GetField("fg", Any);
                        _dlssMfgField = t.GetField("mfg", Any);
                        _dlssActiveQualityProp = t.GetProperty("ActiveQuality", Any);
                        _dlssHasDlssProp = t.GetProperty("HasDlssScaling", Any);
                        _dlssDisabledField = t.GetField("disabled", Any);
                        break;
                    }
                }
            }
            catch { }
        }

        private void GetDlssState(out bool found, out bool srActive, out bool fgOn, out string srName)
        {
            found = false;
            srActive = false;
            fgOn = false;
            srName = "Unknown";
            EnsureDlssReflection();
            if (_dlssSelfField == null) return;
            try
            {
                object self = _dlssSelfField.GetValue(null);
                if (self == null) return;
                found = true;
                bool disabled = _dlssDisabledField != null && (bool)_dlssDisabledField.GetValue(self);
                if (_dlssActiveQualityProp != null)
                {
                    object q = _dlssActiveQualityProp.GetValue(self, null);
                    if (q != null)
                    {
                        int qi = Convert.ToInt32(q);
                        srActive = !disabled && qi != 0;
                        srName = q.ToString();
                    }
                }
                if (_dlssFgField != null)
                {
                    var fgEntry = _dlssFgField.GetValue(self) as ConfigEntry<bool>;
                    if (fgEntry != null && fgEntry.Value) fgOn = true;
                }
                if (_dlssMfgField != null)
                {
                    var mfgEntry = _dlssMfgField.GetValue(self) as ConfigEntry<bool>;
                    if (mfgEntry != null && mfgEntry.Value) fgOn = true;
                }
            }
            catch { }
        }

        private bool TryDisableDlssFg()
        {
            EnsureDlssReflection();
            if (_dlssSelfField == null) return false;
            try
            {
                object self = _dlssSelfField.GetValue(null);
                if (self == null) return false;
                bool changed = false;
                if (_dlssFgField != null && _dlssFgField.GetValue(self) is ConfigEntry<bool> fgEntry && fgEntry.Value)
                {
                    fgEntry.Value = false;
                    changed = true;
                }
                if (_dlssMfgField != null && _dlssMfgField.GetValue(self) is ConfigEntry<bool> mfgEntry && mfgEntry.Value)
                {
                    mfgEntry.Value = false;
                    changed = true;
                }
                return changed;
            }
            catch { return false; }
        }

        private static string ResolveGameRoot()
        {
            try
            {
                string dataPath = Application.dataPath;
                if (!string.IsNullOrEmpty(dataPath))
                {
                    string parent = Path.GetDirectoryName(dataPath);
                    if (!string.IsNullOrEmpty(parent)) return parent;
                }
            }
            catch { }
            return Environment.CurrentDirectory;
        }

        private string FindReflex2WarpIniPath()
        {
            string rootIni = Path.Combine(_gameRootDir, "Reflex2Warp.ini");
            if (File.Exists(rootIni)) return rootIni;
            string pluginIni = Path.Combine(_gameRootDir, "BepInEx", "plugins", "NuclearOptionWarpBridge", "Reflex2Warp.ini");
            if (File.Exists(pluginIni)) return pluginIni;
            return rootIni;
        }

        private void RefreshDiskChecks()
        {
            try
            {
                string pluginDir = Path.Combine(_gameRootDir, "BepInEx", "plugins", "NuclearOptionWarpBridge");
                _diskHasAddon = File.Exists(Path.Combine(_gameRootDir, "reflex2warp.addon64")) ||
                                File.Exists(Path.Combine(pluginDir, "reflex2warp.addon64"));
                _diskHasInputHelper = File.Exists(Path.Combine(_gameRootDir, "reflex2warp_input.exe")) ||
                                      File.Exists(Path.Combine(pluginDir, "reflex2warp_input.exe"));
                _diskHasLatewarpDll = File.Exists(Path.Combine(_gameRootDir, "BepInEx", "plugins", "NuclearOptionDLSS", "Runtime", "nvngx_latewarp.dll")) ||
                                      File.Exists(Path.Combine(_gameRootDir, "nvngx_latewarp.dll"));
                _diskHasReshade = File.Exists(Path.Combine(_gameRootDir, "ReShade.ini")) ||
                                  File.Exists(Path.Combine(_gameRootDir, "dxgi.dll")) ||
                                  File.Exists(Path.Combine(_gameRootDir, "d3d12.dll"));
            }
            catch { }
        }

        private void LoadIniValues()
        {
            try
            {
                string path = _resolvedIniPath;
                if (string.IsNullOrEmpty(path) || !File.Exists(path)) return;
                foreach (string rawLine in File.ReadAllLines(path))
                {
                    string line = rawLine.Trim();
                    if (line.Length == 0 || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
                    int eq = line.IndexOf('=');
                    if (eq <= 0) continue;
                    string k = line.Substring(0, eq).Trim();
                    string v = line.Substring(eq + 1).Trim();
                    switch (k)
                    {
                        case "Enabled": _r2wEnabled = ParseInt(v, 1) != 0; break;
                        case "PresentFpsCap": _r2wPresentFpsCap = Mathf.Clamp(ParseInt(v, 0), 0, 500); break;
                        case "CleanWarp": _r2wCleanWarp = Mathf.Clamp(ParseInt(v, 1), 0, 2); break;
                        case "PresentQueuedFrames": _r2wQueuedFrames = Mathf.Clamp(ParseInt(v, 1), 1, 3); break;
                        case "NoBridgeTranslate": _r2wTranslate = ParseInt(v, 1) != 0; break;
                        case "EdgeBlur": _r2wEdgeBlur = Mathf.Clamp(ParseFloat(v, 1.0f), 0f, 2f); break;
                        case "LatencyReduction": _r2wLatencyReduction = Mathf.Clamp01(ParseFloat(v, 1.0f)); break;
                        case "NoBridgeMaxHorizonMs": _r2wMaxHorizonMs = Mathf.Clamp(ParseFloat(v, 34.0f), 0f, 80f); break;
                        case "NoBridgeStrength": _r2wStrength = Mathf.Clamp(ParseFloat(v, 1.0f), 0f, 1.5f); break;
                    }
                }
                _iniLoaded = true;
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"AtwSettingsUi.LoadIniValues failed: {ex.Message}");
            }
        }

        private void QueueIniWrite(bool immediate = false)
        {
            _iniWritePending = true;
            _iniWriteAtTime = immediate ? 0f : (Time.realtimeSinceStartup + 0.18f);
        }

        private void WriteIniValues()
        {
            try
            {
                string path = _resolvedIniPath;
                if (string.IsNullOrEmpty(path)) path = FindReflex2WarpIniPath();
                if (string.IsNullOrEmpty(path)) return;

                var updates = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase)
                {
                    ["Enabled"] = _r2wEnabled ? "1" : "0",
                    ["PresentFpsCap"] = _r2wPresentFpsCap.ToString(CultureInfo.InvariantCulture),
                    ["CleanWarp"] = _r2wCleanWarp.ToString(CultureInfo.InvariantCulture),
                    ["PresentQueuedFrames"] = _r2wQueuedFrames.ToString(CultureInfo.InvariantCulture),
                    ["NoBridgeTranslate"] = _r2wTranslate ? "1" : "0",
                    ["EdgeBlur"] = _r2wEdgeBlur.ToString("0.##", CultureInfo.InvariantCulture),
                    ["LatencyReduction"] = _r2wLatencyReduction.ToString("0.##", CultureInfo.InvariantCulture),
                    ["NoBridgeMaxHorizonMs"] = _r2wMaxHorizonMs.ToString("0.#", CultureInfo.InvariantCulture),
                    ["NoBridgeStrength"] = _r2wStrength.ToString("0.##", CultureInfo.InvariantCulture),
                };

                var outLines = new List<string>(64);
                var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                bool hasHeader = false;
                if (File.Exists(path))
                {
                    foreach (string rawLine in File.ReadAllLines(path))
                    {
                        string trimmed = rawLine.Trim();
                        if (trimmed.Equals("[Reflex2Warp]", StringComparison.OrdinalIgnoreCase))
                            hasHeader = true;
                        int eq = trimmed.IndexOf('=');
                        if (trimmed.Length > 0 && trimmed[0] != ';' && trimmed[0] != '#' && trimmed[0] != '[' && eq > 0)
                        {
                            string key = trimmed.Substring(0, eq).Trim();
                            if (updates.TryGetValue(key, out string newVal))
                            {
                                outLines.Add($"{key}={newVal}");
                                seen.Add(key);
                                continue;
                            }
                        }
                        outLines.Add(rawLine);
                    }
                }
                if (!hasHeader)
                    outLines.Insert(0, "[Reflex2Warp]");
                foreach (var kv in updates)
                {
                    if (!seen.Contains(kv.Key))
                        outLines.Add($"{kv.Key}={kv.Value}");
                }

                string tmp = path + ".ui.tmp";
                File.WriteAllLines(tmp, outLines, new UTF8Encoding(false));
                if (File.Exists(path))
                    File.Replace(tmp, path, null);
                else
                    File.Move(tmp, path);
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"AtwSettingsUi.WriteIniValues failed: {ex.Message}");
            }
        }

        private string BuildDiagnosticReport()
        {
            GetDlssState(out bool dlssFound, out bool dlssSrActive, out bool dlssFgOn, out string dlssSrName);
            var sb = new StringBuilder();
            sb.AppendLine("=== Nuclear Option ATW v0.9.7 Diagnostic ===");
            sb.AppendLine($"GPU: {SystemInfo.graphicsDeviceName} | API: {SystemInfo.graphicsDeviceType} | Screen: {Screen.width}x{Screen.height} ({Screen.fullScreenMode})");
            sb.AppendLine($"DLSS Mod: found={dlssFound} SR={dlssSrName} (active={dlssSrActive}) FG={dlssFgOn}");
            sb.AppendLine($"Disk: addon={_diskHasAddon} helper={_diskHasInputHelper} latewarp={_diskHasLatewarpDll} reshade={_diskHasReshade}");
            sb.AppendLine($"Bridge: enabled={_cfg.BridgeEnabled.Value} baseCap={_cfg.TargetBaseFps.Value} sens={_cfg.ViewSensScale.Value:F2} fpsIndep={_cfg.FpsIndependentLook.Value} 4L={_cfg.FourLayerCompositor.Value} ownAir={_cfg.SeparateOwnAircraft.Value} acHud={_cfg.SplitAircraftHud.Value} visor={_cfg.SplitVisorHmd.Value}");
            if (_liveStatus.Connected && _liveStatus.Fresh)
            {
                sb.AppendLine($"Reflex2Warp: enabled={_liveStatus.Enabled} warping={_liveStatus.Warping} overlay={_liveStatus.OverlayShown} latewarpDll={_liveStatus.LatewarpDllLoaded} ngx={_liveStatus.NgxHooked} input={_liveStatus.InputHelperAlive} fg={_liveStatus.FgOn} rtss={_liveStatus.RtssFallback}");
                sb.AppendLine($"Perf: game={_liveStatus.GameFps:F1}fps out={_liveStatus.PresentedFps:F1}Hz/{_liveStatus.RefreshHz:F0}Hz work={_liveStatus.GpuWorkMs:F2}ms wait={_liveStatus.GpuWaitMs:F1}ms(p90={_liveStatus.GpuWaitP90Ms:F1}ms) late={_liveStatus.LateShare * 100f:F1}% hud={_liveStatus.HudCoverage * 100f:F1}%");
                sb.AppendLine($"State: {_liveStatus.StateText}");
                sb.AppendLine($"INI: {_liveStatus.IniPath}");
            }
            else
            {
                sb.AppendLine($"Reflex2Warp: NOT CONNECTED (ini candidate: {_resolvedIniPath})");
            }
            return sb.ToString();
        }

        private static int ParseInt(string s, int fallback) =>
            int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out int v) ? v : fallback;

        private static float ParseFloat(string s, float fallback) =>
            float.TryParse(s, NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : fallback;

        private static int ParseHotkeyVk(string name)
        {
            if (string.IsNullOrWhiteSpace(name)) return VkF9;
            switch (name.Trim().ToUpperInvariant())
            {
                case "F8": return VkF8;
                case "F9": return VkF9;
                case "INSERT": case "INS": return VkInsert;
                case "END": return VkEnd;
                default: return VkF9;
            }
        }

        private static string HotkeyDisplayName(string name)
        {
            if (string.IsNullOrWhiteSpace(name)) return "F9";
            switch (name.Trim().ToUpperInvariant())
            {
                case "F8": return "F8";
                case "INSERT": case "INS": return "Insert";
                case "END": return "End";
                default: return "F9";
            }
        }

        private static Texture2D MakeTex(Color fill, Color? border = null)
        {
            int size = border.HasValue ? 8 : 2;
            var t = new Texture2D(size, size, TextureFormat.RGBA32, false)
            {
                hideFlags = HideFlags.HideAndDontSave,
                wrapMode = TextureWrapMode.Clamp,
                filterMode = FilterMode.Point
            };
            Color b = border ?? fill;
            for (int y = 0; y < size; y++)
            {
                for (int x = 0; x < size; x++)
                {
                    bool isEdge = border.HasValue && (x == 0 || y == 0 || x == size - 1 || y == size - 1);
                    t.SetPixel(x, y, isEdge ? b : fill);
                }
            }
            t.Apply();
            return t;
        }

        private void EnsureStyles()
        {
            if (_stylesInit && _texBgDark != null) return;
            _stylesInit = true;

            _texBgDark = MakeTex(new Color(0.06f, 0.08f, 0.11f, 0.96f), new Color(0.22f, 0.31f, 0.44f, 0.95f));
            _texCard = MakeTex(new Color(0.10f, 0.13f, 0.18f, 0.96f), new Color(0.18f, 0.25f, 0.35f, 0.9f));
            _texCardBorder = MakeTex(new Color(0.16f, 0.22f, 0.30f, 1f));
            _texBtn = MakeTex(new Color(0.15f, 0.20f, 0.27f, 1f), new Color(0.25f, 0.33f, 0.44f, 1f));
            _texBtnHover = MakeTex(new Color(0.20f, 0.27f, 0.36f, 1f), new Color(0.35f, 0.48f, 0.65f, 1f));
            _texBtnActive = MakeTex(new Color(0.15f, 0.39f, 0.85f, 1f), new Color(0.38f, 0.65f, 0.98f, 1f));
            _texBtnGreen = MakeTex(new Color(0.10f, 0.50f, 0.28f, 1f), new Color(0.29f, 0.87f, 0.50f, 1f));
            _texBtnAmber = MakeTex(new Color(0.60f, 0.38f, 0.07f, 1f), new Color(0.96f, 0.68f, 0.18f, 1f));
            _texBtnRed = MakeTex(new Color(0.58f, 0.15f, 0.17f, 1f), new Color(0.95f, 0.35f, 0.38f, 1f));
            _texPill = MakeTex(new Color(0.07f, 0.10f, 0.14f, 0.86f), new Color(0.24f, 0.35f, 0.50f, 0.90f));
            _texPillHover = MakeTex(new Color(0.12f, 0.18f, 0.26f, 0.95f), new Color(0.38f, 0.65f, 0.98f, 1f));
            _texBannerOk = MakeTex(new Color(0.07f, 0.20f, 0.14f, 0.95f), new Color(0.18f, 0.62f, 0.36f, 0.95f));
            _texBannerWarn = MakeTex(new Color(0.24f, 0.17f, 0.06f, 0.95f), new Color(0.85f, 0.58f, 0.12f, 0.95f));
            _texBannerErr = MakeTex(new Color(0.25f, 0.08f, 0.09f, 0.96f), new Color(0.86f, 0.26f, 0.28f, 0.95f));
            _texSliderBg = MakeTex(new Color(0.18f, 0.24f, 0.33f, 1f));
            _texSliderThumb = MakeTex(new Color(0.38f, 0.65f, 0.98f, 1f), new Color(0.85f, 0.93f, 1f, 1f));

            _winStyle = new GUIStyle(GUI.skin.box)
            {
                normal = { background = _texBgDark, textColor = Color.white },
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(16, 16, 14, 14)
            };

            _cardStyle = new GUIStyle(GUI.skin.box)
            {
                normal = { background = _texCard, textColor = Color.white },
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(14, 14, 12, 12),
                margin = new RectOffset(0, 0, 2, 2)
            };

            _titleStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 20,
                fontStyle = FontStyle.Bold,
                richText = true,
                normal = { textColor = Color.white },
                margin = new RectOffset(0, 0, 0, 0),
                padding = new RectOffset(0, 0, 0, 0)
            };

            _subtitleStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 12,
                richText = true,
                normal = { textColor = new Color(0.64f, 0.72f, 0.82f, 1f) },
                margin = new RectOffset(0, 0, 2, 0),
                padding = new RectOffset(0, 0, 0, 0)
            };

            _sectionStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 15,
                fontStyle = FontStyle.Bold,
                richText = true,
                normal = { textColor = new Color(0.92f, 0.96f, 1f, 1f) },
                margin = new RectOffset(0, 0, 0, 2)
            };

            _labelStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 13,
                richText = true,
                wordWrap = true,
                normal = { textColor = new Color(0.90f, 0.93f, 0.97f, 1f) }
            };

            _boldLabelStyle = new GUIStyle(_labelStyle)
            {
                fontStyle = FontStyle.Bold,
                normal = { textColor = Color.white }
            };

            _mutedStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 12,
                richText = true,
                wordWrap = true,
                normal = { textColor = new Color(0.62f, 0.70f, 0.80f, 1f) }
            };

            _btnStyle = new GUIStyle(GUI.skin.button)
            {
                fontSize = 13,
                fontStyle = FontStyle.Bold,
                richText = true,
                alignment = TextAnchor.MiddleCenter,
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(10, 10, 5, 5),
                normal = { background = _texBtn, textColor = new Color(0.90f, 0.94f, 0.98f, 1f) },
                hover = { background = _texBtnHover, textColor = Color.white },
                active = { background = _texBtnActive, textColor = Color.white }
            };

            _btnActiveStyle = new GUIStyle(_btnStyle)
            {
                normal = { background = _texBtnActive, textColor = Color.white },
                hover = { background = _texBtnActive, textColor = Color.white }
            };

            _btnGreenStyle = new GUIStyle(_btnStyle)
            {
                normal = { background = _texBtnGreen, textColor = Color.white },
                hover = { background = _texBtnGreen, textColor = Color.white }
            };

            _btnAmberStyle = new GUIStyle(_btnStyle)
            {
                fontSize = 12,
                normal = { background = _texBtnAmber, textColor = Color.white },
                hover = { background = _texBtnAmber, textColor = Color.white }
            };

            _btnRedStyle = new GUIStyle(_btnStyle)
            {
                normal = { background = _texBtnRed, textColor = Color.white },
                hover = { background = _texBtnRed, textColor = Color.white }
            };

            _tabStyle = new GUIStyle(_btnStyle) { fontSize = 13 };
            _tabActiveStyle = new GUIStyle(_btnActiveStyle) { fontSize = 13 };

            _pillStyle = new GUIStyle(_btnStyle)
            {
                fontSize = 12,
                normal = { background = _texPill, textColor = new Color(0.92f, 0.96f, 1f, 1f) },
                hover = { background = _texPillHover, textColor = Color.white },
                padding = new RectOffset(12, 12, 4, 4)
            };

            _bannerOkStyle = new GUIStyle(_cardStyle)
            {
                normal = { background = _texBannerOk, textColor = Color.white },
                padding = new RectOffset(12, 12, 8, 8)
            };
            _bannerWarnStyle = new GUIStyle(_cardStyle)
            {
                normal = { background = _texBannerWarn, textColor = Color.white },
                padding = new RectOffset(12, 12, 8, 8)
            };
            _bannerErrStyle = new GUIStyle(_cardStyle)
            {
                normal = { background = _texBannerErr, textColor = Color.white },
                padding = new RectOffset(12, 12, 8, 8)
            };

            _badgeStyle = new GUIStyle(GUI.skin.label)
            {
                fontSize = 13,
                fontStyle = FontStyle.Bold,
                richText = true,
                alignment = TextAnchor.MiddleRight,
                normal = { textColor = Color.white }
            };

            _sliderStyle = new GUIStyle(GUI.skin.horizontalSlider)
            {
                normal = { background = _texSliderBg },
                fixedHeight = 8f,
                margin = new RectOffset(4, 4, 8, 8)
            };

            _sliderThumbStyle = new GUIStyle(GUI.skin.horizontalSliderThumb)
            {
                normal = { background = _texSliderThumb },
                hover = { background = _texSliderThumb },
                active = { background = _texSliderThumb },
                fixedWidth = 14f,
                fixedHeight = 16f
            };
        }

        private static void DestroyTex(ref Texture2D tex)
        {
            if (tex != null)
            {
                UnityEngine.Object.Destroy(tex);
                tex = null;
            }
        }

        public void Dispose()
        {
            if (_iniWritePending)
            {
                _iniWritePending = false;
                WriteIniValues();
            }
            _statusReader.Dispose();
            DestroyTex(ref _texBgDark);
            DestroyTex(ref _texCard);
            DestroyTex(ref _texCardBorder);
            DestroyTex(ref _texBtn);
            DestroyTex(ref _texBtnHover);
            DestroyTex(ref _texBtnActive);
            DestroyTex(ref _texBtnGreen);
            DestroyTex(ref _texBtnAmber);
            DestroyTex(ref _texBtnRed);
            DestroyTex(ref _texPill);
            DestroyTex(ref _texPillHover);
            DestroyTex(ref _texBannerOk);
            DestroyTex(ref _texBannerWarn);
            DestroyTex(ref _texBannerErr);
            DestroyTex(ref _texSliderBg);
            DestroyTex(ref _texSliderThumb);
        }
    }
}
