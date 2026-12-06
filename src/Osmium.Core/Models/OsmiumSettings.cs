using System.Text.Json.Serialization;
using Osmium.Core.Network;

namespace Osmium.Core.Models;

public enum VideoCodecPreference
{
    Auto = 0,
    H264 = 1,
    Hevc = 2,
    Av1 = 3
}

public enum HardwarePreference
{
    Auto = 0,
    ForceHardware = 1,
    ForceSoftware = 2
}

public enum HostDisplayBehavior
{
    Unchanged = 0,
    Extend = 1,
    Primary = 2,
    Only = 3
}

public enum StreamWindowMode
{
    Fullscreen = 0,
    BorderlessWindowed = 1,
    Windowed = 2
}

public enum CaptureSysKeysMode
{
    Off = 0,
    FullscreenOnly = 1,
    Always = 2
}

public enum RemoteKeyboardMapping
{
    Physical,
    Layout
}

public enum AudioChannelConfig
{
    Stereo = 0,
    Surround51 = 1,
    Surround71 = 2
}

/// <summary>
/// How an outgoing remote session is allowed to reach the host.
/// </summary>
public enum RemoteConnectionMode
{
    /// <summary>Punch a direct path, fall back to the cloud relay when that fails.</summary>
    Auto = 0,

    /// <summary>Only peer-to-peer (LAN, public address or NAT hole punching); never use the relay.</summary>
    PunchOnly = 1,

    /// <summary>Only addresses that are directly reachable; no NAT hole punching and no relay.</summary>
    DirectOnly = 2,

    /// <summary>Always go through the cloud relay, never connect peer-to-peer.</summary>
    RelayOnly = 3
}

public enum UiWindowDisplayMode
{
    Windowed = 0,
    Maximized = 1,
    Fullscreen = 2
}

/// <summary>
/// How the remote picture is placed inside the session window (#9).
/// </summary>
public enum RemoteDisplayMode
{
    /// <summary>Keep the host aspect ratio and letterbox the extra space.</summary>
    Fit = 0,

    /// <summary>Fill the whole surface; the picture may be distorted.</summary>
    Stretch = 1,

    /// <summary>One host pixel per output pixel, clipped to the surface.</summary>
    Original = 2,
    Fill = 3,
    Expand = 4,
    Tile = 5
}

public enum AppThemePreference
{
    Light = 0,
    Dark = 1,
    System = 2
}

public enum OsdDetailLevel
{
    Compact = 0,
    Standard = 1,
    Detailed = 2
}

public enum NetworkOsdSize
{
    Small,
    Medium,
    Large
}

public enum RemoteMouseMode
{
    ControllerMouse = 0,
    VirtualMouse = 1,
    SmartMode = 2
}

public enum FileTransferDirection
{
    Bidirectional = 0,
    ControllerToHostOnly = 1,
    HostToControllerOnly = 2
}

public sealed class RecentSessionRecord
{
    public string DeviceId
    {
        get;
        set;
    } = string.Empty;

    public string Alias
    {
        get;
        set;
    } = string.Empty;

    public string? Remark { get; set; }

    public DateTimeOffset LastConnectedAt
    {
        get;
        set;
    } = DateTimeOffset.UtcNow;

    public string FormattedId => DeviceIdentity.FormatDeviceId(DeviceId);
    public string DisplayName => !string.IsNullOrWhiteSpace(Remark) ? Remark
        : !string.IsNullOrWhiteSpace(Alias) ? Alias : FormattedId;
}

public sealed class RemoteSessionProfile
{
    public int TargetWidth
    {
        get;
        set;
    }

    public int TargetHeight
    {
        get;
        set;
    }

    public int ScalePercent
    {
        get;
        set;
    } = 100;

    public int Fps
    {
        get;
        set;
    }

    public bool AutoAdjustBitrate
    {
        get;
        set;
    }

    public int BitrateKbps
    {
        get;
        set;
    }

    public bool EnableHdr
    {
        get;
        set;
    }

    public bool EnableYuv444
    {
        get;
        set;
    }

    public bool EnableVsync
    {
        get;
        set;
    }

    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public RemoteMouseMode? MouseMode
    {
        get;
        set;
    }

    public RemoteKeyboardMapping KeyboardMapping { get; set; }
    public bool PreferVirtualKeyboard { get; set; }

