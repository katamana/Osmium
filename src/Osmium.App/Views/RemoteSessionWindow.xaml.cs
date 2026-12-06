using System.Collections.Concurrent;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using ShapesPath = Microsoft.UI.Xaml.Shapes.Path;
using Osmium.App.Helpers;
using Osmium.App.Services;
using Osmium.Core.Interop;
using Osmium.Core.Models;
using Osmium.Core.Network;
using Windows.ApplicationModel.DataTransfer;
using Windows.Foundation;
using Windows.Graphics;
using Windows.System;
using WinRT;
using WinRT.Interop;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Osmium.App.Views;

public sealed partial class RemoteSessionWindow : Window
{
    private const int GwlWndProc = -4;
    private const int GclpHCursor = -12;
    private const int IdcArrow = 32512;
    private const int IdcPin = 32671;
    private const int IdcPerson = 32672;
    private const int IdcReverseArrow = 32700;
    private const uint GaRoot = 2;
    private const uint GaRootOwner = 3;
    private const uint WmSize = 0x0005;
    private const uint WmActivate = 0x0006;
    private const uint WmShowWindow = 0x0018;
    private const uint WmSettingChange = 0x001A;
    private const uint SpiSetCursors = 0x0057;
    private const uint WmActivateApp = 0x001C;
    private const uint WmDpiChanged = 0x02E0;
    private const uint WmInput = 0x00FF;
    private const uint WmSetCursor = 0x0020;
    private const uint WmDisplayChange = 0x007E;
    private const uint WmMouseActivate = 0x0021;
    private const uint WmNcDestroy = 0x0082;
    private const uint WmNcLButtonDblClk = 0x00A3;
    private const uint WmSysCommand = 0x0112;
    private const uint ScMove = 0xF010;
    private const uint ScMinimize = 0xF020;
    private const uint SizeMinimized = 1;
    private const uint SwpNoMove = 0x0002;
    private const uint SwpNoZOrder = 0x0004;
    private const uint SwpNoActivate = 0x0010;
    private const uint WmMouseMove = 0x0200;
    private const uint WmParentNotify = 0x0210;
    private const uint WmSizing = 0x0214;
    private const uint WmPointerUpdate = 0x0245;
    private const uint WmPointerEnter = 0x0249;
    private const uint WmKeyDown = 0x0100;
    private const uint WmKeyUp = 0x0101;
    private const uint WmSysKeyDown = 0x0104;
    private const uint WmSysKeyUp = 0x0105;
    private const uint RidInput = 0x10000003;
    private const uint RimTypeMouse = 0;
    private const uint RidevInputSink = 0x00000100;
    private const uint RidevRemove = 0x00000001;
    private const ushort MouseMoveAbsolute = 0x0001;
    private const int WhKeyboardLl = 13;
    private const uint MapVkVscToVkEx = 3;

    private sealed class SubclassedWindowEntry
    {
        public required WeakReference<RemoteSessionWindow> Window
        {
            get;
            init;
        }

        public required IntPtr PrevWndProc
        {
            get;
            init;
        }
    }

    private static readonly ConcurrentDictionary<IntPtr, SubclassedWindowEntry> SubclassedWindows = new();

    private delegate IntPtr WndProcDelegate(IntPtr hwnd, uint msg, IntPtr wParam, IntPtr lParam);

    private delegate IntPtr LowLevelKeyboardProc(int nCode, IntPtr wParam, IntPtr lParam);

    private delegate bool EnumWindowsProc(IntPtr hwnd, IntPtr lParam);

    private RemoteSessionLaunchArgs _launchArgs = null!;
    private readonly Stopwatch _sessionClock = new();
    private int _clientConfirmSent;
    private bool _sessionMutuallyEstablished;
    private long _lastConfirmRetryTickMs;
    private readonly DispatcherQueueTimer _uiTimer;
    private readonly DispatcherQueueTimer _gamepadTimer;
    private readonly DispatcherQueueTimer _toastHideTimer;
    private readonly DispatcherQueueTimer _fullscreenBarHideTimer;

    private IntPtr _hwnd;
    private AppWindow? _appWindow;
    private IntPtr _clientHandle = IntPtr.Zero;
    private volatile bool _isClosed;
    private volatile bool _remoteSessionEnded;
    private volatile bool _isWindowFocused = true;
    private bool _isFullscreen;
    private bool _isUpdatingUi;
    private volatile int _openFlyoutCount;
    private volatile bool _pointerInTopBar;

    private OsmiumClientStartedDelegate? _startedDel;
    private OsmiumClientStatsDelegate? _statsDel;
    private OsmiumClientEndedDelegate? _endedDel;
    private OsmiumClientStatusJsonDelegate? _statusJsonDel;
    private OsmiumClientCursorShapeDelegate? _cursorShapeDel;
    private OsmiumLogDelegate? _logDel;

    private readonly object _subclassLock = new();
    private readonly List<IntPtr> _ownedSubclassedHwnds = [];
    private readonly Dictionary<IntPtr, IntPtr> _savedClassCursors = new();
    private WndProcDelegate? _wndProcDel;
    private EnumWindowsProc? _enumChildDel;
    private IntPtr _wndProcPtr = IntPtr.Zero;
    private static readonly object RawMouseRegistrationLock = new();
    private static IntPtr _rawMouseTarget;
    private IntPtr _blankCursor = IntPtr.Zero;
    private IntPtr _reverseArrowHCursor = IntPtr.Zero;
    private InputCursor? _winUiBlankCursor;
    private int _remoteCursorShape = IdcArrow;
    private readonly Dictionary<int, InputCursor> _remoteInputCursors = new();

    private volatile bool _isCursorCaptured;
    private bool _cursorHidden;
    private bool _userPausedVirtualCapture;
    private bool _hasPrevRawAbs;
    private int _prevRawAbsX;
    private int _prevRawAbsY;

    private readonly object _mousePacerLock = new();
    private readonly ManualResetEventSlim _mousePacerWake = new(false);
    private volatile bool _mousePacerStop;
    private Thread? _mousePacerThread;
    private bool _timerPeriodActive;
    private double _pendingRelX;
    private double _pendingRelY;
    private bool _hasPendingAbsMove;
    private long _lastMouseSendTicks;
    private float _lastSentNormX = -1f;
    private float _lastSentNormY = -1f;
    private volatile int _surfLeftPx;
    private volatile int _surfTopPx;
    private volatile int _surfWidthPx;
    private volatile int _surfHeightPx;
    private volatile int _cachedStreamWidth;
    private volatile int _cachedStreamHeight;

