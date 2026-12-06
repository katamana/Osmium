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
    private void RebuildDisplayTabsIfChanged()
    {
        var displays = _hostStatus.Displays;
        bool same = displays.Count == _renderedTabs.Count;
        if (same)
        {
            for (int i = 0; i < displays.Count; i++)
            {
                if (displays[i].Index != _renderedTabs[i].Index ||
                    displays[i].Width != _renderedTabs[i].Width ||
                    displays[i].Height != _renderedTabs[i].Height ||
                    displays[i].RefreshRate != _renderedTabs[i].RefreshRate ||
                    displays[i].IsPrimary != _renderedTabs[i].IsPrimary ||
                    !string.Equals(displays[i].Name, _renderedTabs[i].Name, StringComparison.Ordinal) ||
                    !string.Equals(displays[i].DeviceName, _renderedTabs[i].DeviceName, StringComparison.Ordinal))
                {
                    same = false;
                    break;
                }
            }
        }

        if (same)
        {
            if (MenuSubDisplay.Items.IndexOf(HostDisplaySettingsSeparator) == 0)
            {
                RebuildDisplayMenuItems();
            }

            UpdateTabSelectionStyles();
            return;
        }

        _renderedTabs = displays.ToList();
        _tabVisuals.Clear();
        DisplayTabsPanel.Children.Clear();

        var transparentBrush = new SolidColorBrush(Colors.Transparent);
        string primaryTag = LocalizationService.GetString("Session_PrimaryDisplayTag");

        foreach (var d in _renderedTabs)
        {
            var tabRoot = new Grid
            {
                Tag = d.Index,
                Height = 32,
                Margin = new Thickness(0, 0, -4, 0),
                VerticalAlignment = VerticalAlignment.Top,
                Background = transparentBrush
            };

            var fillPath = new ShapesPath
            {
                StrokeThickness = 0,
                IsHitTestVisible = false
            };

            var strokePath = new ShapesPath
            {
                StrokeThickness = 1,
                IsHitTestVisible = false
            };

            var row = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = 6,
                VerticalAlignment = VerticalAlignment.Center
            };

            var icon = new FontIcon
            {
                FontFamily = (FontFamily)Application.Current.Resources["FluentIconsFont"],
                Glyph = "\uF35A",
                FontSize = 13
            };
            row.Children.Add(icon);

            string baseName = !string.IsNullOrWhiteSpace(d.DeviceName)
                ? d.DeviceName.Trim()
                : (!string.IsNullOrWhiteSpace(d.Name) ? d.Name.Trim() : $"DISPLAY{d.Index + 1}");
            string tabLabel = _renderedTabs.Count > 1 ? $"{d.Index + 1}. {baseName}" : baseName;
            string primarySuffix = d.IsPrimary ? $" ({primaryTag})" : string.Empty;

            var titleTb = new TextBlock
            {
                Text = tabLabel,
                FontSize = 12,
                MaxWidth = _renderedTabs.Count > 1 ? 150 : 185,
                TextTrimming = TextTrimming.CharacterEllipsis,
                TextWrapping = TextWrapping.NoWrap,
                VerticalAlignment = VerticalAlignment.Center
            };
            row.Children.Add(titleTb);

            var switchBtn = new Button
            {
                Content = row,
                Tag = d.Index,
                Background = transparentBrush,
                BorderThickness = new Thickness(0),
                CornerRadius = new CornerRadius(0),
                Padding = new Thickness(16, 0, 16, 2),
                MinWidth = 0,
                MinHeight = 0,
                HorizontalAlignment = HorizontalAlignment.Stretch,
                VerticalAlignment = VerticalAlignment.Stretch,
                HorizontalContentAlignment = HorizontalAlignment.Center,
                VerticalContentAlignment = VerticalAlignment.Center,
                IsTabStop = false,
                UseSystemFocusVisuals = false
            };
            switchBtn.Resources["ButtonBackgroundPointerOver"] = transparentBrush;
            switchBtn.Resources["ButtonBackgroundPressed"] = transparentBrush;
            switchBtn.Resources["ButtonBorderBrushPointerOver"] = transparentBrush;
            switchBtn.Resources["ButtonBorderBrushPressed"] = transparentBrush;
            switchBtn.Click += DisplayTabSwitch_Click;
            ToolTipService.SetToolTip(switchBtn,
                $"{tabLabel}{primarySuffix} - {d.Width}×{d.Height} @ {d.RefreshRate}Hz");

            tabRoot.Children.Add(fillPath);
            tabRoot.Children.Add(strokePath);
            tabRoot.Children.Add(switchBtn);

            var visual = new DisplayTabVisual
            {
                DisplayIndex = d.Index,
                RootGrid = tabRoot,
                FillPath = fillPath,
                StrokePath = strokePath,
                SwitchButton = switchBtn,
                Icon = icon,
                TitleBlock = titleTb
            };
            tabRoot.SizeChanged += (_, _) => UpdateTabPathGeometries(visual);
            tabRoot.PointerEntered += (_, _) =>
            {
                visual.IsHovered = true;
                UpdateTabSelectionStyles();
            };
            tabRoot.PointerExited += (_, _) =>
            {
                visual.IsHovered = false;
                UpdateTabSelectionStyles();
            };

            _tabVisuals.Add(visual);
            DisplayTabsPanel.Children.Add(tabRoot);

            var sep = new Border
            {
                Tag = ("sep", d.Index),
                Width = 1,
                Height = 14,
                VerticalAlignment = VerticalAlignment.Top,
                Margin = new Thickness(3, 9, -1, 0),
                Background = ResolveDividerBrush(),
                IsHitTestVisible = false
            };
            DisplayTabsPanel.Children.Add(sep);
        }

        RebuildDisplayMenuItems();
        UpdateTabSelectionStyles();
        DispatcherQueue.TryEnqueue(UpdateTitleBarPassthroughRegions);
        DispatcherQueue.TryEnqueue(Microsoft.UI.Dispatching.DispatcherQueuePriority.Low,
            UpdateTitleBarPassthroughRegions);
    }

    private void RebuildDisplayMenuItems()
    {
        var items = MenuSubDisplay.Items;
        while (items.IndexOf(HostDisplaySettingsSeparator) > 0)
            items.RemoveAt(0);
        if (_renderedTabs.Count == 0)
        {
            items.Insert(0, new MenuFlyoutItem
            {
                Text = LocalizationService.GetString("Session_NoDisplays"),
                IsEnabled = false
            });
            return;
        }

        string primaryTag = LocalizationService.GetString("Session_PrimaryDisplayTag");
        int activeIdx = _hostStatus.ActiveDisplayIndex;
        foreach (var d in _renderedTabs)
        {
            string baseName = !string.IsNullOrWhiteSpace(d.DeviceName)
                ? d.DeviceName.Trim()
                : (!string.IsNullOrWhiteSpace(d.Name) ? d.Name.Trim() : $"DISPLAY{d.Index + 1}");
            string prefix = _renderedTabs.Count > 1 ? $"{d.Index + 1}. " : string.Empty;
            string primarySuffix = d.IsPrimary ? $" [{primaryTag}]" : string.Empty;
            var item = new RadioMenuFlyoutItem
            {
                Text = $"{prefix}{baseName}{primarySuffix} ({d.Width}×{d.Height} @ {d.RefreshRate}Hz)",
                GroupName = "HostDisplayGroup",
                Tag = d.Index,
                IsChecked = d.Index == activeIdx
            };
            item.Click += DisplayMenuItem_Click;
            items.Insert(items.IndexOf(HostDisplaySettingsSeparator), item);
        }
    }

    private void UpdateDisplayMenuSelection()
    {
        int activeIdx = _hostStatus.ActiveDisplayIndex;
        foreach (var item in MenuSubDisplay.Items)
        {
            if (item is RadioMenuFlyoutItem radio && radio.Tag is int idx)
            {
                radio.IsChecked = idx == activeIdx;
            }
        }
    }

    private static void UpdateTabPathGeometries(DisplayTabVisual visual)
    {
        double h = double.IsNaN(visual.RootGrid.Height) ? visual.RootGrid.ActualHeight : visual.RootGrid.Height;
        UpdateTopHangingTabPaths(visual.FillPath, visual.StrokePath, visual.RootGrid.ActualWidth, h);
    }

    private void SessionMenuTab_SizeChanged(object sender, SizeChangedEventArgs args)
        => UpdateTopHangingTabPaths(SessionMenuTabFill, SessionMenuTabStroke, args.NewSize.Width, args.NewSize.Height);

    private static void UpdateTopHangingTabPaths(ShapesPath fillPath, ShapesPath strokePath, double w, double h)
    {
        if (w < 24 || h < 16) return;

        fillPath.Data = BuildTopHangingTabGeometry(w, h, 8.0, 8.0, closed: true, inset: 0.0);
        strokePath.Data = BuildTopHangingTabGeometry(w, h, 8.0, 8.0, closed: false, inset: 0.5);
    }

    private static Geometry BuildTopHangingTabGeometry(double w, double h, double skirtR, double cornerR, bool closed,
        double inset)
    {
        double left = inset;
        double top = closed ? 0.0 : inset;
        double right = Math.Max(left + 28.0, w - inset);
        double bottom = h - inset;
        double sR = Math.Min(skirtR, Math.Min((right - left) * 0.16, (bottom - top) * 0.35));
        double cR = Math.Min(cornerR, Math.Min((right - left) * 0.22, (bottom - top) * 0.45));

        var fig = new PathFigure
        {
            StartPoint = new Point(left, top),
            IsClosed = closed,
            IsFilled = closed
        };
        fig.Segments.Add(new ArcSegment
        {
            Point = new Point(left + sR, top + sR),
            Size = new Size(sR, sR),
            SweepDirection = SweepDirection.Clockwise,
            IsLargeArc = false
        });
        fig.Segments.Add(new LineSegment { Point = new Point(left + sR, bottom - cR) });
        fig.Segments.Add(new ArcSegment
        {
            Point = new Point(left + sR + cR, bottom),
            Size = new Size(cR, cR),
            SweepDirection = SweepDirection.Counterclockwise,
            IsLargeArc = false
        });
        fig.Segments.Add(new LineSegment { Point = new Point(right - sR - cR, bottom) });
        fig.Segments.Add(new ArcSegment
        {
            Point = new Point(right - sR, bottom - cR),
            Size = new Size(cR, cR),
            SweepDirection = SweepDirection.Counterclockwise,
            IsLargeArc = false
        });
        fig.Segments.Add(new LineSegment { Point = new Point(right - sR, top + sR) });
        fig.Segments.Add(new ArcSegment
        {
            Point = new Point(right, top),
            Size = new Size(sR, sR),
            SweepDirection = SweepDirection.Clockwise,
            IsLargeArc = false
        });

        var geo = new PathGeometry();
        geo.Figures.Add(fig);
        return geo;
    }

    private Brush ResolveDividerBrush()
        => ResolveThemeBrush("OsmiumDividerBrush", Windows.UI.Color.FromArgb(0x10, 0, 0, 0),
            Windows.UI.Color.FromArgb(0x18, 255, 255, 255));

    private Brush ResolveThemeBrush(string key, Windows.UI.Color fallbackLight, Windows.UI.Color fallbackDark)
    {
        bool isDark = RootSessionGrid.ActualTheme == ElementTheme.Dark;
        string themeKey = isDark ? "Dark" : "Light";
        foreach (var md in Application.Current.Resources.MergedDictionaries)
        {
            if (md.ThemeDictionaries.TryGetValue(themeKey, out var tdObj) &&
                tdObj is ResourceDictionary td &&
                td.TryGetValue(key, out var val) &&
                val is Brush b)
            {
                return b;
            }
        }

        if (Application.Current.Resources.TryGetValue(key, out var topVal) && topVal is Brush topBrush)
        {
            return topBrush;
        }

        return new SolidColorBrush(isDark ? fallbackDark : fallbackLight);
    }

    private void ApplyTitleBarChromeTheme()
    {
        if (_isFullscreen)
        {
            AppTitleBar.Background = new SolidColorBrush(Windows.UI.Color.FromArgb(0x8C, 0x14, 0x18, 0x21));
            TitleBarBottomDivider.Background = new SolidColorBrush(Windows.UI.Color.FromArgb(0x28, 0xFF, 0xFF, 0xFF));
            RemoteHostTitleText.Foreground = new SolidColorBrush(Windows.UI.Color.FromArgb(0xF2, 0xF8, 0xFA, 0xFC));
        }
        else
        {
            AppTitleBar.Background = new SolidColorBrush(Windows.UI.Color.FromArgb(0x01, 0, 0, 0));
            TitleBarBottomDivider.Background = ResolveDividerBrush();
            RemoteHostTitleText.Foreground = ResolveThemeBrush(
                "TextFillColorPrimaryBrush",
                Windows.UI.Color.FromArgb(0xFF, 0x18, 0x1C, 0x24),
                Windows.UI.Color.FromArgb(0xFF, 0xF3, 0xF6, 0xFA));
        }

        UpdateTabSelectionStyles();
    }

    private void UpdateTabSelectionStyles()
    {
        bool isDark = RootSessionGrid.ActualTheme == ElementTheme.Dark;
        Brush activeBg;
        Brush hoverBg;
        Brush activeBorder;
        Brush dividerBrush;
        Brush activeFg;
        Brush hoverFg;
        Brush inactiveFg;

        if (_isFullscreen)
        {
            activeBg = new SolidColorBrush(Windows.UI.Color.FromArgb(0x88, 0x24, 0x2C, 0x3A));
            hoverBg = new SolidColorBrush(Windows.UI.Color.FromArgb(0x2C, 0x00, 0x00, 0x00));
            activeBorder = new SolidColorBrush(Windows.UI.Color.FromArgb(0x44, 0xFF, 0xFF, 0xFF));
            dividerBrush = new SolidColorBrush(Windows.UI.Color.FromArgb(0x30, 0xFF, 0xFF, 0xFF));
            activeFg = new SolidColorBrush(Windows.UI.Color.FromArgb(0xFF, 0xF8, 0xFA, 0xFC));
            hoverFg = new SolidColorBrush(Windows.UI.Color.FromArgb(0xF5, 0xFF, 0xFF, 0xFF));
            inactiveFg = new SolidColorBrush(Windows.UI.Color.FromArgb(0xD8, 0xE2, 0xE8, 0xF0));
        }
        else
        {
            activeBg = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0x26, 0xFF, 0xFF, 0xFF)
                : Windows.UI.Color.FromArgb(0xDC, 0xFF, 0xFF, 0xFF));
            hoverBg = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0x18, 0xFF, 0xFF, 0xFF)
                : Windows.UI.Color.FromArgb(0x12, 0x00, 0x00, 0x00));
            activeBorder = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0x30, 0xFF, 0xFF, 0xFF)
                : Windows.UI.Color.FromArgb(0x22, 0, 0, 0));
            dividerBrush = ResolveDividerBrush();
            activeFg = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0xFF, 0xF8, 0xFA, 0xFC)
                : Windows.UI.Color.FromArgb(0xFF, 0x0F, 0x17, 0x2A));
            hoverFg = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0xF0, 0xFF, 0xFF, 0xFF)
                : Windows.UI.Color.FromArgb(0xE6, 0x0F, 0x17, 0x2A));
            inactiveFg = new SolidColorBrush(isDark
                ? Windows.UI.Color.FromArgb(0xB8, 0xE2, 0xE8, 0xF0)
                : Windows.UI.Color.FromArgb(0xB8, 0x33, 0x41, 0x55));
        }

        SessionMenuTabFill.Fill = activeBg;
        SessionMenuTabStroke.Stroke = activeBorder;
        SessionMenuButton.Foreground = activeFg;

        var transparent = new SolidColorBrush(Colors.Transparent);
        int activeIdx = _hostStatus.ActiveDisplayIndex;

        foreach (var v in _tabVisuals)
        {
            bool active = v.DisplayIndex == activeIdx;
            double targetH = active ? 38.0 : 32.0;
            bool heightChanged = Math.Abs(v.RootGrid.Height - targetH) > 0.1;
            if (heightChanged)
            {
                v.RootGrid.Height = targetH;
            }

            v.FillPath.Fill = active ? activeBg : (v.IsHovered ? hoverBg : transparent);
            v.StrokePath.Stroke = active ? activeBorder : transparent;
            Brush fg = active ? activeFg : (v.IsHovered ? hoverFg : inactiveFg);
            v.Icon.Foreground = fg;
            v.TitleBlock.Foreground = fg;
            v.TitleBlock.FontWeight =
                active ? Microsoft.UI.Text.FontWeights.SemiBold : Microsoft.UI.Text.FontWeights.Normal;
            v.SwitchButton.Padding = active ? new Thickness(16, 0, 16, 0) : new Thickness(16, 0, 16, 2);
            Canvas.SetZIndex(v.RootGrid, active ? 5 : (v.IsHovered ? 2 : 1));
            if (heightChanged)
            {
                UpdateTabPathGeometries(v);
            }
        }

        foreach (var child in DisplayTabsPanel.Children)
        {
            if (child is Border sep && sep.Tag is ValueTuple<string, int> pair && pair.Item1 == "sep")
            {
                int leftIdx = pair.Item2;
                int pos = _renderedTabs.FindIndex(t => t.Index == leftIdx);
                bool nextIsActive = pos >= 0 && pos + 1 < _renderedTabs.Count &&
                                    _renderedTabs[pos + 1].Index == activeIdx;
                sep.Background = dividerBrush;
                sep.Visibility = (leftIdx == activeIdx || nextIsActive) ? Visibility.Collapsed : Visibility.Visible;
            }
        }

        UpdateDisplayMenuSelection();
    }

    private bool RestoreRememberedWindowSize(RemoteSessionWindowSize? remembered, bool recenter = true)
    {
        if (_appWindow == null || remembered is not { Width: >= 360, Height: >= 320 }) return false;

        var display = DisplayArea.GetFromWindowId(_appWindow.Id, DisplayAreaFallback.Primary);
        if (display == null) return false;
        var workArea = display.WorkArea;
        uint dpi = GetDpiForWindow(_hwnd);
        double scale = dpi > 0 ? dpi / 96.0 : 1;
        int width = (int)Math.Min(workArea.Width, Math.Round(remembered.Width * scale));
        int height = (int)Math.Min(workArea.Height, Math.Round(remembered.Height * scale));
        if (width <= 0 || height <= 0) return false;

        _appWindow.Resize(new SizeInt32(width, height));
        if (recenter)
            WindowManagerHelper.CenterWindowOnScreen(_appWindow, width, height);
        return true;
    }

    private void CaptureWindowPlacement()
    {
        if (!_sessionPlacementApplied || _isFullscreen || _appWindow?.Presenter is not OverlappedPresenter presenter) return;

        var state = presenter.State;
        if (state == OverlappedPresenterState.Maximized)
        {
            if (_lastWindowPlacement is { IsMaximized: false } placement)
                _lastWindowPlacement = placement with { IsMaximized = true };
            return;
        }

        if (state != OverlappedPresenterState.Restored) return;
        if (_lastWindowPlacement?.IsMaximized == true)
            _hasRememberedWindowSize = true;

        var size = _appWindow.Size;
        uint dpi = GetDpiForWindow(_hwnd);
        double scale = dpi > 0 ? dpi / 96.0 : 1;
        int width = (int)Math.Round(size.Width / scale);
        int height = (int)Math.Round(size.Height / scale);
        if (width >= 360 && height >= 320)
            _lastWindowPlacement = new RemoteSessionWindowSize(width, height) { IsMaximized = false };
    }

    private void TryAdaptWindowSizeToHostAspect(int hostW, int hostH, bool recenter, bool markAdapted)
    {
        if (!_sessionPlacementApplied || _isClosed || _appWindow == null || _hasRememberedWindowSize ||
            _isFullscreen || hostW < 64 || hostH < 64) return;
        if ((_viewQuarterTurns & 1) != 0) (hostW, hostH) = (hostH, hostW);

        if (_appWindow.Presenter is OverlappedPresenter op && op.State != OverlappedPresenterState.Restored)
        {
            _lastAutoSizedHostW = hostW;
            _lastAutoSizedHostH = hostH;
            if (markAdapted) _hasAdaptedToStreamAspect = true;
            return;
        }

        if (_lastAutoSizedHostW == hostW && _lastAutoSizedHostH == hostH && (!markAdapted || _hasAdaptedToStreamAspect))
        {
            return;
        }

        try
        {
            var displayArea = DisplayArea.GetFromWindowId(_appWindow.Id, DisplayAreaFallback.Primary);
            if (displayArea == null) return;

            var workArea = displayArea.WorkArea;
            uint dpi = _hwnd != IntPtr.Zero ? GetDpiForWindow(_hwnd) : 96u;
            double scale = dpi > 0 ? dpi / 96.0 : 1.0;

            double barDip = AppTitleBar.ActualHeight > 1 ? AppTitleBar.ActualHeight : 46.0;
            int titleBarPx = (int)Math.Round(barDip * scale);
            int minWpx = (int)Math.Ceiling((hostW < hostH ? 380.0 : 560.0) * scale);

            int maxClientWpx = Math.Max(minWpx, (int)Math.Floor(workArea.Width * 0.90));
            int maxVideoHpx = Math.Max(280,
                (int)Math.Floor(workArea.Height * 0.90) - titleBarPx - (int)Math.Round(16.0 * scale));

            double fitScale = Math.Min((double)maxClientWpx / hostW, (double)maxVideoHpx / hostH);
            double chosenScale = Math.Min(1.0, fitScale);

            int videoWpx = Math.Max(minWpx, (int)Math.Round(hostW * chosenScale));
            int videoHpx = Math.Max(240, (int)Math.Round((double)videoWpx * hostH / hostW));
            if (videoHpx > maxVideoHpx)
            {
                videoHpx = maxVideoHpx;
                videoWpx = Math.Max(minWpx, (int)Math.Round((double)videoHpx * hostW / hostH));
            }

            if (videoWpx > maxClientWpx)
            {
                videoWpx = maxClientWpx;
                videoHpx = Math.Max(240, (int)Math.Round((double)videoWpx * hostH / hostW));
            }

            _lastAutoSizedHostW = hostW;
            _lastAutoSizedHostH = hostH;
            if (markAdapted) _hasAdaptedToStreamAspect = true;

            int targetClientW = videoWpx;
            int targetClientH = videoHpx + titleBarPx;
            if (_hwnd != IntPtr.Zero &&
                GetWindowRect(_hwnd, out var wr) &&
                GetClientRect(_hwnd, out var cr) &&
                wr.Right > wr.Left && cr.Bottom > cr.Top)
            {
                int overheadW = Math.Max(0, (wr.Right - wr.Left) - (cr.Right - cr.Left));
                int overheadH = Math.Max(0, (wr.Bottom - wr.Top) - (cr.Bottom - cr.Top));
                int outerW = Math.Min(workArea.Width, targetClientW + overheadW);
                int outerH = Math.Min(workArea.Height, targetClientH + overheadH);
                int left = Math.Clamp(wr.Left, workArea.X, workArea.X + workArea.Width - outerW);
                int top = Math.Clamp(wr.Top, workArea.Y, workArea.Y + workArea.Height - outerH);
                SetWindowPos(_hwnd, IntPtr.Zero, left, top, outerW, outerH, SwpNoZOrder | SwpNoActivate);
            }
            else
            {
                _appWindow.ResizeClient(new SizeInt32(targetClientW, targetClientH));
            }

            if (recenter)
            {
                WindowManagerHelper.CenterWindowOnScreen(_appWindow, targetClientW, targetClientH);
            }

            DispatcherQueue.TryEnqueue(() =>
            {
                VerifyAndTrimVideoViewportAspect(hostW, hostH, recenter);
                UpdateVideoSwapChainSize();
                UpdateCachedVideoSurfaceBounds();
            });
        }
        catch
        {
        }
    }

    private void VerifyAndTrimVideoViewportAspect(int hostW, int hostH, bool recenter)
    {
        if (_isClosed || _isFullscreen || _hasRememberedWindowSize || _hwnd == IntPtr.Zero || _appWindow == null || hostW <= 0 || hostH <= 0)
            return;
        if (_lastAutoSizedHostW != hostW || _lastAutoSizedHostH != hostH) return;
        if (_appWindow.Presenter is OverlappedPresenter op && op.State != OverlappedPresenterState.Restored)
            return;

        double dipW = VideoSwapChainPanel.ActualWidth;
        double dipH = VideoSwapChainPanel.ActualHeight;
        if (dipW < 64 || dipH < 64) return;

        float scale = VideoSwapChainPanel.CompositionScaleX > 0.1f
            ? VideoSwapChainPanel.CompositionScaleX
            : (float)(VideoSwapChainPanel.XamlRoot?.RasterizationScale ?? 1.0);
        int curWpx = (int)Math.Round(dipW * scale);
        int curHpx = (int)Math.Round(dipH * scale);
        int desiredHpx = Math.Max(200, (int)Math.Round((double)curWpx * hostH / hostW));
        int deltaH = desiredHpx - curHpx;
        if (Math.Abs(deltaH) < 1) return;

        if (GetWindowRect(_hwnd, out var wr))
        {
            var displayArea = DisplayArea.GetFromWindowId(_appWindow.Id, DisplayAreaFallback.Primary);
            if (displayArea == null) return;
            var workArea = displayArea.WorkArea;
            int curWinW = wr.Right - wr.Left;
            int currentWinH = wr.Bottom - wr.Top;
            int newWinH = Math.Min((int)Math.Floor(workArea.Height * 0.90), Math.Max(320, currentWinH + deltaH));
            if (newWinH == currentWinH || newWinH <= 0) return;
            int top = Math.Clamp(wr.Top, workArea.Y, workArea.Y + workArea.Height - newWinH);
            SetWindowPos(_hwnd, IntPtr.Zero, wr.Left, top, curWinW, newWinH, SwpNoZOrder | SwpNoActivate);
            if (recenter)
            {
                WindowManagerHelper.CenterWindowOnScreen(_appWindow, curWinW, newWinH);
            }

            UpdateVideoSwapChainSize();
            UpdateCachedVideoSurfaceBounds();
        }
    }

    private void InitializeOsdShadowLayer()
    {
        OsdShadowPanel.Children.Clear();
        var shadowBrush = new SolidColorBrush(Windows.UI.Color.FromArgb(0xE8, 0, 0, 0));
        foreach (UIElement child in OsdTextPanel.Children)
        {
            if (child is TextBlock src)
            {
                OsdShadowPanel.Children.Add(new TextBlock
                {
                    FontSize = src.FontSize,
                    FontWeight = src.FontWeight,
                    Foreground = shadowBrush,
                    Visibility = src.Visibility,
                    IsHitTestVisible = false
                });
            }
        }
    }

    private void SyncOsdShadow()
    {
        int count = Math.Min(OsdTextPanel.Children.Count, OsdShadowPanel.Children.Count);
        for (int i = 0; i < count; i++)
        {
            if (OsdTextPanel.Children[i] is TextBlock src && OsdShadowPanel.Children[i] is TextBlock dst)
            {
                dst.Text = src.Text;
                dst.Visibility = src.Visibility;
            }
        }
    }

    private void PopulateFpsMenu()
    {
        int[] options = [OsmiumSettings.FollowHostFps, OsmiumSettings.LocalDisplayFps, .. OsmiumSettings.StreamFpsPresets];
        MenuSubFps.Items.Clear();
        foreach (int fps in options.Append(_fpsPreference).Distinct())
        {
            var item = new RadioMenuFlyoutItem
            {
                Text = fps switch
                {
                    OsmiumSettings.FollowHostFps => LocalizationService.GetString("Set_FpsFollowHost"),
                    OsmiumSettings.LocalDisplayFps => LocalizationService.GetString("Set_FpsLocalDisplay"),
                    _ => LocalizationService.Format("Settings_FrameRateFmt", fps)
                },
                GroupName = "FpsGroup",
                Tag = fps,
                IsChecked = fps == _fpsPreference
            };
            item.Click += FpsMenuItem_Click;
            MenuSubFps.Items.Add(item);
        }
    }

    private sealed record ScaleOption(string Label, int Percent, int TargetW, int TargetH);

    private static (int Width, int Height) ScaledVideoSize(int width, int height, double scale) =>
        (Math.Max(2, (int)Math.Round(width * scale) & ~1), Math.Max(2, (int)Math.Round(height * scale) & ~1));

    private static (int Width, int Height) FitVideoSize(int nativeW, int nativeH, int limitW, int limitH)
    {
        if (limitW <= 0 || limitH <= 0) return (nativeW, nativeH);
        if (nativeW != nativeH && (limitW < limitH) != (nativeW < nativeH))
            (limitW, limitH) = (limitH, limitW);
        return ScaledVideoSize(nativeW, nativeH,
            Math.Min(1, Math.Min((double)limitW / nativeW, (double)limitH / nativeH)));
    }

    private void RebuildScaleOptions(int nativeW, int nativeH)
    {
        bool prev = _isUpdatingUi;
        _isUpdatingUi = true;
        try
        {
            nativeW = nativeW > 0 ? nativeW : 1920;
            nativeH = nativeH > 0 ? nativeH : 1080;
            _lastScaleNativeW = nativeW;
            _lastScaleNativeH = nativeH;
            HostNativeResMenuItem.Text = LocalizationService.Format("Session_NativeResFmt", nativeW, nativeH);

            var opts = new List<ScaleOption>
            {
                new(LocalizationService.Format("Session_ScaleNativeFmt", nativeW, nativeH), 100, nativeW, nativeH)
            };

            int[] percents = [85, 75, 60, 50, 35];
            foreach (int pct in percents)
            {
                var (sw, sh) = ScaledVideoSize(nativeW, nativeH, pct / 100.0);
                if (sw < nativeW && sh < nativeH)
                {
                    opts.Add(new(LocalizationService.Format("Session_ScalePercentFmt", pct, sw, sh), pct, sw, sh));
                }
            }

            (int rw, int rh)[] presets = [(2560, 1440), (1920, 1080), (1600, 900), (1280, 720)];
            foreach (var (longSide, shortSide) in presets)
            {
                var (rw, rh) = nativeW < nativeH ? (shortSide, longSide) : (longSide, shortSide);
                var (fw, fh) = FitVideoSize(nativeW, nativeH, rw, rh);
                if (fw < nativeW && fh < nativeH &&
                    !opts.Any(o => o.TargetW == fw && o.TargetH == fh))
                {
                    opts.Add(new(LocalizationService.Format("Session_ScaleBoxFmt", rw, rh, fw, fh), 0, fw, fh));
                }
            }

            int selectedIdx = 0;
            if (_targetCustomWidth > 0 && _targetCustomHeight > 0)
            {
                var (fitW, fitH) = FitVideoSize(nativeW, nativeH, _targetCustomWidth, _targetCustomHeight);

                int matchIdx = -1;
                for (int i = 0; i < opts.Count; i++)
                {
                    if (Math.Abs(opts[i].TargetW - fitW) <= 8 && Math.Abs(opts[i].TargetH - fitH) <= 8)
                    {
                        matchIdx = i;
                        break;
                    }
                }

                if (matchIdx < 0 && (fitW < nativeW || fitH < nativeH))
                {
                    opts.Add(new(
                        LocalizationService.Format("Session_ScaleBoxFmt", _targetCustomWidth, _targetCustomHeight, fitW,
                            fitH), 0, fitW, fitH));
                    matchIdx = opts.Count - 1;
                }

                selectedIdx = matchIdx >= 0 ? matchIdx : 0;
            }
            else
            {
                for (int i = 0; i < opts.Count; i++)
                {
                    if (opts[i].Percent > 0 && opts[i].Percent == _targetScalePercent)
                    {
                        selectedIdx = i;
                        break;
                    }
                }
            }

            MenuSubResolution.Items.Clear();
            for (int i = 0; i < opts.Count; i++)
            {
                var item = new RadioMenuFlyoutItem
                {
                    Text = opts[i].Label,
                    GroupName = "ViewScaleGroup",
                    Tag = opts[i],
                    IsChecked = i == selectedIdx
                };
                item.Click += ViewScaleMenuItem_Click;
                MenuSubResolution.Items.Add(item);
            }
        }
        finally
        {
            _isUpdatingUi = prev;
        }
    }

    private void RefreshVideoParamsForRoute(bool verifiedRouteResponse = false)
    {
        int route = _latestStats.TransportRoute;
        if (_clientHandle == IntPtr.Zero || route <= 0 || route == _videoParamsRoute) return;

        bool usesRelay = route == 4;
        int hostRoute = _hostStatus.TransportRoute;
        bool hostReady = verifiedRouteResponse || (hostRoute > 0 && (hostRoute == 4) == usesRelay);
        if (!hostReady) return;

        int previousRoute = _videoParamsRoute;
        _videoParamsRoute = route;
        if (usesRelay != (previousRoute == 4))
            SendUpdatedVideoParams();
    }

    private int GetSessionBitrateLimitKbps()
    {
        int route = _latestStats.TransportRoute > 0 ? _latestStats.TransportRoute : _launchArgs.TransportRoute;
        return route == 4
            ? Math.Min(_maxBitrateKbps,
                Math.Max(500, App.Engine.Signaling.RelayBitrateLimitKbps(_launchArgs.SessionId)))
            : _maxBitrateKbps;
    }

    private void OnRelayBitrateChanged(string sessionId)
    {
        if (sessionId.Equals(_launchArgs.SessionId, StringComparison.OrdinalIgnoreCase))
            DispatcherQueue.TryEnqueue(() =>
            {
                if (!_isClosed) SendUpdatedVideoParams();
            });
    }

    private void SendUpdatedVideoParams()
    {
        if (_clientHandle == IntPtr.Zero) return;

        int nativeW = _hostStatus.NativeWidth > 0 ? _hostStatus.NativeWidth :
            _latestStats.NativeWidth > 0 ? _latestStats.NativeWidth : 1920;
        int nativeH = _hostStatus.NativeHeight > 0
            ? _hostStatus.NativeHeight
            : _latestStats.NativeHeight > 0 ? _latestStats.NativeHeight : 1080;
        bool useNative = _targetCustomWidth <= 0 || _targetCustomHeight <= 0;
        var (effW, effH) = FitVideoSize(nativeW, nativeH, _targetCustomWidth, _targetCustomHeight);
        int sendW = useNative ? 0 : effW;
        int sendH = useNative ? 0 : effH;

        var virtualDisplay = GetViewedSessionVirtualDisplay(_hostStatus);
        int bitrate = _autoAdjustBitrate
            ? OsmiumSettings.GetDefaultBitrateKbps(virtualDisplay?.Width ?? effW, virtualDisplay?.Height ?? effH,
                virtualDisplay?.RefreshRate ?? _currentFps, _enableYuv444)
            : _preferredBitrateKbps;
        _requestedBitrateKbps = Math.Clamp(bitrate, 500, GetSessionBitrateLimitKbps());
        int route = _latestStats.TransportRoute > 0 ? _latestStats.TransportRoute : _launchArgs.TransportRoute;
        if (route == 4)
            _requestedBitrateKbps = Math.Min(_requestedBitrateKbps,
                App.Engine.Signaling.RelayBitrateLimitKbps(_launchArgs.SessionId));

        App.Engine.Logging.Info(
            $"Client SendUpdatedVideoParams: send={sendW}x{sendH} (native={nativeW}x{nativeH}), fps={_currentFps}, bitrate={_requestedBitrateKbps}kbps, hdr={(_hostStatus.HostHdrEnabled && _enableHdr ? 1 : 0)}, yuv444={(_enableYuv444 ? 1 : 0)}");

        NativeMethods.Osmium_ClientUpdateVideoParams(
            _clientHandle,
            sendW,
            sendH,
            _currentFps,
            _requestedBitrateKbps,
            (_hostStatus.HostHdrEnabled && _enableHdr) ? 1 : 0,
            _enableYuv444 ? 1 : 0);
    }

    private void RefreshLocalMicList()
    {
        bool prev = _isUpdatingUi;
        _isUpdatingUi = true;
        try
        {
            var buf = new OsmiumAudioDeviceInfo[16];
            int count = NativeMethods.Osmium_EnumMicDevices(buf, buf.Length);
            _localMicDevices = buf.Take(count).ToList();

            MenuSubLocalMic.Items.Clear();
            int sel = -1;
            for (int i = 0; i < _localMicDevices.Count; i++)
            {
                var mic = _localMicDevices[i];
                if (!string.IsNullOrEmpty(_selectedLocalMicId) && mic.Id == _selectedLocalMicId)
                {
                    sel = i;
                }
                else if (sel < 0 && mic.IsDefault != 0)
                {
                    sel = i;
                }
            }

            if (_localMicDevices.Count == 0)
            {
                MenuSubLocalMic.Items.Add(new MenuFlyoutItem
                {
                    Text = LocalizationService.GetString("Session_NoLocalMic"),
                    IsEnabled = false
                });
                VirtualMicMenuItem.IsEnabled = false;
            }
            else
            {
                VirtualMicMenuItem.IsEnabled = true;
                int chosenIdx = Math.Max(0, sel);
                _selectedLocalMicId = _localMicDevices[chosenIdx].Id;

                for (int i = 0; i < _localMicDevices.Count; i++)
                {
                    var mic = _localMicDevices[i];
                    var item = new RadioMenuFlyoutItem
                    {
                        Text = mic.IsDefault != 0
                            ? LocalizationService.Format("Session_MicDefaultFmt", mic.Name)
                            : mic.Name,
                        GroupName = "LocalMicGroup",
                        Tag = mic.Id,
                        IsChecked = i == chosenIdx
                    };
                    item.Click += LocalMicMenuItem_Click;
                    MenuSubLocalMic.Items.Add(item);
                }
            }
        }
        finally
        {
            _isUpdatingUi = prev;
        }
    }

    private bool IsVirtualMouseEngagedNow => _mouseMode == 1;

    private bool UseHostCursorWithControllerMouse =>
        _mouseMode == 0 && App.Engine.SettingsService.Settings.ShowHostCursorWithControllerMouse;

    /// <summary>ControlMouseMode.hideHostCursor: 0 lets the host draw its cursor into the video.</summary>
    private int HideHostCursorFlag => IsVirtualMouseEngagedNow || UseHostCursorWithControllerMouse ? 0 : 1;

    private bool CanUseRemoteCursor
        => _isWindowFocused &&
           !_desktopPairRequested &&
           !DesktopPairTransitionBlocksPointer &&
           !_isClosed &&
           !_remoteSessionEnded &&
           !_userPausedVirtualCapture &&
           !_hostStatus.RequiresSecureDesktopInput &&
           !_linkInterrupted &&
           _clientHandle != IntPtr.Zero &&
           _openFlyoutCount == 0;

    private bool ShouldHideLocalVideoCursor
        => CanUseRemoteCursor && (IsVirtualMouseEngagedNow || UseHostCursorWithControllerMouse ||
           CurrentSmartMouseStatus is { Mode: SmartMouseMode.Confined } or
               { Mode: SmartMouseMode.Absolute, Visibility: SmartMouseVisibility.Hidden });

    private bool ShouldCaptureCursorNow
        => CanUseRemoteCursor &&
           IsSessionWindowForeground(out IntPtr fg) &&
           fg == _hwnd &&
           Volatile.Read(ref _rawMouseTarget) == _hwnd &&
           (IsVirtualMouseEngagedNow || (CurrentSmartMouseStatus is { Mode: SmartMouseMode.Relative } &&
               (_isCursorCaptured || CanBeginSmartMouseCapture())));

    private void SyncKeyboardHookAndCursorCapture(bool allowSmartMouseEntry = true)
    {
        if (_isClosed) return;

        if (IsWindowMinimizedOrHidden())
        {
            _isWindowFocused = false;
        }

        bool isForeground = IsSessionWindowForeground(out IntPtr fg);
        if (_hwnd != IntPtr.Zero && _isWindowFocused && isForeground && fg == _hwnd)
            EnsureRawInputRegistration();

        if (ShouldCaptureCursorNow)
        {
            if (allowSmartMouseEntry || IsVirtualMouseEngagedNow) EngageCursorCapture();
            ApplyRemoteCursorShapeToSurface();
        }
        else
        {
            var align = _smartMousePointerCaptured && CanUseRemoteCursor &&
                        isForeground && fg == _hwnd &&
                        CurrentSmartMouseStatus is { Mode: not SmartMouseMode.Relative, Visibility: SmartMouseVisibility.Visible } state
                ? state : null;
            ReleaseCursorCapture(manualPause: false);
            if (align != null) RestoreSmartMousePosition(align);
        }

        SyncSessionKeyboardCapture();
    }

    private void OnCoordinatorClientSessionEstablished(string sessionId, long startedAtUnixMs)
    {
        if (_isClosed || _remoteSessionEnded) return;
        if (!string.Equals(sessionId, _launchArgs.SessionId, StringComparison.Ordinal)) return;

        DispatcherQueue.TryEnqueue(() =>
        {
            if (_isClosed || _remoteSessionEnded || _sessionMutuallyEstablished) return;
            _sessionMutuallyEstablished = true;
            _sessionClock.Restart();
            UpdateOsdDisplay();
        });
    }

    private void NotifyClientReadyForMutualConfirm()
    {
        if (_isClosed || _remoteSessionEnded || _sessionMutuallyEstablished) return;

        if (Interlocked.Exchange(ref _clientConfirmSent, 1) == 0)
        {
            _lastConfirmRetryTickMs = Environment.TickCount64;
            _ = App.Engine.Coordinator.ConfirmClientSessionAsync(_launchArgs.SessionId);
        }

        if (App.Engine.Coordinator.IsClientSessionEstablished(_launchArgs.SessionId))
        {
            _sessionMutuallyEstablished = true;
            if (!_sessionClock.IsRunning)
            {
                _sessionClock.Restart();
            }
        }
    }

    private void OnCoordinatorClientSessionEnded(string sessionId, string reason)
    {
        if (_isClosed) return;
        // Other windows may be controlling other devices; only react to our own session.
        if (!string.Equals(sessionId, _launchArgs.SessionId, StringComparison.Ordinal)) return;
        DispatcherQueue.TryEnqueue(() => HandleRemoteSessionEnded(reason));
    }

    private static string BuildSessionEndedText(string? msg)
    {
        if (string.IsNullOrWhiteSpace(msg) || msg.Contains("Host ended", StringComparison.OrdinalIgnoreCase))
        {
            return LocalizationService.GetString("Session_EndedByHost");
        }

        string trimmed = msg.Trim();
        if (trimmed == "HOST_CAPTURE_INIT_FAILED")
        {
            return LocalizationService.GetString("Session_EndedHostCaptureFailed");
        }

        if (trimmed == "HOST_RELAY_BLOCKED")
        {
            return LocalizationService.GetString("Session_EndedHostRelayBlocked");
        }

        if (trimmed.StartsWith("HOST_HW_ENCODER_UNAVAILABLE", StringComparison.Ordinal))
        {
            string codec = ExtractEndedCodeArg(trimmed);
            return string.IsNullOrEmpty(codec)
                ? LocalizationService.GetString("Session_EndedHostHwEncoderUnavailable")
                : LocalizationService.Format("Session_EndedHostHwEncoderUnavailableFmt", codec);
        }

        if (trimmed.StartsWith("HOST_ENCODER_UNSUPPORTED", StringComparison.Ordinal))
        {
            string codec = ExtractEndedCodeArg(trimmed);
            return string.IsNullOrEmpty(codec)
                ? LocalizationService.GetString("Session_EndedHostEncoderUnsupported")
                : LocalizationService.Format("Session_EndedHostEncoderUnsupportedFmt", codec);
        }

        if (trimmed.StartsWith("HOST_ENCODER_INIT_FAILED", StringComparison.Ordinal))
        {
            string codec = ExtractEndedCodeArg(trimmed);
            return string.IsNullOrEmpty(codec)
                ? LocalizationService.GetString("Session_EndedHostEncoderFailed")
                : LocalizationService.Format("Session_EndedHostEncoderFailedFmt", codec);
        }

        return LocalizationService.Format("Session_EndedFmt", trimmed);
    }

    private static string ExtractEndedCodeArg(string code)
    {
        int idx = code.IndexOf(':');
        if (idx < 0 || idx + 1 >= code.Length) return string.Empty;
        string arg = code[(idx + 1)..].Trim();
        return string.Equals(arg, "AUTO", StringComparison.OrdinalIgnoreCase) ? string.Empty : arg;
    }

    private void HandleRemoteSessionEnded(string? msg)
    {
        if (_isClosed || _remoteSessionEnded) return;
        _remoteSessionEnded = true;
        string reason = BuildSessionEndedText(msg);
        App.Engine.Logging.Info(reason);
        App.Engine.Coordinator.ReportClientSessionFailure(_launchArgs.SessionId, msg ?? reason);
        Close();
    }
}
