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
    private InputCursor? EnsureWinUiBlankCursor()
    {
        if (_winUiBlankCursor != null) return _winUiBlankCursor;
        try
        {
            _winUiBlankCursor = InputDesktopResourceCursor.CreateFromModule("OsmiumEngine.dll", 101);
        }
        catch
        {
            try
            {
                string dllPath = Path.Combine(AppContext.BaseDirectory, "OsmiumEngine.dll");
                _winUiBlankCursor = InputDesktopResourceCursor.CreateFromModule(dllPath, 101);
            }
            catch
            {
            }
        }

        return _winUiBlankCursor;
    }

    private void EngageCursorCapture()
    {
        if (_isCursorCaptured || _hwnd == IntPtr.Zero || _remoteSessionEnded ||
            VideoInputSurface.XamlRoot == null || IsWindowMinimizedOrHidden()) return;

        try
        {
            if (!GetClientRect(_hwnd, out var cr) || (cr.Right - cr.Left) < 16 || (cr.Bottom - cr.Top) < 16) return;
            if (!GetWindowRect(_hwnd, out var wr) || (wr.Right - wr.Left) < 16 || (wr.Bottom - wr.Top) < 16) return;
            if (VideoInputSurface.ActualWidth < 16 || VideoInputSurface.ActualHeight < 16) return;

            EnsureChildHwndsSubclassed();
            UpdateCachedVideoSurfaceBounds();

            float scale = (float)VideoInputSurface.XamlRoot.RasterizationScale;
            var ptDip = VideoInputSurface.TransformToVisual(null).TransformPoint(new Point(0, 0));
            var topLeft = new NativePoint
            {
                X = (int)Math.Round(ptDip.X * scale),
                Y = (int)Math.Round(ptDip.Y * scale)
            };
            ClientToScreen(_hwnd, ref topLeft);

            int widthPx = Math.Max(16, (int)Math.Round(VideoInputSurface.ActualWidth * scale));
            int heightPx = Math.Max(16, (int)Math.Round(VideoInputSurface.ActualHeight * scale));
            int cx = topLeft.X + widthPx / 2;
            int cy = topLeft.Y + heightPx / 2;
            if (cx < wr.Left || cx >= wr.Right || cy < wr.Top || cy >= wr.Bottom) return;

            InputCursor? blankUi = EnsureWinUiBlankCursor();
            if (blankUi != null)
            {
                RootSessionGrid.CustomCursor = blankUi;
                VideoInputSurface.CustomCursor = blankUi;
            }

            if (_blankCursor == IntPtr.Zero)
            {
                _blankCursor = CreateBlankCursor();
            }

            _hasPrevRawAbs = false;
            lock (_mousePacerLock)
            {
                _isCursorCaptured = true;
                _hasPendingAbsMove = false;
                if (_clientHandle != IntPtr.Zero)
                {
                    // A click before the first relative move must not replay an old absolute position.
                    NativeMethods.Osmium_ClientSendMouseMove(_clientHandle, 0, 0, 0);
                }
            }

            SetBlankClassCursors(true);
            if (_blankCursor != IntPtr.Zero)
            {
                SetCursor(_blankCursor);
            }

            if (!_cursorHidden)
            {
                int guard = 0;
                while (ShowCursor(false) >= 0 && guard++ < 16)
                {
                }

                _cursorHidden = true;
            }

            var clip = new NativeRect { Left = cx, Top = cy, Right = cx + 1, Bottom = cy + 1 };
            SetCursorPos(cx + 1, cy);
            SetCursorPos(cx, cy);
            if (!ClipCursor(ref clip))
            {
                ReleaseCursorCapture(manualPause: false);
                return;
            }

            if (_blankCursor != IntPtr.Zero)
            {
                SetCursor(_blankCursor);
            }

            UpdateMouseModeStatusLabel();
            ShowTopToast(LocalizationService.GetString("Session_ToastCursorCaptured"));
        }
        catch
        {
            ReleaseCursorCapture(manualPause: false);
        }
    }


    private void ReleaseCursorCaptureWin32()
    {
        bool wasCapturedOrHidden = _isCursorCaptured || _cursorHidden;
        _hasPrevRawAbs = false;
        if (_isCursorCaptured)
        {
            ClipCursor(IntPtr.Zero);
            _isCursorCaptured = false;
        }

        lock (_mousePacerLock)
        {
            _pendingRelX = 0.0;
            _pendingRelY = 0.0;
            _hasPendingAbsMove = false;
        }

        SetBlankClassCursors(false);

        if (_cursorHidden)
        {
            int guard = 0;
            while (ShowCursor(true) < 0 && guard++ < 16)
            {
            }

            _cursorHidden = false;
        }

        if (wasCapturedOrHidden)
        {
            IntPtr arrow = LoadCursor(IntPtr.Zero, (IntPtr)IdcArrow);
            if (arrow != IntPtr.Zero)
            {
                SetCursor(arrow);
            }
        }
    }

    private void InvalidateDynamicRemoteCursors()
    {
        if (_remoteInputCursors.Remove(IdcReverseArrow, out var oldCursor))
        {
            if (ReferenceEquals(VideoInputSurface.CustomCursor, oldCursor))
            {
                VideoInputSurface.CustomCursor = null;
            }

            oldCursor.Dispose();
        }

        IntPtr oldH = Interlocked.Exchange(ref _reverseArrowHCursor, IntPtr.Zero);
        if (oldH != IntPtr.Zero)
        {
            Win32CursorHelper.DestroyCursorHandle(oldH);
        }

        if (!_isClosed && !_remoteSessionEnded && _remoteCursorShape == IdcReverseArrow)
        {
            ApplyRemoteCursorShapeToSurface();
        }
    }

    private void ApplyRemoteCursorShapeToSurface()
    {
        if (_isClosed || _isCursorCaptured) return;
        if (ShouldHideLocalVideoCursor)
        {
            VideoInputSurface.CustomCursor = EnsureWinUiBlankCursor();
            return;
        }
        if (_remoteCursorShape == IdcArrow || _remoteCursorShape == 0)
        {
            VideoInputSurface.CustomCursor = null;
            return;
        }

        if (!_remoteInputCursors.TryGetValue(_remoteCursorShape, out var cursor))
        {
            if (_remoteCursorShape == IdcReverseArrow &&
                Win32CursorHelper.TryCreateMirroredSystemArrowCursor(out IntPtr reverseH, out InputCursor? reverseCursor) &&
                reverseCursor != null)
            {
                IntPtr prevH = Interlocked.Exchange(ref _reverseArrowHCursor, reverseH);
                if (prevH != IntPtr.Zero)
                {
                    Win32CursorHelper.DestroyCursorHandle(prevH);
                }

                cursor = reverseCursor;
                _remoteInputCursors[_remoteCursorShape] = cursor;
            }
            else
            {
                var shape = _remoteCursorShape switch
                {
                    32513 => InputSystemCursorShape.IBeam,
                    32514 => InputSystemCursorShape.Wait,
                    32515 => InputSystemCursorShape.Cross,
                    32516 => InputSystemCursorShape.UpArrow,
                    32642 => InputSystemCursorShape.SizeNorthwestSoutheast,
                    32643 => InputSystemCursorShape.SizeNortheastSouthwest,
                    32644 => InputSystemCursorShape.SizeWestEast,
                    32645 => InputSystemCursorShape.SizeNorthSouth,
                    32646 => InputSystemCursorShape.SizeAll,
                    32648 => InputSystemCursorShape.UniversalNo,
                    32649 => InputSystemCursorShape.Hand,
                    32650 => InputSystemCursorShape.AppStarting,
                    32651 => InputSystemCursorShape.Help,
                    IdcPin => InputSystemCursorShape.Pin,
                    IdcPerson => InputSystemCursorShape.Person,
                    _ => InputSystemCursorShape.Arrow
                };
                cursor = InputSystemCursor.Create(shape);
                _remoteInputCursors[_remoteCursorShape] = cursor;
            }
        }

        VideoInputSurface.CustomCursor = cursor;
    }

    private void ReleaseCursorCapture(bool manualPause)
    {
        if (manualPause) _userPausedVirtualCapture = true;

        ReleaseCursorCaptureWin32();
        ApplyRemoteCursorShapeToSurface();
        RootSessionGrid.CustomCursor = null;
        UpdateMouseModeStatusLabel();
    }

    private bool _linkInterrupted;
    private long _linkInterruptedSince;


    private void UpdateLinkInterruptionNotice(int silentMs, int route, bool renderedNewFrame)
    {
        long now = Environment.TickCount64;
        if (!_linkInterrupted)
        {
            if (silentMs < 2000) return;

            _linkInterruptedSince = now - silentMs;
            _linkInterrupted = true;
            SyncKeyboardHookAndCursorCapture();
        }

        if (silentMs < 1000 && renderedNewFrame)
        {
            _linkInterrupted = false;
            SyncKeyboardHookAndCursorCapture();
            ShowTopToast(LocalizationService.GetString("Session_ToastLinkRestored"));
            return;
        }

        long elapsedSeconds = (now - _linkInterruptedSince) / 1000;
        int limitSeconds = route == 4 ? CloudRelayTransport.RecoveryTimeoutSeconds : 20;
        if (elapsedSeconds >= limitSeconds)
        {
            HandleRemoteSessionEnded(LocalizationService.Format("Session_LinkLostReason", limitSeconds));
            return;
        }

        ShowTopToast(LocalizationService.Format("Session_ToastLinkInterruptedFmt", elapsedSeconds));
    }

    private bool _topToastHiding;

    private void ShowTopToast(string text) => ShowTopToast(text, persistent: false);

    private void ShowTopToast(string text, bool persistent)
    {
        _toastHideTimer.Stop();
        TopToastText.Text = text;
        if (TopToastBanner.Visibility == Visibility.Visible && !_topToastHiding)
        {
            if (!persistent) _toastHideTimer.Start();
            return;
        }

        _topToastHiding = false;
        _toastStoryboard?.Stop();
        _toastStoryboard = null;

        if (TopToastBanner.Visibility != Visibility.Visible)
        {
            TopToastTranslate.Y = -72;
            TopToastBanner.Opacity = 0;
            TopToastBanner.Visibility = Visibility.Visible;
        }

        var sb = new Storyboard();
        var slideIn = new DoubleAnimation
        {
            From = TopToastTranslate.Y,
            To = 0,
            Duration = new Duration(TimeSpan.FromMilliseconds(260)),
            EasingFunction = new ExponentialEase { Exponent = 5, EasingMode = EasingMode.EaseOut }
        };
        Storyboard.SetTarget(slideIn, TopToastTranslate);
        Storyboard.SetTargetProperty(slideIn, "Y");

        var fadeIn = new DoubleAnimation
        {
            From = TopToastBanner.Opacity,
            To = 1.0,
            Duration = new Duration(TimeSpan.FromMilliseconds(180)),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }
        };
        Storyboard.SetTarget(fadeIn, TopToastBanner);
        Storyboard.SetTargetProperty(fadeIn, "Opacity");

        sb.Children.Add(slideIn);
        sb.Children.Add(fadeIn);
        _toastStoryboard = sb;
        sb.Completed += (_, _) =>
        {
            if (ReferenceEquals(_toastStoryboard, sb))
            {
                TopToastTranslate.Y = 0;
                TopToastBanner.Opacity = 1.0;
                _toastStoryboard = null;
            }
        };
        sb.Begin();

        if (!persistent) _toastHideTimer.Start();
    }

    private void HideTopToastAnimated()
    {
        if (_isClosed || _topToastHiding || TopToastBanner.Visibility != Visibility.Visible) return;
        _topToastHiding = true;
        _toastStoryboard?.Stop();

        var sb = new Storyboard();
        var slideOut = new DoubleAnimation
        {
            From = TopToastTranslate.Y,
            To = -72,
            Duration = new Duration(TimeSpan.FromMilliseconds(220)),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn }
        };
        Storyboard.SetTarget(slideOut, TopToastTranslate);
        Storyboard.SetTargetProperty(slideOut, "Y");

        var fadeOut = new DoubleAnimation
        {
            From = TopToastBanner.Opacity,
            To = 0.0,
            Duration = new Duration(TimeSpan.FromMilliseconds(180)),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseIn }
        };
        Storyboard.SetTarget(fadeOut, TopToastBanner);
        Storyboard.SetTargetProperty(fadeOut, "Opacity");

        sb.Children.Add(slideOut);
        sb.Children.Add(fadeOut);
        _toastStoryboard = sb;
        sb.Completed += (_, _) =>
        {
            if (!ReferenceEquals(_toastStoryboard, sb)) return;
            _toastStoryboard = null;
            _topToastHiding = false;
            TopToastTranslate.Y = -72;
            TopToastBanner.Opacity = 0;
            TopToastBanner.Visibility = Visibility.Collapsed;
        };
        sb.Begin();
    }

    private void UiTimer_Tick(DispatcherQueueTimer sender, object args)
    {
        if (_isClosed) return;
        bool isOurFgNow = _hwnd != IntPtr.Zero && IsSessionWindowForeground(out _);
        if (_isWindowFocused != isOurFgNow)
        {
            _isWindowFocused = isOurFgNow;
            SyncKeyboardHookAndCursorCapture();
        }
        else if (ShouldCaptureCursorNow != _isCursorCaptured)
        {
            SyncKeyboardHookAndCursorCapture();
        }

        if (_firstVideoFrameSeen && !_sessionMutuallyEstablished && !_remoteSessionEnded &&
            Environment.TickCount64 - _lastConfirmRetryTickMs >= 2000)
        {
            _lastConfirmRetryTickMs = Environment.TickCount64;
            _ = App.Engine.Coordinator.ConfirmClientSessionAsync(_launchArgs.SessionId);
        }

        UpdateOsdDisplay();
    }

    private void UpdateOsdDisplay()
    {
        var s = _latestStats;
        int route = s.TransportRoute > 0 ? s.TransportRoute : _launchArgs.TransportRoute;
        string routeLabel = FormatTransportRouteLabel(route);
        if (route == 4 && _launchArgs.GetVideoRelayInfo?.Invoke() is { Location.Length: > 0 } relay)
        {
            routeLabel = $"{routeLabel} {relay.Location}";
        }
        TitleNetworkPanel.Visibility = _remoteSessionEnded ? Visibility.Collapsed : Visibility.Visible;
        if (!_remoteSessionEnded)
        {
            TitleLatencyText.Text = $"{s.RttMs} ms";
            TitleBitrateText.Text = $"{s.BitrateMbps:F2} Mbps";
            TitlePacketLossText.Text = LocalizationService.Format("Session_TitlePacketLossFmt", s.PacketLossPercent);
            TitleFpsText.Text = $"{s.Fps:F1} FPS";
            TitleRouteText.Text = routeLabel;
        }

        if (OsdOverlayBorder.Visibility != Visibility.Visible) return;

        var elapsed = _sessionClock.Elapsed;
        string elapsedStr = $"{(int)elapsed.TotalHours:00}:{elapsed.Minutes:00}:{elapsed.Seconds:00}";
        int natW = s.NativeWidth > 0 ? s.NativeWidth : _hostStatus.NativeWidth;
        int natH = s.NativeHeight > 0 ? s.NativeHeight : _hostStatus.NativeHeight;
        int vidW = s.VideoWidth > 0 ? s.VideoWidth : natW;
        int vidH = s.VideoHeight > 0 ? s.VideoHeight : natH;

        OsdConnTypeText.Text = LocalizationService.Format("Session_OsdConnTypeFmt", routeLabel);
        OsdLatencyText.Text = LocalizationService.Format("Session_OsdLatencyFmt", s.RttMs);
        OsdNativeResText.Text = LocalizationService.Format("Session_OsdNativeResFmt", natW, natH);
        OsdStreamResText.Text = LocalizationService.Format("Session_OsdStreamResFmt", vidW, vidH);
        OsdFpsText.Text = LocalizationService.Format("Session_OsdFpsFmt", $"{s.Fps:F1}");
        OsdBitrateText.Text = LocalizationService.Format("Session_OsdBitrateFmt", $"{s.BitrateMbps:F2}");
        OsdDurationText.Text = LocalizationService.Format("Session_OsdDurationFmt", elapsedStr);

        var detail = App.Engine.SettingsService.Settings.OsdDetailLevel;
        if (detail == OsdDetailLevel.Compact)
        {
            OsdStreamResText.Visibility = Visibility.Collapsed;
            OsdPacketLossText.Visibility = Visibility.Collapsed;
            OsdDecodeText.Visibility = Visibility.Collapsed;
            OsdCodecText.Visibility = Visibility.Collapsed;
            OsdMouseText.Visibility = Visibility.Collapsed;
            OsdPeerText.Visibility = Visibility.Collapsed;
        }
        else if (detail == OsdDetailLevel.Standard)
        {
            OsdStreamResText.Visibility = Visibility.Visible;
            OsdPacketLossText.Visibility = Visibility.Visible;
            OsdPacketLossText.Text = LocalizationService.Format("Session_OsdPacketLossSimpleFmt",
                $"{s.PacketLossPercent:F2}", s.DroppedFrames);
            OsdDecodeText.Visibility = Visibility.Collapsed;
            OsdCodecText.Visibility = Visibility.Collapsed;
            OsdMouseText.Visibility = Visibility.Collapsed;
            OsdPeerText.Visibility = Visibility.Collapsed;
        }
        else
        {
            OsdStreamResText.Visibility = Visibility.Visible;
            OsdPacketLossText.Visibility = Visibility.Visible;
            OsdPacketLossText.Text = LocalizationService.Format("Session_OsdPacketLossDetailedFmt",
                $"{s.PacketLossPercent:F2}", s.LostPackets, s.ReceivedPackets + s.LostPackets, s.DroppedFrames);
            OsdDecodeText.Visibility = Visibility.Visible;
            OsdDecodeText.Text = LocalizationService.Format("Session_OsdDecodeFmt", $"{s.DecodeLatencyMs:F1}");
            OsdCodecText.Visibility = Visibility.Visible;
            string hdrTag = s.EnableHdr != 0 ? "HDR10" : "SDR";
            string cFmt = s.EnableYuv444 != 0 ? "YUV444" : "YUV420";
            OsdCodecText.Text = LocalizationService.Format("Session_OsdCodecFmt",
                string.IsNullOrEmpty(s.CodecName) ? "--" : s.CodecName,
                string.IsNullOrEmpty(s.DecoderName) ? "--" : s.DecoderName, hdrTag, cFmt);
            OsdMouseText.Visibility = Visibility.Visible;
            string mText = _mouseMode switch
            {
                1 => LocalizationService.GetString("Session_OsdMouseVirtual"),
                2 => LocalizationService.GetString(_hostStatus.SmartFullscreenEngaged
                    ? "Session_OsdMouseSmartSoftware"
                    : "Session_OsdMouseSmartController"),
                _ => LocalizationService.GetString("Session_OsdMouseController")
            };
            OsdMouseText.Text = LocalizationService.Format("Session_OsdMouseFmt", mText);
            OsdPeerText.Visibility = route == 4 ? Visibility.Collapsed : Visibility.Visible;
            if (route != 4)
            {
                OsdPeerText.Text = LocalizationService.Format("Session_OsdPeerFmt", s.PeerEndpoint);
            }
        }

        SyncOsdShadow();
    }

    private static string FormatTransportRouteLabel(int route) => route switch
    {
        1 => LocalizationService.GetString("Session_RouteLan"),
        2 => LocalizationService.GetString("Session_RouteIpv6"),
        3 => LocalizationService.GetString("Session_RouteDirect"),
        4 => LocalizationService.GetString("Session_RouteRelay"),
        _ => LocalizationService.GetString("Session_RouteDirect")
    };

    private string BuildDebugSnapshotText()
    {
        var s = _latestStats;
        var elapsed = _sessionClock.Elapsed;
        string elapsedStr = $"{(int)elapsed.TotalHours:00}:{elapsed.Minutes:00}:{elapsed.Seconds:00}";
        int route = s.TransportRoute > 0 ? s.TransportRoute : _launchArgs.TransportRoute;
        string routeLabel = FormatTransportRouteLabel(route);

        int natW = s.NativeWidth > 0 ? s.NativeWidth : _hostStatus.NativeWidth;
        int natH = s.NativeHeight > 0 ? s.NativeHeight : _hostStatus.NativeHeight;
        string localEp = !string.IsNullOrWhiteSpace(s.LocalEndpoint)
            ? s.LocalEndpoint
            : (s.LocalPort > 0 ? $"0.0.0.0:{s.LocalPort}" : LocalizationService.GetString("Session_LocalAutoPort"));
        var sb = new StringBuilder();
        sb.AppendLine(LocalizationService.Format("Session_DbgLineRouteFmt", routeLabel));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineLocalFmt", localEp));
        if (route == 4)
        {
            AppendRelayDebugLine(sb, "Session_DbgLineVideoRelayFmt", _launchArgs.GetVideoRelayInfo?.Invoke());
        }
        else
        {
            string peerEp = !string.IsNullOrWhiteSpace(s.PeerEndpoint) ? s.PeerEndpoint : _launchArgs.ActiveEndpoint;
            sb.AppendLine(LocalizationService.Format("Session_DbgLinePeerFmt", peerEp));
        }
        AppendRelayDebugLine(sb, "Session_DbgLineAudioRelayFmt", _launchArgs.GetAudioRelayInfo?.Invoke());
        sb.AppendLine(LocalizationService.Format("Session_DbgLineSigHostFmt", _launchArgs.SignalingServerHost,
            _launchArgs.SignalingServerIp));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineSigUriFmt", _launchArgs.SignalingServerUrl));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineNativeFmt", natW, natH));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineStreamFmt", s.VideoWidth, s.VideoHeight));
        sb.AppendLine(LocalizationService.Format("Session_DbgLinePerfFmt", $"{s.Fps:F1}", s.RttMs,
            $"{s.DecodeLatencyMs:F2}"));
        int hostHz = _hostStatus.Displays.FirstOrDefault(d => d.Index == _hostStatus.ActiveDisplayIndex)?.RefreshRate ??
                     0;
        int clientHz = GetSessionMonitorRefreshRate();
        sb.AppendLine(LocalizationService.Format("Session_DbgLineFpsPathFmt",
            _currentFps, _hostStatus.Fps > 0 ? _hostStatus.Fps.ToString() : "—",
            _receivedVideoFps?.ToString("F1") ?? "—",
            hostHz > 0 ? hostHz.ToString() : "—", clientHz > 0 ? clientHz.ToString() : "—",
            LocalizationService.GetString(_enableVsync ? "Common_On" : "Common_Off")));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineBitrateFmt", $"{_requestedBitrateKbps / 1000.0:F1}",
            _hostStatus.BitrateKbps > 0 ? $"{_hostStatus.BitrateKbps / 1000.0:F1}" : "—", $"{s.BitrateMbps:F2}"));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineDurationFmt", elapsedStr));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineLossFmt", $"{s.PacketLossPercent:F2}", s.LostPackets,
            s.ReceivedPackets, s.DroppedFrames));
        sb.AppendLine(LocalizationService.Format("Session_DbgLineCodecFmt", s.CodecName, s.DecoderName,
            s.EnableHdr != 0 ? "HDR10" : "SDR", s.EnableYuv444 != 0 ? "4:4:4" : "4:2:0"));
        sb.AppendLine(LocalizationService.Format("Session_DbgLinePeripheralFmt", _mouseMode, _isCursorCaptured,
            _hostStatus.VirtualSpeakerActive, _hostStatus.VirtualMicActive));
        return sb.ToString().TrimEnd();
    }

    private RectInt32 _refreshRateDisplayBounds;
    private long _refreshRateCacheUntil;
    private int _cachedDisplayRefreshRate;

    private int GetSessionMonitorRefreshRate()
    {
        if (_appWindow == null) return 0;
        var area = DisplayArea.GetFromWindowId(_appWindow.Id, DisplayAreaFallback.Nearest);
        if (area == null) return 0;

        var bounds = area.OuterBounds;
        long now = Environment.TickCount64;
        if (now < _refreshRateCacheUntil && _refreshRateDisplayBounds.Equals(bounds))
            return _cachedDisplayRefreshRate;

        var displays = new OsmiumDisplayInfo[16];
        int count = NativeMethods.Osmium_EnumDisplays(displays, displays.Length);
        int refreshRate = 0;
        for (int i = 0; i < Math.Min(count, displays.Length); i++)
        {
            var d = displays[i];
            if (d.Left == bounds.X && d.Top == bounds.Y && d.Width == bounds.Width && d.Height == bounds.Height)
            {
                refreshRate = d.RefreshRate;
                break;
            }
        }

        _refreshRateDisplayBounds = bounds;
        _cachedDisplayRefreshRate = refreshRate;
        _refreshRateCacheUntil = now + 2000;
        return refreshRate;
    }

    private void ApplyOsdVisibilityAndDetailLayout()
    {
        OsdOverlayBorder.Visibility = App.Engine.SettingsService.Settings.ShowPerformanceOverlay
            ? Visibility.Visible
            : Visibility.Collapsed;
        UpdateOsdDisplay();
    }

    private void DisplayTabSwitch_Click(object sender, RoutedEventArgs e)
    {
        if (sender is Button { Tag: int idx })
        {
            SwitchToHostDisplay(idx);
        }
    }

    private void DisplayMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (sender is RadioMenuFlyoutItem { Tag: int idx })
        {
            SwitchToHostDisplay(idx);
        }
    }

    private void SwitchToHostDisplay(int idx)
    {
        if (_clientHandle == IntPtr.Zero || _isClosed || _remoteSessionEnded) return;
        bool changed = _hostStatus.ActiveDisplayIndex != idx;
        _pendingDisplaySwitchIndex = idx;
        _lastDisplaySwitchTickMs = Environment.TickCount64;
        NativeMethods.Osmium_ClientSwitchDisplay(_clientHandle, idx);
        _hostStatus.ActiveDisplayIndex = idx;
        UpdateTabSelectionStyles();
        if (_displayIndex != idx)
        {
            _displayIndex = idx;
            SaveSessionProfile();
        }

        if (changed)
        {
            var disp = _renderedTabs.FirstOrDefault(t => t.Index == idx);
            string dispLabel = disp != null
                ? (!string.IsNullOrWhiteSpace(disp.DeviceName)
                    ? $"{idx + 1}. {disp.DeviceName.Trim()}"
                    : $"#{idx + 1}")
                : $"#{idx + 1}";
            ShowTopToast(LocalizationService.Format("Session_SwitchedDisplayFmt", dispLabel));
        }

        DispatcherQueue.TryEnqueue(() =>
        {
            if (!_isClosed)
            {
                VideoInputSurface.Focus(FocusState.Programmatic);
            }
        });
    }

    private void ViewScaleMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        if (sender is RadioMenuFlyoutItem { Tag: ScaleOption opt })
        {
            if (opt.Percent == 100)
            {
                _targetScalePercent = 100;
                _targetCustomWidth = 0;
                _targetCustomHeight = 0;
            }
            else
            {
                _targetCustomWidth = opt.TargetW;
                _targetCustomHeight = opt.TargetH;
                _targetScalePercent = opt.Percent > 0 ? opt.Percent : 100;
            }

            App.Engine.SettingsService.Settings.ClientScalePercent = _targetScalePercent;
            SaveSessionProfile();
            SendUpdatedVideoParams();
        }
    }

    private void FpsMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        if (sender is RadioMenuFlyoutItem { Tag: int fps })
        {
            _hasSessionFpsOverride = true;
            _fpsPreference = fps;
            UpdateEffectiveFps();
            SaveSessionProfile();
        }
    }

    private void UpdateEffectiveFps()
    {
        int localHz = _fpsPreference == OsmiumSettings.LocalDisplayFps ? GetSessionMonitorRefreshRate() : 0;
        int hostHz = _hostStatus.Displays?.FirstOrDefault(display =>
            display.Index == _hostStatus.ActiveDisplayIndex)?.RefreshRate ?? 0;
        int next = OsmiumSettings.ResolveStreamFps(_fpsPreference, localHz, hostHz);
        if (next == _currentFps) return;
        _currentFps = next;
        RefreshTargetMouseSamplingHz();
        SendUpdatedVideoParams();
    }

    private void HdrMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        if (!_hostStatus.HostHdrEnabled)
        {
            _enableHdr = false;
            if (HdrMenuItem.IsChecked)
            {
                _isUpdatingUi = true;
                try
                {
                    HdrMenuItem.IsChecked = false;
                }
                finally
                {
                    _isUpdatingUi = false;
                }
            }

            ShowTopToast(LocalizationService.GetString("Session_HdrRequiresHostHint"));
            return;
        }

        _enableHdr = HdrMenuItem.IsChecked;
        SaveSessionProfile();
        SendUpdatedVideoParams();
    }

    private void Yuv444MenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        _enableYuv444 = Yuv444MenuItem.IsChecked;
        SaveSessionProfile();
        SendUpdatedVideoParams();
    }

    private async void SessionBitrateMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isClosed || _remoteSessionEnded || _clientHandle == IntPtr.Zero ||
            RootSessionGrid.XamlRoot == null) return;

        int maxKbps = GetSessionBitrateLimitKbps();
        var autoBitrate = new CheckBox
        {
            Content = LocalizationService.GetString("Set_AutoBitrate"),
            IsChecked = _autoAdjustBitrate
        };
        var bitrateBox = new NumberBox
        {
            Header = "Mbps",
            Minimum = 0.5,
            Maximum = maxKbps / 1000.0,
            Value = Math.Min(_requestedBitrateKbps, maxKbps) / 1000.0,
            IsEnabled = !_autoAdjustBitrate
        };
        autoBitrate.Checked += (_, _) => bitrateBox.IsEnabled = false;
        autoBitrate.Unchecked += (_, _) => bitrateBox.IsEnabled = true;
        var content = new StackPanel { Spacing = 8 };
        content.Children.Add(autoBitrate);
        content.Children.Add(bitrateBox);
        var dialog = new ContentDialog
        {
            XamlRoot = RootSessionGrid.XamlRoot,
            RequestedTheme = RootSessionGrid.ActualTheme,
            Title = LocalizationService.GetString("Set_BitrateTitle"),
            Content = content,
            PrimaryButtonText = LocalizationService.GetString("Dialog_Ok"),
            CloseButtonText = LocalizationService.GetString("Dialog_Cancel"),
            DefaultButton = ContentDialogButton.Primary
        };

        _openFlyoutCount++;
        ReleaseCursorCapture(manualPause: false);
        ReleaseHeldRemoteInput(includeKeys: false);
        SyncKeyboardHookAndCursorCapture();
        try
        {
            if (await dialog.ShowAsync() != ContentDialogResult.Primary || _isClosed || _remoteSessionEnded) return;
            bool automatic = autoBitrate.IsChecked == true;
            if (!automatic)
            {
                if (!double.IsFinite(bitrateBox.Value)) return;
                _preferredBitrateKbps = Math.Clamp((int)Math.Round(bitrateBox.Value * 1000.0), 500, maxKbps);
            }

            _autoAdjustBitrate = automatic;
            SaveSessionProfile();
            SendUpdatedVideoParams();
        }
        catch (Exception ex)
        {
            App.Engine.Logging.Warn($"Could not show session bitrate settings: {ex.Message}");
        }
        finally
        {
            if (_openFlyoutCount > 0) _openFlyoutCount--;
            if (!_isClosed && !_remoteSessionEnded && _openFlyoutCount == 0)
            {
                VideoInputSurface.Focus(FocusState.Programmatic);
                SyncKeyboardHookAndCursorCapture();
            }
        }
    }

    private void VsyncMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi || _clientHandle == IntPtr.Zero) return;
        _enableVsync = VsyncMenuItem.IsChecked;
        SaveSessionProfile();
        NativeMethods.Osmium_ClientSetVsync(_clientHandle, _enableVsync ? 1 : 0);
    }

    private void MouseModeMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle == IntPtr.Zero || sender is not RadioMenuFlyoutItem { Tag: string tagStr } ||
            !int.TryParse(tagStr, out int mode))
        {
            return;
        }

        _mouseMode = Math.Clamp(mode, 0, 2);
        _userPausedVirtualCapture = false;
        UpdateMouseModeStatusLabel();
        UpdateSoftwareCursorVisual();

        App.Engine.SettingsService.Settings.PreferredMouseMode = (RemoteMouseMode)_mouseMode;
        SaveSessionProfile();

        NativeMethods.Osmium_ClientSetMouseMode(_clientHandle, _mouseMode, HideHostCursorFlag);
        DispatcherQueue.TryEnqueue(() =>
        {
            if (!_isClosed)
            {
                VideoInputSurface.Focus(FocusState.Programmatic);
                SyncKeyboardHookAndCursorCapture();
                ApplyRemoteCursorShapeToSurface();
            }
        });
    }

    private void HostCursorMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        App.Engine.SettingsService.Settings.ShowHostCursorWithControllerMouse = HostCursorMenuItem.IsChecked;
        App.Engine.SettingsService.SaveSettings();
        if (_clientHandle != IntPtr.Zero)
        {
            NativeMethods.Osmium_ClientSetMouseMode(_clientHandle, _mouseMode, HideHostCursorFlag);
        }

        ApplyRemoteCursorShapeToSurface();
    }

    private void ReleaseCursorLockItem_Click(object sender, RoutedEventArgs e)
    {
        ReleaseCursorCapture(manualPause: true);
    }

    private void VirtualAudioMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi || _clientHandle == IntPtr.Zero) return;
        _virtualSpeakerEnabled = VirtualSpeakerMenuItem.IsChecked;
        _virtualMicEnabled = VirtualMicMenuItem.IsChecked;
        SaveSessionProfile();
        NativeMethods.Osmium_ClientSetVirtualAudio(
            _clientHandle,
            _virtualSpeakerEnabled ? 1 : 0,
            _virtualMicEnabled ? 1 : 0,
            string.IsNullOrWhiteSpace(_selectedLocalMicId) ? null : _selectedLocalMicId);
    }

    private void LocalMicMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        if (sender is RadioMenuFlyoutItem { Tag: string id })
        {
            _selectedLocalMicId = id;
            App.Engine.SettingsService.Settings.PreferredLocalMicDeviceId = id;
            SaveSessionProfile();

            if (_virtualMicEnabled && _clientHandle != IntPtr.Zero)
            {
                NativeMethods.Osmium_ClientSetVirtualAudio(
                    _clientHandle,
                    _virtualSpeakerEnabled ? 1 : 0,
                    1,
                    id);
            }
        }
    }

    private void SyncPrivacyScreenMenu()
    {
        PrivacyScreenMenuItem.Visibility = _hostStatus.AllowPrivacyScreen ? Visibility.Visible : Visibility.Collapsed;
        PrivacyScreenMenuItem.IsEnabled = !_hostStatus.RequiresSecureDesktopInput || _hostStatus.PrivacyScreenActive;
        PrivacyScreenMenuItem.Text = LocalizationService.GetString(_hostStatus.PrivacyScreenActive
            ? "Session_DisablePrivacyScreen"
            : "Session_EnablePrivacyScreen");
    }

    private void PrivacyScreenMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle == IntPtr.Zero || !_hostStatus.AllowPrivacyScreen || !PrivacyScreenMenuItem.IsEnabled) return;
        _privacyScreenWanted = !_hostStatus.PrivacyScreenActive;
        SaveSessionProfile();
        NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, _privacyScreenWanted ? 6 : 7);
    }

    private void SendCtrlAltDel_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle != IntPtr.Zero)
        {
            NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, 1);
        }
    }

    private void OpenTaskManager_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle != IntPtr.Zero)
        {
            NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, 2);
        }
    }

    private void RemoteInstallDrivers_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle == IntPtr.Zero) return;
        NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, 4);
        ShowTopToast(LocalizationService.GetString("Session_ToastDriverInstallSent"));
    }

    private void RemoteUninstallDrivers_Click(object sender, RoutedEventArgs e)
    {
        if (_clientHandle == IntPtr.Zero) return;
        NativeMethods.Osmium_ClientSendSystemAction(_clientHandle, 5);
        ShowTopToast(LocalizationService.GetString("Session_ToastDriverUninstallSent"));
    }

    private void OsdToggleMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        var s = App.Engine.SettingsService.Settings;
        s.ShowPerformanceOverlay = OsdToggleMenuItem.IsChecked;
        App.Engine.SettingsService.SaveSettings();
        ApplyOsdVisibilityAndDetailLayout();
    }

    private void OsdDetailMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdatingUi) return;
        if (sender is RadioMenuFlyoutItem { Tag: string tagStr } &&
            int.TryParse(tagStr, out int level))
        {
            var detail = (OsdDetailLevel)Math.Clamp(level, 0, 2);
            App.Engine.SettingsService.Settings.OsdDetailLevel = detail;
            App.Engine.SettingsService.SaveSettings();
            ApplyOsdVisibilityAndDetailLayout();
        }
    }

    private static void AppendRelayDebugLine(StringBuilder text, string key, RelayConnectionInfo? relay)
    {
        if (relay == null) return;

        text.AppendLine(LocalizationService.Format(key, relay.Endpoint,
            string.IsNullOrEmpty(relay.NodeLabel) ? "—" : relay.NodeLabel,
            string.IsNullOrEmpty(relay.Location) ? "—" : relay.Location,
            string.IsNullOrEmpty(relay.Isp) ? "—" : relay.Isp));
    }

    private async void ViewDebugInfo_Click(object sender, RoutedEventArgs e)
    {
        if (_isClosed || _isDebugDialogOpen || RootSessionGrid.XamlRoot == null) return;
        _isDebugDialogOpen = true;
        _openFlyoutCount++;
        ReleaseCursorCapture(manualPause: false);
        ReleaseHeldRemoteInput(includeKeys: false);
        SyncKeyboardHookAndCursorCapture();
        try
        {
            var textBlock = new TextBlock
            {
                Text = BuildDebugSnapshotText(),
                FontFamily = new FontFamily("Consolas"),
                FontSize = 12,
                IsTextSelectionEnabled = true,
                TextWrapping = TextWrapping.Wrap
            };
            var scroll = new ScrollViewer
            {
                MaxHeight = 380,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                Content = textBlock
            };
            var dlg = new ContentDialog
            {
                XamlRoot = RootSessionGrid.XamlRoot,
                RequestedTheme = RootSessionGrid.ActualTheme,
                Title = LocalizationService.GetString("Session_DebugInfoTitle"),
                Content = scroll,
                PrimaryButtonText = LocalizationService.GetString("Session_CopyDebugInfo"),
                CloseButtonText = LocalizationService.GetString("Dialog_Ok"),
                DefaultButton = ContentDialogButton.Close
            };

            var result = await dlg.ShowAsync();
            if (result == ContentDialogResult.Primary)
            {
                CopyDebugInfo_Click(sender, e);
            }
        }
        catch
        {
        }
        finally
        {
            _isDebugDialogOpen = false;
            if (_openFlyoutCount > 0) _openFlyoutCount--;
            if (!_isClosed && _openFlyoutCount == 0)
            {
                VideoInputSurface.Focus(FocusState.Programmatic);
                SyncKeyboardHookAndCursorCapture();
            }
        }
    }

    private void CopyDebugInfo_Click(object sender, RoutedEventArgs e)
    {
        var dp = new DataPackage();
        dp.SetText(BuildDebugSnapshotText());
        Clipboard.SetContent(dp);
        ShowTopToast(LocalizationService.GetString("Session_ToastDebugCopied"));
    }

    private void FullscreenBtn_Click(object sender, RoutedEventArgs e)
    {
        SetFullscreenState(!_isFullscreen);
    }

    private void SetFullscreenState(bool fullscreen)
    {
        if (_appWindow == null || _isFullscreen == fullscreen) return;
        FullscreenMenuItem.Text =
            LocalizationService.GetString(fullscreen ? "Session_FullscreenExit" : "Session_FullscreenEnter");

        if (fullscreen)
        {
            CaptureWindowPlacement();
            _isFullscreen = true;
            SetTitleBar(null);
            _appWindow.SetPresenter(AppWindowPresenterKind.FullScreen);
            TopBarRow.Height = new GridLength(0);
            Grid.SetRow(AppTitleBar, 1);
            AppTitleBar.VerticalAlignment = VerticalAlignment.Top;
            AppTitleBar.Padding = new Thickness(12, 0, 12, 0);
            AppTitleBar.Visibility = Visibility.Collapsed;
            FullscreenTopHoverTrigger.Visibility = Visibility.Visible;
        }
        else
        {
            FullscreenTopHoverTrigger.Visibility = Visibility.Collapsed;
            _fullscreenBarHideTimer.Stop();
            _appWindow.SetPresenter(AppWindowPresenterKind.Overlapped);
            if (_lastWindowPlacement is { IsMaximized: false } placement)
                RestoreRememberedWindowSize(placement, recenter: false);
            else if (_appWindow.Presenter is OverlappedPresenter presenter)
                presenter.Maximize();
            _isFullscreen = false;
            TopBarRow.Height = new GridLength(46);
            Grid.SetRow(AppTitleBar, 0);
            AppTitleBar.VerticalAlignment = VerticalAlignment.Stretch;
            AppTitleBar.Visibility = Visibility.Visible;
            SetTitleBar(AppTitleBar);
        }

        ApplyTitleBarChromeTheme();
        UpdateTitleBarCaptionMetrics();
        SyncKeyboardHookAndCursorCapture();
        DispatcherQueue.TryEnqueue(() =>
        {
            UpdateTitleBarCaptionMetrics();
            UpdateTitleBarPassthroughRegions();
            UpdateCachedVideoSurfaceBounds();
        });
    }

    private void FullscreenTopHoverTrigger_PointerEntered(object sender, PointerRoutedEventArgs e)
    {
        if (!_isFullscreen) return;
        _pointerInTopBar = true;
        _fullscreenBarHideTimer.Stop();
        AppTitleBar.Visibility = Visibility.Visible;
        UpdateTitleBarPassthroughRegions();
    }

    private void AppTitleBar_PointerEntered(object sender, PointerRoutedEventArgs e)
    {
        _pointerInTopBar = true;
        _fullscreenBarHideTimer.Stop();
    }

    private void AppTitleBar_PointerExited(object sender, PointerRoutedEventArgs e)
    {
        _pointerInTopBar = false;
        if (_isFullscreen && _openFlyoutCount == 0)
        {
            _fullscreenBarHideTimer.Stop();
            _fullscreenBarHideTimer.Start();
        }
    }

    private void SettingsFlyout_Opened(object? sender, object e)
    {
        _openFlyoutCount++;
        ReleaseCursorCapture(manualPause: false);
        ReleaseHeldRemoteInput(includeKeys: false);
        SyncKeyboardHookAndCursorCapture();
    }

    private void SessionMenuFlyout_Opened(object? sender, object e)
    {
        SettingsFlyout_Opened(sender, e);
        RefreshLocalMicList();
        UpdateDisplayMenuSelection();
        UpdateTransferStatusHintUi();
        SyncRemoteChatMenuItem();
    }

    private void SyncRemoteChatMenuItem()
    {
        if (RemoteChatMenuItem == null) return;
        // Per session: the chat service may currently be bound to another session's peer, so only
        // rely on what this session negotiated (issue #28).
        bool supported = _launchArgs.ChatSupported;
        bool enabledLocally = App.Engine.SettingsService.Settings.EnableRemoteChat;

        if (!supported)
        {
            RemoteChatMenuItem.IsEnabled = false;
            RemoteChatMenuItem.Text = LocalizationService.GetString("Session_MenuChatUnsupported");
        }
        else if (!enabledLocally)
        {
            RemoteChatMenuItem.IsEnabled = false;
            RemoteChatMenuItem.Text = LocalizationService.GetString("Session_MenuChatDisabled");
        }
        else
        {
            RemoteChatMenuItem.IsEnabled = !_remoteSessionEnded;
            RemoteChatMenuItem.Text = LocalizationService.GetString("Session_MenuChat");
        }
    }

    private async void RemoteChatMenuItem_Click(object sender, RoutedEventArgs e)
    {
        if (_isClosed || _remoteSessionEnded) return;
        ReleaseCursorCapture(manualPause: false);
        ReleaseHeldRemoteInput(includeKeys: false);
        if (App.CurrentApp != null)
        {
            await App.CurrentApp.OpenRemoteChatFromControlMenuAsync(ShowTopToast, RootSessionGrid.XamlRoot,
                _launchArgs.SessionId);
        }
    }

    private void SettingsFlyout_Closed(object? sender, object e)
    {
        if (_openFlyoutCount > 0) _openFlyoutCount--;
        if (_openFlyoutCount == 0)
        {
            if (IsSessionWindowForeground(out IntPtr fg) && fg == _hwnd)
            {
                _isWindowFocused = true;
            }
            else if (IsWindowMinimizedOrHidden())
            {
                _isWindowFocused = false;
            }

            if (_isFullscreen && !_pointerInTopBar)
            {
                _fullscreenBarHideTimer.Start();
            }

            if (_isWindowFocused && !IsWindowMinimizedOrHidden())
            {
                VideoInputSurface.Focus(FocusState.Programmatic);
            }

            SyncKeyboardHookAndCursorCapture();
        }
    }

    private void DisconnectBtn_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}