    public bool VirtualSpeaker
    {
        get;
        set;
    }

    public bool VirtualMic
    {
        get;
        set;
    }

    public string LocalMicDeviceId
    {
        get;
        set;
    } = string.Empty;

    public bool SharedClipboard
    {
        get;
        set;
    }

    public bool FileTransfer
    {
        get;
        set;
    }

    public int DisplayIndex
    {
        get;
        set;
    } = -1;

    public bool PrivacyScreen
    {
        get;
        set;
    }
}

public sealed record RemoteSessionWindowSize(int Width, int Height)
{
    public bool IsMaximized { get; init; } = true;
}

public sealed class OsmiumSettings
{
    public List<PortMappingRule> PortMappingRules { get; set; } = [];
    public int ParallelFileTransfers { get; set; } = 3;

    public const string FixedSignalingServerUrl = "wss://api.osmiumremote.org";
    public const int MinStreamFps = 10;
    public const int MaxStreamWidth = 8192;
    public const int MaxStreamHeight = 4320;
    public const int MaxStreamFps = 460;
    public const int FollowHostFps = -1;
    public const int LocalDisplayFps = -2;
    public static IReadOnlyList<int> StreamFpsPresets { get; } =
        Array.AsReadOnly<int>([30, 60, 90, 120, 144, 165, 240, 360, MaxStreamFps]);

    public static int ResolveStreamFps(int preference, int localHz = 0, int hostHz = 0)
    {
        int fps = preference switch
        {
            FollowHostFps => hostHz,
            LocalDisplayFps => hostHz > 0 ? Math.Min(localHz > 0 ? localHz : 60, hostHz) : localHz,
            _ => preference
        };
        return Math.Clamp(fps > 0 ? fps : 60, MinStreamFps, MaxStreamFps);
    }

    public string SignalingServerOverride
    {
        get;
        set;
    } = string.Empty;

    [JsonIgnore]
    public string SignalingServerUrl => string.IsNullOrWhiteSpace(SignalingServerOverride)
        ? FixedSignalingServerUrl
        : SignalingServerOverride.Trim();

    public string? LastAnnouncedUpdateVersion
    {
        get;
        set;
    }

    public List<string> DismissedAnnouncementIds
    {
        get;
        set;
    } = [];

    public int StunPortOverride
    {
        get;
        set;
    } = 0;

    [JsonIgnore] public bool AutoConnectSignaling => true;

    public RemoteConnectionMode ConnectionMode
    {
        get;
        set;
    } = RemoteConnectionMode.Auto;

    /// <summary>
    /// Legacy "relay only" flag, kept so settings written by older builds still load correctly.
    /// It is now a view onto <see cref="RemoteConnectionMode"/>.
    /// </summary>
    public bool RelayOnly
    {
        get => ConnectionMode == RemoteConnectionMode.RelayOnly;
        set
        {
            if (value)
            {
                ConnectionMode = RemoteConnectionMode.RelayOnly;
            }
            else if (ConnectionMode == RemoteConnectionMode.RelayOnly)
            {
                ConnectionMode = RemoteConnectionMode.Auto;
            }
        }
    }

    public bool ConservativeNatPunch
    {
        get;
        set;
    }

    public bool BypassLocalProxy
    {
        get;
        set;
    } = true;

    public bool EnableEncryption
    {
        get;
        set;
    } = true;

    public bool AllowRemoteControl
    {
        get;
        set;
    } = true;

    public const int DefaultLanPort = 47642;

    public bool AllowLanRemoteControl { get; set; }

    public int LanListenPort { get; set; } = DefaultLanPort;

    public bool AutomaticRelayFallback { get; set; } = true;

    public bool RequireApprovalDialog
    {
        get;
        set;
    } = false;

    /// <summary>
    /// Picture placement used by the controlling window. Remembered across
    /// sessions and switchable from the in-session menu (#9).
    /// </summary>
    public RemoteDisplayMode DisplayMode
    {
        get;
        set;
    } = RemoteDisplayMode.Fit;

    public bool FullscreenBarOnLeft { get; set; }

    /// <summary>
    /// Local playback volume of the remote audio, in percent. It only scales
    /// what this machine plays; the host keeps capturing audio unchanged.
    /// </summary>
    public int ClientOutputVolume
    {
        get;
        set;
    } = 100;

