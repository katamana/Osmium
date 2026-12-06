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
    private bool TryComputeNormalizedVideoCoords(Point localDip, out float nx, out float ny)
    {
        if (_desktopPairRequested)
            return TryMapDesktopPairPoint(localDip.X, localDip.Y, VideoInputSurface.ActualWidth,
                VideoInputSurface.ActualHeight, out nx, out ny);
        (nx, ny) = MapToVideo(localDip.X, localDip.Y, CurrentVideoViewportDip());
        return !DesktopPairTransitionBlocksPointer;
    }

    private void VideoInputSurface_PointerEntered(object sender, PointerRoutedEventArgs e)
    {
        UpdateCachedVideoSurfaceBounds();
        if (_clientHandle == IntPtr.Zero || _isCursorCaptured || _isClosed || _remoteSessionEnded ||
            _openFlyoutCount > 0) return;
        var pt = e.GetCurrentPoint(VideoInputSurface);
        if (TryComputeNormalizedVideoCoords(pt.Position, out float nx, out float ny))
            SendAbsoluteMouseImmediate(nx, ny);
        if (CurrentSmartMouseStatus is { Mode: SmartMouseMode.Relative }) SyncKeyboardHookAndCursorCapture();
    }

    private void VideoInputSurface_PointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (_hwnd != IntPtr.Zero && GetForegroundWindow() != _hwnd)
        {
            SetForegroundWindow(_hwnd);
        }

        _isWindowFocused = true;
        VideoInputSurface.Focus(FocusState.Programmatic);
        UpdateCachedVideoSurfaceBounds();
        if (_clientHandle == IntPtr.Zero || _remoteSessionEnded) return;

        if (_userPausedVirtualCapture && IsVirtualMouseEngagedNow && !_hostStatus.RequiresSecureDesktopInput)
        {
            _userPausedVirtualCapture = false;
            SyncKeyboardHookAndCursorCapture();
            e.Handled = true;
            return;
        }

        SyncKeyboardHookAndCursorCapture(allowSmartMouseEntry: false);

        if (_isCursorCaptured)
        {
            e.Handled = true;
            return;
        }

        var pt = e.GetCurrentPoint(VideoInputSurface);
        // Ctrl + drag scrolls the 1:1 picture instead of clicking the host (#9).
        if (!_desktopPairRequested && IsControlDown() && TryBeginViewPan(pt.Position))
        {
            VideoInputSurface.CapturePointer(e.Pointer);
            e.Handled = true;
            return;
        }
        if (!TryComputeNormalizedVideoCoords(pt.Position, out float nx, out float ny))
        {
            e.Handled = true;
            return;
        }
        SendAbsoluteMouseImmediate(nx, ny, force: true);

        byte btn = PressedButtonOf(pt.Properties.PointerUpdateKind);
        if (btn != 0)
        {
            NativeMethods.Osmium_ClientSendMouseButton(_clientHandle, btn, 1);
            VideoInputSurface.CapturePointer(e.Pointer);
        }

        e.Handled = true;
    }

    private void VideoInputSurface_PointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_isPanningView)
        {
            EndViewPan();
            try
            {
                VideoInputSurface.ReleasePointerCapture(e.Pointer);
            }
            catch
            {
            }

            e.Handled = true;
            return;
        }

        if (_clientHandle == IntPtr.Zero || _remoteSessionEnded) return;

        if (_isCursorCaptured)
        {
            e.Handled = true;
            return;
        }

        var pt = e.GetCurrentPoint(VideoInputSurface);
        if (TryComputeNormalizedVideoCoords(pt.Position, out float nx, out float ny))
            SendAbsoluteMouseImmediate(nx, ny, force: true);

        byte btn = ReleasedButtonOf(pt.Properties.PointerUpdateKind);
        if (btn != 0)
        {
            NativeMethods.Osmium_ClientSendMouseButton(_clientHandle, btn, 0);
            try
            {
                VideoInputSurface.ReleasePointerCapture(e.Pointer);
            }
            catch
            {
            }
        }

        e.Handled = true;
    }

    private static byte PressedButtonOf(PointerUpdateKind kind) => kind switch
    {
        PointerUpdateKind.LeftButtonPressed => 1,
        PointerUpdateKind.MiddleButtonPressed => 2,
        PointerUpdateKind.RightButtonPressed => 3,
        PointerUpdateKind.XButton1Pressed => 4,
        PointerUpdateKind.XButton2Pressed => 5,
        _ => 0
    };

    private static byte ReleasedButtonOf(PointerUpdateKind kind) => kind switch
    {
        PointerUpdateKind.LeftButtonReleased => 1,
        PointerUpdateKind.MiddleButtonReleased => 2,
        PointerUpdateKind.RightButtonReleased => 3,
        PointerUpdateKind.XButton1Released => 4,
        PointerUpdateKind.XButton2Released => 5,
        _ => 0
    };

    private void VideoInputSurface_PointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_isPanningView)
        {
            TryContinueViewPan(e.GetCurrentPoint(VideoInputSurface).Position);
            e.Handled = true;
            return;
        }
        
        
        if (_clientHandle != IntPtr.Zero && !_isCursorCaptured && !_isClosed && !_remoteSessionEnded)
        {
            var kind = e.GetCurrentPoint(VideoInputSurface).Properties.PointerUpdateKind;
            byte released = ReleasedButtonOf(kind);
            byte pressed = PressedButtonOf(kind);
            if (released != 0)
            {
                NativeMethods.Osmium_ClientSendMouseButton(_clientHandle, released, 0);
            }
            else if (pressed != 0 && _openFlyoutCount == 0 &&
                     TryComputeNormalizedVideoCoords(e.GetCurrentPoint(VideoInputSurface).Position, out float nx, out float ny))
            {
                SendAbsoluteMouseImmediate(nx, ny, force: true);
                NativeMethods.Osmium_ClientSendMouseButton(_clientHandle, pressed, 1);
            }
        }

        if (_clientHandle == IntPtr.Zero || _isCursorCaptured || _isClosed || _remoteSessionEnded ||
            _openFlyoutCount > 0) return;
        if (!_isWindowFocused)
        {
            if (IsSessionWindowForeground(out IntPtr fg) && fg == _hwnd)
                _isWindowFocused = true;
            else if (_mouseMode != 0)
                return;
        }

        var pt = e.GetCurrentPoint(VideoInputSurface);
        if (TryComputeNormalizedVideoCoords(pt.Position, out float cx, out float cy))
            SendAbsoluteMouseImmediate(cx, cy);
    }

    private void VideoInputSurface_PointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if (_clientHandle == IntPtr.Zero || _isCursorCaptured) return;
        var pt = e.GetCurrentPoint(VideoInputSurface);
        if (_desktopPairRequested || DesktopPairTransitionBlocksPointer)
        {
            if (!TryComputeNormalizedVideoCoords(pt.Position, out float nx, out float ny)) return;
            SendAbsoluteMouseImmediate(nx, ny, force: true);
        }
        short delta = (short)pt.Properties.MouseWheelDelta;
        if (pt.Properties.IsHorizontalMouseWheel)
        {
            SendMouseWheelInput(delta, 0);
        }
        else
        {
            SendMouseWheelInput(0, delta);
        }

        e.Handled = true;
    }

    private void SendMouseWheelInput(short deltaX, short deltaY)
    {
        if (_clientHandle == IntPtr.Zero) return;
        short adjY = App.Engine.SettingsService.Settings.ReverseScrollDirection
            ? (short)Math.Clamp(-(int)deltaY, short.MinValue, short.MaxValue)
            : deltaY;
        if (deltaX != 0 || adjY != 0)
        {
            NativeMethods.Osmium_ClientSendMouseWheel(_clientHandle, deltaX, adjY);
        }
    }

    private void VideoInputSurface_PointerExited(object sender, PointerRoutedEventArgs e)
    {
    }

    private bool IsTextInputFocused()
    {
        if (RootSessionGrid.XamlRoot == null) return false;
        var focused = FocusManager.GetFocusedElement(RootSessionGrid.XamlRoot);
        return focused is TextBox or PasswordBox or RichEditBox;
    }

    private bool IsControlDown() => _keyboardHook?.IsControlDown == true || GetAsyncKeyState(0x11) < 0;

    private bool ExecuteSessionShortcut(VirtualKey key)
    {
        if (_isClosed) return false;
        switch (key)
        {
            case VirtualKey.M:
                if (_isCursorCaptured || (IsSmartMouse && !_userPausedVirtualCapture))
                    ReleaseCursorCapture(manualPause: true);
                else if (IsVirtualMouseEngagedNow || IsSmartMouse)
                {
                    _userPausedVirtualCapture = false;
                    SyncKeyboardHookAndCursorCapture();
                }

                return true;
            case VirtualKey.Q:
                Close();
                return true;
            case VirtualKey.F:
                SetFullscreenState(!_isFullscreen);
                return true;
            case VirtualKey.I:
                ToggleImmersiveFullscreen();
                return true;
            case VirtualKey.O:
                var s = App.Engine.SettingsService.Settings;
                s.ShowPerformanceOverlay = !s.ShowPerformanceOverlay;
                _isUpdatingUi = true;
                OsdToggleMenuItem.IsChecked = s.ShowPerformanceOverlay;
                _isUpdatingUi = false;
                App.Engine.SettingsService.SaveSettings();
                ApplyOsdVisibilityAndDetailLayout();
                return true;
            default:
                return false;
        }
    }

    private void RootSessionGrid_PreviewKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (RouteWindowKeyboardEvent((ushort)e.Key, (ushort)e.KeyStatus.ScanCode, e.KeyStatus.IsExtendedKey, down: true))
            e.Handled = true;
    }

    private void RootSessionGrid_PreviewKeyUp(object sender, KeyRoutedEventArgs e)
    {
        if (RouteWindowKeyboardEvent((ushort)e.Key, (ushort)e.KeyStatus.ScanCode, e.KeyStatus.IsExtendedKey, down: false))
            e.Handled = true;
    }

    private static ushort ResolveExactVk(ushort vk, ushort scanCode, bool isExtended)
    {
        if (vk is 0x10 or 0x11 or 0x12)
        {
            uint mapped = MapVirtualKey(isExtended ? (uint)(0xE000 | scanCode) : scanCode, MapVkVscToVkEx);
            if (mapped != 0) return (ushort)mapped;
        }

        return vk;
    }

    private void RemoteSessionWindow_Activated(object sender, WindowActivatedEventArgs args)
    {
        ImmersiveWindowHelper.SyncContentBridges(this);
        bool wasFocused = _isWindowFocused;
        _isWindowFocused = args.WindowActivationState != WindowActivationState.Deactivated &&
                           !IsWindowMinimizedOrHidden();
        if (_desktopPairPresenter is { } presenter) presenter.IsAlwaysOnTop = _isWindowFocused;
        if (!_isWindowFocused)
        {
            if (wasFocused) RememberClipboardOnDeactivation();
            ReleaseCursorCapture(manualPause: false);
            SyncSessionKeyboardCapture();
            ReleaseHeldRemoteInput(includeKeys: false);
        }
        else
        {
            SyncKeyboardHookAndCursorCapture();
            OnSessionWindowActivatedForClipboard();
        }
    }

    
    
    private void ReleaseHeldRemoteInput(bool includeKeys)
    {
        if (includeKeys) ReleaseSessionKeyboard();
        IntPtr handle = _clientHandle;
        if (handle == IntPtr.Zero || _remoteSessionEnded) return;
        NativeMethods.Osmium_ClientReleaseHeldInput(handle, 0);
    }

    private void VideoSwapChainPanel_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        UpdateVideoSwapChainSize();
    }

    private void VideoSwapChainPanel_CompositionScaleChanged(SwapChainPanel sender, object args)
    {
        UpdateVideoSwapChainSize();
    }

    private void UpdateVideoSwapChainSize()
    {
        if (_clientHandle == IntPtr.Zero || _isClosed) return;
        double w = VideoSwapChainPanel.ActualWidth;
        double h = VideoSwapChainPanel.ActualHeight;
        if (w < 16 || h < 16) return;

        float scale = VideoSwapChainPanel.CompositionScaleX > 0.1f
            ? VideoSwapChainPanel.CompositionScaleX
            : (float)(VideoSwapChainPanel.XamlRoot?.RasterizationScale ?? 1.0);
        int wPx = Math.Max(64, (int)Math.Ceiling(w * scale));
        int hPx = Math.Max(64, (int)Math.Ceiling(h * scale));
        float exactScale = (float)(wPx / w);
        if (wPx == _lastSwapChainPxW && hPx == _lastSwapChainPxH && Math.Abs(exactScale - _lastSwapChainScale) < 0.001f)
        {
            return;
        }

        _lastSwapChainPxW = wPx;
        _lastSwapChainPxH = hPx;
        _lastSwapChainScale = exactScale;
        NativeMethods.Osmium_ClientResize(_clientHandle, wPx, hPx, exactScale);
    }

    private void RemoteSessionWindow_SizeChanged(object sender, WindowSizeChangedEventArgs args)
    {
        ImmersiveWindowHelper.SyncContentBridges(this);
        UpdateVideoSwapChainSize();
        DispatcherQueue.TryEnqueue(() =>
        {
            UpdateVideoSwapChainSize();
            UpdateTitleBarPassthroughRegions();
            UpdateCachedVideoSurfaceBounds();
        });
    }

    private void UpdateTitleBarCaptionMetrics()
    {
        if (_appWindow == null || AppTitleBar.XamlRoot == null) return;
        try
        {
            if (_isFullscreen || !ExtendsContentIntoTitleBar)
            {
                AppTitleBar.Padding = new Thickness(12, 0, 12, 0);
                TitleBarBottomDivider.Margin = new Thickness(-12, 0, -12, 0);
                return;
            }

            double scale = Math.Max(0.5, AppTitleBar.XamlRoot.RasterizationScale);
            double rightInsetDip = _appWindow.TitleBar.RightInset > 0
                ? _appWindow.TitleBar.RightInset / scale
                : 138.0;
            AppTitleBar.Padding = new Thickness(12, 0, rightInsetDip, 0);
            TitleBarBottomDivider.Margin = new Thickness(-12, 0, -(rightInsetDip + 16), 0);
        }
        catch
        {
        }
    }

    private void UpdateTitleBarPassthroughRegions()
    {
        if (_appWindow == null || AppTitleBar.XamlRoot == null) return;
        try
        {
            UpdateTitleBarCaptionMetrics();
            if (!ExtendsContentIntoTitleBar) return;
            AppTitleBar.UpdateLayout();

            var nonClient = InputNonClientPointerSource.GetForWindowId(_appWindow.Id);
            if (_isFullscreen)
            {
                nonClient.SetRegionRects(NonClientRegionKind.Caption, []);
                if (AppTitleBar.Visibility != Visibility.Visible || AppTitleBar.ActualWidth <= 1 ||
                    AppTitleBar.ActualHeight <= 1)
                {
                    nonClient.SetRegionRects(NonClientRegionKind.Passthrough, []);
                    return;
                }

                float fsScale = (float)AppTitleBar.XamlRoot.RasterizationScale;
                var barPt = AppTitleBar.TransformToVisual(null).TransformPoint(new Point(0, 0));
                nonClient.SetRegionRects(NonClientRegionKind.Passthrough, [
                    new RectInt32(
                        (int)Math.Floor(barPt.X * fsScale),
                        (int)Math.Floor(barPt.Y * fsScale),
                        (int)Math.Ceiling(AppTitleBar.ActualWidth * fsScale),
                        (int)Math.Ceiling(AppTitleBar.ActualHeight * fsScale))
                ]);
                return;
            }

            if (AppTitleBar.Visibility != Visibility.Visible)
            {
                nonClient.SetRegionRects(NonClientRegionKind.Passthrough, []);
                return;
            }

            float scale = (float)AppTitleBar.XamlRoot.RasterizationScale;
            var rects = new List<RectInt32>();

            void AddElementRect(FrameworkElement el, double? maxWidth = null)
            {
                if (el.Visibility != Visibility.Visible || el.ActualWidth <= 1 || el.ActualHeight <= 1) return;
                double w = maxWidth.HasValue ? Math.Min(el.ActualWidth, maxWidth.Value) : el.ActualWidth;
                if (w <= 1) return;
                var pt = el.TransformToVisual(null).TransformPoint(new Point(0, 0));
                rects.Add(new RectInt32(
                    (int)Math.Floor(pt.X * scale),
                    (int)Math.Floor(pt.Y * scale),
                    (int)Math.Ceiling(w * scale),
                    (int)Math.Ceiling(el.ActualHeight * scale)));
            }

            AddElementRect(BrowserTabsArea);
            AddElementRect(SessionMenuButton);

            nonClient.SetRegionRects(NonClientRegionKind.Passthrough, rects.ToArray());
        }
        catch
        {
        }
    }

    private void AttachInputWndProc()
    {
        if (_hwnd == IntPtr.Zero) return;

        lock (_subclassLock)
        {
            if (_blankCursor == IntPtr.Zero)
            {
                _blankCursor = CreateBlankCursor();
            }

            if (_wndProcDel == null)
            {
                _wndProcDel = SubclassInputWndProc;
                _wndProcPtr = Marshal.GetFunctionPointerForDelegate(_wndProcDel);
            }

            _enumChildDel ??= (child, _) =>
            {
                SubclassWindowLocked(child);
                return true;
            };

            SubclassWindowLocked(_hwnd);
            EnumChildWindows(_hwnd, _enumChildDel, IntPtr.Zero);
        }

        AttachClipboardListener();
    }

    private void EnsureRawInputRegistration()
    {
        lock (RawMouseRegistrationLock)
        {
            if (_rawMouseTarget != _hwnd)
            {
                var mouse = new RawInputDevice { UsagePage = 1, Usage = 2, Flags = RidevInputSink, Target = _hwnd };
                if (RegisterRawInputDevices([mouse], 1, (uint)Marshal.SizeOf<RawInputDevice>())) _rawMouseTarget = _hwnd;
            }
        }
    }

    private void EnsureChildHwndsSubclassed()
    {
        if (_hwnd == IntPtr.Zero || _isClosed || _wndProcPtr == IntPtr.Zero) return;
        lock (_subclassLock)
        {
            _enumChildDel ??= (child, _) =>
            {
                SubclassWindowLocked(child);
                return true;
            };
            SubclassWindowLocked(_hwnd);
            EnumChildWindows(_hwnd, _enumChildDel, IntPtr.Zero);
        }
    }

    private void SubclassWindowLocked(IntPtr targetHwnd)
    {
        if (targetHwnd == IntPtr.Zero || _wndProcPtr == IntPtr.Zero || SubclassedWindows.ContainsKey(targetHwnd))
            return;

        GetWindowThreadProcessId(targetHwnd, out uint pid);
        if (pid != (uint)Environment.ProcessId) return;

        IntPtr prev = SetWindowLongPtr(targetHwnd, GwlWndProc, _wndProcPtr);
        if (prev != IntPtr.Zero && prev != _wndProcPtr)
        {
            SubclassedWindows[targetHwnd] = new SubclassedWindowEntry
            {
                Window = new WeakReference<RemoteSessionWindow>(this),
                PrevWndProc = prev
            };
            if (!_ownedSubclassedHwnds.Contains(targetHwnd))
            {
                _ownedSubclassedHwnds.Add(targetHwnd);
            }
        }
        else if (prev == _wndProcPtr)
        {
        }
    }

    private void SetBlankClassCursors(bool blank)
    {
        lock (_subclassLock)
        {
            if (blank)
            {
                if (_blankCursor == IntPtr.Zero) return;
                foreach (IntPtr h in _ownedSubclassedHwnds)
                {
                    if (!IsWindow(h)) continue;
                    IntPtr prev = SetClassLongPtr(h, GclpHCursor, _blankCursor);
                    if (prev != _blankCursor && !_savedClassCursors.ContainsKey(h))
                    {
                        _savedClassCursors[h] = prev;
                    }
                }
            }
            else
            {
                foreach (var kv in _savedClassCursors)
                {
                    if (IsWindow(kv.Key))
                    {
                        SetClassLongPtr(kv.Key, GclpHCursor, kv.Value);
                    }
                }

                _savedClassCursors.Clear();
            }
        }
    }

    private static IntPtr CreateBlankCursor()
    {
        byte[] andMask = new byte[128];
        Array.Fill(andMask, (byte)0xFF);
        byte[] xorMask = new byte[128];
        return CreateCursor(GetModuleHandle(null), 0, 0, 32, 32, andMask, xorMask);
    }

    private void DetachInputWndProcAndHooks()
    {
        DetachClipboardListener();
        StopSessionKeyboardCapture();
        _keyboardHook?.Dispose();
        _keyboardHook = null;

        lock (RawMouseRegistrationLock)
        {
            if (_hwnd != IntPtr.Zero && _rawMouseTarget == _hwnd)
            {
                var rid = new RawInputDevice { UsagePage = 0x01, Usage = 0x02, Flags = RidevRemove, Target = IntPtr.Zero };
                RegisterRawInputDevices([rid], 1, (uint)Marshal.SizeOf<RawInputDevice>());
                _rawMouseTarget = IntPtr.Zero;
            }
        }

        SetBlankClassCursors(false);

        lock (_subclassLock)
        {
            for (int i = _ownedSubclassedHwnds.Count - 1; i >= 0; i--)
            {
                IntPtr h = _ownedSubclassedHwnds[i];
                if (SubclassedWindows.TryRemove(h, out var entry) && IsWindow(h))
                {
                    if (GetWindowLongPtr(h, GwlWndProc) == _wndProcPtr)
                    {
                        SetWindowLongPtr(h, GwlWndProc, entry.PrevWndProc);
                    }
                }
            }

            _ownedSubclassedHwnds.Clear();
        }

        IntPtr blank = Interlocked.Exchange(ref _blankCursor, IntPtr.Zero);
        if (blank != IntPtr.Zero)
        {
            DestroyCursor(blank);
        }
    }

    private static IntPtr SubclassInputWndProc(IntPtr hwnd, uint msg, IntPtr wParam, IntPtr lParam)
    {
        if (SubclassedWindows.TryGetValue(hwnd, out var entry))
        {
            entry.Window.TryGetTarget(out var win);

            if (msg == WmNcDestroy)
            {
                SubclassedWindows.TryRemove(hwnd, out _);
                if (win != null)
                {
                    lock (win._subclassLock)
                    {
                        if (win._savedClassCursors.Remove(hwnd, out IntPtr origCursor) && IsWindow(hwnd))
                        {
                            SetClassLongPtr(hwnd, GclpHCursor, origCursor);
                        }

                        win._ownedSubclassedHwnds.Remove(hwnd);
                    }
                }

                if (GetWindowLongPtr(hwnd, GwlWndProc) == (win?._wndProcPtr ?? IntPtr.Zero))
                {
                    SetWindowLongPtr(hwnd, GwlWndProc, entry.PrevWndProc);
                }

                return CallWindowProc(entry.PrevWndProc, hwnd, msg, wParam, lParam);
            }

            if (win != null && !win._isClosed)
            {
                if (win._isFullscreen)
                {
                    if (msg == WmNcLButtonDblClk)
                    {
                        return IntPtr.Zero;
                    }

                    if (msg == WmSysCommand && (((uint)wParam.ToInt64()) & 0xFFF0U) == ScMove)
                    {
                        return IntPtr.Zero;
                    }
                }

                if (hwnd == win._hwnd)
                {
                    if (msg == WmDisplayChange && win._desktopPairRequested)
                        win.DispatcherQueue.TryEnqueue(() => win.UpdateDesktopPair(displaysChanged: true));
                    if (msg == WmSizing) win._hasRememberedWindowSize = true;
                    bool minimizingOrDeactivating =
                        (msg == WmSysCommand && (((uint)wParam.ToInt64()) & 0xFFF0U) == ScMinimize) ||
                        (msg == WmSize && (uint)wParam.ToInt64() == SizeMinimized) ||
                        (msg == WmShowWindow && wParam == IntPtr.Zero) ||
                        (msg == WmActivateApp && wParam == IntPtr.Zero) ||
                        (msg == WmActivate && ((((uint)wParam.ToInt64()) & 0xFFFFU) == 0 ||
                                               ((((uint)wParam.ToInt64()) >> 16) & 0xFFFFU) != 0));
                    if (minimizingOrDeactivating)
                    {
                        if (win._isWindowFocused) win.RememberClipboardOnDeactivation();
                        win._isWindowFocused = false;
                        win.ReleaseCursorCaptureWin32();
                        if (msg != WmActivate || !IsKeyboardWindowForeground(win._hwnd))
                            win.StopSessionKeyboardCapture();
                        win.ReleaseHeldRemoteInput(includeKeys: false);
                        win.DispatcherQueue.TryEnqueue(() =>
                        {
                            if (!win._isClosed)
                            {
                                win.SyncKeyboardHookAndCursorCapture();
                            }
                        });
                    }
                }

                if (msg == WmParentNotify && (((uint)wParam.ToInt64()) & 0xFFFF) == 1)
                {
                    win.EnsureChildHwndsSubclassed();
                }

                if (hwnd == win._hwnd &&
                    (msg == WmDpiChanged ||
                     (msg == WmSettingChange && (uint)wParam.ToInt64() == SpiSetCursors)))
                {
                    win.DispatcherQueue.TryEnqueue(() =>
                    {
                        if (!win._isClosed)
                        {
                            win.InvalidateDynamicRemoteCursors();
                        }
                    });
                }

                if (msg == WmClipboardUpdate && hwnd == win._hwnd && !win._remoteSessionEnded)
                {
                    win.OnLocalClipboardUpdated();
                }

                if (msg is WmKeyDown or WmKeyUp or WmSysKeyDown or WmSysKeyUp)
                {
                    uint keyData = unchecked((uint)lParam.ToInt64());
                    ushort scan = (ushort)((keyData >> 16) & 0xff);
                    bool extended = (keyData & 0x01000000) != 0;
                    bool down = msg is WmKeyDown or WmSysKeyDown;
                    if (win.RouteWindowKeyboardEvent((ushort)wParam.ToInt64(), scan, extended, down))
                        return IntPtr.Zero;
                }

                if (msg == WmInput && hwnd == win._hwnd && Volatile.Read(ref _rawMouseTarget) == hwnd &&
                    win._isWindowFocused && !win._remoteSessionEnded && win._openFlyoutCount == 0 &&
                    !win.IsWindowMinimizedOrHidden())
                {
                    win.ProcessSessionRawInput(lParam);
                }

                if (msg == WmSetCursor && (lParam.ToInt64() & 0xFFFF) == 1 && win.TrySetRemoteBitmapCursor())
                    return new IntPtr(1);

                if (win._isCursorCaptured && win._isWindowFocused && !win._remoteSessionEnded &&
                    !win.IsWindowMinimizedOrHidden())
                {
                    if (msg == WmSetCursor)
                    {
                        IntPtr blank = win._blankCursor;
                        if (blank != IntPtr.Zero) SetCursor(blank);
                        return new IntPtr(1);
                    }

                    if (msg == WmMouseMove || msg == WmPointerUpdate || msg == WmPointerEnter || msg == WmMouseActivate)
                    {
                        if (msg == WmMouseMove && GetCursorPos(out var cur) && GetClipCursor(out var clip) &&
                            (clip.Right - clip.Left) <= 2 && (clip.Bottom - clip.Top) <= 2)
                        {
                            int cx = clip.Left;
                            int cy = clip.Top;
                            if (cur.X != cx || cur.Y != cy)
                            {
                                SetCursorPos(cx, cy);
                            }
                        }

                        IntPtr res = CallWindowProc(entry.PrevWndProc, hwnd, msg, wParam, lParam);
                        IntPtr blank = win._blankCursor;
                        if (blank != IntPtr.Zero) SetCursor(blank);
                        return res;
                    }
                }
            }

            return CallWindowProc(entry.PrevWndProc, hwnd, msg, wParam, lParam);
        }

        return DefWindowProc(hwnd, msg, wParam, lParam);
    }

    private void RefreshTargetMouseSamplingHz()
    {
        // Test build: send moves at up to 1 kHz instead of ~1.2x host fps (149 Hz at 120 fps held a
        // move back by up to 6.7 ms).
        _targetMouseSamplingHz = 1000;
    }

    private void UpdateCachedVideoSurfaceBounds()
    {
        try
        {
            if (_isClosed || VideoInputSurface.XamlRoot == null) return;
            double vw = VideoInputSurface.ActualWidth;
            double vh = VideoInputSurface.ActualHeight;
            if (vw < 16 || vh < 16) return;

            float scale = (float)VideoInputSurface.XamlRoot.RasterizationScale;
            var ptDip = VideoInputSurface.TransformToVisual(null).TransformPoint(new Point(0, 0));
            _surfLeftPx = (int)Math.Round(ptDip.X * scale);
            _surfTopPx = (int)Math.Round(ptDip.Y * scale);
            _surfWidthPx = Math.Max(1, (int)Math.Round(vw * scale));
            _surfHeightPx = Math.Max(1, (int)Math.Round(vh * scale));

            int sw = _latestStats.VideoWidth > 0 ? _latestStats.VideoWidth : _hostStatus.StreamWidth;
            int sh = _latestStats.VideoHeight > 0 ? _latestStats.VideoHeight : _hostStatus.StreamHeight;
            if (sw > 0 && sh > 0)
            {
                _cachedStreamWidth = sw;
                _cachedStreamHeight = sh;
            }
        }
        catch
        {
        }
    }

    private bool TryComputeNormFromClientPx(int clientX, int clientY, out float nx, out float ny)
    {
        int sl = _surfLeftPx;
        int st = _surfTopPx;
        int sw = _surfWidthPx;
        int sh = _surfHeightPx;
        if (sw <= 1 || sh <= 1 || clientX < sl || clientX >= sl + sw || clientY < st || clientY >= st + sh)
        {
            nx = 0;
            ny = 0;
            return false;
        }

        double localX = clientX - sl;
        double localY = clientY - st;
        if (_desktopPairRequested)
            return TryMapDesktopPairPoint(localX, localY, sw, sh, out nx, out ny);
        int srcW = _cachedStreamWidth;
        int srcH = _cachedStreamHeight;
        Rect vp = ComputeVideoViewportRect(sw, sh, srcW, srcH, 1.0);
        (nx, ny) = MapToVideo(localX, localY, vp);
        return !DesktopPairTransitionBlocksPointer;
    }

    private bool TrySampleCurrentCursorNorm(out float nx, out float ny)
    {
        nx = 0;
        ny = 0;
        if (_hwnd == IntPtr.Zero || _pointerInTopBar) return false;
        if (!GetCursorPos(out var scr)) return false;

        IntPtr hoveredRoot = GetAncestor(WindowFromPoint(scr), GaRoot);
        if (hoveredRoot != _hwnd) return false;

        if (!ScreenToClient(_hwnd, ref scr)) return false;
        return TryComputeNormFromClientPx(scr.X, scr.Y, out nx, out ny);
    }

    private void SendAbsoluteMouseImmediate(float nx, float ny, bool force = false)
    {
        lock (_mousePacerLock)
        {
            IntPtr handle = _clientHandle;
            if (handle == IntPtr.Zero || _isCursorCaptured || _isClosed || _remoteSessionEnded) return;
            if (!force && Math.Abs(nx - _lastSentNormX) < 1e-5f && Math.Abs(ny - _lastSentNormY) < 1e-5f)
                return;

            _lastSentNormX = nx;
            _lastSentNormY = ny;
            _hasPendingAbsMove = false;
            _lastMouseSendTicks = Stopwatch.GetTimestamp();
            NativeMethods.Osmium_ClientSendMouseMove(handle, 1, nx, ny);
        }
    }

    private void FlushPendingMouseLocked(IntPtr handle, long nowTicks)
    {
        if (_isCursorCaptured)
        {
            if (_pendingRelX != 0.0 || _pendingRelY != 0.0)
            {
                float dx = (float)_pendingRelX;
                float dy = (float)_pendingRelY;
                _pendingRelX = 0.0;
                _pendingRelY = 0.0;
                _lastMouseSendTicks = nowTicks;
                (dx, dy) = RotateCoordinates(dx, dy, (4 - _viewQuarterTurns) % 4, extent: 0);
                NativeMethods.Osmium_ClientSendMouseMove(handle, 0, dx, dy);
            }
        }
        else if (_hasPendingAbsMove)
        {
            _hasPendingAbsMove = false;
            if (TrySampleCurrentCursorNorm(out float nx, out float ny) &&
                (Math.Abs(nx - _lastSentNormX) >= 1e-5f || Math.Abs(ny - _lastSentNormY) >= 1e-5f))
            {
                _lastSentNormX = nx;
                _lastSentNormY = ny;
                _lastMouseSendTicks = nowTicks;
                NativeMethods.Osmium_ClientSendMouseMove(handle, 1, nx, ny);
            }
        }
    }
}