    private volatile int _targetMouseSamplingHz = 80;

    private sealed class DisplayTabVisual
    {
        public int DisplayIndex
        {
            get;
            init;
        }

        public Grid RootGrid
        {
            get;
            init;
        } = null!;

        public ShapesPath FillPath
        {
            get;
            init;
        } = null!;

        public ShapesPath StrokePath
        {
            get;
            init;
        } = null!;

        public Button SwitchButton
        {
            get;
            init;
        } = null!;

        public FontIcon Icon
        {
            get;
            init;
        } = null!;

        public TextBlock TitleBlock
        {
            get;
            init;
        } = null!;

        public bool IsHovered
        {
            get;
            set;
        }
    }

    private OsmiumClientStats _latestStats;
    private long _lastStatsSampleTime;
    private double? _receivedVideoFps;
    private HostSessionStatusDto _hostStatus = new();
    private List<HostStatusDisplayDto> _renderedTabs = [];
    private readonly List<DisplayTabVisual> _tabVisuals = [];
    private int _pendingDisplaySwitchIndex = -1;
    private long _lastDisplaySwitchTickMs;
    private bool _isDebugDialogOpen;
    private List<OsmiumAudioDeviceInfo> _localMicDevices = [];
    private bool _firstVideoFrameSeen;
    private bool _pipelineInitFailed;
    private int _lastScaleNativeW = 1920;
    private int _lastScaleNativeH = 1080;
    private bool _hasAdaptedToStreamAspect;
    private bool _hasRememberedWindowSize;
    private bool _sessionPlacementApplied;
    private RemoteSessionWindowSize? _lastWindowPlacement;
    private int _lastAutoSizedHostW;
    private int _lastAutoSizedHostH;
    private int _lastSwapChainPxW;
    private int _lastSwapChainPxH;
    private float _lastSwapChainScale;
    private Storyboard? _toastStoryboard;

    private int _targetScalePercent;
    private int _targetCustomWidth;
    private int _targetCustomHeight;
    private int _currentFps;
    private int _fpsPreference;
    private bool _hasSessionFpsOverride;
    private int _maxBitrateKbps;
    private int _requestedBitrateKbps;
    private int _videoParamsRoute;
    private bool _autoAdjustBitrate;
    private bool _enableHdr;
    private bool _hasReceivedHostHdrStatus;
    private bool _hostHdrAvailable;
    private bool _enableYuv444;
    private bool _enableVsync;
    private int _mouseMode;
    private bool _virtualSpeakerEnabled;
    private bool _virtualMicEnabled;
    private string _selectedLocalMicId = string.Empty;
    private RemoteSessionProfile? _savedProfile;
    private int _preferredBitrateKbps;
    private int _displayIndex = -1;
    private bool _privacyScreenWanted;
    private bool _sessionRestoreDone;

    private RemoteSessionWindow()
    {
        InitializeComponent();

        _uiTimer = DispatcherQueue.CreateTimer();
        _uiTimer.Interval = TimeSpan.FromMilliseconds(250);
        _uiTimer.Tick += UiTimer_Tick;

        _gamepadTimer = DispatcherQueue.CreateTimer();
        _gamepadTimer.Interval = TimeSpan.FromMilliseconds(16);
        _gamepadTimer.Tick += (_, _) =>
        {
            if (!_isClosed && !_remoteSessionEnded && _clientHandle != IntPtr.Zero)
            {
                NativeMethods.Osmium_ClientPollInput(_clientHandle,
                    (_isWindowFocused && !IsTextInputFocused()) ? 1 : 0);
            }
        };

        _toastHideTimer = DispatcherQueue.CreateTimer();
        _toastHideTimer.Interval = TimeSpan.FromSeconds(3.2);
        _toastHideTimer.Tick += (_, _) =>
        {
            _toastHideTimer.Stop();
            HideTopToastAnimated();
        };

        _fullscreenBarHideTimer = DispatcherQueue.CreateTimer();
        _fullscreenBarHideTimer.Interval = TimeSpan.FromMilliseconds(650);
        _fullscreenBarHideTimer.Tick += (_, _) =>
        {
            _fullscreenBarHideTimer.Stop();
            if (_isFullscreen && !_isImmersiveFullscreen && !_pointerInTopBar && _openFlyoutCount == 0)
            {
                CollapseFullscreenBar();
            }
        };

        Closed += RemoteSessionWindow_Closed;
    }

    public RemoteSessionWindow(RemoteSessionLaunchArgs launchArgs) : this()
    {
        AttachSession(launchArgs);
    }