    public int HostDisplayIndex
    {
        get;
        set;
    } = 0;

    public HostDisplayBehavior HostDisplayBehavior { get; set; }

    public int HostMaxWidth
    {
        get;
        set;
    } = 0;

    public int HostMaxHeight
    {
        get;
        set;
    } = 0;

    public bool HostLimitVideoRates
    {
        get;
        set;
    }

    public bool HostFixedFrameRate
    {
        get;
        set;
    }

    public int HostMaxFps
    {
        get;
        set;
    } = 120;

    public int HostMaxBitrateKbps
    {
        get;
        set;
    } = 60000;

    public VideoCodecPreference HostCodec
    {
        get;
        set;
    } = VideoCodecPreference.Auto;

    public HardwarePreference HostEncoderMode
    {
        get;
        set;
    } = HardwarePreference.Auto;

    public bool HostCaptureAudio
    {
        get;
        set;
    } = true;

    public bool HostAllowInputControl
    {
        get;
        set;
    } = true;

    public bool HostCaptureCursor
    {
        get;
        set;
    } = true;

    public bool HostWakeDisplayOnConnect
    {
        get;
        set;
    } = true;

    public bool HostDisableEnergySaverDuringSession
    {
        get;
        set;
    } = true;

    public bool HostAllowPrivacyScreen
    {
        get;
        set;
    } = true;

    public bool HostUsePrivacyWallpaper
    {
        get;
        set;
    }

    public bool HostAllowRemoteDriverMgmt
    {
        get;
        set;
    } = true;

    public bool HostRequireDriverConfirm
    {
        get;
        set;
    } = false;

    public int SettingsSchemaVersion
    {
        get;
        set;
    } = 0;

    public int TargetWidth
    {
        get;
        set;
    } = 0;

    public int TargetHeight
    {
        get;
        set;
    } = 0;

    public int Fps
    {
        get;
        set;
    } = 60;

    public int BitrateKbps
    {
        get;
        set;
    } = 20000;

    public bool UnlockBitrate
    {
        get;
        set;
    } = false;

    public bool AutoAdjustBitrate
    {
        get;
        set;
    } = true;

    public int PacketSize
    {
        get;
        set;
    } = 1240;

    public StreamWindowMode WindowMode
    {
        get;
        set;
    } = StreamWindowMode.Windowed;

    public VideoCodecPreference VideoCodec
    {
        get;
        set;
    } = VideoCodecPreference.Auto;

    public HardwarePreference VideoDecoderMode
    {
        get;
        set;
    } = HardwarePreference.Auto;

    public string PreferredEncoderGpuId
    {
        get;
        set;
    } = string.Empty;

    public string PreferredEncoderGpuName
    {
        get;
        set;
    } = string.Empty;

    public string PreferredDecoderGpuId
    {
        get;
        set;
    } = string.Empty;

    public string PreferredDecoderGpuName
    {
        get;
        set;
    } = string.Empty;

    public bool EnableVsync
    {
        get;
        set;
    } = true;

    public bool EnableFramePacing
    {
        get;
        set;
    } = false;

    public bool EnableHdr
    {
        get;
        set;
    } = false;

    public bool EnableYuv444
    {
        get;
        set;
    } = false;

    public bool ShowPerformanceOverlay
    {
        get;
        set;
    } = false;

    public OsdDetailLevel OsdDetailLevel
    {
        get;
        set;
    } = OsdDetailLevel.Standard;

    public bool ShowNetworkOsd { get; set; }

    public NetworkOsdSize NetworkOsdSize { get; set; } = NetworkOsdSize.Medium;

    public int ClientScalePercent
    {
        get;
        set;
    } = 100;

    public bool ShowConnectionWarnings
    {
        get;
        set;
    } = true;

    public bool ShowConfigurationWarnings
    {
        get;
        set;
    } = true;

    public AudioChannelConfig AudioChannels
    {
        get;
        set;
    } = AudioChannelConfig.Stereo;

    public bool MuteHostSpeakers
    {
        get;
        set;
    } = false;

    public bool MuteOnFocusLoss
    {
        get;
        set;
    } = false;

    public string PreferredLocalMicDeviceId
    {
        get;
        set;
    } = string.Empty;

    public bool AbsoluteMouseMode
    {
        get;
        set;
    } = true;

