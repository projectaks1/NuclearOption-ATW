using System;
using System.Collections.Generic;
using System.Diagnostics;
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
    /// Accessible, DPI-scaled in-game Settings, Live Warping Indicator, and Logs UI
    /// for Nuclear Option ATW. Uses an explicit Save &amp; Apply workflow and gathers all
    /// troubleshooting logs into a single ATW_Logs folder.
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
            public ConfigEntry<string> MenuHotkey;
            public ConfigEntry<bool> ShowMenuButton;
            public ConfigEntry<bool> ShowStatusHud;
            public ConfigEntry<string> StatusHudCorner;
            public ConfigEntry<bool> FirstRunHintShown;
            public Action SaveConfig;
            public Action<bool> OnOpenStateChanged;
        }

        private struct EditableSettings
        {
            // Reflex2Warp.ini settings
            public bool AtwEnabled;
            public int PresentFpsCap;
            public int CleanWarpMode;
            public bool Translate6Dof;
            public float EdgeBlur;
            public float MaxHorizonMs;
            public float MotionStrength;

            // BepInEx plugin settings
            public int TargetBaseFps;
            public bool FpsIndependentLook;
            public float ViewSensScale;
            public bool ReduceCanopyGlare;
            public bool ShowStatusHud;
            public string StatusHudCorner;
            public bool ShowMenuButton;
            public string MenuHotkey;

            public bool EqualsSettings(in EditableSettings o)
            {
                return AtwEnabled == o.AtwEnabled &&
                       PresentFpsCap == o.PresentFpsCap &&
                       CleanWarpMode == o.CleanWarpMode &&
                       Translate6Dof == o.Translate6Dof &&
                       Mathf.Abs(EdgeBlur - o.EdgeBlur) < 0.005f &&
                       Mathf.Abs(MaxHorizonMs - o.MaxHorizonMs) < 0.25f &&
                       Mathf.Abs(MotionStrength - o.MotionStrength) < 0.005f &&
                       TargetBaseFps == o.TargetBaseFps &&
                       FpsIndependentLook == o.FpsIndependentLook &&
                       Mathf.Abs(ViewSensScale - o.ViewSensScale) < 0.005f &&
                       ReduceCanopyGlare == o.ReduceCanopyGlare &&
                       ShowStatusHud == o.ShowStatusHud &&
                       string.Equals(StatusHudCorner ?? "TopRight", o.StatusHudCorner ?? "TopRight", StringComparison.OrdinalIgnoreCase) &&
                       ShowMenuButton == o.ShowMenuButton &&
                       string.Equals(MenuHotkey ?? "F9", o.MenuHotkey ?? "F9", StringComparison.OrdinalIgnoreCase);
            }
        }

        private readonly BridgeBindings _cfg;
        private readonly ManualLogSource _log;
        private readonly StatusMemoryReader _statusReader = new StatusMemoryReader();

        private bool _isOpen;
        private int _activeTab; // 0 = Settings, 1 = Live Status & Logs
        private Vector2 _scrollPos;
        private Rect _windowRect = new Rect(0, 0, 760, 680);
        private bool _windowInitialized;
        private float _lastScale = -1f;
        private int _lastScreenW;
        private int _lastScreenH;

        private bool _hotkeyWasDown;
        private bool _escWasDown;

        // First-run banner & confirmation toast
        private float _firstRunBannerUntil = -1f;
        private string _toastText;
        private float _toastUntil;

        // Live status & pre-menu snapshot (so opening the menu doesn't make ATW look "off"!)
        private AtwLiveStatus _liveStatus;
        private float _nextPollTime;
        private uint _lastSyncedConfigGen;
        private bool _iniLoaded;
        private string _resolvedIniPath;
        private bool _wasWarpingBeforeOpen;
        private bool _wasOverlayBeforeOpen;
        private bool _wasInCockpitBeforeOpen;
        private float _preOpenGameFps;
        private float _preOpenPresentedFps;
        private bool _preOpenCleanWarp;
        private float _lastActiveWarpTime = -999f;
        private float _lastActiveGameFps;
        private float _lastActivePresentedFps;
        private bool _lastActiveOverlay;

        // Applied vs Draft settings (Save & Apply model)
        private EditableSettings _applied;
        private EditableSettings _draft;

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
        private bool _diskHasNativeDll;
        private bool _diskHasAddon;
        private bool _diskHasInputHelper;
        private bool _diskHasLatewarpDll;
        private bool _diskHasReshade;
        private string _gameRootDir;

        // Cached IMGUI textures & styles
        private bool _stylesInit;
        private Texture2D _texBgDark;
        private Texture2D _texCard;
        private Texture2D _texFooter;
        private Texture2D _texBtn;
        private Texture2D _texBtnHover;
        private Texture2D _texBtnActive;
        private Texture2D _texBtnGreen;
        private Texture2D _texBtnAmber;
        private Texture2D _texBtnRed;
        private Texture2D _texPill;
        private Texture2D _texPillHover;
        private Texture2D _texHudOk;
        private Texture2D _texHudWarn;
        private Texture2D _texHudMuted;
        private Texture2D _texHudErr;
        private Texture2D _texBannerOk;
        private Texture2D _texBannerWarn;
        private Texture2D _texBannerErr;
        private Texture2D _texSliderBg;
        private Texture2D _texSliderThumb;

        private GUIStyle _winStyle;
        private GUIStyle _cardStyle;
        private GUIStyle _footerStyle;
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
        private GUIStyle _hudOkStyle;
        private GUIStyle _hudWarnStyle;
        private GUIStyle _hudMutedStyle;
        private GUIStyle _hudErrStyle;
        private GUIStyle _bannerOkStyle;
        private GUIStyle _bannerWarnStyle;
        private GUIStyle _bannerErrStyle;
        private GUIStyle _sliderStyle;
        private GUIStyle _sliderThumbStyle;

        public bool IsOpen => _isOpen;

        public AtwSettingsUi(BridgeBindings bindings, ManualLogSource log)
        {
            _cfg = bindings;
            _log = log;
            _gameRootDir = ResolveGameRoot();
            _resolvedIniPath = FindReflex2WarpIniPath();
            LoadAppliedFromConfigsAndIni();
            _draft = _applied;
            if (!_cfg.FirstRunHintShown.Value)
                _firstRunBannerUntil = Time.realtimeSinceStartup + 14f;
        }

        private bool HasUnsavedChanges => !_draft.EqualsSettings(in _applied);

        public void Update(bool inLiveCockpit, bool isPaused)
        {
            float now = Time.realtimeSinceStartup;

            // 1. Edge-triggered hotkey (works regardless of Unity Input System / Rewired)
            if (Application.isFocused)
            {
                int vk = ParseHotkeyVk(_cfg.MenuHotkey.Value);
                bool down = vk > 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
                if (down && !_hotkeyWasDown)
                {
                    SetOpen(!_isOpen, inLiveCockpit);
                }
                _hotkeyWasDown = down;

                bool escDown = (GetAsyncKeyState(VkEscape) & 0x8000) != 0;
                if (_isOpen && escDown && !_escWasDown)
                {
                    SetOpen(false, inLiveCockpit);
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

            // 3. Poll live status from reflex2warp.addon64 when menu open, status HUD visible, or menu pill visible
            bool needPoll = _isOpen || _cfg.ShowStatusHud.Value || (_cfg.ShowMenuButton.Value && (!inLiveCockpit || isPaused));
            if (needPoll && now >= _nextPollTime)
            {
                _nextPollTime = now + (_isOpen ? 0.25f : 0.45f);
                if (_statusReader.TryRead(out AtwLiveStatus st))
                {
                    _liveStatus = st;
                    if (!string.IsNullOrEmpty(st.IniPath) && File.Exists(st.IniPath))
                        _resolvedIniPath = st.IniPath;

                    if (st.Fresh && (st.Warping || st.OverlayShown))
                    {
                        _lastActiveWarpTime = now;
                        _lastActiveGameFps = st.GameFps;
                        _lastActivePresentedFps = st.PresentedFps;
                        _lastActiveOverlay = st.OverlayShown;
                    }

                    // Sync live INI values when reflex2warp changed them externally (e.g. user pressed F7)
                    if (st.Fresh && st.ConfigGeneration != 0 && st.ConfigGeneration != _lastSyncedConfigGen)
                    {
                        _lastSyncedConfigGen = st.ConfigGeneration;
                        bool hadUnsaved = HasUnsavedChanges;
                        _applied.AtwEnabled = st.Enabled;
                        _applied.PresentFpsCap = st.PresentFpsCap;
                        _applied.CleanWarpMode = Mathf.Clamp(st.CleanWarpMode, 0, 2);
                        _applied.Translate6Dof = st.NoBridgeTranslate;
                        _applied.EdgeBlur = Mathf.Clamp(st.EdgeBlur, 0f, 2f);
                        _applied.MaxHorizonMs = Mathf.Clamp(st.NoBridgeMaxHorizonMs, 0f, 80f);
                        _applied.MotionStrength = Mathf.Clamp(st.NoBridgeStrength, 0f, 1.5f);
                        if (!hadUnsaved)
                        {
                            _draft.AtwEnabled = _applied.AtwEnabled;
                            _draft.PresentFpsCap = _applied.PresentFpsCap;
                            _draft.CleanWarpMode = _applied.CleanWarpMode;
                            _draft.Translate6Dof = _applied.Translate6Dof;
                            _draft.EdgeBlur = _applied.EdgeBlur;
                            _draft.MaxHorizonMs = _applied.MaxHorizonMs;
                            _draft.MotionStrength = _applied.MotionStrength;
                        }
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

        public void SetOpen(bool open, bool inLiveCockpit = false)
        {
            if (_isOpen == open) return;
            _isOpen = open;
            // Notify Plugin immediately BEFORE touching CursorManager so CursorManager.set_Visible prefix sees exact state!
            try { _cfg.OnOpenStateChanged?.Invoke(open); } catch { }

            if (open)
            {
                if (!_cfg.FirstRunHintShown.Value)
                {
                    _cfg.FirstRunHintShown.Value = true;
                    _firstRunBannerUntil = -1f;
                }

                // Snapshot whether ATW was actively warping right before this menu paused the overlay!
                float now = Time.realtimeSinceStartup;
                bool recentlyWarping = (now - _lastActiveWarpTime) <= 1.75f;
                bool liveWarping = _liveStatus.Connected && _liveStatus.Fresh && (_liveStatus.Warping || _liveStatus.OverlayShown);
                _wasInCockpitBeforeOpen = inLiveCockpit;
                _wasWarpingBeforeOpen = liveWarping || (inLiveCockpit && recentlyWarping);
                _wasOverlayBeforeOpen = liveWarping ? _liveStatus.OverlayShown : _lastActiveOverlay;
                _preOpenGameFps = liveWarping && _liveStatus.GameFps > 1f ? _liveStatus.GameFps : _lastActiveGameFps;
                _preOpenPresentedFps = liveWarping && _liveStatus.PresentedFps > 1f ? _liveStatus.PresentedFps : _lastActivePresentedFps;
                _preOpenCleanWarp = _liveStatus.CleanWarpActive;

                if (!_iniLoaded) LoadAppliedFromConfigsAndIni();
                if (!HasUnsavedChanges) _draft = _applied;

                RefreshDiskChecks();
                _nextPollTime = 0f;
                try { CursorManager.Refresh(); } catch { }
                Cursor.visible = true;
                Cursor.lockState = CursorLockMode.None;
            }
            else
            {
                try { CursorManager.Refresh(); } catch { }
            }
        }

        public void OnGUI(bool inLiveCockpit, bool isPaused)
        {
            bool showStatusHud = !_isOpen && _cfg.ShowStatusHud.Value;
            bool showPill = !_isOpen && _cfg.ShowMenuButton.Value && (!inLiveCockpit || isPaused);
            bool showFirstRun = !_isOpen && _firstRunBannerUntil > 0f && Time.realtimeSinceStartup < _firstRunBannerUntil;
            bool showToast = !string.IsNullOrEmpty(_toastText) && Time.realtimeSinceStartup < _toastUntil;

            if (!_isOpen && !showStatusHud && !showPill && !showFirstRun && !showToast)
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
            GUI.matrix = Matrix4x4.TRS(Vector3.zero, Quaternion.identity, new Vector3(scale, scale, 1f));
            int prevDepth = GUI.depth;
            GUI.depth = -2000;

            try
            {
                if (showStatusHud)
                    DrawLiveStatusHudBadge(virtW, virtH, inLiveCockpit);

                if (showPill)
                    DrawMenuPill(virtW, inLiveCockpit);

                if (showFirstRun)
                    DrawFirstRunBanner(virtW, showPill ? 52f : 16f, inLiveCockpit);

                if (_isOpen)
                {
                    Color prevColor = GUI.color;
                    GUI.color = new Color(0f, 0f, 0f, 0.40f);
                    GUI.DrawTexture(new Rect(0, 0, virtW, virtH), Texture2D.whiteTexture);
                    GUI.color = prevColor;

                    _windowRect = GUI.Window(948271, _windowRect, DrawWindow, GUIContent.none, _winStyle);
                    _windowRect.x = Mathf.Clamp(_windowRect.x, 8f, Mathf.Max(8f, virtW - _windowRect.width - 8f));
                    _windowRect.y = Mathf.Clamp(_windowRect.y, 8f, Mathf.Max(8f, virtH - _windowRect.height - 8f));
                }

                if (showToast)
                    DrawToast(virtW, virtH);
            }
            finally
            {
                GUI.depth = prevDepth;
                GUI.matrix = prevMatrix;
            }
        }

        private void DrawLiveStatusHudBadge(float virtW, float virtH, bool inLiveCockpit)
        {
            string label;
            GUIStyle style;

            if (!_liveStatus.Connected || !_liveStatus.Fresh)
            {
                label = "●  ATW: NOT CONNECTED";
                style = _hudErrStyle;
            }
            else if (!_liveStatus.Enabled)
            {
                label = "●  ATW: OFF (F7)";
                style = _hudWarnStyle;
            }
            else if (_liveStatus.OverlayShown && _liveStatus.Warping)
            {
                if (_liveStatus.GameFps > 1f && _liveStatus.PresentedFps > 1f)
                    label = $"●  ATW WARPING  {_liveStatus.GameFps:F0} → {_liveStatus.PresentedFps:F0} FPS";
                else
                    label = "●  ATW WARPING";
                style = _hudOkStyle;
            }
            else if (_liveStatus.Warping)
            {
                if (_liveStatus.GameFps > 1f)
                    label = $"●  ATW ACTIVE (IN-BAND)  {_liveStatus.GameFps:F0} FPS";
                else
                    label = "●  ATW ACTIVE (IN-BAND)";
                style = _hudWarnStyle;
            }
            else if (inLiveCockpit)
            {
                label = _liveStatus.FgOn ? "●  ATW: PAUSED (DLSS FG ON)" : "●  ATW: STANDBY (COCKPIT)";
                style = _liveStatus.FgOn ? _hudWarnStyle : _hudMutedStyle;
            }
            else
            {
                label = "●  ATW: STANDBY";
                style = _hudMutedStyle;
            }

            Vector2 size = style.CalcSize(new GUIContent(label));
            float w = Mathf.Max(155f, size.x + 18f);
            float h = 25f;
            float margin = 12f;

            string corner = _cfg.StatusHudCorner != null ? (_cfg.StatusHudCorner.Value ?? "TopRight") : "TopRight";
            float x = virtW - w - margin;
            float y = margin;
            if (string.Equals(corner, "TopLeft", StringComparison.OrdinalIgnoreCase))
            {
                x = margin;
                y = margin;
            }
            else if (string.Equals(corner, "BottomLeft", StringComparison.OrdinalIgnoreCase))
            {
                x = margin;
                y = virtH - h - margin;
            }
            else if (string.Equals(corner, "BottomRight", StringComparison.OrdinalIgnoreCase))
            {
                x = virtW - w - margin;
                y = virtH - h - margin;
            }

            GUI.Box(new Rect(x, y, w, h), label, style);
        }

        private void DrawMenuPill(float virtW, bool inLiveCockpit)
        {
            string hk = string.IsNullOrEmpty(_cfg.MenuHotkey.Value) ? "F9" : _cfg.MenuHotkey.Value;
            string dot;
            if (_liveStatus.Connected && _liveStatus.Fresh)
                dot = _liveStatus.Enabled ? "<color=#5EE698>●</color>" : "<color=#F2B84B>●</color>";
            else
                dot = "<color=#F26D6D>●</color>";

            string text = $"{dot}  ATW Settings [{hk}]";
            float w = 178f;
            float h = 28f;
            Rect r = new Rect((virtW - w) * 0.5f, 12f, w, h);
            if (GUI.Button(r, text, _pillStyle))
            {
                SetOpen(true, inLiveCockpit);
            }
        }

        private void DrawFirstRunBanner(float virtW, float y, bool inLiveCockpit)
        {
            string hk = string.IsNullOrEmpty(_cfg.MenuHotkey.Value) ? "F9" : _cfg.MenuHotkey.Value;
            float w = Mathf.Min(540f, virtW - 40f);
            float h = 44f;
            Rect r = new Rect((virtW - w) * 0.5f, y, w, h);
            GUI.Box(r, GUIContent.none, _bannerOkStyle);

            Rect txt = new Rect(r.x + 14f, r.y + 5f, r.width - 150f, r.height - 10f);
            GUI.Label(txt, $"<b>Nuclear Option ATW v0.10.2 Ready</b>\nPress <b>{hk}</b> anytime to open ATW Settings &amp; Health Check.", _labelStyle);

            if (GUI.Button(new Rect(r.xMax - 134f, r.y + 8f, 84f, 28f), "Open", _btnGreenStyle))
            {
                _firstRunBannerUntil = -1f;
                SetOpen(true, inLiveCockpit);
            }
            if (GUI.Button(new Rect(r.xMax - 44f, r.y + 8f, 32f, 28f), "✕", _btnStyle))
            {
                _firstRunBannerUntil = -1f;
                _cfg.FirstRunHintShown.Value = true;
                _cfg.SaveConfig?.Invoke();
            }
        }

        private void DrawToast(float virtW, float virtH)
        {
            float w = Mathf.Min(480f, virtW - 40f);
            float h = 34f;
            Rect r = new Rect((virtW - w) * 0.5f, virtH - 56f, w, h);
            GUI.Box(r, _toastText, _bannerOkStyle);
        }

        private void ShowToast(string msg, float seconds = 3.2f)
        {
            _toastText = msg;
            _toastUntil = Time.realtimeSinceStartup + seconds;
        }

        private void DrawWindow(int id)
        {
            // Header bar (draggable)
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("Nuclear Option ATW  <color=#7CC4FA>v0.10.2</color>", _titleStyle);
            GUILayout.Label("Asynchronous Timewarp Settings, Health Check & Logs", _subtitleStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();

            // Live Warping State Pill (preserves active warping status while menu temporarily pauses overlay!)
            DrawHeaderStatusChip();
            GUILayout.Space(8f);
            if (GUILayout.Button("✕  Close", _btnStyle, GUILayout.Width(84f), GUILayout.Height(30f)))
            {
                SetOpen(false);
            }
            GUILayout.EndHorizontal();

            GUI.DragWindow(new Rect(0, 0, _windowRect.width - 100f, 52f));

            GUILayout.Space(8f);

            // Tabs (2 clean tabs)
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Settings", _activeTab == 0 ? _tabActiveStyle : _tabStyle, GUILayout.Height(32f))) _activeTab = 0;
            GUILayout.Space(6f);
            if (GUILayout.Button("Live Status & Logs", _activeTab == 1 ? _tabActiveStyle : _tabStyle, GUILayout.Height(32f))) _activeTab = 1;
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            // Scrollable body
            _scrollPos = GUILayout.BeginScrollView(_scrollPos, false, false, GUILayout.ExpandHeight(true));
            if (_activeTab == 0) DrawSettingsTab();
            else DrawStatusAndLogsTab();
            GUILayout.EndScrollView();

            GUILayout.Space(8f);

            // Pinned Save & Apply Footer Bar
            DrawSaveApplyFooter();
        }

        private void DrawHeaderStatusChip()
        {
            string badgeText;
            GUIStyle chipStyle;
            if (!_liveStatus.Connected || !_liveStatus.Fresh)
            {
                badgeText = "● NOT CONNECTED";
                chipStyle = _hudErrStyle;
            }
            else if (!_applied.AtwEnabled)
            {
                badgeText = "● ATW OFF (F7)";
                chipStyle = _hudWarnStyle;
            }
            else if (_wasWarpingBeforeOpen)
            {
                if (_preOpenGameFps > 1f && _preOpenPresentedFps > 1f)
                    badgeText = $"● WARPING ({_preOpenGameFps:F0} → {_preOpenPresentedFps:F0} FPS • PAUSED FOR MENU)";
                else
                    badgeText = "● WARPING ACTIVE (PAUSED FOR MENU)";
                chipStyle = _hudOkStyle;
            }
            else if (_liveStatus.Warping || _liveStatus.OverlayShown)
            {
                badgeText = $"● WARPING {_liveStatus.GameFps:F0} → {_liveStatus.PresentedFps:F0} FPS";
                chipStyle = _hudOkStyle;
            }
            else
            {
                badgeText = "● STANDBY (ENTER COCKPIT)";
                chipStyle = _hudMutedStyle;
            }

            GUILayout.Label(badgeText, chipStyle, GUILayout.Height(30f));
        }

        private void DrawSaveApplyFooter()
        {
            bool dirty = HasUnsavedChanges;
            GUILayout.BeginHorizontal(_footerStyle);
            if (dirty)
                GUILayout.Label("<color=#F2B84B><b>● Unsaved changes</b></color> — click <b>Save &amp; Apply</b> to write and activate.", _labelStyle);
            else
                GUILayout.Label("<color=#8FA6BA>All settings saved and active.</color>", _mutedStyle);

            GUILayout.FlexibleSpace();

            if (GUILayout.Button("Reset Defaults", _btnStyle, GUILayout.Width(116f), GUILayout.Height(30f)))
            {
                StageRecommendedDefaults();
                ShowToast("Recommended defaults staged — click Save & Apply to activate.");
            }
            GUILayout.Space(6f);

            bool prevEnabled = GUI.enabled;
            GUI.enabled = dirty;
            if (GUILayout.Button("Discard", _btnStyle, GUILayout.Width(76f), GUILayout.Height(30f)))
            {
                _draft = _applied;
                ShowToast("Unsaved edits discarded.");
            }
            GUILayout.Space(6f);
            if (GUILayout.Button("Save & Apply", dirty ? _btnGreenStyle : _btnStyle, GUILayout.Width(124f), GUILayout.Height(30f)))
            {
                SaveAndApplyDraft();
            }
            GUI.enabled = prevEnabled;
            GUILayout.EndHorizontal();
        }

        // ============================================================================================
        // TAB 0: SETTINGS
        // ============================================================================================

        private void DrawSettingsTab()
        {
            // 1. Compact Preflight Health Check banner (with immediate one-click fixes if any issue exists)
            DrawPreflightCard(compact: true);
            GUILayout.Space(8f);

            // 2. Core Controls
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Core ATW Settings", _sectionStyle);

            // Master ATW toggle
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("Asynchronous Timewarp (ATW)", _boldLabelStyle);
            GUILayout.Label("Master switch for cockpit reprojection (also toggleable in-flight with F7).", _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();
            if (GUILayout.Button(_draft.AtwEnabled ? "Enabled" : "Disabled", _draft.AtwEnabled ? _btnGreenStyle : _btnRedStyle, GUILayout.Width(116f), GUILayout.Height(28f)))
            {
                _draft.AtwEnabled = !_draft.AtwEnabled;
            }
            GUILayout.EndHorizontal();

            GUILayout.Space(10f);

            // Target Display Reprojection Rate
            float monHz = _liveStatus.RefreshHz > 30f ? _liveStatus.RefreshHz : (float)Screen.currentResolution.refreshRateRatio.value;
            string capLabel = _draft.PresentFpsCap <= 0 ? $"Monitor Native ({monHz:F0} Hz)" : $"{_draft.PresentFpsCap} Hz";
            GUILayout.Label($"Target Reprojection Rate:  <color=#7CC4FA><b>{capLabel}</b></color>", _boldLabelStyle);
            GUILayout.Label("How many warped frames per second ATW outputs. Use Monitor Native when you have GPU headroom, or 120 Hz on 240 Hz laptops/GPUs to lower overlay GPU cost.", _mutedStyle);
            GUILayout.BeginHorizontal();
            if (GUILayout.Button($"Monitor ({monHz:F0} Hz)", _draft.PresentFpsCap == 0 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.PresentFpsCap = 0;
            if (GUILayout.Button("120 Hz", _draft.PresentFpsCap == 120 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.PresentFpsCap = 120;
            if (GUILayout.Button("90 Hz", _draft.PresentFpsCap == 90 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.PresentFpsCap = 90;
            if (GUILayout.Button("60 Hz", _draft.PresentFpsCap == 60 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.PresentFpsCap = 60;
            GUILayout.EndHorizontal();
            GUILayout.Space(4f);
            float rawCap = GUILayout.HorizontalSlider(_draft.PresentFpsCap, 0f, 360f, _sliderStyle, _sliderThumbStyle);
            int snappedCap = rawCap < 30f ? 0 : Mathf.RoundToInt(rawCap / 5f) * 5;
            if (snappedCap != _draft.PresentFpsCap) _draft.PresentFpsCap = snappedCap;

            GUILayout.Space(10f);

            // Optional Base Game FPS Cap
            string baseCapLabel = _draft.TargetBaseFps <= 0 ? "Uncapped (Default)" : $"{_draft.TargetBaseFps} FPS";
            GUILayout.Label($"Base Game FPS Cap:  <color=#7CC4FA><b>{baseCapLabel}</b></color>", _boldLabelStyle);
            GUILayout.Label("Leave Uncapped for best CPU-bound performance. If your GPU stays at 99% and ATW stutters, cap base FPS slightly below your average (e.g. 60) to reserve GPU headroom.", _mutedStyle);
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Uncapped", _draft.TargetBaseFps == 0 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.TargetBaseFps = 0;
            if (GUILayout.Button("90 FPS", _draft.TargetBaseFps == 90 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.TargetBaseFps = 90;
            if (GUILayout.Button("72 FPS", _draft.TargetBaseFps == 72 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.TargetBaseFps = 72;
            if (GUILayout.Button("60 FPS", _draft.TargetBaseFps == 60 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.TargetBaseFps = 60;
            if (GUILayout.Button("45 FPS", _draft.TargetBaseFps == 45 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.TargetBaseFps = 45;
            GUILayout.EndHorizontal();
            GUILayout.Space(4f);
            float rawBase = GUILayout.HorizontalSlider(_draft.TargetBaseFps, 0f, 144f, _sliderStyle, _sliderThumbStyle);
            int snappedBase = rawBase < 25f ? 0 : Mathf.RoundToInt(rawBase / 5f) * 5;
            if (snappedBase != _draft.TargetBaseFps) _draft.TargetBaseFps = snappedBase;
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // 3. Controls & Cockpit Visuals
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Controls & Cockpit Visuals", _sectionStyle);

            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label("Cockpit Look Mode", _boldLabelStyle);
            GUILayout.Label("Mouse Free Look keeps turn speed identical at any FPS (best for mouse). Switch to Gamepad / HOTAS if you mainly pan with a stick or hat switch.", _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.Space(10f);
            if (GUILayout.Button("Mouse Free Look", _draft.FpsIndependentLook ? _btnActiveStyle : _btnStyle, GUILayout.Width(134f), GUILayout.Height(28f)))
                _draft.FpsIndependentLook = true;
            if (GUILayout.Button("Gamepad / HOTAS", !_draft.FpsIndependentLook ? _btnActiveStyle : _btnStyle, GUILayout.Width(134f), GUILayout.Height(28f)))
                _draft.FpsIndependentLook = false;
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            GUILayout.Label($"Mouse Free Look Sensitivity Multiplier:  <color=#7CC4FA><b>{_draft.ViewSensScale:F2}x</b></color>  (1.00x = game default)", _boldLabelStyle);
            GUILayout.Label("Useful for high-DPI mice so Free Look turns stay finely tuned and synced to ATW.", _mutedStyle);
            GUILayout.BeginHorizontal();
            float newSens = GUILayout.HorizontalSlider(_draft.ViewSensScale, 0.10f, 2.00f, _sliderStyle, _sliderThumbStyle);
            newSens = Mathf.Round(newSens * 20f) / 20f;
            if (Mathf.Abs(newSens - _draft.ViewSensScale) >= 0.005f) _draft.ViewSensScale = newSens;
            if (GUILayout.Button("1.00x", _btnStyle, GUILayout.Width(60f), GUILayout.Height(22f))) _draft.ViewSensScale = 1.0f;
            GUILayout.EndHorizontal();

            GUILayout.Space(8f);

            DrawToggleRow("Reduce Canopy Sun Glare",
                "Softens harsh specular sunlight reflections on transparent canopy glass so reflections don't shear during fast reprojection.",
                _draft.ReduceCanopyGlare, v => _draft.ReduceCanopyGlare = v);
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // 4. Reprojection Tuning (Advanced)
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Reprojection Tuning", _sectionStyle);

            if (_liveStatus.Connected && !_liveStatus.CustomWarpActive)
            {
                GUILayout.Label("Clean-Warp Mode (Legacy Latewarp)", _boldLabelStyle);
                GUILayout.Label("Applies only when Legacy NVIDIA Latewarp A/B mode is selected.", _mutedStyle);
                GUILayout.BeginHorizontal();
                if (GUILayout.Button("Off", _draft.CleanWarpMode == 0 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.CleanWarpMode = 0;
                if (GUILayout.Button("Auto", _draft.CleanWarpMode == 1 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.CleanWarpMode = 1;
                if (GUILayout.Button("Prefer Always", _draft.CleanWarpMode == 2 ? _btnActiveStyle : _btnStyle, GUILayout.Height(26f))) _draft.CleanWarpMode = 2;
                GUILayout.EndHorizontal();
                GUILayout.Space(8f);
            }

            DrawToggleRow("6-DoF World Translation",
                "Reprojects forward/sideways aircraft motion using depth in addition to camera rotation. Disable only if troubleshooting parallax artifacts.",
                _draft.Translate6Dof, v => _draft.Translate6Dof = v);

            GUILayout.Space(8f);
            GUILayout.Label($"Disocclusion Edge Blur:  <color=#7CC4FA><b>{_draft.EdgeBlur:F2}</b></color>  (default 1.00)", _boldLabelStyle);
            GUILayout.Label("Smooths newly uncovered screen borders during fast camera pans.", _mutedStyle);
            float newBlur = Mathf.Round(GUILayout.HorizontalSlider(_draft.EdgeBlur, 0f, 2f, _sliderStyle, _sliderThumbStyle) * 20f) / 20f;
            if (Mathf.Abs(newBlur - _draft.EdgeBlur) >= 0.005f) _draft.EdgeBlur = newBlur;

            GUILayout.Space(8f);
            GUILayout.Label($"Max Extrapolation Horizon:  <color=#7CC4FA><b>{_draft.MaxHorizonMs:F0} ms</b></color>  (default 34 ms)", _boldLabelStyle);
            GUILayout.Label("Caps how far forward ATW extrapolates motion during heavy CPU hitches to prevent overshoot.", _mutedStyle);
            float newHor = Mathf.Round(GUILayout.HorizontalSlider(_draft.MaxHorizonMs, 0f, 80f, _sliderStyle, _sliderThumbStyle));
            if (Mathf.Abs(newHor - _draft.MaxHorizonMs) >= 0.5f) _draft.MaxHorizonMs = newHor;

            GUILayout.Space(8f);
            GUILayout.Label($"Motion Warp Strength:  <color=#7CC4FA><b>{_draft.MotionStrength:F2}</b></color>  (default 1.00)", _boldLabelStyle);
            float newStr = Mathf.Round(GUILayout.HorizontalSlider(_draft.MotionStrength, 0f, 1.5f, _sliderStyle, _sliderThumbStyle) * 20f) / 20f;
            if (Mathf.Abs(newStr - _draft.MotionStrength) >= 0.005f) _draft.MotionStrength = newStr;
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // 5. Status Indicator & Menu Preferences
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("On-Screen Indicator & Menu Options", _sectionStyle);

            DrawToggleRow("Show Live ATW Status Indicator in Flight",
                "Displays a compact corner badge showing in real time when ATW is actively warping frames (Base FPS → ATW FPS), in Standby, or Off.",
                _draft.ShowStatusHud, v => _draft.ShowStatusHud = v);

            if (_draft.ShowStatusHud)
            {
                GUILayout.Space(4f);
                GUILayout.BeginHorizontal();
                GUILayout.Label("Indicator Corner:", _labelStyle, GUILayout.Width(130f));
                foreach (var corner in new[] { ("TopRight", "Top-Right"), ("TopLeft", "Top-Left"), ("BottomRight", "Bottom-Right"), ("BottomLeft", "Bottom-Left") })
                {
                    bool sel = string.Equals(_draft.StatusHudCorner, corner.Item1, StringComparison.OrdinalIgnoreCase);
                    if (GUILayout.Button(corner.Item2, sel ? _btnActiveStyle : _btnStyle, GUILayout.Height(24f)))
                        _draft.StatusHudCorner = corner.Item1;
                }
                GUILayout.EndHorizontal();
            }

            GUILayout.Space(8f);
            DrawToggleRow("Show Top-Center Menu Button",
                "Shows the small 'ATW Settings' pill at the top of the Main Menu and Pause Menu (hidden while flying).",
                _draft.ShowMenuButton, v => _draft.ShowMenuButton = v);

            GUILayout.Space(6f);
            GUILayout.BeginHorizontal();
            GUILayout.Label("Menu Hotkey:", _boldLabelStyle, GUILayout.Width(120f));
            foreach (string hk in new[] { "F9", "F8", "Insert", "End", "None" })
            {
                bool sel = string.Equals(_draft.MenuHotkey, hk, StringComparison.OrdinalIgnoreCase);
                if (GUILayout.Button(hk, sel ? _btnActiveStyle : _btnStyle, GUILayout.Width(72f), GUILayout.Height(26f)))
                    _draft.MenuHotkey = hk;
            }
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();
        }

        // ============================================================================================
        // TAB 1: LIVE STATUS & LOGS
        // ============================================================================================

        private void DrawStatusAndLogsTab()
        {
            // 1. Clear Active Warping Status Banner
            DrawActiveStatusExplainCard();
            GUILayout.Space(8f);

            // 2. Live Performance Readout
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Live Performance Telemetry", _sectionStyle);

            if (_liveStatus.Connected && _liveStatus.Fresh)
            {
                float shownGameFps = (_wasWarpingBeforeOpen && _preOpenGameFps > 1f) ? _preOpenGameFps : _liveStatus.GameFps;
                float shownOutFps = (_wasWarpingBeforeOpen && _preOpenPresentedFps > 1f) ? _preOpenPresentedFps : _liveStatus.PresentedFps;
                string fpsNote = _wasWarpingBeforeOpen ? " (captured right before menu opened)" : "";

                GUILayout.BeginHorizontal();
                DrawMetricBox("Base Game FPS", shownGameFps > 0.5f ? $"{shownGameFps:F1}" : "--");
                GUILayout.Space(6f);
                DrawMetricBox("ATW Output FPS", shownOutFps > 0.5f ? $"{shownOutFps:F1}" : "--");
                GUILayout.Space(6f);
                DrawMetricBox("Display Refresh", _liveStatus.RefreshHz > 1f ? $"{_liveStatus.RefreshHz:F0} Hz" : $"{Screen.currentResolution.refreshRateRatio.value:F0} Hz");
                GUILayout.Space(6f);
                DrawMetricBox("ATW GPU Work", _liveStatus.GpuWorkMs > 0.01f ? $"{_liveStatus.GpuWorkMs:F2} ms" : "--");
                GUILayout.EndHorizontal();

                if (!string.IsNullOrEmpty(fpsNote))
                {
                    GUILayout.Space(3f);
                    GUILayout.Label($"<color=#8FA6BA>Metrics above reflect live cockpit state{fpsNote}.</color>", _mutedStyle);
                }

                GUILayout.Space(8f);
                string hudCov = _liveStatus.HudCoverage >= 0f ? $"{_liveStatus.HudCoverage * 100f:F1}%" : "N/A";
                string extraMetric = !_liveStatus.CustomWarpActive && _liveStatus.CleanWarpShare >= 0f
                    ? $"   |   <b>Clean-Warp:</b> {_liveStatus.CleanWarpShare * 100f:F0}%"
                    : "";
                GUILayout.Label(
                    $"<b>GPU Wait:</b> {_liveStatus.GpuWaitMs:F2} ms (p90 {_liveStatus.GpuWaitP90Ms:F2} ms)   |   " +
                    $"<b>Late Frames:</b> {_liveStatus.LateShare * 100f:F1}%   |   " +
                    $"<b>HUD Coverage:</b> {hudCov}{extraMetric}", _labelStyle);

                GUILayout.Space(6f);
                string hostLabel = _liveStatus.StandaloneHostActive ? "<color=#6FE08F>Standalone (No ReShade)</color>" : "<color=#E6C86E>ReShade</color>";
                string engLabel = _liveStatus.CustomWarpActive ? "<color=#6FE08F>Custom HLSL v0.10.2</color>"
                    : (_liveStatus.LatewarpDllLoaded ? "<color=#E6C86E>Legacy Latewarp</color>" : "<color=#F26D6D>Inactive</color>");
                string hsLabel = _liveStatus.RenderHandshakeActive ? "<color=#6FE08F>Direct RT</color>"
                    : (_liveStatus.NgxHooked ? "<color=#E6C86E>Streamline</color>" : "<color=#8FA6BA>Ready (Enter Cockpit)</color>");
                GUILayout.Label(
                    $"<b>Pipeline:</b>  " +
                    $"Host: {hostLabel}   " +
                    $"Engine: {engLabel}   " +
                    $"Sync: {hsLabel}   " +
                    $"4-Layer: {YesNoBadge(_liveStatus.FourLayerActive)}   " +
                    $"Overlay: {YesNoBadge(_liveStatus.OverlayShown || _wasOverlayBeforeOpen)}   " +
                    $"Raw Input: {YesNoBadge(_liveStatus.InputHelperAlive)}", _labelStyle);

                if (!string.IsNullOrEmpty(_liveStatus.StateText))
                {
                    GUILayout.Space(4f);
                    GUILayout.Label($"<b>Compositor State:</b> <color=#B8D4EA>{_liveStatus.StateText}</color>", _mutedStyle);
                }
            }
            else
            {
                GUILayout.Label("<color=#F26D6D><b>Not receiving live status from NoAtwNative.dll.</b></color>\n" +
                    "Verify that Nuclear Option is running in DirectX 12 mode and that NoAtwNative.dll is placed next to NuclearOptionWarpBridge.dll.", _labelStyle);
            }
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // 3. Detailed Preflight Health Check
            DrawPreflightCard(compact: false);

            GUILayout.Space(8f);

            // 4. Unified Logs Folder Card
            string logsDir = GetUnifiedLogsDir();
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Logs & Diagnostics (Single Folder)", _sectionStyle);
            GUILayout.Label("Clicking the button below collects all ATW logs and configs (<b>BepInEx LogOutput.log</b>, <b>NoAtwNative.log</b>, <b>Reflex2Warp.ini</b>, <b>WarpBridge.cfg</b>, and a fresh <b>ATW_Diagnostic_Summary.txt</b>) into one folder and opens it in File Explorer.", _mutedStyle);
            GUILayout.Space(4f);
            GUILayout.Label($"<b>Logs Folder:</b> <color=#9CC2E5>{logsDir}</color>", _mutedStyle);
            GUILayout.Label($"<b>Active INI:</b> <color=#9CC2E5>{(_resolvedIniPath ?? "(not found)")}</color>", _mutedStyle);
            GUILayout.Space(6f);

            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Open Logs Folder (ATW_Logs)", _btnActiveStyle, GUILayout.Width(230f), GUILayout.Height(32f)))
            {
                CollectAndOpenLogsFolder();
            }
            GUILayout.Space(8f);
            if (GUILayout.Button("Re-run Health Check", _btnStyle, GUILayout.Width(160f), GUILayout.Height(32f)))
            {
                RefreshDiskChecks();
                _nextPollTime = 0f;
                ShowToast("Health check refreshed.");
            }
            GUILayout.EndHorizontal();
            GUILayout.EndVertical();

            GUILayout.Space(8f);

            // 5. Quick Reference
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label("Quick Reference", _sectionStyle);
            GUILayout.Label(
                "• <b>When ATW activates:</b> Automatically inside any live aircraft cockpit (including Q-4D Hammerhead). Hands control back to the game in menus, hangars, map view, and external cameras.\n" +
                "• <b>Hotkeys:</b>  <b>F9</b> = ATW Settings  |  <b>F7</b> = Toggle ATW On/Off.\n" +
                "• <b>Presenter Rate (120 Hz vs Native):</b> On CPU-bound setups with GPU headroom, native refresh keeps GPU clocks boosted and recycles frames faster; on GPU-bound setups, 120 Hz cuts overlay GPU cost in half.\n" +
                "• <b>If ATW pauses or stutters:</b> Disable RTSS / MSI Afterburner for NuclearOption.exe and ensure Borderless Windowed mode.",
                _labelStyle);
            GUILayout.EndVertical();
        }

        private void DrawActiveStatusExplainCard()
        {
            if (!_liveStatus.Connected || !_liveStatus.Fresh)
            {
                GUILayout.BeginVertical(_bannerErrStyle);
                GUILayout.Label("<b>ATW Status: NOT CONNECTED</b>", _boldLabelStyle);
                GUILayout.Label("NuclearOptionWarpBridge is loaded, but the native ATW runtime (NoAtwNative.dll) is not reporting live status. Check the Preflight Health Check below.", _labelStyle);
                GUILayout.EndVertical();
            }
            else if (!_applied.AtwEnabled)
            {
                GUILayout.BeginVertical(_bannerWarnStyle);
                GUILayout.Label("<b>ATW Status: DISABLED (Toggled Off)</b>", _boldLabelStyle);
                GUILayout.Label("Press <b>F7</b> or enable Asynchronous Timewarp on the Settings tab and click <b>Save &amp; Apply</b>.", _labelStyle);
                GUILayout.EndVertical();
            }
            else if (_wasWarpingBeforeOpen)
            {
                string rateInfo = (_preOpenGameFps > 1f && _preOpenPresentedFps > 1f)
                    ? $" — was actively warping <b>{_preOpenGameFps:F0} → {_preOpenPresentedFps:F0} FPS</b>"
                    : " — was actively warping frames";
                string modeInfo = _wasOverlayBeforeOpen ? "DirectComposition High-Hz Overlay" : "In-Band Reprojection";
                GUILayout.BeginVertical(_bannerOkStyle);
                GUILayout.Label($"<b>ATW Status: ACTIVE{rateInfo}</b>", _boldLabelStyle);
                GUILayout.Label($"Mode: <b>{modeInfo}</b>. The ATW overlay temporarily pauses while this settings window is open so you can interact with it, and automatically resumes warping as soon as you close this menu.", _labelStyle);
                GUILayout.EndVertical();
            }
            else if (_wasInCockpitBeforeOpen)
            {
                GUILayout.BeginVertical(_bannerWarnStyle);
                GUILayout.Label("<b>ATW Status: IN COCKPIT — NOT WARPING</b>", _boldLabelStyle);
                GUILayout.Label($"ATW was connected in the cockpit but not actively warping frames ({(_liveStatus.StateText ?? "check Preflight Health Check below")}).", _labelStyle);
                GUILayout.EndVertical();
            }
            else
            {
                GUILayout.BeginVertical(_bannerOkStyle);
                GUILayout.Label("<b>ATW Status: READY / STANDBY</b>", _boldLabelStyle);
                GUILayout.Label("All systems connected. Enter any aircraft cockpit and ATW will automatically start warping frames (watch the corner live indicator turn green).", _labelStyle);
                GUILayout.EndVertical();
            }
        }

        // ============================================================================================
        // PREFLIGHT HEALTH CHECK
        // ============================================================================================

        private struct HealthItem
        {
            public int Severity; // 0 = OK, 1 = Warning, 2 = Error
            public string Title;
            public string Detail;
            public string FixLabel;
            public Action FixAction;
        }

        private List<HealthItem> EvaluateHealth()
        {
            var items = new List<HealthItem>(8);

            // 1. DirectX 12
            bool isDx12 = SystemInfo.graphicsDeviceType == GraphicsDeviceType.Direct3D12;
            items.Add(new HealthItem
            {
                Severity = isDx12 ? 0 : 2,
                Title = "Graphics API: DirectX 12",
                Detail = isDx12
                    ? "Running on DirectX 12."
                    : $"Running on {SystemInfo.graphicsDeviceType}. Set Steam Launch Options to 'Play Nuclear Option (DirectX 12)' or add -force-d3d12."
            });

            // 2. DirectX 12 GPU (v0.10.2 is vendor-agnostic: NVIDIA, AMD, and Intel supported!)
            string gpu = SystemInfo.graphicsDeviceName ?? "Unknown GPU";
            items.Add(new HealthItem
            {
                Severity = isDx12 ? 0 : 1,
                Title = $"GPU: {gpu}",
                Detail = $"Detected {gpu} ({SystemInfo.graphicsMemorySize} MB VRAM) — v0.10.2 vendor-agnostic HLSL warper supported on NVIDIA, AMD, and Intel."
            });

            // 3. Borderless Windowed
            bool isBorderless = Screen.fullScreenMode == FullScreenMode.FullScreenWindow || Screen.fullScreenMode == FullScreenMode.Windowed;
            items.Add(new HealthItem
            {
                Severity = isBorderless ? 0 : 2,
                Title = "Display Mode: Borderless Windowed",
                Detail = isBorderless
                    ? $"Mode is {Screen.fullScreenMode} ({Screen.width}x{Screen.height})."
                    : "Exclusive Fullscreen disables DirectComposition high-Hz presentation. Switch to Borderless Windowed.",
                FixLabel = isBorderless ? null : "Switch to Borderless",
                FixAction = isBorderless ? (Action)null : () =>
                {
                    Screen.fullScreenMode = FullScreenMode.FullScreenWindow;
                    ShowToast("Switched to Borderless Windowed mode!");
                }
            });

            // 4. Layer-1 Warp Engine (v0.10.2 Built-in O(1) Custom HLSL — standalone, zero ReShade/DLSS/NGX/Latewarp!)
            bool addonConnected = _liveStatus.Connected && _liveStatus.Fresh;
            bool customWarp = addonConnected && _liveStatus.CustomWarpActive;
            bool hasLatewarp = (_liveStatus.Connected && _liveStatus.LatewarpDllLoaded) || _diskHasLatewarpDll;
            items.Add(new HealthItem
            {
                Severity = (customWarp || !addonConnected || hasLatewarp) ? 0 : 1,
                Title = "Standalone Warp Engine (v0.10.2)",
                Detail = customWarp
                    ? "Built-in O(1) Custom HLSL 6-DoF Layer-1 Warper active — zero ReShade, DLSS, Streamline, NGX, or Latewarp dependency."
                    : (addonConnected
                        ? (hasLatewarp ? "Legacy NVIDIA Latewarp A/B mode active." : "Legacy Latewarp selected but nvngx_latewarp.dll not loaded; set WarpEngine=0 for Custom HLSL v0.10.2.")
                        : "Built-in O(1) Custom HLSL warper ready (standalone, no ReShade, DLSS, or Latewarp required).")
            });

            // 5. Optional DLSS Frame Generation conflict check (only surfaced if an external DLSS mod has FG turned ON)
            InspectNuclearDlss(out bool dlssFound, out bool dlssActive, out bool fgOn, out string dlssQuality, out Action disableFgAction);
            if (dlssFound && (fgOn || (_liveStatus.Connected && _liveStatus.FgOn)))
            {
                items.Add(new HealthItem
                {
                    Severity = 1,
                    Title = "DLSS Frame Generation Conflict",
                    Detail = "Turn DLSS Frame Generation OFF for ATW — ATW replaces Frame Generation with lower-latency cockpit reprojection.",
                    FixLabel = disableFgAction != null ? "Disable DLSS FG" : null,
                    FixAction = disableFgAction
                });
            }
            else if (dlssFound && dlssActive)
            {
                items.Add(new HealthItem
                {
                    Severity = 0,
                    Title = "Optional DLSS Super Resolution",
                    Detail = $"External NuclearOptionDLSS detected ({dlssQuality}, Frame Gen OFF) — ATW runs independently."
                });
            }

            // 6. Render-Thread Frame Sync
            items.Add(new HealthItem
            {
                Severity = 0,
                Title = "Frame Sync (Direct Render-Thread Handshake)",
                Detail = (addonConnected && _liveStatus.RenderHandshakeActive)
                    ? "Active (NoAtwRenderEvent paired directly to Unity Time.frameCount)."
                    : "Ready — binds automatically upon entering the aircraft cockpit."
            });

            // 7. Native ATW Runtime (Standalone NoAtwNative.dll — zero ReShade required!)
            items.Add(new HealthItem
            {
                Severity = addonConnected ? 0 : 2,
                Title = "Native ATW Runtime (NoAtwNative.dll)",
                Detail = addonConnected
                    ? (_liveStatus.RtssFallback
                        ? "Connected, but RTSS/Afterburner forced in-band fallback. Disable RTSS for NuclearOption.exe for full high-Hz ATW."
                        : (_liveStatus.StandaloneHostActive
                            ? "Standalone BepInEx native runtime active (zero ReShade required) and reporting live telemetry."
                            : "Connected via legacy ReShade add-on (reflex2warp.addon64) and reporting live telemetry."))
                    : (_diskHasNativeDll
                        ? "NoAtwNative.dll found on disk, but not reporting live status yet — check NoAtwNative.log and BepInEx LogOutput.log."
                        : (_diskHasReshade && _diskHasAddon
                            ? "Legacy ReShade files present, but reflex2warp.addon64 is not active."
                            : "NoAtwNative.dll not found next to NuclearOptionWarpBridge.dll. Place NoAtwNative.dll in the plugin folder."))
            });

            // 7. Raw mouse input helper
            bool inputOk = addonConnected ? _liveStatus.InputHelperAlive : _diskHasInputHelper;
            if (!inputOk)
            {
                items.Add(new HealthItem
                {
                    Severity = 1,
                    Title = "Raw Mouse Input Helper (reflex2warp_input.exe)",
                    Detail = _diskHasInputHelper
                        ? "reflex2warp_input.exe is on disk but not running yet (check Windows Defender exclusions if Free Look feels delayed)."
                        : "reflex2warp_input.exe is missing next to reflex2warp.addon64."
                });
            }

            // 8. RTSS conflict warning
            if (addonConnected && _liveStatus.RtssFallback)
            {
                items.Add(new HealthItem
                {
                    Severity = 1,
                    Title = "Overlay Conflict Detected (RTSS / Afterburner)",
                    Detail = "RivaTuner Statistics Server intercepted DirectComposition. Add NuclearOption.exe to RTSS with Application Detection Level = None."
                });
            }

            return items;
        }

        private void DrawPreflightCard(bool compact)
        {
            var items = EvaluateHealth();
            int errs = 0, warns = 0;
            foreach (var it in items)
            {
                if (it.Severity == 2) errs++;
                else if (it.Severity == 1) warns++;
            }

            GUIStyle boxStyle = errs > 0 ? _bannerErrStyle : (warns > 0 ? _bannerWarnStyle : _bannerOkStyle);
            GUILayout.BeginVertical(boxStyle);

            GUILayout.BeginHorizontal();
            if (errs == 0 && warns == 0)
                GUILayout.Label("<b>✓  Preflight Health Check: All Systems Ready</b>", _boldLabelStyle);
            else if (errs > 0)
                GUILayout.Label($"<b>✕  Preflight Health Check: {errs} Setup Issue(s) Need Attention</b>", _boldLabelStyle);
            else
                GUILayout.Label($"<b>!  Preflight Health Check: {warns} Warning(s)</b>", _boldLabelStyle);

            GUILayout.FlexibleSpace();
            if (compact && errs == 0 && warns == 0)
            {
                if (GUILayout.Button("View Details", _btnStyle, GUILayout.Width(96f), GUILayout.Height(22f)))
                    _activeTab = 1;
            }
            GUILayout.EndHorizontal();

            if (!compact || errs > 0 || warns > 0)
            {
                GUILayout.Space(4f);
                foreach (var it in items)
                {
                    if (compact && it.Severity == 0) continue;
                    string icon = it.Severity == 0 ? "<color=#5EE698>✓</color>" : (it.Severity == 1 ? "<color=#F2B84B>!</color>" : "<color=#F26D6D>✕</color>");
                    GUILayout.BeginHorizontal();
                    GUILayout.Label($"{icon}  <b>{it.Title}:</b> {it.Detail}", _labelStyle);
                    if (!string.IsNullOrEmpty(it.FixLabel) && it.FixAction != null)
                    {
                        GUILayout.Space(8f);
                        if (GUILayout.Button(it.FixLabel, _btnAmberStyle, GUILayout.Width(148f), GUILayout.Height(24f)))
                        {
                            try { it.FixAction(); } catch (Exception ex) { _log?.LogWarning($"ATW UI fix '{it.FixLabel}' failed: {ex.Message}"); }
                        }
                    }
                    GUILayout.EndHorizontal();
                }
            }

            GUILayout.EndVertical();
        }

        // ============================================================================================
        // SAVE & APPLY / DEFAULTS
        // ============================================================================================

        private void StageRecommendedDefaults()
        {
            _draft.AtwEnabled = true;
            _draft.PresentFpsCap = 0; // Display native refresh
            _draft.CleanWarpMode = 1; // Auto
            _draft.Translate6Dof = true;
            _draft.EdgeBlur = 1.0f;
            _draft.MaxHorizonMs = 34.0f;
            _draft.MotionStrength = 1.0f;
            _draft.TargetBaseFps = 0; // Uncapped
            _draft.FpsIndependentLook = true;
            _draft.ViewSensScale = 1.0f;
            _draft.ReduceCanopyGlare = true;
            _draft.ShowStatusHud = true;
            _draft.StatusHudCorner = "TopRight";
            _draft.ShowMenuButton = true;
            _draft.MenuHotkey = "F9";
        }

        private void SaveAndApplyDraft()
        {
            // 1. Apply BepInEx settings & save config
            _cfg.TargetBaseFps.Value = _draft.TargetBaseFps;
            _cfg.FpsIndependentLook.Value = _draft.FpsIndependentLook;
            _cfg.ViewSensScale.Value = _draft.ViewSensScale;
            _cfg.ReduceCanopyGlare.Value = _draft.ReduceCanopyGlare;
            _cfg.ShowStatusHud.Value = _draft.ShowStatusHud;
            _cfg.StatusHudCorner.Value = _draft.StatusHudCorner;
            _cfg.ShowMenuButton.Value = _draft.ShowMenuButton;
            _cfg.MenuHotkey.Value = _draft.MenuHotkey;
            try { _cfg.SaveConfig?.Invoke(); } catch { }

            // 2. Write Reflex2Warp.ini atomically (reflex2warp.addon64 hot-reloads within ~250 ms)
            bool iniOk = WriteIniValues(in _draft);

            // 3. Commit applied snapshot
            _applied = _draft;
            _nextPollTime = 0f;

            ShowToast(iniOk
                ? "Settings saved and applied!"
                : "Plugin settings saved, but Reflex2Warp.ini could not be written (check permissions).");
        }

        // ============================================================================================
        // UNIFIED LOGS FOLDER (ATW_Logs)
        // ============================================================================================

        private string GetUnifiedLogsDir()
        {
            string root = !string.IsNullOrEmpty(_gameRootDir) ? _gameRootDir : Directory.GetCurrentDirectory();
            return Path.Combine(root, "ATW_Logs");
        }

        private void CollectAndOpenLogsFolder()
        {
            try
            {
                string logsDir = GetUnifiedLogsDir();
                Directory.CreateDirectory(logsDir);

                // 1. Write fresh ATW_Diagnostic_Summary.txt
                string summaryPath = Path.Combine(logsDir, "ATW_Diagnostic_Summary.txt");
                File.WriteAllText(summaryPath, BuildDiagnosticReport(), Encoding.UTF8);

                // 2. Gather latest copies of scattered logs/configs into ATW_Logs (FileShare.ReadWrite safe!)
                int copied = 0;
                string root = !string.IsNullOrEmpty(_gameRootDir) ? _gameRootDir : Directory.GetCurrentDirectory();
                string iniDir = !string.IsNullOrEmpty(_resolvedIniPath) ? Path.GetDirectoryName(_resolvedIniPath) : root;

                copied += TryCopyLogSafe(Path.Combine(root, "BepInEx", "LogOutput.log"), Path.Combine(logsDir, "BepInEx_LogOutput.log")) ? 1 : 0;
                copied += TryCopyLogSafe(Path.Combine(root, "BepInEx", "config", "com.nuclearoption.warpbridge.cfg"), Path.Combine(logsDir, "NuclearOptionWarpBridge.cfg")) ? 1 : 0;

                copied += TryCopyLogSafe(Path.Combine(root, "NoAtwNative.log"), Path.Combine(logsDir, "NoAtwNative.log")) ? 1 : 0;

                string reshadeLog = File.Exists(Path.Combine(root, "ReShade.log"))
                    ? Path.Combine(root, "ReShade.log")
                    : (!string.IsNullOrEmpty(iniDir) ? Path.Combine(iniDir, "ReShade.log") : null);
                copied += TryCopyLogSafe(reshadeLog, Path.Combine(logsDir, "ReShade.log")) ? 1 : 0;

                copied += TryCopyLogSafe(_resolvedIniPath, Path.Combine(logsDir, "Reflex2Warp.ini")) ? 1 : 0;

                // Any reflex2warp*.log in game root or addon folder
                foreach (string searchDir in new[] { root, iniDir })
                {
                    if (string.IsNullOrEmpty(searchDir) || !Directory.Exists(searchDir)) continue;
                    foreach (string f in Directory.GetFiles(searchDir, "reflex2warp*.log"))
                    {
                        copied += TryCopyLogSafe(f, Path.Combine(logsDir, Path.GetFileName(f))) ? 1 : 0;
                    }
                }

                // 3. Open the ATW_Logs folder in Windows Explorer
                Process.Start(new ProcessStartInfo
                {
                    FileName = logsDir,
                    UseShellExecute = true
                });

                ShowToast($"Collected {copied + 1} files in ATW_Logs and opened folder!");
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"ATW UI CollectAndOpenLogsFolder failed: {ex.Message}");
                ShowToast("Could not open ATW_Logs folder — check BepInEx LogOutput.log.");
            }
        }

        private static bool TryCopyLogSafe(string srcPath, string dstPath)
        {
            if (string.IsNullOrEmpty(srcPath) || !File.Exists(srcPath)) return false;
            try
            {
                using (var src = new FileStream(srcPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                using (var dst = new FileStream(dstPath, FileMode.Create, FileAccess.Write, FileShare.Read))
                {
                    src.CopyTo(dst);
                }
                return true;
            }
            catch
            {
                return false;
            }
        }

        // ============================================================================================
        // HELPERS: UI WIDGETS, DLSS REFLECTION, INI READ/WRITE, DIAGNOSTICS
        // ============================================================================================

        private void DrawToggleRow(string title, string desc, bool value, Action<bool> onChanged)
        {
            GUILayout.BeginHorizontal();
            GUILayout.BeginVertical();
            GUILayout.Label(title, _boldLabelStyle);
            if (!string.IsNullOrEmpty(desc)) GUILayout.Label(desc, _mutedStyle);
            GUILayout.EndVertical();
            GUILayout.FlexibleSpace();
            if (GUILayout.Button(value ? "ON" : "OFF", value ? _btnGreenStyle : _btnStyle, GUILayout.Width(76f), GUILayout.Height(26f)))
                onChanged(!value);
            GUILayout.EndHorizontal();
        }

        private void DrawMetricBox(string label, string value)
        {
            GUILayout.BeginVertical(_cardStyle);
            GUILayout.Label(label, _mutedStyle);
            GUILayout.Label($"<size=17><b>{value}</b></size>", _labelStyle);
            GUILayout.EndVertical();
        }

        private static string YesNoBadge(bool ok) => ok ? "<color=#5EE698><b>YES</b></color>" : "<color=#F26D6D><b>NO</b></color>";

        private void InspectNuclearDlss(out bool found, out bool active, out bool fgOn, out string quality, out Action disableFgAction)
        {
            found = false;
            active = false;
            fgOn = false;
            quality = "Unknown";
            disableFgAction = null;

            if (!_dlssReflectInit)
            {
                _dlssReflectInit = true;
                try
                {
                    foreach (Assembly asm in AppDomain.CurrentDomain.GetAssemblies())
                    {
                        Type t = asm.GetType("NuclearDLSS", false);
                        if (t == null) continue;
                        const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                        _dlssSelfField = t.GetField("self", Any);
                        _dlssFgField = t.GetField("fg", Any);
                        _dlssMfgField = t.GetField("mfg", Any);
                        _dlssActiveQualityProp = t.GetProperty("ActiveQuality", Any);
                        _dlssHasDlssProp = t.GetProperty("HasDLSS", Any);
                        _dlssDisabledField = t.GetField("disabled", Any);
                        break;
                    }
                }
                catch { }
            }

            if (_dlssSelfField == null) return;
            try
            {
                object self = _dlssSelfField.GetValue(null);
                if (self == null) return;
                found = true;

                bool disabled = _dlssDisabledField != null && (bool)_dlssDisabledField.GetValue(self);
                object qObj = _dlssActiveQualityProp != null ? _dlssActiveQualityProp.GetValue(self, null) : null;
                quality = qObj != null ? qObj.ToString() : "Unknown";
                bool hasDlss = _dlssHasDlssProp == null || (bool)_dlssHasDlssProp.GetValue(self, null);
                active = !disabled && hasDlss && !string.Equals(quality, "Off", StringComparison.OrdinalIgnoreCase);

                ConfigEntry<bool> fgEntry = _dlssFgField?.GetValue(self) as ConfigEntry<bool>;
                ConfigEntry<bool> mfgEntry = _dlssMfgField?.GetValue(self) as ConfigEntry<bool>;
                fgOn = (fgEntry != null && fgEntry.Value) || (mfgEntry != null && mfgEntry.Value);

                if (fgOn && (fgEntry != null || mfgEntry != null))
                {
                    disableFgAction = () =>
                    {
                        if (fgEntry != null) fgEntry.Value = false;
                        if (mfgEntry != null) mfgEntry.Value = false;
                        ShowToast("Disabled DLSS Frame Generation!");
                    };
                }
            }
            catch { }
        }

        private string ResolveGameRoot()
        {
            try
            {
                string dataDir = Application.dataPath;
                if (!string.IsNullOrEmpty(dataDir))
                {
                    DirectoryInfo parent = Directory.GetParent(dataDir);
                    if (parent != null && parent.Exists) return parent.FullName;
                }
            }
            catch { }
            return Directory.GetCurrentDirectory();
        }

        private string FindReflex2WarpIniPath()
        {
            if (!string.IsNullOrEmpty(_liveStatus.IniPath) && File.Exists(_liveStatus.IniPath))
                return _liveStatus.IniPath;
            string root = _gameRootDir;
            string[] candidates =
            {
                Path.Combine(root, "Reflex2Warp.ini"),
                Path.Combine(root, "BepInEx", "plugins", "NuclearOptionWarpBridge", "Reflex2Warp.ini")
            };
            foreach (string c in candidates)
            {
                if (File.Exists(c)) return c;
            }
            return candidates[0];
        }

        private void RefreshDiskChecks()
        {
            try
            {
                string root = _gameRootDir;
                string asmDir = Path.GetDirectoryName(typeof(AtwSettingsUi).Assembly.Location) ?? string.Empty;
                string pluginDir = Path.Combine(root, "BepInEx", "plugins", "NuclearOptionWarpBridge");
                string iniDir = !string.IsNullOrEmpty(_resolvedIniPath) ? Path.GetDirectoryName(_resolvedIniPath) : root;

                _diskHasNativeDll = (!string.IsNullOrEmpty(asmDir) && File.Exists(Path.Combine(asmDir, "NoAtwNative.dll"))) ||
                                    File.Exists(Path.Combine(pluginDir, "NoAtwNative.dll")) ||
                                    File.Exists(Path.Combine(root, "NoAtwNative.dll"));
                _diskHasReshade = File.Exists(Path.Combine(root, "dxgi.dll")) || File.Exists(Path.Combine(root, "d3d12.dll"));
                _diskHasAddon = File.Exists(Path.Combine(root, "reflex2warp.addon64")) ||
                                File.Exists(Path.Combine(pluginDir, "reflex2warp.addon64")) ||
                                (!string.IsNullOrEmpty(iniDir) && File.Exists(Path.Combine(iniDir, "reflex2warp.addon64")));
                _diskHasInputHelper = (!string.IsNullOrEmpty(asmDir) && File.Exists(Path.Combine(asmDir, "reflex2warp_input.exe"))) ||
                                      File.Exists(Path.Combine(root, "reflex2warp_input.exe")) ||
                                      File.Exists(Path.Combine(pluginDir, "reflex2warp_input.exe")) ||
                                      (!string.IsNullOrEmpty(iniDir) && File.Exists(Path.Combine(iniDir, "reflex2warp_input.exe")));
                _diskHasLatewarpDll = File.Exists(Path.Combine(root, "BepInEx", "plugins", "NuclearOptionDLSS", "Runtime", "nvngx_latewarp.dll")) ||
                                      File.Exists(Path.Combine(root, "nvngx_latewarp.dll"));
            }
            catch { }
        }

        private void LoadAppliedFromConfigsAndIni()
        {
            _applied = new EditableSettings
            {
                AtwEnabled = true,
                PresentFpsCap = 0,
                CleanWarpMode = 1,
                Translate6Dof = true,
                EdgeBlur = 1.0f,
                MaxHorizonMs = 34.0f,
                MotionStrength = 1.0f,
                TargetBaseFps = _cfg.TargetBaseFps.Value,
                FpsIndependentLook = _cfg.FpsIndependentLook.Value,
                ViewSensScale = _cfg.ViewSensScale.Value,
                ReduceCanopyGlare = _cfg.ReduceCanopyGlare.Value,
                ShowStatusHud = _cfg.ShowStatusHud.Value,
                StatusHudCorner = _cfg.StatusHudCorner.Value,
                ShowMenuButton = _cfg.ShowMenuButton.Value,
                MenuHotkey = _cfg.MenuHotkey.Value
            };

            try
            {
                _resolvedIniPath = FindReflex2WarpIniPath();
                if (string.IsNullOrEmpty(_resolvedIniPath) || !File.Exists(_resolvedIniPath)) return;
                string[] lines = File.ReadAllLines(_resolvedIniPath);
                foreach (string raw in lines)
                {
                    string line = raw.Trim();
                    if (line.Length == 0 || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
                    int eq = line.IndexOf('=');
                    if (eq <= 0) continue;
                    string k = line.Substring(0, eq).Trim();
                    string v = line.Substring(eq + 1).Trim();
                    if (k.Equals("Enabled", StringComparison.OrdinalIgnoreCase) && int.TryParse(v, out int en)) _applied.AtwEnabled = en != 0;
                    else if (k.Equals("PresentFpsCap", StringComparison.OrdinalIgnoreCase) && int.TryParse(v, out int cap)) _applied.PresentFpsCap = Mathf.Clamp(cap, 0, 500);
                    else if (k.Equals("CleanWarp", StringComparison.OrdinalIgnoreCase) && int.TryParse(v, out int cw)) _applied.CleanWarpMode = Mathf.Clamp(cw, 0, 2);
                    else if (k.Equals("NoBridgeTranslate", StringComparison.OrdinalIgnoreCase) && int.TryParse(v, out int tr)) _applied.Translate6Dof = tr != 0;
                    else if (k.Equals("EdgeBlur", StringComparison.OrdinalIgnoreCase) && float.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out float eb)) _applied.EdgeBlur = Mathf.Clamp(eb, 0f, 2f);
                    else if (k.Equals("NoBridgeMaxHorizonMs", StringComparison.OrdinalIgnoreCase) && float.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out float mh)) _applied.MaxHorizonMs = Mathf.Clamp(mh, 0f, 80f);
                    else if (k.Equals("NoBridgeStrength", StringComparison.OrdinalIgnoreCase) && float.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out float st)) _applied.MotionStrength = Mathf.Clamp(st, 0f, 1.5f);
                }
                _iniLoaded = true;
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"ATW UI LoadAppliedFromConfigsAndIni failed: {ex.Message}");
            }
        }

        private bool WriteIniValues(in EditableSettings s)
        {
            try
            {
                if (string.IsNullOrEmpty(_resolvedIniPath))
                    _resolvedIniPath = FindReflex2WarpIniPath();
                if (string.IsNullOrEmpty(_resolvedIniPath)) return false;

                var updates = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase)
                {
                    ["Enabled"] = s.AtwEnabled ? "1" : "0",
                    ["PresentFpsCap"] = s.PresentFpsCap.ToString(CultureInfo.InvariantCulture),
                    ["LatencyReduction"] = "1",
                    ["CleanWarp"] = s.CleanWarpMode.ToString(CultureInfo.InvariantCulture),
                    ["NoBridgeTranslate"] = s.Translate6Dof ? "1" : "0",
                    ["EdgeBlur"] = s.EdgeBlur.ToString("0.##", CultureInfo.InvariantCulture),
                    ["NoBridgeMaxHorizonMs"] = s.MaxHorizonMs.ToString("0.#", CultureInfo.InvariantCulture),
                    ["NoBridgeStrength"] = s.MotionStrength.ToString("0.##", CultureInfo.InvariantCulture),
                };

                var outLines = new List<string>(64);
                var written = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                bool hasHeader = false;

                if (File.Exists(_resolvedIniPath))
                {
                    foreach (string raw in File.ReadAllLines(_resolvedIniPath))
                    {
                        string trimmed = raw.Trim();
                        if (trimmed.Equals("[Reflex2Warp]", StringComparison.OrdinalIgnoreCase)) hasHeader = true;
                        int eq = trimmed.IndexOf('=');
                        if (eq > 0 && trimmed[0] != ';' && trimmed[0] != '#' && trimmed[0] != '[')
                        {
                            string k = trimmed.Substring(0, eq).Trim();
                            if (updates.TryGetValue(k, out string newVal))
                            {
                                outLines.Add($"{k}={newVal}");
                                written.Add(k);
                                continue;
                            }
                        }
                        outLines.Add(raw);
                    }
                }

                if (!hasHeader) outLines.Insert(0, "[Reflex2Warp]");
                foreach (var kv in updates)
                {
                    if (!written.Contains(kv.Key))
                        outLines.Add($"{kv.Key}={kv.Value}");
                }

                string dir = Path.GetDirectoryName(_resolvedIniPath);
                if (!string.IsNullOrEmpty(dir) && !Directory.Exists(dir)) Directory.CreateDirectory(dir);
                string tmp = _resolvedIniPath + ".ui.tmp";
                File.WriteAllLines(tmp, outLines, new UTF8Encoding(false));
                if (File.Exists(_resolvedIniPath))
                    File.Replace(tmp, _resolvedIniPath, null);
                else
                    File.Move(tmp, _resolvedIniPath);
                return true;
            }
            catch (Exception ex)
            {
                _log?.LogWarning($"ATW UI WriteIniValues failed ({_resolvedIniPath}): {ex.Message}");
                return false;
            }
        }

        private string BuildDiagnosticReport()
        {
            var sb = new StringBuilder(1024);
            sb.AppendLine("=== Nuclear Option ATW v0.10.2 Diagnostic Summary ===");
            sb.AppendLine($"Timestamp: {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
            sb.AppendLine($"GPU: {SystemInfo.graphicsDeviceName} ({SystemInfo.graphicsMemorySize} MB VRAM)");
            sb.AppendLine($"Graphics API: {SystemInfo.graphicsDeviceType}");
            sb.AppendLine($"Display: {Screen.width}x{Screen.height} @ {Screen.currentResolution.refreshRateRatio.value:F0} Hz ({Screen.fullScreenMode})");
            sb.AppendLine($"Active INI: {_resolvedIniPath}");
            sb.AppendLine($"Addon Connected: {_liveStatus.Connected} (fresh={_liveStatus.Fresh}, ageMs={_liveStatus.AgeMs:F0})");
            if (_liveStatus.Connected)
            {
                sb.AppendLine($"State: {_liveStatus.StateText}");
                sb.AppendLine($"Was Warping Before Menu: {_wasWarpingBeforeOpen} (preOpenGame={_preOpenGameFps:F1}, preOpenOut={_preOpenPresentedFps:F1})");
                sb.AppendLine($"Live FPS: Game={_liveStatus.GameFps:F1}, Presented={_liveStatus.PresentedFps:F1}, MonitorHz={_liveStatus.RefreshHz:F1}");
                sb.AppendLine($"GPU Work/Wait: work={_liveStatus.GpuWorkMs:F2}ms, wait={_liveStatus.GpuWaitMs:F2}ms (p90={_liveStatus.GpuWaitP90Ms:F2}ms), late={_liveStatus.LateShare * 100f:F1}%");
                sb.AppendLine($"Flags: Enabled={_liveStatus.Enabled}, Warping={_liveStatus.Warping}, StandaloneHost={_liveStatus.StandaloneHostActive}, CustomWarp={_liveStatus.CustomWarpActive}, RenderHandshake={_liveStatus.RenderHandshakeActive}, Overlay={_liveStatus.OverlayShown}, LatewarpDLL={_liveStatus.LatewarpDllLoaded}, NGX={_liveStatus.NgxHooked}, Input={_liveStatus.InputHelperAlive}, FG={_liveStatus.FgOn}, 4Layer={_liveStatus.FourLayerActive}, RTSSFallback={_liveStatus.RtssFallback}");
            }
            sb.AppendLine($"Applied Settings: AtwEnabled={_applied.AtwEnabled}, PresentFpsCap={_applied.PresentFpsCap}, TargetBaseFps={_applied.TargetBaseFps}, CleanWarp={_applied.CleanWarpMode}, Translate6Dof={_applied.Translate6Dof}, EdgeBlur={_applied.EdgeBlur:F2}, MaxHorizonMs={_applied.MaxHorizonMs:F0}, MotionStrength={_applied.MotionStrength:F2}, FpsIndepLook={_applied.FpsIndependentLook}, ViewSensScale={_applied.ViewSensScale:F2}, ReduceCanopyGlare={_applied.ReduceCanopyGlare}");
            sb.AppendLine("Preflight Checks:");
            foreach (var it in EvaluateHealth())
            {
                string tag = it.Severity == 0 ? "[OK]" : (it.Severity == 1 ? "[WARN]" : "[ERR]");
                sb.AppendLine($"  {tag} {it.Title}: {it.Detail}");
            }
            return sb.ToString();
        }

        private static int ParseHotkeyVk(string name)
        {
            if (string.IsNullOrEmpty(name) || name.Equals("None", StringComparison.OrdinalIgnoreCase)) return 0;
            if (name.Equals("F9", StringComparison.OrdinalIgnoreCase)) return VkF9;
            if (name.Equals("F8", StringComparison.OrdinalIgnoreCase)) return VkF8;
            if (name.Equals("Insert", StringComparison.OrdinalIgnoreCase)) return VkInsert;
            if (name.Equals("End", StringComparison.OrdinalIgnoreCase)) return VkEnd;
            return VkF9;
        }

        // ============================================================================================
        // IMGUI STYLING
        // ============================================================================================

        private static Texture2D MakeTex(Color c)
        {
            var t = new Texture2D(2, 2, TextureFormat.RGBA32, false) { hideFlags = HideFlags.HideAndDontSave };
            var px = new[] { c, c, c, c };
            t.SetPixels(px);
            t.Apply();
            return t;
        }

        private static Texture2D MakeBorderedTex(Color fill, Color border)
        {
            const int s = 16;
            var t = new Texture2D(s, s, TextureFormat.RGBA32, false) { hideFlags = HideFlags.HideAndDontSave };
            var px = new Color[s * s];
            for (int y = 0; y < s; y++)
            {
                for (int x = 0; x < s; x++)
                {
                    bool isBorder = x == 0 || y == 0 || x == s - 1 || y == s - 1;
                    px[y * s + x] = isBorder ? border : fill;
                }
            }
            t.SetPixels(px);
            t.Apply();
            return t;
        }

        private void EnsureStyles()
        {
            if (_stylesInit && _texBgDark != null) return;
            _stylesInit = true;

            _texBgDark = MakeBorderedTex(new Color(0.075f, 0.095f, 0.125f, 0.96f), new Color(0.24f, 0.34f, 0.45f, 0.95f));
            _texCard = MakeBorderedTex(new Color(0.11f, 0.135f, 0.175f, 0.94f), new Color(0.20f, 0.27f, 0.36f, 0.85f));
            _texFooter = MakeBorderedTex(new Color(0.09f, 0.115f, 0.155f, 0.98f), new Color(0.26f, 0.36f, 0.48f, 0.95f));
            _texBtn = MakeBorderedTex(new Color(0.17f, 0.21f, 0.27f, 0.95f), new Color(0.30f, 0.38f, 0.48f, 0.9f));
            _texBtnHover = MakeBorderedTex(new Color(0.23f, 0.29f, 0.37f, 0.98f), new Color(0.45f, 0.62f, 0.82f, 0.95f));
            _texBtnActive = MakeBorderedTex(new Color(0.16f, 0.38f, 0.62f, 0.98f), new Color(0.45f, 0.74f, 0.98f, 1.0f));
            _texBtnGreen = MakeBorderedTex(new Color(0.13f, 0.42f, 0.27f, 0.98f), new Color(0.36f, 0.84f, 0.56f, 1.0f));
            _texBtnAmber = MakeBorderedTex(new Color(0.48f, 0.34f, 0.10f, 0.98f), new Color(0.95f, 0.72f, 0.28f, 1.0f));
            _texBtnRed = MakeBorderedTex(new Color(0.46f, 0.16f, 0.18f, 0.98f), new Color(0.92f, 0.42f, 0.44f, 1.0f));
            _texPill = MakeBorderedTex(new Color(0.08f, 0.10f, 0.14f, 0.84f), new Color(0.32f, 0.48f, 0.64f, 0.90f));
            _texPillHover = MakeBorderedTex(new Color(0.14f, 0.20f, 0.28f, 0.95f), new Color(0.48f, 0.74f, 0.96f, 1.0f));
            _texHudOk = MakeBorderedTex(new Color(0.06f, 0.24f, 0.15f, 0.86f), new Color(0.32f, 0.86f, 0.54f, 0.95f));
            _texHudWarn = MakeBorderedTex(new Color(0.26f, 0.19f, 0.06f, 0.86f), new Color(0.92f, 0.70f, 0.26f, 0.95f));
            _texHudMuted = MakeBorderedTex(new Color(0.08f, 0.10f, 0.14f, 0.78f), new Color(0.34f, 0.42f, 0.52f, 0.82f));
            _texHudErr = MakeBorderedTex(new Color(0.28f, 0.08f, 0.09f, 0.88f), new Color(0.92f, 0.40f, 0.42f, 0.95f));
            _texBannerOk = MakeBorderedTex(new Color(0.09f, 0.22f, 0.16f, 0.94f), new Color(0.30f, 0.74f, 0.48f, 0.90f));
            _texBannerWarn = MakeBorderedTex(new Color(0.26f, 0.20f, 0.09f, 0.94f), new Color(0.90f, 0.68f, 0.26f, 0.92f));
            _texBannerErr = MakeBorderedTex(new Color(0.28f, 0.11f, 0.12f, 0.94f), new Color(0.90f, 0.40f, 0.42f, 0.92f));
            _texSliderBg = MakeTex(new Color(0.18f, 0.23f, 0.30f, 1f));
            _texSliderThumb = MakeBorderedTex(new Color(0.45f, 0.74f, 0.98f, 1f), new Color(0.85f, 0.94f, 1f, 1f));

            _winStyle = new GUIStyle(GUI.skin.window)
            {
                normal = { background = _texBgDark, textColor = Color.white },
                onNormal = { background = _texBgDark, textColor = Color.white },
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(14, 14, 12, 12)
            };
            _cardStyle = new GUIStyle(GUI.skin.box)
            {
                normal = { background = _texCard, textColor = Color.white },
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(12, 12, 10, 10),
                margin = new RectOffset(0, 0, 2, 2)
            };
            _footerStyle = new GUIStyle(GUI.skin.box)
            {
                normal = { background = _texFooter, textColor = Color.white },
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(12, 12, 8, 8),
                margin = new RectOffset(0, 0, 0, 0)
            };
            _titleStyle = new GUIStyle(GUI.skin.label) { fontSize = 18, fontStyle = FontStyle.Bold, richText = true, normal = { textColor = Color.white }, margin = new RectOffset(0, 0, 0, 0) };
            _subtitleStyle = new GUIStyle(GUI.skin.label) { fontSize = 11, richText = true, normal = { textColor = new Color(0.68f, 0.76f, 0.84f) }, margin = new RectOffset(0, 0, 0, 0) };
            _sectionStyle = new GUIStyle(GUI.skin.label) { fontSize = 14, fontStyle = FontStyle.Bold, richText = true, normal = { textColor = new Color(0.62f, 0.84f, 1f) }, margin = new RectOffset(0, 0, 0, 6) };
            _labelStyle = new GUIStyle(GUI.skin.label) { fontSize = 12, wordWrap = true, richText = true, normal = { textColor = new Color(0.92f, 0.95f, 0.98f) } };
            _boldLabelStyle = new GUIStyle(_labelStyle) { fontStyle = FontStyle.Bold };
            _mutedStyle = new GUIStyle(_labelStyle) { fontSize = 11, normal = { textColor = new Color(0.66f, 0.74f, 0.82f) } };

            _btnStyle = MakeBtnStyle(_texBtn, _texBtnHover, Color.white);
            _btnActiveStyle = MakeBtnStyle(_texBtnActive, _texBtnActive, Color.white, FontStyle.Bold);
            _btnGreenStyle = MakeBtnStyle(_texBtnGreen, _texBtnGreen, Color.white, FontStyle.Bold);
            _btnAmberStyle = MakeBtnStyle(_texBtnAmber, _texBtnAmber, Color.white, FontStyle.Bold);
            _btnRedStyle = MakeBtnStyle(_texBtnRed, _texBtnRed, Color.white, FontStyle.Bold);

            _tabStyle = MakeBtnStyle(_texBtn, _texBtnHover, new Color(0.84f, 0.89f, 0.94f));
            _tabStyle.fontSize = 13;
            _tabActiveStyle = MakeBtnStyle(_texBtnActive, _texBtnActive, Color.white, FontStyle.Bold);
            _tabActiveStyle.fontSize = 13;

            _pillStyle = MakeBtnStyle(_texPill, _texPillHover, new Color(0.93f, 0.96f, 1f), FontStyle.Bold);
            _pillStyle.fontSize = 12;

            _hudOkStyle = MakeHudStyle(_texHudOk, new Color(0.82f, 1.0f, 0.88f));
            _hudWarnStyle = MakeHudStyle(_texHudWarn, new Color(1.0f, 0.90f, 0.65f));
            _hudMutedStyle = MakeHudStyle(_texHudMuted, new Color(0.82f, 0.87f, 0.92f));
            _hudErrStyle = MakeHudStyle(_texHudErr, new Color(1.0f, 0.78f, 0.78f));

            _bannerOkStyle = new GUIStyle(_cardStyle) { normal = { background = _texBannerOk, textColor = Color.white }, alignment = TextAnchor.MiddleCenter };
            _bannerWarnStyle = new GUIStyle(_cardStyle) { normal = { background = _texBannerWarn, textColor = Color.white } };
            _bannerErrStyle = new GUIStyle(_cardStyle) { normal = { background = _texBannerErr, textColor = Color.white } };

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
                fixedWidth = 16f,
                fixedHeight = 16f
            };
        }

        private static GUIStyle MakeBtnStyle(Texture2D normalTex, Texture2D hoverTex, Color textColor, FontStyle fs = FontStyle.Normal)
        {
            return new GUIStyle(GUI.skin.button)
            {
                fontSize = 12,
                fontStyle = fs,
                richText = true,
                alignment = TextAnchor.MiddleCenter,
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(8, 8, 4, 4),
                normal = { background = normalTex, textColor = textColor },
                hover = { background = hoverTex, textColor = Color.white },
                active = { background = hoverTex, textColor = Color.white }
            };
        }

        private static GUIStyle MakeHudStyle(Texture2D bg, Color textColor)
        {
            return new GUIStyle(GUI.skin.box)
            {
                fontSize = 11,
                fontStyle = FontStyle.Bold,
                richText = true,
                alignment = TextAnchor.MiddleCenter,
                border = new RectOffset(2, 2, 2, 2),
                padding = new RectOffset(10, 10, 3, 3),
                normal = { background = bg, textColor = textColor }
            };
        }

        public void Dispose()
        {
            _statusReader.Dispose();
            DestroyTex(ref _texBgDark);
            DestroyTex(ref _texCard);
            DestroyTex(ref _texFooter);
            DestroyTex(ref _texBtn);
            DestroyTex(ref _texBtnHover);
            DestroyTex(ref _texBtnActive);
            DestroyTex(ref _texBtnGreen);
            DestroyTex(ref _texBtnAmber);
            DestroyTex(ref _texBtnRed);
            DestroyTex(ref _texPill);
            DestroyTex(ref _texPillHover);
            DestroyTex(ref _texHudOk);
            DestroyTex(ref _texHudWarn);
            DestroyTex(ref _texHudMuted);
            DestroyTex(ref _texHudErr);
            DestroyTex(ref _texBannerOk);
            DestroyTex(ref _texBannerWarn);
            DestroyTex(ref _texBannerErr);
            DestroyTex(ref _texSliderBg);
            DestroyTex(ref _texSliderThumb);
            _stylesInit = false;
        }

        private static void DestroyTex(ref Texture2D tex)
        {
            if (tex != null)
            {
                UnityEngine.Object.Destroy(tex);
                tex = null;
            }
        }
    }
}