    internal void AttachSession(RemoteSessionLaunchArgs launchArgs)
    {
        if (_isClosed || HasAttachedSession) throw new InvalidOperationException(nameof(AttachSession));

        _launchArgs = launchArgs;
        _videoParamsRoute = launchArgs.TransportRoute;
        bool reusingConnectionWindow = !ReferenceEquals(Content, RootSessionGrid);
        if (reusingConnectionWindow)
            Content = RootSessionGrid;
        ClearConnectionProgress();
        InitializeNetworkOsd();
        WeakNetworkText.Text = LocalizationService.GetString("Session_WeakNetworkNotice");

        var s = App.Engine.SettingsService.Settings;
        _displayMode = InitialDisplayMode();
        InitializeOutputVolume();
        _savedProfile = App.Engine.SettingsService.GetSessionProfile(launchArgs.TargetDeviceId);
        if (_savedProfile is { } keyboardProfile)
        {
            _keyboardMapping = Enum.IsDefined(keyboardProfile.KeyboardMapping)
                ? keyboardProfile.KeyboardMapping : RemoteKeyboardMapping.Physical;
            _preferVirtualKeyboard = keyboardProfile.PreferVirtualKeyboard;
        }
        _hasSessionFpsOverride = _savedProfile is { Fps: not 0 };
        _fpsPreference = _savedProfile is { Fps: not 0 } ? _savedProfile.Fps : s.Fps;
        _currentFps = Math.Clamp(launchArgs.InitialConfig.Fps > 0 ? launchArgs.InitialConfig.Fps : 60,
            OsmiumSettings.MinStreamFps, OsmiumSettings.MaxStreamFps);
        RefreshTargetMouseSamplingHz();
        _maxBitrateKbps = s.UnlockBitrate ? 500000 : 150000;
        _requestedBitrateKbps = Math.Clamp(
            launchArgs.InitialConfig.BitrateKbps > 0 ? launchArgs.InitialConfig.BitrateKbps : 20000,
            500, GetSessionBitrateLimitKbps());
        _preferredBitrateKbps = _savedProfile?.BitrateKbps > 0 ? _savedProfile.BitrateKbps : s.BitrateKbps;
        _autoAdjustBitrate = _savedProfile?.AutoAdjustBitrate ?? s.AutoAdjustBitrate;
        _displayIndex = _savedProfile?.DisplayIndex ?? -1;
        _privacyScreenWanted = _savedProfile?.PrivacyScreen == true;
        _enableHdr = launchArgs.InitialConfig.EnableHdr != 0;
        _enableYuv444 = launchArgs.InitialConfig.EnableYuv444 != 0;
        _enableVsync = launchArgs.InitialConfig.EnableVsync != 0;
        _mouseMode = launchArgs.InitialConfig.MouseMode;
        _virtualSpeakerEnabled = launchArgs.InitialConfig.EnableVirtualSpeaker != 0;
        _virtualMicEnabled = launchArgs.InitialConfig.EnableVirtualMic != 0;
        _selectedLocalMicId = launchArgs.InitialConfig.LocalMicDeviceId ?? string.Empty;
        _targetScalePercent = Math.Clamp(_savedProfile?.ScalePercent ?? s.ClientScalePercent, 25, 100);
        _targetCustomWidth = launchArgs.InitialConfig.TargetWidth;
        _targetCustomHeight = launchArgs.InitialConfig.TargetHeight;

        InitializeOsdShadowLayer();
        InitializeChromeAndTheme();
        if (!reusingConnectionWindow) ApplyInitialSessionPlacement();
        InitializeUiDefaults();

        Activated += RemoteSessionWindow_Activated;
        SizeChanged += RemoteSessionWindow_SizeChanged;
        VideoStageGrid.SizeChanged += (_, e) =>
        {
            if (e.NewSize.Width > 0 && e.NewSize.Height > 0)
            {
                VideoStageGrid.Clip = new RectangleGeometry
                {
                    Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height)
                };
            }
        };
        VideoSwapChainPanel.SizeChanged += VideoSwapChainPanel_SizeChanged;
        VideoSwapChainPanel.CompositionScaleChanged += VideoSwapChainPanel_CompositionScaleChanged;
        VideoInputSurface.SizeChanged += (_, _) => UpdateCachedVideoSurfaceBounds();
        DisplayTabsPanel.SizeChanged += (_, _) => UpdateTitleBarPassthroughRegions();
        BrowserTabsArea.SizeChanged += (_, _) => UpdateTitleBarPassthroughRegions();
        TitleBarCenter.SizeChanged += (_, args) => BrowserTabsArea.MaxWidth = args.NewSize.Width * 0.62;
        TitleNetworkPanel.SizeChanged += (_, args) =>
            TitleNetworkClip.Rect = new Rect(0, 0, args.NewSize.Width, args.NewSize.Height);
        RootSessionGrid.Loaded += RootSessionGrid_Loaded;
        RootSessionGrid.GotFocus += (_, _) => SyncSessionKeyboardCapture();
        RootSessionGrid.LostFocus += (_, _) => DispatcherQueue.TryEnqueue(SyncSessionKeyboardCapture);
        RootSessionGrid.PreviewKeyDown += RootSessionGrid_PreviewKeyDown;
        RootSessionGrid.PreviewKeyUp += RootSessionGrid_PreviewKeyUp;
        RootSessionGrid.ActualThemeChanged += (_, _) =>
        {
            ImmersiveWindowHelper.ApplyImmersiveFrame(this, RootSessionGrid.ActualTheme == ElementTheme.Dark);
            ApplyTitleBarChromeTheme();
        };
        App.Engine.Coordinator.ClientSessionEstablished += OnCoordinatorClientSessionEstablished;
        App.Engine.Coordinator.ClientSessionEnded += OnCoordinatorClientSessionEnded;
        if (!_launchArgs.IsLan) App.Engine.Signaling.RelayBitrateChanged += OnRelayBitrateChanged;
        LocalizationService.LanguageChanged += OnLanguageChanged;
        if (RootSessionGrid.IsLoaded) DispatcherQueue.TryEnqueue(StartSessionUi);
    }

    private void OnLanguageChanged()
    {
        if (_isClosed) return;
        DispatcherQueue.TryEnqueue(ApplyLocalization);
    }

    private void InitializeChromeAndTheme()
    {
        try
        {
            SystemBackdrop ??= new MicaBackdrop();
        }
        catch
        {
            RootSessionGrid.Background = (Brush)Application.Current.Resources["ApplicationPageBackgroundThemeBrush"];
        }

        ImmersiveWindowHelper.SetCustomTitleBar(this, AppTitleBar);
        ImmersiveWindowHelper.EnsureTopInsetFixAttached(this);

        _hwnd = WindowNative.GetWindowHandle(this);
        var winId = Win32Interop.GetWindowIdFromWindow(_hwnd);
        _appWindow = AppWindow.GetFromWindowId(winId);
        _appWindow.Changed += (_, a) =>
        {
            if (_isClosed) return;

            bool minimized = IsWindowMinimizedOrHidden() ||
                             (_appWindow.Presenter is OverlappedPresenter op &&
                              op.State == OverlappedPresenterState.Minimized);
            if (minimized)
            {
                _isWindowFocused = false;
                ReleaseCursorCapture(manualPause: false);
                StopSessionKeyboardCapture();
            }

            bool placementChanged = a.DidSizeChange || a.DidPresenterChange;
            if (placementChanged)
                CaptureWindowPlacement();

            if (placementChanged || a.DidVisibilityChange)
            {
                DispatcherQueue.TryEnqueue(() =>
                {
                    if (_isClosed) return;
                    UpdateTitleBarCaptionMetrics();
                    UpdateTitleBarPassthroughRegions();
                    UpdateCachedVideoSurfaceBounds();
                    SyncKeyboardHookAndCursorCapture();
                });
            }

            if (a.DidPositionChange && _fpsPreference == OsmiumSettings.LocalDisplayFps)
                UpdateEffectiveFps();
        };

        string hostTitle = string.IsNullOrWhiteSpace(_launchArgs.HostName)
            ? DeviceIdentity.FormatDeviceId(_launchArgs.TargetDeviceId)
            : _launchArgs.HostName;
        Title = LocalizationService.Format("Session_WindowTitleFmt", hostTitle);
        string chipTitle = !string.IsNullOrWhiteSpace(_launchArgs.TargetDeviceName)
            ? _launchArgs.TargetDeviceName
            : hostTitle;
        RemoteHostTitleText.Text = string.IsNullOrWhiteSpace(chipTitle)
            ? LocalizationService.GetString("Session_DefaultHostTitle")
            : chipTitle;

        SetSessionWindowIcon(_appWindow);

        var pref = App.Engine.SettingsService.Settings.UiTheme;
        RootSessionGrid.RequestedTheme = pref switch
        {
            AppThemePreference.Light => ElementTheme.Light,
            AppThemePreference.Dark => ElementTheme.Dark,
            _ => ElementTheme.Default
        };
        bool isDark = pref == AppThemePreference.Dark ||
                      (pref == AppThemePreference.System &&
                       Application.Current.RequestedTheme == ApplicationTheme.Dark);
        ImmersiveWindowHelper.ApplyImmersiveFrame(this, isDark);
        ApplyTitleBarChromeTheme();

        PopupCornerHelper.Install(this, RootSessionGrid);
        PopupCornerHelper.AttachMenuFlyout(SessionMenuFlyout, SessionMenuButton);
    }

    private void ApplyInitialSessionPlacement()
    {
        if (_sessionPlacementApplied || _isClosed || _hiddenByBossKey || _appWindow == null) return;
        _sessionPlacementApplied = true;

        if (_appWindow.Presenter is OverlappedPresenter presenter)
        {
            presenter.PreferredMinimumWidth = 360;
            presenter.PreferredMinimumHeight = 320;
        }

        var remembered = App.Engine.SettingsService.GetSessionWindowSize(_launchArgs.TargetDeviceId);
        _hasRememberedWindowSize = RestoreRememberedWindowSize(remembered);
        if (!_hasRememberedWindowSize)
        {
            int width = _cachedStreamWidth > 0 ? _cachedStreamWidth : _launchArgs.InitialConfig.TargetWidth;
            int height = _cachedStreamHeight > 0 ? _cachedStreamHeight : _launchArgs.InitialConfig.TargetHeight;
            TryAdaptWindowSizeToHostAspect(width > 0 ? width : 1280, height > 0 ? height : 720,
                recenter: true, markAdapted: _firstVideoFrameSeen);
        }
        CaptureWindowPlacement();

        if (remembered?.IsMaximized != false && _appWindow.Presenter is OverlappedPresenter windowPresenter)
        {
            windowPresenter.Maximize();
            CaptureWindowPlacement();
        }

        if (App.Engine.SettingsService.Settings.WindowMode == StreamWindowMode.Fullscreen)
        {
            SetFullscreenState(true);
        }
    }

    private void InitializeUiDefaults()
    {
        _isUpdatingUi = true;
        try
        {
            HdrMenuItem.IsEnabled = false;
            HdrMenuItem.IsChecked = false;
            Yuv444MenuItem.IsChecked = _enableYuv444;
            VsyncMenuItem.IsChecked = _enableVsync;

            VirtualSpeakerMenuItem.IsChecked = _virtualSpeakerEnabled;
            VirtualMicMenuItem.IsChecked = _virtualMicEnabled;

            MouseModeControllerMenuItem.IsChecked = _mouseMode == 0;
            MouseModeVirtualMenuItem.IsChecked = _mouseMode == 1;
            MouseModeSmartMenuItem.IsChecked = _mouseMode == 2;
            HostCursorMenuItem.IsChecked = App.Engine.SettingsService.Settings.ShowHostCursorWithControllerMouse;

            PopulateFpsMenu();
            RebuildScaleOptions(1920, 1080);

            var s = App.Engine.SettingsService.Settings;
            OsdToggleMenuItem.IsChecked = s.ShowPerformanceOverlay;
            int osdIdx = Math.Clamp((int)s.OsdDetailLevel, 0, 2);
            OsdDetailCompactMenuItem.IsChecked = osdIdx == 0;
            OsdDetailStandardMenuItem.IsChecked = osdIdx == 1;
            OsdDetailDetailedMenuItem.IsChecked = osdIdx == 2;
            ApplyOsdVisibilityAndDetailLayout();
            InitializeClipboardAndTransferDefaults();

            ApplyLocalization();
        }
        finally
        {
            _isUpdatingUi = false;
        }
    }

    private void ApplyLocalization()
    {
        if (_isClosed) return;

        bool prev = _isUpdatingUi;
        _isUpdatingUi = true;
        try
        {
            if (string.IsNullOrWhiteSpace(_launchArgs.HostName) &&
                string.IsNullOrWhiteSpace(_launchArgs.TargetDeviceId))
            {
                RemoteHostTitleText.Text = LocalizationService.GetString("Session_DefaultHostTitle");
            }

            if (_pipelineInitFailed)
            {
                WaitingVideoText.Text = LocalizationService.GetString("Session_PipelineInitFailed");
            }
            else if (!_firstVideoFrameSeen)
            {
                WaitingVideoText.Text = LocalizationService.GetString("Session_WaitingVideo");
            }

            SessionMenuBtnText.Text = LocalizationService.GetString("Session_ControlCenter");
            ToolTipService.SetToolTip(SessionMenuButton, LocalizationService.GetString("Session_MenuTooltip"));

            MenuSubDisplay.Text = LocalizationService.GetString("Session_MenuDisplay");
            ApplyDisplayModeLocalization();
            ApplyHostDisplaySettingsLocalization();
            SyncSessionVirtualDisplayMenu();
            FullscreenBarCornerMenu.Text = LocalizationService.GetString("Session_FullscreenBarCorner");
            FullscreenBarLeftItem.Text = LocalizationService.GetString("Session_FullscreenBarLeft");
            FullscreenBarRightItem.Text = LocalizationService.GetString("Session_FullscreenBarRight");
            string showBar = LocalizationService.GetString("Session_FullscreenBarShow");
            string hideBar = LocalizationService.GetString("Session_FullscreenBarHide");
            ToolTipService.SetToolTip(FullscreenBarRevealButton, showBar);
            ToolTipService.SetToolTip(FullscreenBarCollapseButton, hideBar);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(FullscreenBarRevealButton, showBar);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(FullscreenBarCollapseButton, hideBar);
            ApplyOutputVolumeLocalization();
            MenuSubQuality.Text = LocalizationService.GetString("Session_MenuQuality");
            MenuSubResolution.Text = LocalizationService.GetString("Session_MenuResolution");
            MenuSubFps.Text = LocalizationService.GetString("Session_MenuFps");
            SessionBitrateMenuItem.Text = LocalizationService.GetString("Set_BitrateTitle") + "…";
            HostNativeResMenuItem.Text = _hostStatus.NativeWidth > 0 && _hostStatus.NativeHeight > 0
                ? LocalizationService.Format("Session_NativeResFmt", _hostStatus.NativeWidth, _hostStatus.NativeHeight)
                : LocalizationService.GetString("Session_NativeResUnknown");

            HdrMenuItem.Text = _hostStatus.HostHdrEnabled
                ? LocalizationService.GetString("Session_HdrHeader")
                : $"{LocalizationService.GetString("Session_HdrHeader")} ({LocalizationService.GetString("Session_HdrUnavailableShort")})";
            Yuv444MenuItem.Text = LocalizationService.GetString("Session_Yuv444Header");
            VsyncMenuItem.Text = LocalizationService.GetString("Session_VsyncHeader");

            MenuSubMouse.Text = LocalizationService.GetString("Session_MenuMouse");
            MouseModeControllerMenuItem.Text = LocalizationService.GetString("Session_UseControllerMouse");
        ApplyKeyboardMenuText();
            MouseModeVirtualMenuItem.Text = LocalizationService.GetString("Session_UseVirtualMouse");
            MouseModeSmartMenuItem.Text = LocalizationService.GetString("Session_SmartMode");
            HostCursorMenuItem.Text = LocalizationService.GetString("Session_HostCursorWithControllerMouse");
            ReleaseCursorLockMenuItem.Text = LocalizationService.GetString("Session_ReleaseCursorLock");

            MenuSubAudio.Text = LocalizationService.GetString("Session_MenuAudio");
            VirtualSpeakerMenuItem.Text = LocalizationService.GetString("Session_VirtualSpeaker");
            VirtualMicMenuItem.Text = LocalizationService.GetString("Session_VirtualMic");
            MenuSubLocalMic.Text = LocalizationService.GetString("Session_LocalMicHeader");

            MenuSubClipboardTransfer.Text = LocalizationService.GetString("Session_ClipboardTransferTitle");
            SharedClipboardMenuItem.Text = LocalizationService.GetString("Session_SharedClipboardHeader");
            FileTransferMenuItem.Text = LocalizationService.GetString("Session_FileTransferHeader");
            UpdateTransferStatusHintUi();

            MenuSubTools.Text = LocalizationService.GetString("Session_MenuTools");
            SyncPrivacyScreenMenu();
            HostLockedPill.Text = LocalizationService.GetString("Session_ScreenLocked");
            TaskManagerMenuItem.Text = LocalizationService.GetString("Session_TaskManagerBtn");
            MenuSubDrivers.Text = LocalizationService.GetString("Session_DriversTitle");
            UpdateHostDriverStatusUi();

            MenuSubMore.Text = LocalizationService.GetString("Session_MenuMore");
            UseRelayMenuItem.Text = LocalizationService.GetString("Session_UseRelay");
            AutomaticRelayFallbackMenuItem.Text = LocalizationService.GetString("Session_AutomaticRelayFallback");
            OsdToggleMenuItem.Text = LocalizationService.GetString("Session_OsdToggleHeader");
            MenuSubOsdDetail.Text = LocalizationService.GetString("Session_OsdDetailHeader");
            OsdDetailCompactMenuItem.Text = LocalizationService.GetString("Session_OsdCompact");
            OsdDetailStandardMenuItem.Text = LocalizationService.GetString("Session_OsdStandard");
            OsdDetailDetailedMenuItem.Text = LocalizationService.GetString("Session_OsdDetailed");
            ViewDebugInfoMenuItem.Text = LocalizationService.GetString("Session_ViewDebugInfo");
            CopyDebugInfoMenuItem.Text = LocalizationService.GetString("Session_CopyDebugInfo");

            FullscreenMenuItem.Text =
                LocalizationService.GetString(_isFullscreen ? "Session_FullscreenExit" : "Session_FullscreenEnter");
            DisconnectMenuItem.Text = LocalizationService.GetString("Session_DisconnectBtn");

            PopulateFpsMenu();
            RebuildScaleOptions(_lastScaleNativeW, _lastScaleNativeH);
            RefreshLocalMicList();
            _renderedTabs.Clear();
            RebuildDisplayTabsIfChanged();
            UpdateOsdDisplay();
        }
        finally
        {
            _isUpdatingUi = prev;
        }
    }

    private void UpdateMouseModeStatusLabel()
    {
        if (MouseModeControllerMenuItem == null) return;
        MouseModeControllerMenuItem.IsChecked = _mouseMode == 0;
        MouseModeVirtualMenuItem.IsChecked = _mouseMode == 1;
        MouseModeSmartMenuItem.IsChecked = _mouseMode == 2;
    }

    private void RootSessionGrid_Loaded(object sender, RoutedEventArgs e) => StartSessionUi();

    private void StartSessionUi()
    {
        if (_isClosed || _remoteSessionEnded || _sessionUiStarted) return;
        _sessionUiStarted = true;
        _isWindowFocused = IsSessionWindowForeground(out _);
        AttachInputWndProc();
        UpdateCachedVideoSurfaceBounds();
        StartEmbeddedNativeSession();
        StartMousePacer();
        ApplyTitleBarChromeTheme();
        UpdateTitleBarPassthroughRegions();
        if (_lastAutoSizedHostW > 0 && _lastAutoSizedHostH > 0)
        {
            DispatcherQueue.TryEnqueue(() =>
                VerifyAndTrimVideoViewportAspect(_lastAutoSizedHostW, _lastAutoSizedHostH,
                    recenter: !_hasAdaptedToStreamAspect));
        }

        _uiTimer.Start();
        _gamepadTimer.Start();
        SyncKeyboardHookAndCursorCapture();
    }

    private void CompleteFirstVideoFrame(int width, int height)
    {
        if (_isClosed || _remoteSessionEnded || _firstVideoFrameSeen) return;
        _firstVideoFrameSeen = true;
        NotifyClientReadyForMutualConfirm();

        if (width > 0 && height > 0)
        {
            _cachedStreamWidth = width;
            _cachedStreamHeight = height;
        }
        if (!_sessionPlacementApplied)
            ApplyInitialSessionPlacement();
        else if (width > 0 && height > 0)
            TryAdaptWindowSizeToHostAspect(width, height, recenter: !_hasAdaptedToStreamAspect, markAdapted: true);

        WaitingProgressRing.IsActive = false;
        WaitingProgressRing.Visibility = Visibility.Collapsed;
        WaitingVideoOverlay.Visibility = Visibility.Collapsed;
    }

    private void StartEmbeddedNativeSession()
    {
        if (_clientHandle != IntPtr.Zero || _isClosed || _remoteSessionEnded) return;

        float scaleX = VideoSwapChainPanel.CompositionScaleX > 0.1f
            ? VideoSwapChainPanel.CompositionScaleX
            : (float)(RootSessionGrid.XamlRoot?.RasterizationScale ?? 1.0);
        double dipW = Math.Max(320.0, VideoSwapChainPanel.ActualWidth);
        double dipH = Math.Max(200.0, VideoSwapChainPanel.ActualHeight);
        int initW = Math.Max(64, (int)Math.Ceiling(dipW * scaleX));
        int initH = Math.Max(64, (int)Math.Ceiling(dipH * scaleX));
        float exactScale = (float)(initW / dipW);

        IntPtr panelUnk = ((IWinRTObject)VideoSwapChainPanel).NativeObject.ThisPtr;

        _startedDel = (w, h, codec, dec) =>
        {
            if (_isClosed || _remoteSessionEnded) return;
            App.Engine.Logging.Info($"Embedded stream active: {w}x{h} {codec} via {dec}");
            DispatcherQueue.TryEnqueue(() => CompleteFirstVideoFrame(w, h));
        };

        _statsDel = (in OsmiumClientStats stats) =>
        {
            if (_isClosed || _remoteSessionEnded) return;
            OsmiumClientStats copy = stats;
            long sampleTime = Stopwatch.GetTimestamp();
            long sampleTick = Environment.TickCount64;
            DispatcherQueue.TryEnqueue(() =>
            {
                if (_isClosed || _remoteSessionEnded) return;
                if (_lastStatsSampleTime != 0 && sampleTime > _lastStatsSampleTime)
                {
                    uint received = unchecked(copy.ReceivedFrames - _latestStats.ReceivedFrames);
                    _receivedVideoFps =
                        received / Stopwatch.GetElapsedTime(_lastStatsSampleTime, sampleTime).TotalSeconds;
                }

                _lastStatsSampleTime = sampleTime;
                int previousRoute = _latestStats.TransportRoute;
                _latestStats = copy;
                UpdateRelayMenuItems();
                if (copy.TransportRoute > 0) Volatile.Write(ref _uploadRoute, copy.TransportRoute);
                int route = copy.TransportRoute > 0 ? copy.TransportRoute : _launchArgs.TransportRoute;
                UpdateLinkInterruptionNotice(copy.LinkSilentMs, route);
                if (_remoteSessionEnded) return;
                ObserveNetworkQuality(in copy, sampleTick, previousRoute > 0 && previousRoute != route);
                RefreshVideoParamsForRoute(previousRoute == route && copy.RttMs > 0 && copy.LinkSilentMs < 1000);
                if (copy.VideoWidth > 0 && copy.VideoHeight > 0)
                {
                    _cachedStreamWidth = copy.VideoWidth;
                    _cachedStreamHeight = copy.VideoHeight;
                    TryAdaptWindowSizeToHostAspect(copy.VideoWidth, copy.VideoHeight,
                        recenter: !_hasAdaptedToStreamAspect, markAdapted: true);
                }

                RefreshTargetMouseSamplingHz();
                if (!_firstVideoFrameSeen && copy.RenderedFrames > 0)
                    CompleteFirstVideoFrame(copy.VideoWidth, copy.VideoHeight);

                SampleNetworkOsd(in copy, sampleTick);
                UpdateOsdDisplay();
            });
        };

        _endedDel = (code, msg) =>
        {
            if (_isClosed) return;
            App.Engine.Logging.Info($"Embedded stream ended ({code}): {msg}");
            DispatcherQueue.TryEnqueue(() => HandleRemoteSessionEnded(msg));
        };

        _statusJsonDel = json =>
        {
            if (_isClosed || _remoteSessionEnded || string.IsNullOrWhiteSpace(json)) return;
            DispatcherQueue.TryEnqueue(() =>
            {
                if (_isClosed || _remoteSessionEnded) return;
                ApplyHostStatusJson(json);
            });
        };

        _logDel = msg => App.Engine.Logging.RawNative(msg);
        if (_launchArgs.IsLan)
        {
            MenuSubClipboardTransfer.Visibility = Visibility.Collapsed;
            MenuSubDrivers.Visibility = Visibility.Collapsed;
        }
        if (!_launchArgs.IsLan || _launchArgs.Encrypted)
            SetupAuxTransferChannel();

        var cfg = _launchArgs.InitialConfig;
        cfg.ShowPerformanceOverlay = 0;

        var callbacks = new OsmiumClientCallbacks
        {
            OnStarted = Marshal.GetFunctionPointerForDelegate(_startedDel),
            OnStatsUpdated = Marshal.GetFunctionPointerForDelegate(_statsDel),
            OnEnded = Marshal.GetFunctionPointerForDelegate(_endedDel),
            OnLog = Marshal.GetFunctionPointerForDelegate(_logDel),
            OnStatusJson = Marshal.GetFunctionPointerForDelegate(_statusJsonDel),
            OnAuxData = _auxDataDel != null ? Marshal.GetFunctionPointerForDelegate(_auxDataDel) : IntPtr.Zero
        };

        if (NativeMethods.Osmium_StartClientEmbedded(
                _launchArgs.Transport,
                panelUnk,
                initW,
                initH,
                exactScale,
                in cfg,
                in callbacks,
                out IntPtr handle) == 0 || handle == IntPtr.Zero)
        {
            DisposeAuxTransferChannel();
            _pipelineInitFailed = true;
            WaitingProgressRing.IsActive = false;
            WaitingProgressRing.Visibility = Visibility.Collapsed;
            WaitingVideoText.Text = LocalizationService.GetString("Session_PipelineInitFailed");
            DispatcherQueue.TryEnqueue(() => HandleRemoteSessionEnded(WaitingVideoText.Text));
            return;
        }

        _clientHandle = handle;
        if (UseHostCursorWithControllerMouse)
        {
            NativeMethods.Osmium_ClientSetMouseMode(handle, _mouseMode, HideHostCursorFlag);
        }

        PushDisplayModeToNative(syncRotation: true);
        ApplyOutputVolume();
        _cursorShapeDel = shapeId =>
        {
            if (_isClosed || _remoteSessionEnded) return;
            DispatcherQueue.TryEnqueue(() =>
            {
                if (_isClosed || _remoteSessionEnded) return;
                _remoteCursorShape = shapeId;
                ApplyRemoteCursorShapeToSurface();
            });
        };
        NativeMethods.Osmium_ClientSetCursorShapeCallback(handle, _cursorShapeDel);
        _cursorImageDel = QueueRemoteCursorImage;
        NativeMethods.Osmium_ClientSetCursorImageCallback(handle, _cursorImageDel);
        _launchArgs.OnClientHandleReady?.Invoke(handle);
        if (_fpsPreference == OsmiumSettings.LocalDisplayFps)
            UpdateEffectiveFps();
        if (!_launchArgs.IsLan) StartAuxTransferAfterSessionReady();
        DispatcherQueue.TryEnqueue(UpdateVideoSwapChainSize);
        SyncKeyboardHookAndCursorCapture();

        if (_virtualSpeakerEnabled || _virtualMicEnabled)
        {
            NativeMethods.Osmium_ClientSetVirtualAudio(
                _clientHandle,
                _virtualSpeakerEnabled ? 1 : 0,
                _virtualMicEnabled ? 1 : 0,
                string.IsNullOrWhiteSpace(_selectedLocalMicId) ? null : _selectedLocalMicId);
        }
    }

    private void ApplyHostStatusJson(string json)
    {
        try
        {
            var dto = JsonSerializer.Deserialize<HostSessionStatusDto>(json);
            if (dto == null) return;
            if (dto.SystemDisplay is { } systemDisplay)
            {
                UpdateHostDisplaySettings(systemDisplay);
                return;
            }

            bool nativeSizeChanged = dto.NativeWidth != _hostStatus.NativeWidth ||
                                     dto.NativeHeight != _hostStatus.NativeHeight;
            bool lastActionChanged = !string.IsNullOrEmpty(dto.LastAction) &&
                                     ((dto.LastActionSeq > 0 && dto.LastActionSeq != _hostStatus.LastActionSeq) ||
                                      dto.LastAction != _hostStatus.LastAction);

            ObserveSessionVirtualDisplayStatus(dto);
            if (_pendingDisplaySwitchIndex >= 0)
            {
                if (dto.ActiveDisplayIndex == _pendingDisplaySwitchIndex ||
                    Environment.TickCount64 - _lastDisplaySwitchTickMs > 1200)
                {
                    _pendingDisplaySwitchIndex = -1;
                }
                else
                {
                    dto.ActiveDisplayIndex = _pendingDisplaySwitchIndex;
                }
            }

            var previousVirtual = GetViewedSessionVirtualDisplay(_hostStatus);
            var currentVirtual = GetViewedSessionVirtualDisplay(dto);
            bool virtualModeChanged = previousVirtual?.Width != currentVirtual?.Width ||
                                      previousVirtual?.Height != currentVirtual?.Height ||
                                      previousVirtual?.RefreshRate != currentVirtual?.RefreshRate;
            _hostStatus = dto;
            UpdateDesktopPair(displaysChanged: true);
            SyncSessionVirtualDisplayMenu();
            UpdateKeyboardStatus();
            UpdateSmartMouseStatus(dto);
            SyncHostDisplaySettingsMenu();
            if (_fpsPreference is OsmiumSettings.FollowHostFps or OsmiumSettings.LocalDisplayFps)
                UpdateEffectiveFps();
            RefreshVideoParamsForRoute();
            if (dto.StreamWidth > 0 && dto.StreamHeight > 0 && _cachedStreamWidth <= 0)
            {
                _cachedStreamWidth = dto.StreamWidth;
                _cachedStreamHeight = dto.StreamHeight;
            }

            RefreshTargetMouseSamplingHz();
            RebuildDisplayTabsIfChanged();

            if (nativeSizeChanged && dto.NativeWidth > 0 && dto.NativeHeight > 0)
            {
                if (_targetScalePercent > 0 && _targetScalePercent < 100)
                {
                    (_targetCustomWidth, _targetCustomHeight) =
                        ScaledVideoSize(dto.NativeWidth, dto.NativeHeight, _targetScalePercent / 100.0);
                }
                SendUpdatedVideoParams();

                RebuildScaleOptions(dto.NativeWidth, dto.NativeHeight);
                if (dto.StreamWidth > 0 && dto.StreamHeight > 0)
                {
                    TryAdaptWindowSizeToHostAspect(dto.StreamWidth, dto.StreamHeight,
                        recenter: !_hasAdaptedToStreamAspect, markAdapted: true);
                }
            }
            else if (virtualModeChanged)
            {
                SendUpdatedVideoParams();
            }

            HostLockedPillBorder.Visibility = dto.RequiresSecureDesktopInput
                ? Visibility.Visible
                : Visibility.Collapsed;
            HostLockedPill.Text = LocalizationService.GetString(
                dto.ScreenLocked ? "Session_ScreenLocked" : "Session_SecureDesktop");
            RestoreSavedSessionState();
            SyncPrivacyScreenMenu();
            if (dto.DesktopPair?.Active != true) SyncHdrAvailabilityFromHostStatus(dto.HostHdrEnabled);
            UpdateHostDriverStatusUi();

            SyncKeyboardHookAndCursorCapture();

            if (lastActionChanged)
            {
                if (dto.LastAction is "AUDIO_UPDATED" or "AUDIO_DRIVER_UNAVAILABLE" or
                    "VIRTUAL_SPEAKER_ROUTE_FAILED" or "VIRTUAL_AUDIO_ATTACH_FAILED")
                {
                    _virtualSpeakerEnabled = dto.VirtualSpeakerActive;
                    _virtualMicEnabled = dto.VirtualMicActive;
                    _isUpdatingUi = true;
                    try
                    {
                        VirtualSpeakerMenuItem.IsChecked = _virtualSpeakerEnabled;
                        VirtualMicMenuItem.IsChecked = _virtualMicEnabled;
                    }
                    finally
                    {
                        _isUpdatingUi = false;
                    }
                }

                string? noticeKey = dto.LastAction switch
                {
                    "SAS_SENT" => "Session_NoticeSasSent",
                    "SAS_NEEDS_ADMIN" => "Session_NoticeSasNeedsAdmin",
                    "TASKMGR_OPENED" => "Session_NoticeTaskMgrOpened",
                    "PRIVACY_SCREEN_UNAVAILABLE" => "Session_PrivacyScreenUnavailable",
                    "AUDIO_DRIVER_UNAVAILABLE" => "Session_NoticeAudioDriverUnavailable",
                    "VIRTUAL_AUDIO_ATTACH_FAILED" => "Session_NoticeVirtualAudioAttachFailed",
                    "VIRTUAL_SPEAKER_ROUTE_FAILED" => "Session_NoticeVirtualSpeakerFailed",
                    "DRIVER_INSTALLED" => "Session_NoticeDriverInstalled",
                    "DRIVER_INSTALL_FAILED" => "Session_NoticeDriverInstallFailed",
                    "DRIVER_UNINSTALLED" => "Session_NoticeDriverUninstalled",
                    "DRIVER_UNINSTALL_FAILED" => "Session_NoticeDriverUninstallFailed",
                    "DRIVER_MGMT_DISABLED" => "Session_NoticeDriverMgmtDisabled",
                    "DRIVER_MGMT_DENIED" => "Session_NoticeDriverMgmtDenied",
                    "DISPLAY_SETTING_UPDATED" => "Session_HostDisplayUpdated",
                    "DISPLAY_SETTING_FAILED" => "Session_HostDisplayFailed",
                    _ => null
                };
                if (!string.IsNullOrEmpty(noticeKey)) ShowTopToast(LocalizationService.GetString(noticeKey));
            }
        }
        catch (Exception ex)
        {
            App.Engine.Logging.Warn($"Parse HostStatusJson failed: {ex.Message}");
        }
    }

    private void RestoreSavedSessionState()
    {
        if (_sessionRestoreDone || !_firstVideoFrameSeen || _clientHandle == IntPtr.Zero) return;
        _sessionRestoreDone = true;

        // Launch-time auto bitrate assumed 1080p for a native-size stream; correct it once the host size is known.
        bool nativeTarget = _targetCustomWidth <= 0 || _targetCustomHeight <= 0;
        if (_autoAdjustBitrate && nativeTarget && _hostStatus.NativeWidth > 0 && _hostStatus.NativeHeight > 0 &&
            (_hostStatus.NativeWidth != 1920 || _hostStatus.NativeHeight != 1080))
        {
            SendUpdatedVideoParams();
        }

        if (_displayIndex >= 0 && _displayIndex != _hostStatus.ActiveDisplayIndex && !IsViewingSessionVirtualDisplay &&
            _hostStatus.Displays.Any(d => d.Index == _displayIndex))
        {
            SwitchToHostDisplay(_displayIndex);
        }

        if (_privacyScreenWanted && _hostStatus.AllowPrivacyScreen && !_hostStatus.PrivacyScreenActive &&
            !_hostStatus.RequiresSecureDesktopInput)
        {
            NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, 6);
        }
    }

    private void SaveSessionProfile()
    {
        if (string.IsNullOrWhiteSpace(_launchArgs.TargetDeviceId)) return;
        App.Engine.SettingsService.SaveSessionProfile(_launchArgs.TargetDeviceId, new RemoteSessionProfile
        {
            TargetWidth = _targetCustomWidth,
            TargetHeight = _targetCustomHeight,
            ScalePercent = _targetScalePercent,
            Fps = _hasSessionFpsOverride ? _fpsPreference : 0,
            AutoAdjustBitrate = _autoAdjustBitrate,
            BitrateKbps = _preferredBitrateKbps,
            EnableHdr = _enableHdr,
            EnableYuv444 = _enableYuv444,
            EnableVsync = _enableVsync,
            MouseMode = (RemoteMouseMode)_mouseMode,
            KeyboardMapping = _keyboardMapping,
            PreferVirtualKeyboard = _preferVirtualKeyboard,
            VirtualSpeaker = _virtualSpeakerEnabled,
            VirtualMic = _virtualMicEnabled,
            LocalMicDeviceId = _selectedLocalMicId,
            SharedClipboard = _sharedClipboardEnabled,
            FileTransfer = _fileTransferEnabled,
            DisplayIndex = _displayIndex,
            PrivacyScreen = _privacyScreenWanted
        });
    }

    private void SyncHdrAvailabilityFromHostStatus(bool hostHdrEnabled)
    {
        bool firstSync = !_hasReceivedHostHdrStatus;
        bool wasAvailable = _hostHdrAvailable;
        _hasReceivedHostHdrStatus = true;
        _hostHdrAvailable = hostHdrEnabled;

        if (!hostHdrEnabled)
        {
            HdrMenuItem.IsEnabled = false;
            HdrMenuItem.Text =
                $"{LocalizationService.GetString("Session_HdrHeader")} ({LocalizationService.GetString("Session_HdrUnavailableShort")})";

            bool needNotifyReset = _enableHdr || HdrMenuItem.IsChecked;
            _enableHdr = false;
            _isUpdatingUi = true;
            try
            {
                HdrMenuItem.IsChecked = false;
            }
            finally
            {
                _isUpdatingUi = false;
            }

            if (needNotifyReset)
            {
                SendUpdatedVideoParams();
                if (!firstSync && wasAvailable)
                {
                    ShowTopToast(LocalizationService.GetString("Session_HdrRequiresHostHint"));
                }
            }

            return;
        }

        HdrMenuItem.IsEnabled = true;
        HdrMenuItem.Text = LocalizationService.GetString("Session_HdrHeader");

        if (firstSync)
        {
            _isUpdatingUi = true;
            try
            {
                HdrMenuItem.IsChecked = _enableHdr;
            }
            finally
            {
                _isUpdatingUi = false;
            }
        }
    }

    private void UpdateHostDriverStatusUi()
    {
        var dto = _hostStatus;
        if (dto.Displays.Count == 0 && !dto.HasUsbIpDriver && string.IsNullOrEmpty(dto.LastAction))
        {
            HostDriverStatusMenuItem.Text = LocalizationService.GetString("Session_DriverChecking");
        }
        else
        {
            string usbText =
                LocalizationService.GetString(
                    dto.HasUsbIpDriver ? "Session_DriverUsbReady" : "Session_DriverUsbMissing");
            string policyNote = LocalizationService.GetString(dto.AllowRemoteDriverMgmt
                ? "Session_DriverPolicyEnabled"
                : "Session_DriverPolicyDisabled");
            HostDriverStatusMenuItem.Text = $"{usbText} - {policyNote}";
        }

        RemoteInstallDriversMenuItem.IsEnabled = dto.AllowRemoteDriverMgmt;
        RemoteInstallDriversMenuItem.Text = LocalizationService.GetString(dto.HasUsbIpDriver
            ? "Session_RemoteReinstallDriver"
            : "Session_RemoteInstallDriver");
        RemoteUninstallDriversMenuItem.IsEnabled = dto.AllowRemoteDriverMgmt && dto.HasUsbIpDriver;
        RemoteUninstallDriversMenuItem.Text = LocalizationService.GetString("Session_RemoteUninstallDriver");
    }
}