    public RemoteMouseMode PreferredMouseMode
    {
        get;
        set;
    } = RemoteMouseMode.SmartMode;

    /// <summary>
    /// With the controller mouse, hide the local cursor over the video and let the host draw its
    /// cursor into the stream, so the pointer and dragged content move together.
    /// </summary>
    public bool ShowHostCursorWithControllerMouse
    {
        get;
        set;
    } = false;

    public bool AbsoluteTouchMode
    {
        get;
        set;
    } = true;

    public bool SwapMouseButtons
    {
        get;
        set;
    } = false;

    public bool ReverseScrollDirection
    {
        get;
        set;
    } = false;

    public CaptureSysKeysMode CaptureSysKeys
    {
        get;
        set;
    } = CaptureSysKeysMode.Always;

    public uint BossKeyModifiers { get; set; } = 7;
    public uint BossKeyVirtualKey { get; set; } = 0x42;

    public bool MultiController
    {
        get;
        set;
    } = true;

    public bool SwapFaceButtons
    {
        get;
        set;
    } = false;

    public bool GamepadMouse
    {
        get;
        set;
    } = true;

    public bool BackgroundGamepad
    {
        get;
        set;
    } = false;

    public UiWindowDisplayMode UiDisplayMode
    {
        get;
        set;
    } = UiWindowDisplayMode.Windowed;

    public AppThemePreference UiTheme
    {
        get;
        set;
    } = AppThemePreference.Light;

    public bool KeepAwake
    {
        get;
        set;
    } = true;

    public bool CloseToTray
    {
        get;
        set;
    } = false;

    public bool HideToTrayOnMinimize
    {
        get;
        set;
    } = false;

    public bool ShowLaunchAnimation
    {
        get;
        set;
    } = true;

    public bool HostNotifyOnConnect
    {
        get;
        set;
    } = true;

    public bool HostFlashTaskbarOnConnect
    {
        get;
        set;
    } = true;

    public bool HostLockWindowDuringRemote
    {
        get;
        set;
    } = false;

    public bool HostLockScreenAfterSession
    {
        get;
        set;
    } = false;

    public bool HostPopupWindowOnConnect
    {
        get;
        set;
    } = false;

    public bool HostPopupWindowOnlyNonSameAccount
    {
        get;
        set;
    } = false;

    public bool HostAllowFileTransfer
    {
        get;
        set;
    } = true;

    public bool HostAllowRemotePower
    {
        get;
        set;
    } = false;

    public bool HostAllowQuickLaunch
    {
        get;
        set;
    } = false;

    public bool EnableSharedClipboard
    {
        get;
        set;
    } = false;

    public bool SharedClipboardSyncImages
    {
        get;
        set;
    } = true;

    public int SharedClipboardMaxSizeMb
    {
        get;
        set;
    } = 8;

    public bool EnableFileTransfer
    {
        get;
        set;
    } = false;

    public FileTransferDirection FileTransferDirection
    {
        get;
        set;
    } = FileTransferDirection.Bidirectional;

    // Saved for compatibility with clipboard file transfers.
    public int FileTransferMaxSizeMb
    {
        get;
        set;
    } = 256;

    public bool AdvancedSettingsUnlocked
    {
        get;
        set;
    } = false;

    public int AdvStunProbeTimeoutMs
    {
        get;
        set;
    } = 3500;

    public int AdvP2pPunchTimeoutMs
    {
        get;
        set;
    } = 1800;

    public int AdvP2pMaxAttempts
    {
        get;
        set;
    } = 2;

    public int AdvKcpMode
    {
        get;
        set;
    } = 0;

    public int AdvKcpIntervalMs
    {
        get;
        set;
    } = 10;

    public int AdvKcpMinRtoMs
    {
        get;
        set;
    } = 20;

    public int AdvKcpWndSize
    {
        get;
        set;
    } = 128;

    public bool AdvRelayAutoUpgradeP2p
    {
        get;
        set;
    } = true;

    public int AdvRelayUpgradeInitialDelaySec
    {
        get;
        set;
    } = 1;

    public int AdvRelayUpgradeIntervalSec
    {
        get;
        set;
    } = 15;

    public int AdvRelayMaxVideoQueueKb
    {
        get;
        set;
    } = 512;

    public int AdvRelaySendWindowMaxKb
    {
        get;
        set;
    } = 1024;

    public int AdvRelayConnectTimeoutMs
    {
        get;
        set;
    } = 12000;

    public int AdvRelaySilenceTimeoutMs
    {
        get;
        set;
    } = 4000;

    public int AdvRelayMaxBitrateKbps
    {
        get;
        set;
    } = 16000;

    public int AdvSwapChainBufferCount
    {
        get;
        set;
    } = 2;

    public int AdvPresentSyncMode
    {
        get;
        set;
    } = 0;

    public int AdvSwDecodeThreads
    {
        get;
        set;
    } = 4;

    public bool AdvHostGpuZeroCopyEncode
    {
        get;
        set;
    } = true;

    public int AdvHostFecMode
    {
        get;
        set;
    } = 0;

    public int AdvHostCaptureMode
    {
        get;
        set;
    } = 0;

    public void ResetAdvancedSettingsToDefaults()
    {
        AdvStunProbeTimeoutMs = 3500;
        AdvP2pPunchTimeoutMs = 1800;
        AdvP2pMaxAttempts = 2;
        AdvKcpMode = 0;
        AdvKcpIntervalMs = 10;
        AdvKcpMinRtoMs = 20;
        AdvKcpWndSize = 128;
        AdvRelayAutoUpgradeP2p = true;
        AdvRelayUpgradeInitialDelaySec = 1;
        AdvRelayUpgradeIntervalSec = 15;
        AdvRelayMaxVideoQueueKb = 512;
        AdvRelaySendWindowMaxKb = 1024;
        AdvRelayConnectTimeoutMs = 12000;
        AdvRelaySilenceTimeoutMs = 4000;
        AdvRelayMaxBitrateKbps = 16000;
        AdvSwapChainBufferCount = 2;
        AdvPresentSyncMode = 0;
        AdvSwDecodeThreads = 4;
        AdvHostGpuZeroCopyEncode = true;
        AdvHostFecMode = 0;
        AdvHostCaptureMode = 0;
    }

    public bool HostAllowVirtualKeyboard { get; set; }

    public bool ShowSameAccountDevicesInSidebar
    {
        get;
        set;
    } = true;

    public bool ShowLocalDeviceInSidebar
    {
        get;
        set;
    } = true;

    public HashSet<string> HiddenSidebarDeviceIds
    {
        get;
        set;
    } = new(StringComparer.Ordinal);

    public string Language
    {
        get;
        set;
    } = "auto";

    public List<RecentSessionRecord> RecentSessions
    {
        get;
        set;
    } = [];

    public Dictionary<string, RemoteSessionProfile> RemoteSessionProfiles
    {
        get;
        set;
    } = new(StringComparer.Ordinal);

    public Dictionary<string, RemoteSessionWindowSize> RemoteSessionWindowSizes { get; set; } = new();

    public static int GetDefaultBitrateKbps(int width, int height, int fps, bool yuv444 = false)
    {
        int effW = width > 0 ? width : 1920;
        int effH = height > 0 ? height : 1080;
        double fpsFactor = (fps <= 60 ? fps : Math.Sqrt(fps / 60.0) * 60.0) / 30.0;
        long pixels = (long)Math.Max(1, effW) * Math.Max(1, effH);
        (long px, double factor)[] table =
        [
            (640L * 360L, 1.0),
            (854L * 480L, 2.0),
            (1280L * 720L, 5.0),
            (1920L * 1080L, 10.0),
            (2560L * 1440L, 20.0),
            (3840L * 2160L, 40.0),
            (5120L * 2880L, 65.0),
            (7680L * 4320L, 120.0)
        ];

        double resFactor = table[^1].factor;
        for (int i = 0; i < table.Length; i++)
        {
            if (pixels == table[i].px)
            {
                resFactor = table[i].factor;
                break;
            }

            if (pixels < table[i].px)
            {
                if (i == 0)
                {
                    resFactor = table[0].factor;
                }
                else
                {
                    double t = (double)(pixels - table[i - 1].px) / (table[i].px - table[i - 1].px);
                    resFactor = table[i - 1].factor + t * (table[i].factor - table[i - 1].factor);
                }

                break;
            }
        }

        if (yuv444) resFactor *= 2.0;

        return Math.Clamp((int)Math.Round(resFactor * fpsFactor) * 1000, 1000, 500000);
    }
}
