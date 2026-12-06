#include "OsmiumNative.h"
#include "OsmiumCommon.h"
#include "AdvancedTuning.h"
#include "OsmiumProtocol.h"
#include "VideoDecodeGate.h"
#include "VideoKeyframeRepair.h"
#include "WanVideoPolicy.h"
#include "OsmiumFec.h"
#include "OsmiumTransport.h"
#include "DriverSetupHelper.h"
#include "GpuAdapterHelper.h"
#include "UsbIpVirtualDevices.h"
#include "VirtualDisplayManager.h"
#include "HostSystemAgent.h"
#include "HostCapture.h"
#include "HostPrivacyScreen.h"
#include "HostVideoEncoder.h"
#include "HostAudioCapture.h"
#include "HostInputInjector.h"
#include "HostTextFocus.h"
#include "ClientVideoDecoder.h"
#include "ClientAudioPlayer.h"
#include "ClientMicCapture.h"
#include "ClientInputCapture.h"

#include <SDL3/SDL.h>

extern "C" {
#include <libavutil/log.h>
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <objbase.h>
#include <sstream>
#include <thread>
#include <timeapi.h>
#include <vector>

#pragma comment(lib, "winmm.lib")

using namespace osmium;

namespace
{
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

    class ScopedHighResTimer
    {
    public:
        ScopedHighResTimer()
        {
            m_PeriodActive = (timeBeginPeriod(1) == TIMERR_NOERROR);
            m_Timer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!m_Timer)
            {
                m_Timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
        }

        ~ScopedHighResTimer()
        {
            if (m_Timer)
            {
                CloseHandle(m_Timer);
                m_Timer = nullptr;
            }
            if (m_PeriodActive)
            {
                timeEndPeriod(1);
                m_PeriodActive = false;
            }
        }

        ScopedHighResTimer(const ScopedHighResTimer&) = delete;
        ScopedHighResTimer& operator=(const ScopedHighResTimer&) = delete;

        void WaitUntilUs(uint64_t targetUs) const
        {
            uint64_t nowUs = NowMicros();
            if (nowUs >= targetUs) return;

            uint64_t remUs = targetUs - nowUs;
            if (remUs > 1000ULL)
            {
                uint64_t sleepUs = remUs - 800ULL;
                if (m_Timer)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>(sleepUs * 10ULL);
                    if (SetWaitableTimer(m_Timer, &due, 0, nullptr, nullptr, FALSE))
                    {
                        WaitForSingleObject(m_Timer, static_cast<DWORD>(sleepUs / 1000ULL + 5ULL));
                    }
                }
                else
                {
                    DWORD ms = static_cast<DWORD>(sleepUs / 1000ULL);
                    if (ms > 0) Sleep(ms);
                }
            }

            while (NowMicros() < targetUs)
            {
                YieldProcessor();
            }
        }

    private:
        HANDLE m_Timer = nullptr;
        bool m_PeriodActive = false;
    };

    bool g_Initialized = false;
    std::atomic<bool> g_ClientStopRequested{false};
    std::atomic<bool> g_ClientOverlayToggleRequested{false};

    void FfmpegLogBridge(void*, int level, const char* fmt, va_list vl)
    {
        if (level > AV_LOG_WARNING) return;
        char buf[1024];
        vsnprintf(buf, sizeof(buf), fmt, vl);
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        {
            buf[--len] = '\0';
        }
        if (len > 0)
        {
            OSM_LOG_WARN("[FFmpeg] %s", buf);
        }
    }

    std::string EscapeJson(const char* raw)
    {
        if (!raw) return {};
        std::string out;
        out.reserve(strlen(raw) + 8);
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p; ++p)
        {
            char c = static_cast<char>(*p);
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else if (*p >= 0x20) out.push_back(c);
        }
        return out;
    }

    class ActionSeqDeduplicator
    {
    public:
        bool Accept(uint16_t seq)
        {
            if (seq == 0) return true;
            if (!m_HasSeq)
            {
                m_HasSeq = true;
                m_MaxSeq = seq;
                m_Window[0] = 1ULL;
                m_Window[1] = 0ULL;
                m_Window[2] = 0ULL;
                m_Window[3] = 0ULL;
                return true;
            }

            const int16_t diff = static_cast<int16_t>(seq - m_MaxSeq);
            if (diff == 0) return false;
            if (diff > 0)
            {
                const uint32_t shift = static_cast<uint32_t>(diff);
                if (shift >= 256U)
                {
                    m_Window[0] = 1ULL;
                    m_Window[1] = 0ULL;
                    m_Window[2] = 0ULL;
                    m_Window[3] = 0ULL;
                }
                else
                {
                    const uint32_t wordShift = shift / 64U;
                    const uint32_t bitShift = shift % 64U;
                    uint64_t next[4]{};
                    for (uint32_t i = 0; i < 4U; ++i)
                    {
                        if (i + wordShift < 4U)
                        {
                            next[i + wordShift] |= (m_Window[i] << bitShift);
                        }
                        if (bitShift > 0U && i + wordShift + 1U < 4U)
                        {
                            next[i + wordShift + 1U] |= (m_Window[i] >> (64U - bitShift));
                        }
                    }
                    memcpy(m_Window, next, sizeof(m_Window));
                    m_Window[0] |= 1ULL;
                }
                m_MaxSeq = seq;
                return true;
            }

            const uint32_t age = static_cast<uint32_t>(-static_cast<int32_t>(diff));
            if (age >= 256U) return false;
            const uint32_t wordIdx = age / 64U;
            const uint64_t mask = 1ULL << (age % 64U);
            if ((m_Window[wordIdx] & mask) != 0ULL) return false;
            m_Window[wordIdx] |= mask;
            return true;
        }


        bool IsNotNewerThan(uint16_t seq) const
        {
            return !m_HasSeq || static_cast<int16_t>(seq - m_MaxSeq) >= 0;
        }

    private:
        bool m_HasSeq = false;
        uint16_t m_MaxSeq = 0;
        uint64_t m_Window[4]{};
    };

    struct HostVideoSettings
    {
        int32_t width = 0;
        int32_t height = 0;
        int32_t fps = 60;
        int32_t bitrateKbps = 20000;
        bool hdr = false;
        bool yuv444 = false;

        bool operator==(const HostVideoSettings&) const = default;
    };

    HostVideoSettings ApplyHostVideoLimits(const OsmiumHostConfig& config, HostVideoSettings settings,
                                           int32_t route)
    {
        const auto limitDimension = [](int32_t value, int32_t limit)
        {
            if (limit <= 0) return std::max(0, value);
            return value > 0 ? std::min(value, limit) : limit;
        };
        constexpr int32_t supportedMaxFps = 240;
        constexpr int32_t supportedRelayMaxBitrateKbps = 16000;
        const int32_t supportedMaxBitrateKbps =
            route == static_cast<int32_t>(TransportRoute::CloudRelay)
                ? std::clamp(config.relayMaxBitrateKbps > 0 ? config.relayMaxBitrateKbps : supportedRelayMaxBitrateKbps,
                             500, supportedRelayMaxBitrateKbps)
                : 500000;
        const int32_t maxFps = std::clamp(config.maxFps > 0 ? config.maxFps : supportedMaxFps, 10, supportedMaxFps);
        const int32_t maxBitrateKbps = std::clamp(
            config.maxBitrateKbps > 0 ? config.maxBitrateKbps : supportedMaxBitrateKbps, 500, supportedMaxBitrateKbps);

        settings.width = limitDimension(settings.width, config.maxWidth);
        settings.height = limitDimension(settings.height, config.maxHeight);
        settings.fps = std::clamp(settings.fps > 0 ? settings.fps : HostVideoSettings{}.fps, 10, maxFps);
        settings.bitrateKbps = std::clamp(
            settings.bitrateKbps > 0 ? settings.bitrateKbps : HostVideoSettings{}.bitrateKbps,
            500, maxBitrateKbps);
        return settings;
    }

    struct HostSessionContext
    {
        OsmiumTransport* transport = nullptr;
        std::atomic<OsmiumTransport*> audioTransport{nullptr};
        std::mutex audioAttachMutex;
        OsmiumHostConfig config{};
        std::string preferredEncoderGpuId;
        std::wstring targetDisplayDeviceName;
        bool isExtendedDisplay = false;
        OsmiumClientConfig clientProfile{};
        OsmiumHostCallbacks callbacks{};

        HostCapture capture;
        HostPrivacyScreen privacyScreen;
        HostVideoEncoder encoder;
        HostAudioCapture audio;
        HostInputInjector injector;
        HostTextFocus textFocus;
        UsbIpVirtualDevices virtualUsb;
        HostSystemAgent systemAgent;
        ActionSeqDeduplicator actionDedup;

        std::atomic<uint8_t> audioQualityPreset{0};
        std::atomic<uint16_t> audioRequestedBitrateKbps{0};

        std::mutex cfgMutex;
        int32_t activeDisplayIndex = 0;
        HostVideoSettings requestedVideoSettings;
        HostVideoSettings videoSettings;
        bool lastHostHdr = false;
        int32_t mouseMode = 0;
        bool hideHostCursorInHostMode = true;
        bool smartEngaged = false;
        bool sessionLocked = false;
        bool secureDesktopActive = false;
        std::atomic<bool> desktopInputResetPending{false};
        bool virtualMouseRequested = false;
        bool virtualSpeakerRequested = false;
        bool virtualMicRequested = false;
        std::string lastActionMsg;
        uint32_t lastActionSeq = 0;
        std::string fatalEndReason;
        std::wstring privacyWallpaperPath;

        std::atomic<bool> allowPrivacyScreen{false};
        std::atomic<bool> captureUsesDuplication{false};
        std::atomic<bool> reconfigNeeded{false};
        std::atomic<bool> statusDirty{true};
        std::atomic<bool> displayCacheDirty{true};
        std::atomic<bool> driverCacheDirty{true};
        std::atomic<bool> idrRecoveryPending{true};
        std::atomic<uint64_t> lastKeyFrameEmitMs{0};
        std::atomic<uint64_t> lastIdrReqAcceptedMs{0};
        std::atomic<uint32_t> idrReqBurstCount{0};
        std::atomic<uint64_t> idrReqBurstWindowStartMs{0};
        std::atomic<bool> emergencyIdrShrinkPending{false};
        std::atomic<bool> clientSupportsFec{false};
        std::atomic<uint32_t> clientFeedbackRttMs{0};
        std::atomic<uint32_t> clientFeedbackLossPermille{0};
        std::atomic<uint64_t> clientFeedbackSeq{0};
        std::atomic<bool> bitrateLimitChanged{false};
        std::atomic<int32_t> congestionLevel{0};
        std::atomic<bool> stopFlag{false};

        struct CachedKeyFrame
        {
            uint32_t frameId = 0;
            proto::VideoCodecId codecId = proto::VideoCodecId::H264;
            uint16_t width = 0;
            uint16_t height = 0;
            uint8_t colorFlags = 0;
            uint64_t captureTimeUs = 0;
            size_t maxChunkPayload = proto::kMaxWanVideoChunkPayload;
            uint16_t totalChunks = 0;
            uint32_t totalRetransmittedChunks = 0;
            std::vector<uint8_t> data;
        };

        struct PendingKeyNackRequest
        {
            uint32_t frameId = 0;
            std::vector<uint16_t> chunkIndices;
        };

        std::mutex keyNackMutex;
        CachedKeyFrame lastKeyCache;
        std::deque<PendingKeyNackRequest> pendingKeyNacks;

        std::atomic<uint32_t> frameIdCounter{1};
        std::atomic<uint32_t> audioSeqCounter{1};
        std::atomic<uint64_t> bytesSentWindow{0};
        std::atomic<uint32_t> framesEncodedWindow{0};
        std::atomic<uint32_t> totalEncodedFrames{0};
        std::atomic<uint32_t> droppedFrames{0};

        std::atomic<int32_t> cachedNativeW{1920};
        std::atomic<int32_t> cachedNativeH{1080};
        std::atomic<int32_t> cachedStreamW{1920};
        std::atomic<int32_t> cachedStreamH{1080};
        std::atomic<bool> cachedHostHdr{false};
        std::atomic<bool> cachedPqHdr{false};
        std::atomic<bool> cachedYuv444{false};

        std::vector<OsmiumDisplayInfo> cachedDisplays;
        bool cachedHasUsb = false;
        uint64_t lastDisplayEnumMs = 0;
        uint64_t lastDriverProbeMs = 0;

        std::mutex statusMutex;
        std::condition_variable statusCv;

        std::mutex sysActionMutex;
        std::condition_variable sysActionCv;
        std::deque<int32_t> sysActionQueue;

        std::thread videoThread;
        std::thread recvThread;
        std::thread audioRecvThread;
        std::thread sysActionThread;
        std::thread statusThread;
    };

    void NotifyHostStatusDirty(HostSessionContext* ctx, bool refreshDisplays = false, bool refreshDriver = false)
    {
        if (!ctx) return;
        if (refreshDisplays) ctx->displayCacheDirty.store(true, std::memory_order_release);
        if (refreshDriver) ctx->driverCacheDirty.store(true, std::memory_order_release);
        ctx->statusDirty.store(true, std::memory_order_release);
        ctx->statusCv.notify_one();
    }

    void PushHostStatusJson(HostSessionContext* ctx)
    {
        if (!ctx || !ctx->transport || ctx->stopFlag.load()) return;

        const uint64_t nowMs = NowMillis();
        if (ctx->displayCacheDirty.exchange(false, std::memory_order_acq_rel) ||
            ctx->lastDisplayEnumMs == 0 || (nowMs - ctx->lastDisplayEnumMs) >= 10000ULL)
        {
            ctx->cachedDisplays = HostCapture::EnumerateDisplays();
            ctx->lastDisplayEnumMs = nowMs;
        }
        if (ctx->driverCacheDirty.exchange(false, std::memory_order_acq_rel) ||
            ctx->lastDriverProbeMs == 0 || (nowMs - ctx->lastDriverProbeMs) >= 30000ULL)
        {
            ctx->cachedHasUsb = UsbIpVirtualDevices::IsDriverAvailable();
            ctx->lastDriverProbeMs = nowMs;
        }

        const auto& displays = ctx->cachedDisplays;
        int32_t activeIdx = 0;
        int32_t nativeW = ctx->cachedNativeW.load(std::memory_order_relaxed);
        int32_t nativeH = ctx->cachedNativeH.load(std::memory_order_relaxed);
        int32_t streamW = ctx->cachedStreamW.load(std::memory_order_relaxed);
        int32_t streamH = ctx->cachedStreamH.load(std::memory_order_relaxed);
        HostVideoSettings video;
        bool hostHdrEnabled = ctx->cachedHostHdr.load(std::memory_order_relaxed);
        bool hdr = ctx->cachedPqHdr.load(std::memory_order_relaxed);
        bool yuv444 = ctx->cachedYuv444.load(std::memory_order_relaxed);
        int32_t mMode = 0;
        bool smartEng = false;
        bool vMouse = ctx->virtualUsb.IsVirtualMouseActive();
        bool vSpk = ctx->virtualUsb.IsVirtualSpeakerActive();
        bool vMic = ctx->virtualUsb.IsVirtualMicActive();
        bool locked = false;
        bool secureDesktop = false;
        bool hasUsb = ctx->cachedHasUsb;
        std::string lastAct;
        uint32_t lastActSeq = 0;

        {
            std::lock_guard<std::mutex> lock(ctx->cfgMutex);
            activeIdx = ctx->activeDisplayIndex;
            video = ctx->videoSettings;
            mMode = ctx->mouseMode;
            smartEng = ctx->smartEngaged;
            locked = ctx->sessionLocked;
            secureDesktop = ctx->secureDesktopActive;
            lastAct = ctx->lastActionMsg;
            lastActSeq = ctx->lastActionSeq;
        }

        for (const auto& d : displays)
        {
            if (d.index == activeIdx)
            {
                nativeW = d.width;
                nativeH = d.height;
                break;
            }
        }

        std::ostringstream oss;
        oss << "{\"activeDisplayIndex\":" << activeIdx
            << ",\"transportRoute\":" << ctx->transport->GetTransportRoute()
            << ",\"nativeWidth\":" << nativeW
            << ",\"nativeHeight\":" << nativeH
            << ",\"streamWidth\":" << streamW
            << ",\"streamHeight\":" << streamH
            << ",\"fps\":" << video.fps
            << ",\"bitrateKbps\":" << video.bitrateKbps
            << ",\"hostHdrEnabled\":" << (hostHdrEnabled ? "true" : "false")
            << ",\"hdr\":" << (hdr ? "true" : "false")
            << ",\"yuv444\":" << (yuv444 ? "true" : "false")
            << ",\"mouseMode\":" << mMode
            << ",\"virtualMouseEngaged\":" << ((mMode == 1 || (mMode == 2 && smartEng)) ? "true" : "false")
            << ",\"virtualMouseHardware\":" << (vMouse ? "true" : "false")
            << ",\"smartFullscreenEngaged\":" << (smartEng ? "true" : "false")
            << ",\"virtualSpeakerActive\":" << (vSpk ? "true" : "false")
            << ",\"virtualMicActive\":" << (vMic ? "true" : "false")
            << ",\"screenLocked\":" << (locked ? "true" : "false")
            << ",\"secureDesktopActive\":" << (secureDesktop ? "true" : "false")
            << ",\"hasUsbIpDriver\":" << (hasUsb ? "true" : "false")
            << ",\"allowRemoteDriverMgmt\":" << (ctx->config.allowRemoteDriverMgmt ? "true" : "false")
            << ",\"allowPrivacyScreen\":" << ((ctx->allowPrivacyScreen.load() && !ctx->isExtendedDisplay) ? "true" : "false")
            << ",\"privacyScreenActive\":" << (ctx->privacyScreen.IsActive() ? "true" : "false")
            << ",\"touchInput\":" << ((!locked && !secureDesktop && HostTouchInjector::IsSupported()) ? "true" : "false")
            << ",\"extendedDisplay\":" << (ctx->isExtendedDisplay ? "true" : "false")
            << ",\"lastAction\":\"" << EscapeJson(lastAct.c_str()) << "\""
            << ",\"lastActionSeq\":" << lastActSeq
            << ",\"displays\":[";

        std::vector<OsmiumDisplayInfo> reportedDisplays;
        if (ctx->isExtendedDisplay)
        {
            for (const auto& d : displays)
            {
                if (d.index == activeIdx)
                {
                    reportedDisplays.push_back(d);
                    break;
                }
            }
        }
        else
        {
            reportedDisplays = displays;
        }

        size_t maxDisp = std::min<size_t>(reportedDisplays.size(), 8);
        for (size_t i = 0; i < maxDisp; ++i)
        {
            const auto& d = reportedDisplays[i];
            std::ostringstream item;
            if (i > 0) item << ",";
            item << "{\"index\":" << d.index
                << ",\"width\":" << d.width
                << ",\"height\":" << d.height
                << ",\"refreshRate\":" << d.refreshRate
                << ",\"isPrimary\":" << (d.isPrimary ? "true" : "false")
                << ",\"name\":\"" << EscapeJson(d.name) << "\""
                << ",\"deviceName\":\"" << EscapeJson(d.deviceName) << "\"}";
            std::string itemStr = item.str();
            if (oss.str().size() + itemStr.size() + 4 > proto::kMaxVideoChunkPayload)
            {
                break;
            }
            oss << itemStr;
        }
        oss << "]}";

        std::string json = oss.str();
        std::vector<uint8_t> pkt(sizeof(proto::AppPacketHeader) + json.size());
        memset(pkt.data(), 0, sizeof(proto::AppPacketHeader));
        memcpy(pkt.data() + sizeof(proto::AppPacketHeader), json.data(), json.size());
        ctx->transport->SendEncrypted(proto::AppPacketType::HostStatusJson, pkt.data(), pkt.size());
    }

    void HostStatusLoop(HostSessionContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uint64_t lastPushMs = 0;
        bool lastPrivacyActive = false;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            {
                std::unique_lock<std::mutex> lock(ctx->statusMutex);
                ctx->statusCv.wait_for(lock, std::chrono::milliseconds(500), [ctx]
                {
                    return ctx->stopFlag.load(std::memory_order_acquire) ||
                        ctx->statusDirty.load(std::memory_order_acquire);
                });
            }
            if (ctx->stopFlag.load(std::memory_order_acquire)) break;

            const uint64_t nowMs = NowMillis();
            const bool privacyActive = ctx->privacyScreen.IsActive();
            if (ctx->statusDirty.exchange(false, std::memory_order_acq_rel) ||
                privacyActive != lastPrivacyActive ||
                lastPushMs == 0 ||
                (nowMs - lastPushMs) >= 2000ULL)
            {
                lastPrivacyActive = privacyActive;
                lastPushMs = nowMs;
                PushHostStatusJson(ctx);
            }
        }

        if (SUCCEEDED(hrCom)) CoUninitialize();
    }

    struct HostCursorSilhouette
    {
        int w = 0;
        int h = 0;
        int hotX = 0;
        int hotY = 0;
        int minX = 0;
        int maxX = -1;
        int minY = 0;
        int maxY = -1;
        int visibleCount = 0;
        double cx = 0.0;
        double cy = 0.0;
        std::vector<uint8_t> visible;
    };

    bool ExtractHostCursorSilhouette(HCURSOR hCursor, HostCursorSilhouette& out)
    {
        if (!hCursor) return false;
        ICONINFO ii{};
        if (!GetIconInfo(hCursor, &ii)) return false;

        int w = 0;
        int h = 0;
        BITMAP bm{};
        if (ii.hbmColor)
        {
            if (GetObjectW(ii.hbmColor, sizeof(bm), &bm) > 0)
            {
                w = bm.bmWidth;
                h = std::abs(bm.bmHeight);
            }
        }
        else if (ii.hbmMask)
        {
            if (GetObjectW(ii.hbmMask, sizeof(bm), &bm) > 0)
            {
                w = bm.bmWidth;
                h = std::abs(bm.bmHeight) / 2;
            }
        }

        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);

        if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;

        HDC hdcScreen = GetDC(nullptr);
        HDC hdcBlack = CreateCompatibleDC(hdcScreen);
        HDC hdcWhite = CreateCompatibleDC(hdcScreen);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        uint32_t* bitsBlack = nullptr;
        uint32_t* bitsWhite = nullptr;
        HBITMAP dibBlack = hdcBlack
            ? CreateDIBSection(hdcBlack, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bitsBlack), nullptr, 0)
            : nullptr;
        HBITMAP dibWhite = hdcWhite
            ? CreateDIBSection(hdcWhite, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bitsWhite), nullptr, 0)
            : nullptr;

        bool ok = false;
        if (hdcBlack && hdcWhite && dibBlack && dibWhite && bitsBlack && bitsWhite)
        {
            HGDIOBJ oldB = SelectObject(hdcBlack, dibBlack);
            HGDIOBJ oldW = SelectObject(hdcWhite, dibWhite);

            const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
            std::fill(bitsBlack, bitsBlack + n, 0x00000000u);
            std::fill(bitsWhite, bitsWhite + n, 0x00FFFFFFu);

            const BOOL d1 = DrawIconEx(hdcBlack, 0, 0, hCursor, w, h, 0, nullptr, DI_NORMAL);
            const BOOL d2 = DrawIconEx(hdcWhite, 0, 0, hCursor, w, h, 0, nullptr, DI_NORMAL);
            GdiFlush();

            if (d1 && d2)
            {
                out.w = w;
                out.h = h;
                out.hotX = static_cast<int>(ii.xHotspot);
                out.hotY = static_cast<int>(ii.yHotspot);
                out.visible.assign(n, 0);
                out.minX = w;
                out.minY = h;
                out.maxX = -1;
                out.maxY = -1;
                out.visibleCount = 0;
                double sumX = 0.0;
                double sumY = 0.0;

                for (int y = 0; y < h; ++y)
                {
                    for (int x = 0; x < w; ++x)
                    {
                        const uint32_t pb = bitsBlack[static_cast<size_t>(y) * w + x];
                        const uint32_t pw = bitsWhite[static_cast<size_t>(y) * w + x];
                        const int dr = static_cast<int>((pw >> 16) & 0xFF) - static_cast<int>((pb >> 16) & 0xFF);
                        const int dg = static_cast<int>((pw >> 8) & 0xFF) - static_cast<int>((pb >> 8) & 0xFF);
                        const int db = static_cast<int>(pw & 0xFF) - static_cast<int>(pb & 0xFF);

                        const bool inverted = (dr < -64) || (dg < -64) || (db < -64);
                        const int avgDiff = (std::max(0, dr) + std::max(0, dg) + std::max(0, db)) / 3;
                        const int alpha = 255 - std::clamp(avgDiff, 0, 255);

                        if (inverted || alpha >= 96)
                        {
                            out.visible[static_cast<size_t>(y) * w + x] = 1;
                            out.minX = std::min(out.minX, x);
                            out.maxX = std::max(out.maxX, x);
                            out.minY = std::min(out.minY, y);
                            out.maxY = std::max(out.maxY, y);
                            ++out.visibleCount;
                            sumX += x;
                            sumY += y;
                        }
                    }
                }

                if (out.visibleCount > 0)
                {
                    out.cx = sumX / static_cast<double>(out.visibleCount);
                    out.cy = sumY / static_cast<double>(out.visibleCount);
                    ok = true;
                }
            }

            SelectObject(hdcBlack, oldB);
            SelectObject(hdcWhite, oldW);
        }

        if (dibBlack) DeleteObject(dibBlack);
        if (dibWhite) DeleteObject(dibWhite);
        if (hdcBlack) DeleteDC(hdcBlack);
        if (hdcWhite) DeleteDC(hdcWhite);
        if (hdcScreen) ReleaseDC(nullptr, hdcScreen);
        return ok;
    }

    double ComputeCursorBoxIoU(const HostCursorSilhouette& a, const HostCursorSilhouette& b, bool flipB)
    {
        const int aBw = a.maxX - a.minX + 1;
        const int aBh = a.maxY - a.minY + 1;
        const int bBw = b.maxX - b.minX + 1;
        const int bBh = b.maxY - b.minY + 1;
        if (aBw <= 0 || aBh <= 0 || bBw <= 0 || bBh <= 0) return 0.0;

        constexpr int kGrid = 24;
        int inter = 0;
        int uni = 0;
        for (int gy = 0; gy < kGrid; ++gy)
        {
            const int ay = a.minY + (gy * aBh) / kGrid;
            const int by = b.minY + (gy * bBh) / kGrid;
            for (int gx = 0; gx < kGrid; ++gx)
            {
                const int ax = a.minX + (gx * aBw) / kGrid;
                const int bxOff = flipB ? (bBw - 1 - (gx * bBw) / kGrid) : ((gx * bBw) / kGrid);
                const int bx = b.minX + bxOff;
                const bool va = a.visible[static_cast<size_t>(ay) * a.w + ax] != 0;
                const bool vb = b.visible[static_cast<size_t>(by) * b.w + bx] != 0;
                if (va && vb) ++inter;
                if (va || vb) ++uni;
            }
        }
        return uni > 0 ? static_cast<double>(inter) / static_cast<double>(uni) : 0.0;
    }

    bool IsReverseArrowSilhouette(const HostCursorSilhouette& c, const HostCursorSilhouette& stdArrow)
    {
        const int aBw = stdArrow.maxX - stdArrow.minX + 1;
        const int aBh = stdArrow.maxY - stdArrow.minY + 1;
        const int cBw = c.maxX - c.minX + 1;
        const int cBh = c.maxY - c.minY + 1;
        if (aBw < 6 || aBh < 8 || cBw < 6 || cBh < 8) return false;

        // Only match against standard right-handed (top-left tip) system arrow.
        const double aRelX = static_cast<double>(stdArrow.hotX - stdArrow.minX) / std::max(1, aBw - 1);
        const double aRelY = static_cast<double>(stdArrow.hotY - stdArrow.minY) / std::max(1, aBh - 1);
        if (aRelX >= 0.45 || aRelY >= 0.35) return false;

        const double cRelX = static_cast<double>(c.hotX - c.minX) / std::max(1, cBw - 1);
        const double cRelY = static_cast<double>(c.hotY - c.minY) / std::max(1, cBh - 1);
        const double centroidRelX = (c.cx - c.minX) / std::max(1, cBw - 1);
        const double centroidRelY = (c.cy - c.minY) / std::max(1, cBh - 1);

        // Reverse arrow has hotspot near top-right with body extending down and left.
        if (cRelX < 0.70 || cRelX > 1.15 || cRelY < -0.15 || cRelY > 0.28) return false;
        if (centroidRelX > 0.72 || centroidRelX > cRelX - 0.14 || centroidRelY < 0.28) return false;

        const double aspect = static_cast<double>(cBw) / static_cast<double>(cBh);
        if (aspect < 0.32 || aspect > 1.35) return false;

        // Verify a narrow top-right tip widening below (rejects flat boxes/badges).
        const int topBandEnd = c.minY + std::max(2, cBh / 5);
        double topSumX = 0.0;
        int topCount = 0;
        int topRows = 0;
        int topSpanSum = 0;
        int maxRowSpan = 0;
        for (int y = c.minY; y <= c.maxY; ++y)
        {
            int rowMin = c.w;
            int rowMax = -1;
            for (int x = c.minX; x <= c.maxX; ++x)
            {
                if (c.visible[static_cast<size_t>(y) * c.w + x])
                {
                    rowMin = std::min(rowMin, x);
                    rowMax = std::max(rowMax, x);
                    if (y < topBandEnd)
                    {
                        topSumX += x;
                        ++topCount;
                    }
                }
            }
            if (rowMax >= rowMin)
            {
                const int span = rowMax - rowMin + 1;
                maxRowSpan = std::max(maxRowSpan, span);
                if (y < topBandEnd)
                {
                    topSpanSum += span;
                    ++topRows;
                }
            }
        }
        if (topCount == 0 || topRows == 0 || maxRowSpan < 5) return false;
        const double topMeanRelX = ((topSumX / topCount) - c.minX) / std::max(1, cBw - 1);
        const double topAvgSpan = static_cast<double>(topSpanSum) / static_cast<double>(topRows);
        if (topMeanRelX < 0.60 || topAvgSpan > 0.62 * static_cast<double>(maxRowSpan)) return false;

        const double iouMirror = ComputeCursorBoxIoU(c, stdArrow, true);
        const double iouNormal = ComputeCursorBoxIoU(c, stdArrow, false);
        return (iouMirror >= 0.48) && (iouMirror > iouNormal + 0.12);
    }

    uint16_t QueryHostStandardCursorId()
    {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor)
        {
            return proto::kCursorShapeHidden;
        }

        static constexpr uint16_t kStdCursorIds[] = {
            proto::kCursorShapeArrow, // 32512 IDC_ARROW
            32513,                    // IDC_IBEAM
            32514,                    // IDC_WAIT
            32515,                    // IDC_CROSS
            32516,                    // IDC_UPARROW
            32642,                    // IDC_SIZENWSE
            32643,                    // IDC_SIZENESW
            32644,                    // IDC_SIZEWE
            32645,                    // IDC_SIZENS
            32646,                    // IDC_SIZEALL
            32648,                    // IDC_NO
            32649,                    // IDC_HAND
            32650,                    // IDC_APPSTARTING
            32651,                    // IDC_HELP
            proto::kCursorShapePin,   // 32671 IDC_PIN
            proto::kCursorShapePerson // 32672 IDC_PERSON
        };

        HCURSOR hStdArrow = nullptr;
        for (const uint16_t id : kStdCursorIds)
        {
            HCURSOR hStd = LoadCursorW(nullptr, MAKEINTRESOURCEW(id));
            if (id == proto::kCursorShapeArrow) hStdArrow = hStd;
            if (hStd && ci.hCursor == hStd)
            {
                return id;
            }
        }

        struct CustomCursorCacheEntry
        {
            HCURSOR handle = nullptr;
            HCURSOR stdArrow = nullptr;
            uint64_t cachedAtMs = 0;
            uint16_t shapeId = proto::kCursorShapeArrow;
        };
        struct CachedStdSilhouette
        {
            HCURSOR handle = nullptr;
            uint16_t id = proto::kCursorShapeArrow;
            bool valid = false;
            HostCursorSilhouette sil;
        };

        static std::mutex s_CursorCacheMutex;
        static CustomCursorCacheEntry s_CustomCache[8]{};
        static size_t s_CustomCacheNext = 0;
        static CachedStdSilhouette s_StdSilhouettes[std::size(kStdCursorIds)]{};
        static uint64_t s_StdSilhouettesRefreshedAtMs = 0;

        std::lock_guard<std::mutex> lock(s_CursorCacheMutex);
        const uint64_t nowMs = GetTickCount64();
        for (const auto& e : s_CustomCache)
        {
            if (e.handle == ci.hCursor &&
                e.stdArrow == hStdArrow &&
                (nowMs - e.cachedAtMs) < 5000ULL)
            {
                return e.shapeId;
            }
        }

        uint16_t classified = proto::kCursorShapeArrow;
        HostCursorSilhouette cand{};
        if (ExtractHostCursorSilhouette(ci.hCursor, cand))
        {
            // Lazily refresh standard cursor silhouettes whenever handles change or cache ages out.
            const bool stdStale = (s_StdSilhouettesRefreshedAtMs == 0) ||
                                  ((nowMs - s_StdSilhouettesRefreshedAtMs) >= 10000ULL);
            for (size_t i = 0; i < std::size(kStdCursorIds); ++i)
            {
                HCURSOR hStd = LoadCursorW(nullptr, MAKEINTRESOURCEW(kStdCursorIds[i]));
                if (stdStale || s_StdSilhouettes[i].handle != hStd)
                {
                    s_StdSilhouettes[i].handle = hStd;
                    s_StdSilhouettes[i].id = kStdCursorIds[i];
                    s_StdSilhouettes[i].valid = hStd && ExtractHostCursorSilhouette(hStd, s_StdSilhouettes[i].sil);
                }
            }
            if (stdStale) s_StdSilhouettesRefreshedAtMs = nowMs;

            if (s_StdSilhouettes[0].valid && IsReverseArrowSilhouette(cand, s_StdSilhouettes[0].sil))
            {
                classified = proto::kCursorShapeReverseArrow;
            }
            else
            {
                // Also recognize private/copied clones of standard cursors (e.g. CopyCursor / non-shared LoadImage).
                const int cBw = cand.maxX - cand.minX + 1;
                const int cBh = cand.maxY - cand.minY + 1;
                const double cRelX = static_cast<double>(cand.hotX - cand.minX) / std::max(1, cBw - 1);
                const double cRelY = static_cast<double>(cand.hotY - cand.minY) / std::max(1, cBh - 1);
                const double cAspect = static_cast<double>(cBw) / std::max(1, cBh);

                double bestIoU = 0.88;
                for (const auto& stdItem : s_StdSilhouettes)
                {
                    if (!stdItem.valid) continue;
                    const int sBw = stdItem.sil.maxX - stdItem.sil.minX + 1;
                    const int sBh = stdItem.sil.maxY - stdItem.sil.minY + 1;
                    const double sRelX = static_cast<double>(stdItem.sil.hotX - stdItem.sil.minX) / std::max(1, sBw - 1);
                    const double sRelY = static_cast<double>(stdItem.sil.hotY - stdItem.sil.minY) / std::max(1, sBh - 1);
                    const double sAspect = static_cast<double>(sBw) / std::max(1, sBh);
                    const double aspectRatio = cAspect / std::max(1e-6, sAspect);

                    if (std::abs(cRelX - sRelX) > 0.15 || std::abs(cRelY - sRelY) > 0.15) continue;
                    if (aspectRatio < 0.75 || aspectRatio > 1.33) continue;

                    const double iou = ComputeCursorBoxIoU(cand, stdItem.sil, false);
                    if (iou >= bestIoU)
                    {
                        bestIoU = iou;
                        classified = stdItem.id;
                    }
                }
            }
        }

        s_CustomCache[s_CustomCacheNext] = {ci.hCursor, hStdArrow, nowMs, classified};
        s_CustomCacheNext = (s_CustomCacheNext + 1) % std::size(s_CustomCache);
        return classified;
    }

    void ApplyHostMouseModeLocked(HostSessionContext* ctx)
    {
        if (ctx->isExtendedDisplay)
        {
            ctx->virtualMouseRequested = false;
            ctx->injector.SetVirtualMousePreferred(false);
            ctx->capture.SetCaptureCursor(ctx->config.captureCursor != 0);
            return;
        }
        const bool restrictedInput = ctx->sessionLocked || ctx->secureDesktopActive;
        if (ctx->mouseMode == 2)
        {
            // Smart mode keeps the controller mouse (#40): a fullscreen app that
            // grabs the cursor must not switch the session to the host mouse.
            // The host cursor stays hidden so the client draws its own, and the
            // virtual HID mouse is never attached - attaching and detaching it
            // makes Windows play the USB connect/disconnect chime and adds
            // latency exactly when the cursor is pulled back out.
            ctx->virtualMouseRequested = false;
            ctx->injector.SetVirtualMousePreferred(false);
            const bool hideHostCursor = ctx->smartEngaged || ctx->hideHostCursorInHostMode;
            ctx->capture.SetCaptureCursor(restrictedInput || !hideHostCursor);
            return;
        }

        bool engageVirtual = !restrictedInput && (ctx->mouseMode == 1);
        ctx->virtualMouseRequested = engageVirtual;
        ctx->injector.SetVirtualMousePreferred(engageVirtual);

        bool shouldCaptureCursor = restrictedInput || engageVirtual || !ctx->hideHostCursorInHostMode;
        ctx->capture.SetCaptureCursor(shouldCaptureCursor);
    }

    void HostSysActionLoop(HostSessionContext* ctx)
    {
        while (!ctx->stopFlag.load())
        {
            int32_t action = 0;
            {
                std::unique_lock<std::mutex> lock(ctx->sysActionMutex);
                ctx->sysActionCv.wait_for(lock, std::chrono::milliseconds(150), [&]()
                {
                    return ctx->stopFlag.load() || !ctx->sysActionQueue.empty();
                });
                if (ctx->stopFlag.load()) break;
                if (ctx->sysActionQueue.empty()) continue;
                action = ctx->sysActionQueue.front();
                ctx->sysActionQueue.pop_front();
            }

            if (action == static_cast<int32_t>(proto::SystemActionId::EnablePrivacyScreen) ||
                action == static_cast<int32_t>(proto::SystemActionId::DisablePrivacyScreen))
            {
                if (!ctx->allowPrivacyScreen.load()) continue;
                std::string result;
                if (action == static_cast<int32_t>(proto::SystemActionId::DisablePrivacyScreen))
                {
                    ctx->privacyScreen.Hide();
                }
                else if (!ctx->privacyScreen.IsActive())
                {
                    std::wstring path;
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        path = ctx->privacyWallpaperPath;
                    }
                    if (!ctx->captureUsesDuplication.load() || !ctx->privacyScreen.
                                                                     Show(std::move(path), &ctx->stopFlag))
                    {
                        result = "PRIVACY_SCREEN_UNAVAILABLE";
                    }
                }
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = std::move(result);
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::SendCtrlAltDel))
            {
                bool ok = ctx->systemAgent.SendCtrlAltDel();
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = ok ? "SAS_SENT" : "SAS_NEEDS_ADMIN";
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::OpenTaskManager))
            {
                bool ok = ctx->systemAgent.OpenTaskManager();
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = ok ? "TASKMGR_OPENED" : "TASKMGR_FAILED";
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::InstallVirtualDrivers) ||
                action == static_cast<int32_t>(proto::SystemActionId::UninstallVirtualDrivers))
            {
                const bool isInstall = (action == static_cast<int32_t>(proto::SystemActionId::InstallVirtualDrivers));

                if (ctx->config.allowRemoteDriverMgmt == 0)
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    ctx->lastActionMsg = "DRIVER_MGMT_DISABLED";
                    ctx->statusDirty.store(true);
                    continue;
                }

                if (ctx->config.requireLocalDriverConfirm != 0 && ctx->callbacks.onConfirmDriverAction)
                {
                    int32_t allowed = ctx->callbacks.onConfirmDriverAction(isInstall ? 1 : 2);
                    if (allowed == 0)
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->lastActionMsg = "DRIVER_MGMT_DENIED";
                        ctx->statusDirty.store(true);
                        continue;
                    }
                }

                if (!isInstall)
                {
                    ctx->virtualUsb.StopAll();
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->virtualMouseRequested = false;
                        ctx->virtualSpeakerRequested = false;
                        ctx->virtualMicRequested = false;
                    }
                }

                bool ok = false;
                if (DriverSetupHelper::IsProcessElevated())
                {
                    ok = isInstall
                             ? (Osmium_InstallVirtualDrivers() != 0)
                             : (Osmium_UninstallVirtualDrivers() != 0);
                }
                else
                {
                    ok = DriverSetupHelper::RunElevatedSelfDriverOp(isInstall, 60000);
                }

                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                if (isInstall)
                {
                    ctx->lastActionMsg = ok ? "DRIVER_INSTALLED" : "DRIVER_INSTALL_FAILED";
                }
                else
                {
                    ctx->lastActionMsg = ok ? "DRIVER_UNINSTALLED" : "DRIVER_UNINSTALL_FAILED";
                }
                NotifyHostStatusDirty(ctx, false, true);
            }
        }
        ctx->privacyScreen.Hide();
    }

    struct FecFramePlan
    {
        struct Block
        {
            uint16_t start = 0;
            uint8_t dataCount = 0;
            uint8_t parityCount = 0;
        };

        std::vector<Block> blocks;
        std::vector<uint8_t> parity;
        size_t shardBytes = 0;
        size_t parityTotal = 0;
    };


    int ComputeFecPercent(bool isLanRoute, uint32_t lossPermille, bool isKeyFrame = true, int32_t congLevel = 0)
    {
        const int loss = static_cast<int>(std::min<uint32_t>(lossPermille, 1000U));
        if (isLanRoute)
        {
            return std::clamp(10 + (loss * 2) / 10, 10, 40);
        }
        if (isKeyFrame)
        {
            return std::clamp(20 + (loss * 25) / 100, 20, 45);
        }
        if (congLevel >= 2)
        {
            return std::clamp(12 + (loss * 8) / 100, 12, 20);
        }
        if (congLevel == 1)
        {
            return std::clamp(15 + (loss * 10) / 100, 15, 25);
        }
        return std::clamp(15 + (loss * 2) / 10, 15, 35);
    }

    void BuildFecParity(const std::vector<uint8_t>& frame, size_t totalChunks, size_t shardBytes, int percent,
                        int minParity, FecFramePlan& plan, std::vector<uint8_t>& padScratch)
    {
        constexpr size_t kFecMaxBlockData = 120;
        plan.blocks.clear();
        plan.shardBytes = shardBytes;
        plan.parityTotal = 0;
        if (totalChunks == 0 || shardBytes == 0) return;

        const size_t blockCount = (totalChunks + kFecMaxBlockData - 1) / kFecMaxBlockData;
        const size_t base = totalChunks / blockCount;
        const size_t rem = totalChunks % blockCount;
        size_t start = 0;
        for (size_t b = 0; b < blockCount; ++b)
        {
            const int k = static_cast<int>(base + (b < rem ? 1 : 0));
            const int m = std::min(std::max(minParity, (k * percent + 99) / 100), fec::kMaxBlockShards - k);
            plan.blocks.push_back({static_cast<uint16_t>(start), static_cast<uint8_t>(k), static_cast<uint8_t>(m)});
            plan.parityTotal += static_cast<size_t>(m);
            start += static_cast<size_t>(k);
        }
        plan.parity.resize(plan.parityTotal * shardBytes);

        const size_t lastIdx = totalChunks - 1;
        const size_t lastLen = frame.size() - lastIdx * shardBytes;
        const bool padLast = lastLen < shardBytes;
        if (padLast)
        {
            padScratch.assign(shardBytes, 0);
            memcpy(padScratch.data(), frame.data() + lastIdx * shardBytes, lastLen);
        }

        const uint8_t* dataPtrs[fec::kMaxBlockShards];
        uint8_t* parityPtrs[fec::kMaxBlockShards];
        size_t parityOffset = 0;
        for (const auto& blk : plan.blocks)
        {
            for (int i = 0; i < blk.dataCount; ++i)
            {
                const size_t ci = static_cast<size_t>(blk.start) + static_cast<size_t>(i);
                dataPtrs[i] = (padLast && ci == lastIdx) ? padScratch.data() : frame.data() + ci * shardBytes;
            }
            for (int j = 0; j < blk.parityCount; ++j)
            {
                parityPtrs[j] = plan.parity.data() + (parityOffset + static_cast<size_t>(j)) * shardBytes;
            }
            fec::Encode(dataPtrs, blk.dataCount, parityPtrs, blk.parityCount, shardBytes);
            parityOffset += blk.parityCount;
        }
    }

    void HostVideoLoop(HostSessionContext* ctx)
    {
        ScopedHighResTimer hiResTimer;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        ctx->injector.SetVirtualDevices(&ctx->virtualUsb);
        ctx->audio.SetVirtualDevices(&ctx->virtualUsb);

        int32_t activeFps = 60;
        int32_t configuredBitrateKbps = 20000;
        int32_t effectiveBitrateKbps = 20000;
        int32_t previousRoute = ctx->transport->GetTransportRoute();
        uint32_t previousMigration = ctx->transport->GetPathMigrationCount();
        bool pipelineInitialized = false;
        uint64_t lastFeedbackSeq = 0;
        uint64_t lastFeedbackMs = 0;
        uint32_t baselineRttMs = 0;
        uint32_t highRttMildStreak = 0;
        uint32_t highRttSevereStreak = 0;
        uint64_t lastCongestionCutMs = 0;
        int32_t wanLossEpisodeKbps = 0;
        uint32_t wanLossEpisodePermille = 0;
        uint32_t wanPathLossPermille = 0;
        uint64_t cleanSinceMs = 0;
        video::VideoBitrateProbe bitrateProbe;
        uint64_t lastBitrateReopenMs = 0;
        uint64_t lastDrainSkipMs = 0;
        uint64_t lastIdleEncodeMs = 0;
        video::WanPacketPacer wanPacer;
        int activeWanProfile = video::kWanFullProfile;
        int32_t drainSkipFrames = 0;
        bool lastPrivacyActivity = false;
        bool lastEncodedSecureDesktop = false;
        bool allowGpuEncoderInput =
            (GetAdvancedTuning().hostGpuZeroCopyEncode.load(std::memory_order_relaxed) != 0);
        std::string pipelineFailReason;


        auto reconfigurePipeline = [&](bool forceInitCapture, int32_t bitrateOverrideKbps = 0,
                                       bool allowProfileIncrease = false) -> bool
        {
            pipelineFailReason.clear();
            int dispIdx = 0;
            bool capCursor = false;
            HostVideoSettings settings;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                dispIdx = ctx->activeDisplayIndex;
                settings = ctx->videoSettings;
                ApplyHostMouseModeLocked(ctx);
                capCursor = ctx->virtualMouseRequested || !ctx->hideHostCursorInHostMode;
            }

            if (forceInitCapture || dispIdx != ctx->capture.GetDisplayIndex())
            {
                if (!ctx->capture.Initialize(dispIdx, capCursor, ctx->targetDisplayDeviceName))
                {
                    if (!ctx->isExtendedDisplay && dispIdx != 0 && ctx->capture.Initialize(0, capCursor))
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->activeDisplayIndex = 0;
                    }
                    else
                    {
                        pipelineFailReason = "HOST_CAPTURE_INIT_FAILED";
                        return false;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    ctx->activeDisplayIndex = ctx->capture.GetDisplayIndex();
                }
                ctx->injector.SetTargetDisplayRect(ctx->capture.GetDesktopRect());
                ctx->textFocus.SetDisplayRect(ctx->capture.GetDesktopRect());
            }

            ctx->injector.SetEnabled(ctx->config.allowInputControl != 0);
            ctx->capture.RefreshOutputHdrState();
            bool hostHdr = ctx->capture.IsOutputHdr();
            bool effectiveHdr = settings.hdr && hostHdr;
            ctx->lastHostHdr = hostHdr;

            int capW = ctx->capture.GetWidth();
            int capH = ctx->capture.GetHeight();

            int codecPref = ctx->clientProfile.codecPreference != 0
                                ? ctx->clientProfile.codecPreference
                                : ctx->config.codecPreference;


            auto* captureDevice = !effectiveHdr ? ctx->capture.GetDevice() : nullptr;
            const int32_t routeAtOpen = ctx->transport->GetTransportRoute();
            const bool isWanOrRelay =
                (routeAtOpen != static_cast<int32_t>(TransportRoute::LanIPv4));
            const bool isWanP2p =
                (routeAtOpen == static_cast<int32_t>(TransportRoute::P2pIPv4) ||
                 routeAtOpen == static_cast<int32_t>(TransportRoute::PublicIPv6));
            int32_t openBitrateKbps = settings.bitrateKbps;
            bool preserveCongestion = false;
            if (bitrateOverrideKbps > 0)
            {
                openBitrateKbps = bitrateOverrideKbps;
                preserveCongestion = true;
            }
            else if (!pipelineInitialized || routeAtOpen != previousRoute)
            {
                if (isWanP2p) openBitrateKbps = video::StartWanBitrateKbps(settings.bitrateKbps);
            }
            else
            {
                openBitrateKbps = std::min(settings.bitrateKbps, effectiveBitrateKbps);
                preserveCongestion = true;
            }
            openBitrateKbps = std::min(openBitrateKbps, settings.bitrateKbps);
            const int nextWanProfile = isWanP2p
                ? video::SelectWanVideoProfile(activeWanProfile, openBitrateKbps, allowProfileIncrease,
                                               settings.bitrateKbps)
                : video::kWanFullProfile;
            int maxW = settings.width;
            int maxH = settings.height;
            int outFps = settings.fps;
            const int hostRefreshHz = ctx->capture.GetRefreshRate();
            if (ctx->capture.HasDesktopDuplication() && hostRefreshHz >= 24 && outFps > hostRefreshHz)
            {
                OSM_LOG_INFO("Clamping host encode fps %d -> %d to match display refresh rate",
                             outFps, hostRefreshHz);
                outFps = hostRefreshHz;
            }
            if (nextWanProfile < video::kWanFullProfile)
            {
                const auto& profile = video::kWanVideoProfiles[nextWanProfile];
                const bool hasRequestedSize = maxW > 0 && maxH > 0;
                maxW = hasRequestedSize ? std::min(maxW, profile.width) : profile.width;
                maxH = hasRequestedSize ? std::min(maxH, profile.height) : profile.height;
                outFps = std::min(outFps, profile.fps);
            }
            int outW = capW;
            int outH = capH;
            if (maxW > 0 && maxH > 0 && (capW > maxW || capH > maxH))
            {
                const double scale = std::min(static_cast<double>(maxW) / capW,
                                              static_cast<double>(maxH) / capH);
                outW = std::max(256, static_cast<int>(capW * scale) & ~1);
                outH = std::max(144, static_cast<int>(capH * scale) & ~1);
            }
            if (!ctx->encoder.Initialize(capW, capH, outW, outH, outFps, openBitrateKbps, codecPref,
                                         ctx->config.encoderPreference, effectiveHdr, settings.yuv444, captureDevice,
                                         ctx->preferredEncoderGpuId, allowGpuEncoderInput && !effectiveHdr,
                                         isWanOrRelay))
            {
                pipelineFailReason = ctx->encoder.GetLastErrorCode();
                if (pipelineFailReason.empty()) pipelineFailReason = "HOST_ENCODER_INIT_FAILED";
                return false;
            }
            const bool acceptsNv12 = ctx->encoder.AcceptsNv12();
            ctx->capture.SetNv12OutputSize(acceptsNv12 ? ctx->encoder.GetOutWidth() : 0,
                                           acceptsNv12 ? ctx->encoder.GetOutHeight() : 0,
                                           ctx->encoder.GetD3dInputDevice());
            if (isWanP2p && (!pipelineInitialized || nextWanProfile != activeWanProfile))
            {
                OSM_LOG_INFO("WAN stream profile: %dx%d @ %d fps, target %d kbps",
                             ctx->encoder.GetOutWidth(), ctx->encoder.GetOutHeight(), outFps, openBitrateKbps);
            }
            activeWanProfile = nextWanProfile;
            activeFps = outFps;
            configuredBitrateKbps = settings.bitrateKbps;
            effectiveBitrateKbps = openBitrateKbps;
            pipelineInitialized = true;
            if (!preserveCongestion)
            {
                ctx->congestionLevel.store(0, std::memory_order_relaxed);
                cleanSinceMs = 0;
                bitrateProbe.Reset(NowMillis());
            }
            drainSkipFrames = 0;
            ctx->cachedNativeW.store(capW, std::memory_order_relaxed);
            ctx->cachedNativeH.store(capH, std::memory_order_relaxed);
            ctx->cachedStreamW.store(ctx->encoder.GetOutWidth(), std::memory_order_relaxed);
            ctx->cachedStreamH.store(ctx->encoder.GetOutHeight(), std::memory_order_relaxed);
            ctx->cachedHostHdr.store(hostHdr, std::memory_order_relaxed);
            ctx->cachedPqHdr.store(ctx->encoder.IsPqHdrActive(), std::memory_order_relaxed);
            ctx->cachedYuv444.store(ctx->encoder.IsYuv444Active(), std::memory_order_relaxed);
            NotifyHostStatusDirty(ctx, true, false);
            return true;
        };

        if (!reconfigurePipeline(true))
        {
            const std::string failReason = pipelineFailReason.empty()
                                               ? "HOST_ENCODER_INIT_FAILED"
                                               : pipelineFailReason;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->fatalEndReason = failReason;
            }
            if (ctx->callbacks.onEnded)
            {
                ctx->callbacks.onEnded(-1, failReason.c_str());
            }
            return;
        }

        if (ctx->config.captureAudio)
        {
            ctx->audio.Start([ctx](const uint8_t* opusData, int bytes, int sampleCount,
                                   uint64_t captureTimeUs, uint8_t audioFlags,
                                   const uint8_t* prevOpusData, int prevBytes)
            {
                if (ctx->stopFlag.load(std::memory_order_acquire) || bytes <= 0 || bytes > 1350) return;
                OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
                if (!audioTx || !audioTx->IsConnected())
                {
                    audioTx = ctx->transport;
                }
                if (!audioTx || !audioTx->IsConnected()) return;

                const int safeRedBytes = (prevOpusData && prevBytes > 0 && (bytes + prevBytes) <= 1350)
                                             ? prevBytes
                                             : 0;
                uint8_t pkt[sizeof(proto::AudioFrameHeader) + 1400];
                auto* hdr = reinterpret_cast<proto::AudioFrameHeader*>(pkt);
                memset(hdr, 0, sizeof(*hdr));
                hdr->hdr.flags = safeRedBytes > 0
                                     ? audioFlags
                                     : static_cast<uint8_t>(audioFlags & ~proto::kAudioFlagHasPrevRedundant);
                hdr->sequence = ctx->audioSeqCounter.fetch_add(1, std::memory_order_relaxed);
                hdr->captureTimeUs = captureTimeUs;
                hdr->sampleRate = 48000;
                hdr->channels = 2;
                hdr->codecFlags = proto::kAudioCodecFlagOpusAudioMode;
                hdr->sampleCount = static_cast<uint16_t>(sampleCount);
                hdr->payloadBytes = static_cast<uint16_t>(bytes);
                hdr->redundantBytes = static_cast<uint16_t>(safeRedBytes);
                memcpy(pkt + sizeof(proto::AudioFrameHeader), opusData, static_cast<size_t>(bytes));
                if (safeRedBytes > 0)
                {
                    memcpy(pkt + sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes),
                           prevOpusData,
                           static_cast<size_t>(safeRedBytes));
                }
                audioTx->SendEncrypted(
                    proto::AppPacketType::AudioFrame,
                    pkt,
                    sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes) + static_cast<size_t>(safeRedBytes));
            });
        }

        if (ctx->virtualMouseRequested)
        {
            ctx->virtualUsb.SetVirtualMouseEnabled(true);
        }

        uint64_t lastStatsMs = NowMillis();
        uint64_t lastMonitorTickMs = 0;
        uint64_t lastCursorShapePollMs = 0;
        int32_t lastSentCursorShapeId = -1;
        uint64_t lastEncodedPacketMs = NowMillis();
        uint64_t lastEncoderRecoverMs = 0;
        uint32_t consecutiveEncodeErrors = 0;
        uint32_t consecutiveEmptyEncodes = 0;
        double avgEncodeMs = 0.0;
        struct StageTiming
        {
            uint64_t sumUs = 0;
            uint64_t maxUs = 0;
            uint32_t samples = 0;

            void Record(uint64_t elapsedUs)
            {
                sumUs += elapsedUs;
                maxUs = std::max(maxUs, elapsedUs);
                ++samples;
            }

            double MeanMs() const { return samples ? sumUs / (1000.0 * samples) : 0.0; }
            double MaxMs() const { return maxUs / 1000.0; }
        } captureTiming, encodeTiming, sendTiming;
        uint32_t freshCaptureCount = 0;
        uint64_t lastTimingMs = lastStatsMs;
        uint32_t lastTimingEncodedFrames = 0;
        uint32_t timingIdrCount = 0;
        uint32_t timingKeyNackRetx = 0;
        uint32_t timingVideoSendFailures = 0;
        uint64_t probeTrafficBytes = 0;
        uint64_t lastProbeTrafficMs = lastStatsMs;
        uint64_t lastVideoSendFailureMs = 0;
        uint32_t timingFecParity = 0;
        size_t timingMaxFrameBytes = 0;
        size_t timingMaxKeyBytes = 0;
        CapturedFrame capFrame;
        std::vector<EncodedPacket> encodedPackets;
        FecFramePlan fecPlan;
        std::vector<uint8_t> fecPadScratch;
        std::vector<uint8_t> chunkBuf;
        chunkBuf.reserve(sizeof(proto::VideoChunkHeader) + proto::kMaxRelayVideoChunkPayload);

        NotifyHostStatusDirty(ctx, true, true);
        uint64_t nextFrameDeadlineUs = NowMicros();

        auto paceWanPacket = [&](size_t appPayloadBytes, uint64_t paceRateKbps, bool ipv6)
        {
            hiResTimer.WaitUntilUs(wanPacer.nextSendUs);
            const uint64_t ipUdpBytes = ipv6 ? 48ULL : 28ULL;
            const uint64_t wireBytes = appPayloadBytes + sizeof(proto::EncryptedFrameHeader) + ipUdpBytes;
            wanPacer.ScheduleNext(NowMicros(), wireBytes, paceRateKbps);
        };

        auto sendVideoPacket = [&](proto::AppPacketType type) -> bool
        {
            if (ctx->transport->SendEncrypted(type, chunkBuf.data(), chunkBuf.size()))
            {
                ctx->bytesSentWindow.fetch_add(chunkBuf.size());
                probeTrafficBytes += chunkBuf.size();
                return true;
            }
            ++timingVideoSendFailures;
            lastVideoSendFailureMs = NowMillis();
            return false;
        };

        while (!ctx->stopFlag.load())
        {
            uint64_t loopStartUs = NowMicros();

            if (ctx->reconfigNeeded.exchange(false))
            {
                reconfigurePipeline(false);
                consecutiveEncodeErrors = 0;
                consecutiveEmptyEncodes = 0;
                lastEncodedPacketMs = NowMillis();
            }

            bool wantVirtMouse = false;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                wantVirtMouse = ctx->virtualMouseRequested;
            }
            if (wantVirtMouse && !ctx->virtualUsb.IsVirtualMouseActive())
            {
                if (ctx->virtualUsb.SetVirtualMouseEnabled(true))
                {
                    NotifyHostStatusDirty(ctx);
                }
            }
            // The virtual HID mouse is intentionally never detached here (#40):
            // unplugging it makes Windows play the "USB device disconnected"
            // chime every time the session leaves the host mouse mode, and the
            // next attach adds noticeable latency. It is torn down with the
            // session instead.
            if (!wantVirtMouse && ctx->virtualUsb.IsVirtualMouseActive())
            {
                // ... but any button held by the virtual mouse is released, so
                // the host never keeps a button stuck down.
                ctx->virtualUsb.ReleaseVirtualMouseButtons();
            }

            uint64_t nowMs = NowMillis();
            const int32_t route = ctx->transport->GetTransportRoute();
            const uint32_t migration = ctx->transport->GetPathMigrationCount();
            if (route != previousRoute || migration != previousMigration)
            {
                const bool relayChanged = (route == static_cast<int32_t>(TransportRoute::CloudRelay)) !=
                                          (previousRoute == static_cast<int32_t>(TransportRoute::CloudRelay));
                const bool lanChanged = (route == static_cast<int32_t>(TransportRoute::LanIPv4)) !=
                                        (previousRoute == static_cast<int32_t>(TransportRoute::LanIPv4));
                previousRoute = route;
                previousMigration = migration;
                if (relayChanged || lanChanged)
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    ctx->videoSettings = ApplyHostVideoLimits(ctx->config, ctx->requestedVideoSettings, route);
                    ctx->reconfigNeeded.store(true);
                }
                NotifyHostStatusDirty(ctx);
                baselineRttMs = highRttSevereStreak = highRttMildStreak = 0;
                wanLossEpisodeKbps = 0;
                wanLossEpisodePermille = wanPathLossPermille = 0;
                lastFeedbackSeq = ctx->clientFeedbackSeq.load(std::memory_order_acquire);
                lastFeedbackMs = 0;
                cleanSinceMs = 0;
                lastCongestionCutMs = 0;
                bitrateProbe.Reset(nowMs);
                lastProbeTrafficMs = nowMs;
                probeTrafficBytes = 0;
                lastVideoSendFailureMs = 0;
                wanPacer.nextSendUs = loopStartUs;
                ctx->congestionLevel.store(0, std::memory_order_relaxed);
                if (route == static_cast<int32_t>(TransportRoute::P2pIPv4) ||
                    route == static_cast<int32_t>(TransportRoute::PublicIPv6))
                {
                    effectiveBitrateKbps = video::StartWanBitrateKbps(configuredBitrateKbps);
                    ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                }
                ctx->encoder.ForceKeyFrame();
                std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                ctx->pendingKeyNacks.clear();
                ctx->lastKeyCache = {};
            }

            if (ctx->bitrateLimitChanged.exchange(false))
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                configuredBitrateKbps = ctx->videoSettings.bitrateKbps;
                if (configuredBitrateKbps < effectiveBitrateKbps)
                {
                    effectiveBitrateKbps = configuredBitrateKbps;
                    bitrateProbe.Reset(nowMs);
                    ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                }
                NotifyHostStatusDirty(ctx, false, false);
            }

            {
                std::deque<HostSessionContext::PendingKeyNackRequest> nacksToServe;
                HostSessionContext::CachedKeyFrame keySnap;
                bool haveSnap = false;
                {
                    std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                    if (!ctx->pendingKeyNacks.empty() && !ctx->lastKeyCache.data.empty())
                    {
                        nacksToServe.swap(ctx->pendingKeyNacks);
                        keySnap.frameId = ctx->lastKeyCache.frameId;
                        keySnap.codecId = ctx->lastKeyCache.codecId;
                        keySnap.width = ctx->lastKeyCache.width;
                        keySnap.height = ctx->lastKeyCache.height;
                        keySnap.colorFlags = ctx->lastKeyCache.colorFlags;
                        keySnap.captureTimeUs = ctx->lastKeyCache.captureTimeUs;
                        keySnap.maxChunkPayload = ctx->lastKeyCache.maxChunkPayload;
                        keySnap.totalChunks = ctx->lastKeyCache.totalChunks;
                        keySnap.totalRetransmittedChunks = ctx->lastKeyCache.totalRetransmittedChunks;
                        keySnap.data = ctx->lastKeyCache.data;
                        haveSnap = true;
                    }
                    else
                    {
                        ctx->pendingKeyNacks.clear();
                    }
                }
                if (haveSnap)
                {
                    constexpr uint32_t kMaxRetxChunksPerKeyFrame = 256U;
                    const int32_t routeNow = ctx->transport->GetTransportRoute();
                    const bool isLanNow = (routeNow == static_cast<int32_t>(TransportRoute::LanIPv4));
                    const bool isRelayNow = (routeNow == static_cast<int32_t>(TransportRoute::CloudRelay));
                    const int32_t congNow = ctx->congestionLevel.load(std::memory_order_relaxed);
                    const bool paceNack = !isLanNow && !isRelayNow;
                    const bool ipv6 = routeNow == static_cast<int32_t>(TransportRoute::PublicIPv6);
                    const uint32_t maxPerPass = isLanNow ? 64U : (congNow >= 2 ? 20U : 32U);
                    const uint64_t nackRateKbps = video::WanPacingRateKbps(effectiveBitrateKbps, congNow);
                    const uint64_t nackPassCapUs = NowMicros() + 60000ULL;
                    std::vector<uint8_t> seenChunk(keySnap.totalChunks, 0);
                    uint32_t retxCount = 0;
                    uint64_t nextLanSendUs = NowMicros();
                    for (const auto& req : nacksToServe)
                    {
                        if (req.frameId != keySnap.frameId || keySnap.totalChunks == 0) continue;
                        for (uint16_t ci : req.chunkIndices)
                        {
                            if (ctx->stopFlag.load(std::memory_order_relaxed)) break;
                            if (retxCount >= maxPerPass) break;
                            if (keySnap.totalRetransmittedChunks + retxCount >= kMaxRetxChunksPerKeyFrame) break;
                            if (ci >= keySnap.totalChunks || seenChunk[ci]) continue;
                            seenChunk[ci] = 1;
                            const size_t offset = static_cast<size_t>(ci) * keySnap.maxChunkPayload;
                            if (offset >= keySnap.data.size()) continue;
                            const size_t sliceLen = std::min(keySnap.maxChunkPayload, keySnap.data.size() - offset);

                            if (paceNack)
                            {
                                if (wanPacer.ReadyAt(NowMicros()) >= nackPassCapUs) break;
                                paceWanPacket(sizeof(proto::VideoChunkHeader) + sliceLen, nackRateKbps, ipv6);
                            }
                            else if (isLanNow && retxCount > 0)
                            {
                                nextLanSendUs += 90ULL;
                                for (;;)
                                {
                                    const uint64_t nowU = NowMicros();
                                    if (nowU >= nextLanSendUs) break;
                                    if (nextLanSendUs - nowU > 60ULL) SwitchToThread();
                                    else YieldProcessor();
                                }
                            }

                            chunkBuf.resize(sizeof(proto::VideoChunkHeader) + sliceLen);
                            auto* hdr = reinterpret_cast<proto::VideoChunkHeader*>(chunkBuf.data());
                            memset(hdr, 0, sizeof(*hdr));
                            hdr->frameId = keySnap.frameId;
                            hdr->chunkIndex = ci;
                            hdr->totalChunks = keySnap.totalChunks;
                            hdr->codecId = static_cast<uint8_t>(keySnap.codecId);
                            hdr->isKeyFrame = 1;
                            hdr->width = keySnap.width;
                            hdr->height = keySnap.height;
                            hdr->colorFlags = keySnap.colorFlags;
                            hdr->captureTimeUs = keySnap.captureTimeUs;
                            memcpy(chunkBuf.data() + sizeof(proto::VideoChunkHeader), keySnap.data.data() + offset,
                                   sliceLen);

                            if (sendVideoPacket(proto::AppPacketType::VideoChunk)) ++timingKeyNackRetx;
                            ++retxCount;
                        }
                        if (retxCount >= maxPerPass) break;
                    }
                    if (retxCount > 0)
                    {
                        std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                        if (ctx->lastKeyCache.frameId == keySnap.frameId)
                        {
                            ctx->lastKeyCache.totalRetransmittedChunks += retxCount;
                        }
                    }
                }
            }

            const bool relayRoute = route == static_cast<int32_t>(TransportRoute::CloudRelay);
            const bool lanRoute = route == static_cast<int32_t>(TransportRoute::LanIPv4);
            const bool wanP2pRoute = !lanRoute && !relayRoute;
            const int32_t floorKbps = std::min(configuredBitrateKbps, relayRoute
                                          ? 500
                                          : (lanRoute ? std::clamp(configuredBitrateKbps / 8, 2000, 6000)
                                                      : video::kWanMinBitrateKbps));


            if (ctx->emergencyIdrShrinkPending.exchange(false, std::memory_order_acq_rel) &&
                (relayRoute || (!lanRoute && lastFeedbackSeq == 0)))
            {
                const int32_t shrinkFactor = (!lanRoute && !relayRoute) ? 58 : 65;
                const int32_t nextKbps = std::max(floorKbps, (effectiveBitrateKbps * shrinkFactor) / 100);
                if (nextKbps < effectiveBitrateKbps)
                {
                    effectiveBitrateKbps = nextKbps;
                    cleanSinceMs = 0;
                    lastCongestionCutMs = nowMs;
                    bitrateProbe.Cut(nowMs);
                    ctx->congestionLevel.store(2, std::memory_order_relaxed);
                    ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                    OSM_LOG_WARN("Emergency IDR shrink after repeated recovery requests: bitrate -> %d kbps",
                                 effectiveBitrateKbps);
                }
            }


            if (lastFeedbackMs && nowMs - lastFeedbackMs >= 1300ULL) cleanSinceMs = 0;
            const int settledKbps = bitrateProbe.CheckTimeout(nowMs, effectiveBitrateKbps);
            if (settledKbps != effectiveBitrateKbps)
            {
                effectiveBitrateKbps = settledKbps;
                ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
            }
            const uint64_t fbSeq = ctx->clientFeedbackSeq.load(std::memory_order_acquire);
            if (fbSeq != lastFeedbackSeq)
            {
                lastFeedbackSeq = fbSeq;
                lastFeedbackMs = nowMs;
                const uint32_t rttMs = ctx->clientFeedbackRttMs.load(std::memory_order_relaxed);
                const uint32_t lossPermille = ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed);
                const int trafficKbps = rttMs ? static_cast<int>(probeTrafficBytes * 8 /
                    std::max<uint64_t>(1, nowMs - lastProbeTrafficMs)) : 0;
                if (rttMs)
                {
                    lastProbeTrafficMs = nowMs;
                    probeTrafficBytes = 0;
                }
                const bool sendPressure = lastVideoSendFailureMs && nowMs >= lastVideoSendFailureMs &&
                    nowMs - lastVideoSendFailureMs < 600;

                if (rttMs > 0)
                {
                    if (baselineRttMs == 0 || rttMs < baselineRttMs)
                    {
                        baselineRttMs = rttMs;
                    }
                    else if (lossPermille == 0 && rttMs < baselineRttMs + 20U)
                    {
                        baselineRttMs = (baselineRttMs * 15U + rttMs) / 16U;
                    }
                }


                const bool severeRttSample =
                    (rttMs >= 240U && baselineRttMs < 120U) ||
                    (baselineRttMs > 0 && rttMs >= baselineRttMs + 180U);
                const bool mildRttSample =
                    severeRttSample ||
                    (rttMs >= 110U && baselineRttMs > 0 && rttMs >= baselineRttMs + 80U);

                if (rttMs)
                {
                    highRttSevereStreak = severeRttSample ? highRttSevereStreak + 1 : 0;
                    highRttMildStreak = mildRttSample ? highRttMildStreak + 1 : 0;
                }

                const bool bitrateChangeForcesIdr = ctx->encoder.BitrateChangeForcesIdr();

                // WAN P2P follows GCC: queue delay drives cuts; loss under 2% may grow, 2-10% holds,
                // over 10% cuts by half the loss ratio. Loss that stays high after the bitrate has
                // already dropped 30% is path loss: it is left to FEC and subtracted before the bands.
                uint32_t wanLossPermille = lossPermille;
                if (wanP2pRoute)
                {
                    if (lossPermille > 100U)
                    {
                        if (wanLossEpisodeKbps == 0)
                        {
                            wanLossEpisodeKbps = effectiveBitrateKbps;
                            wanLossEpisodePermille = lossPermille;
                        }
                        else if (!mildRttSample && effectiveBitrateKbps * 10 <= wanLossEpisodeKbps * 7 &&
                                 lossPermille * 10U >= wanLossEpisodePermille * 7U)
                        {
                            wanPathLossPermille = std::max(wanPathLossPermille,
                                                           std::min(lossPermille, wanLossEpisodePermille));
                            wanLossEpisodeKbps = 0;
                            OSM_LOG_INFO("WAN loss did not respond to bitrate cuts; treating %.1f%% as path loss",
                                         wanPathLossPermille / 10.0);
                        }
                    }
                    else if (lossPermille < 20U)
                    {
                        wanLossEpisodeKbps = 0;
                    }
                    if (wanPathLossPermille > lossPermille)
                    {
                        wanPathLossPermille -= std::min(wanPathLossPermille - lossPermille, 2U);
                    }
                    wanLossPermille = lossPermille > wanPathLossPermille ? lossPermille - wanPathLossPermille : 0U;
                }
                const bool wanDelaySevere = highRttSevereStreak >= 3U;
                const bool wanDelayMild = highRttMildStreak >= 3U ||
                                          (highRttMildStreak >= 2U && wanLossPermille >= 20U);


                const bool fecOn = !relayRoute &&
                    ctx->clientSupportsFec.load(std::memory_order_relaxed) &&
                    GetAdvancedTuning().hostFecMode.load(std::memory_order_relaxed) != 1;
                const bool severeCongestion = wanP2pRoute
                    ? (wanDelaySevere || wanLossPermille > 100U)
                    : (fecOn
                           ? ((lossPermille >= 100U) ||
                               (lossPermille >= 30U && highRttMildStreak >= 2U) ||
                               (highRttSevereStreak >= 3U))
                           : ((lossPermille >= 25U) ||
                               (highRttSevereStreak >= 3U)));
                const bool mildCongestion =
                    !severeCongestion &&
                    (wanP2pRoute
                         ? (wanDelayMild || wanLossPermille >= 20U)
                         : (fecOn
                                ? ((lossPermille >= 50U) ||
                                    (lossPermille >= 15U && highRttMildStreak >= 1U) ||
                                    (highRttMildStreak >= 3U))
                                : ((lossPermille >= 6U) ||
                                    (highRttMildStreak >= 3U))));

                if (severeCongestion)
                {
                    const int32_t rollback = bitrateProbe.Interrupt(nowMs, effectiveBitrateKbps);
                    cleanSinceMs = 0;
                    ctx->congestionLevel.store(2, std::memory_order_relaxed);
                    const bool wanLossCut = wanP2pRoute && !wanDelaySevere;
                    const uint64_t severeCutGapMs = wanLossCut
                        ? (bitrateChangeForcesIdr ? 2000ULL : 1000ULL)
                        : (bitrateChangeForcesIdr ? 1400ULL : 800ULL);
                    if (lastCongestionCutMs == 0 || (nowMs - lastCongestionCutMs) >= severeCutGapMs)
                    {
                        lastCongestionCutMs = nowMs;
                        // Encoders that restart on every bitrate change cut half as often, so twice as deep.
                        const int32_t lossCutPermille =
                            static_cast<int32_t>(wanLossPermille / 2U) * (bitrateChangeForcesIdr ? 2 : 1);
                        const int32_t cutKbps = !wanP2pRoute
                            ? std::max(floorKbps, (effectiveBitrateKbps * 65) / 100)
                            : (wanLossCut
                                   ? std::max(video::kWanMinBitrateKbps,
                                              effectiveBitrateKbps * (1000 - lossCutPermille) / 1000)
                                   : video::DecreaseWanBitrateKbps(effectiveBitrateKbps, 70));
                        const int32_t nextKbps = std::min(rollback, cutKbps);
                        if (nextKbps < effectiveBitrateKbps)
                        {
                            bitrateProbe.Cut(nowMs);
                            effectiveBitrateKbps = nextKbps;
                            ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                            OSM_LOG_WARN(
                                "Congestion control (severe: rtt=%ums base=%ums loss=%.1f%% pathLoss=%.1f%%): bitrate -> %d kbps",
                                rttMs, baselineRttMs, lossPermille / 10.0, wanPathLossPermille / 10.0,
                                effectiveBitrateKbps);
                        }
                    }
                    if (rollback < effectiveBitrateKbps)
                    {
                        effectiveBitrateKbps = rollback;
                        ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                    }
                    if ((rttMs >= 240U || (baselineRttMs > 0 && rttMs >= baselineRttMs + 180U)) &&
                        (nowMs - lastDrainSkipMs) >= 600ULL)
                    {
                        lastDrainSkipMs = nowMs;
                        drainSkipFrames = std::max(drainSkipFrames, 1);
                    }
                }
                else if (mildCongestion)
                {
                    const int32_t rollback = bitrateProbe.Interrupt(nowMs, effectiveBitrateKbps);
                    cleanSinceMs = 0;
                    ctx->congestionLevel.store(1, std::memory_order_relaxed);
                    // On WAN, 2-10% loss without queue growth only holds the bitrate.
                    const bool mildCuts = wanDelayMild || (!wanP2pRoute && (lossPermille >= 20U || sendPressure));
                    const uint64_t mildCutGapMs = bitrateChangeForcesIdr ? 2500ULL : 1200ULL;
                    if (mildCuts && (lastCongestionCutMs == 0 || (nowMs - lastCongestionCutMs) >= mildCutGapMs))
                    {
                        lastCongestionCutMs = nowMs;
                        const int32_t cutKbps = wanP2pRoute
                            ? std::max(video::kWanMinBitrateKbps, (effectiveBitrateKbps * 85) / 100)
                            : std::max(floorKbps, (effectiveBitrateKbps * 82) / 100);
                        const int32_t nextKbps = std::min(rollback, cutKbps);
                        const bool significantDelta =
                            (nextKbps == floorKbps) ||
                            ((effectiveBitrateKbps - nextKbps) * 100 >= effectiveBitrateKbps * 12);
                        if (nextKbps < effectiveBitrateKbps && (!bitrateChangeForcesIdr || significantDelta))
                        {
                            bitrateProbe.Cut(nowMs);
                            effectiveBitrateKbps = nextKbps;
                            ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                            OSM_LOG_INFO(
                                "Congestion control (mild: rtt=%ums base=%ums loss=%.1f%%): bitrate -> %d kbps",
                                rttMs, baselineRttMs, lossPermille / 10.0, effectiveBitrateKbps);
                        }
                    }
                    if (rollback < effectiveBitrateKbps)
                    {
                        effectiveBitrateKbps = rollback;
                        ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                    }
                }
                else
                {
                    if (cleanSinceMs == 0)
                    {
                        cleanSinceMs = nowMs;
                    }
                    if (!sendPressure && nowMs - cleanSinceMs >= 500)
                    {
                        ctx->congestionLevel.store(0, std::memory_order_relaxed);
                    }
                    const uint32_t probeLoss = wanP2pRoute ? wanLossPermille : lossPermille;
                    const int32_t nextKbps = bitrateProbe.Observe(nowMs, rttMs, probeLoss, trafficKbps,
                        effectiveBitrateKbps, ctx->encoder.GetActiveBitrateKbps(), configuredBitrateKbps,
                        bitrateChangeForcesIdr, sendPressure);
                    if (nextKbps != effectiveBitrateKbps)
                    {
                        effectiveBitrateKbps = nextKbps;
                        ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                    }
                }
            }


            const int32_t activeKbps = ctx->encoder.GetActiveBitrateKbps();
            const uint64_t reopenElapsedMs = (lastBitrateReopenMs == 0) ? UINT64_MAX : (nowMs - lastBitrateReopenMs);
            const bool severeDropReady = (effectiveBitrateKbps * 10 <= activeKbps * 6) && (reopenElapsedMs >= 1400ULL);
            const bool allowProfileIncrease = cleanSinceMs != 0 && nowMs - cleanSinceMs >= 6000ULL;
            const int wantedWanProfile = (!lanRoute && !relayRoute)
                ? video::SelectWanVideoProfile(activeWanProfile, effectiveBitrateKbps, allowProfileIncrease,
                                               configuredBitrateKbps)
                : video::kWanFullProfile;
            const bool profileChanged = wantedWanProfile != activeWanProfile;
            const bool bitrateReopen = !ctx->encoder.SupportsRuntimeBitrate() && effectiveBitrateKbps != activeKbps &&
                (severeDropReady || reopenElapsedMs >= 1150ULL);
            if ((profileChanged && reopenElapsedMs >= 1400ULL) || bitrateReopen)
            {
                lastBitrateReopenMs = nowMs;
                if (bitrateReopen)
                {
                    OSM_LOG_INFO("Reopening %s for bitrate %d -> %d kbps",
                                 ctx->encoder.GetEncoderName().c_str(), activeKbps, effectiveBitrateKbps);
                }
                if (!reconfigurePipeline(false, effectiveBitrateKbps, allowProfileIncrease))
                {
                    OSM_LOG_WARN("Adaptive encoder reopen failed; restoring configured pipeline");
                    reconfigurePipeline(false);
                }
            }

            if (nowMs - lastMonitorTickMs >= 200)
            {
                lastMonitorTickMs = nowMs;

                int32_t mMode = 0;
                bool curSmart = false;
                bool hdrRequested = false;
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    mMode = ctx->mouseMode;
                    curSmart = ctx->smartEngaged;
                    hdrRequested = ctx->videoSettings.hdr;
                }


                if (hdrRequested || ctx->lastHostHdr)
                {
                    ctx->capture.RefreshOutputHdrState();
                    bool curHostHdr = ctx->capture.IsOutputHdr();
                    if (curHostHdr != ctx->lastHostHdr)
                    {
                        ctx->lastHostHdr = curHostHdr;
                        ctx->cachedHostHdr.store(curHostHdr, std::memory_order_relaxed);
                        ctx->reconfigNeeded.store(true);
                        NotifyHostStatusDirty(ctx);
                    }
                }

                const bool refreshChanged = ctx->capture.RefreshOutputRefreshRate();
                const int curHz = ctx->capture.GetRefreshRate();
                if (refreshChanged || (ctx->capture.HasDesktopDuplication() && curHz >= 24))
                {
                    int reqFps = activeFps;
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        reqFps = ctx->videoSettings.fps;
                    }
                    int nextEffectiveFps = (ctx->capture.HasDesktopDuplication() && curHz >= 24)
                                               ? std::min(reqFps, curHz)
                                               : reqFps;
                    if (activeWanProfile < video::kWanFullProfile)
                    {
                        nextEffectiveFps = std::min(nextEffectiveFps, video::kWanVideoProfiles[activeWanProfile].fps);
                    }
                    if (nextEffectiveFps != activeFps)
                    {
                        ctx->reconfigNeeded.store(true);
                    }
                }

                if (mMode == 2)
                {
                    bool nextSmart = HostSystemAgent::IsSmartFullscreenOrCursorLocked(ctx->capture.GetDesktopRect());
                    if (nextSmart != curSmart)
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->smartEngaged = nextSmart;
                        ApplyHostMouseModeLocked(ctx);
                        NotifyHostStatusDirty(ctx);
                    }
                }

                const bool curLocked = HostSystemAgent::IsSessionLocked();
                // Capture keeps its own (hysteretic) desktop state; treat it as authoritative once
                // entered so the status pill and the input path do not flip back and forth while
                // Windows moves input between the logon UI and the desktop.
                const bool curSecure = HostSystemAgent::IsInputDesktopSecure() || ctx->capture.OnSecureDesktop();
                bool desktopChanged = false;
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    if (curLocked != ctx->sessionLocked || curSecure != ctx->secureDesktopActive)
                    {
                        const bool wasRestricted = ctx->sessionLocked || ctx->secureDesktopActive;
                        ctx->sessionLocked = curLocked;
                        ctx->secureDesktopActive = curSecure;
                        ApplyHostMouseModeLocked(ctx);
                        if (wasRestricted != (curLocked || curSecure))
                            ctx->desktopInputResetPending.store(true);
                        desktopChanged = true;
                    }
                }
                if (desktopChanged)
                {
                    OSM_LOG_INFO("Host desktop state: sessionLocked=%d secureDesktop=%d",
                                 curLocked ? 1 : 0, curSecure ? 1 : 0);
                    NotifyHostStatusDirty(ctx);
                }
            }

            if (nowMs - lastCursorShapePollMs >= 33ULL)
            {
                lastCursorShapePollMs = nowMs;
                const uint16_t shapeId = QueryHostStandardCursorId();
                if (static_cast<int32_t>(shapeId) != lastSentCursorShapeId && ctx->transport &&
                    ctx->transport->IsConnected())
                {
                    lastSentCursorShapeId = static_cast<int32_t>(shapeId);
                    proto::HostCursorShapePayload cp{};
                    cp.shapeId = shapeId;
                    ctx->transport->SendEncrypted(proto::AppPacketType::HostCursorShape, &cp, sizeof(cp));
                }
            }

            const bool privacyActive = ctx->privacyScreen.IsActive();
            if (privacyActive != lastPrivacyActivity)
            {
                lastPrivacyActivity = privacyActive;
                NotifyHostStatusDirty(ctx);
            }

            const uint64_t frameIntervalUs = 1000000ULL / static_cast<uint64_t>(activeFps);
            const bool wantPqCapture = ctx->encoder.IsPqHdrActive();

            // Cover one full frame interval plus scheduling jitter so AcquireNextFrame does not
            // time out just before DWM's VSync Present (e.g. 60Hz = 16.67ms needs >= 19ms).
            const int initialCaptureWaitMs = std::clamp<int>(
                static_cast<int>((frameIntervalUs + 999ULL) / 1000ULL) + 2, 5, 36);

            const uint64_t captureStartUs = NowMicros();
            const bool captured = ctx->capture.CaptureNextFrame(capFrame, initialCaptureWaitMs, wantPqCapture,
                                                                &ctx->privacyScreen.ActiveFlag());
            captureTiming.Record(NowMicros() - captureStartUs);
            if (captured && capFrame.updated) ++freshCaptureCount;
            ctx->captureUsesDuplication.store(ctx->capture.HasDesktopDuplication());
            if (captured)
            {
                bool curHostHdr = ctx->capture.IsOutputHdr();
                if (curHostHdr != ctx->lastHostHdr)
                {
                    ctx->lastHostHdr = curHostHdr;
                    ctx->statusDirty.store(true);
                    reconfigurePipeline(false);
                }
                if (ctx->encoder.IsPqHdrActive() != capFrame.isHdr10Pq && capFrame.updated)
                {
                    reconfigurePipeline(false);
                }

                ctx->injector.SetTargetDisplayRect(ctx->capture.GetDesktopRect());
                ctx->textFocus.SetDisplayRect(ctx->capture.GetDesktopRect());
                const int planeRows = capFrame.height + (capFrame.isNv12 ? capFrame.height / 2 : 0);
                if (capFrame.width <= 0 || capFrame.height <= 0 || capFrame.stride <= 0 ||
                    (!capFrame.nv12Texture && capFrame.pixels.size() < static_cast<size_t>(capFrame.stride) *
                        planeRows))
                {
                    continue;
                }
                const int captureWidth = ctx->capture.GetWidth();
                const int captureHeight = ctx->capture.GetHeight();
                if (captureWidth != ctx->encoder.GetSrcWidth() || captureHeight != ctx->encoder.GetSrcHeight())
                {
                    OSM_LOG_INFO("Host capture geometry changed (%dx%d -> %dx%d); reconfiguring encoder",
                                 ctx->encoder.GetSrcWidth(), ctx->encoder.GetSrcHeight(), captureWidth, captureHeight);
                    if (!reconfigurePipeline(false))
                    {
                        Sleep(50);
                        continue;
                    }
                }
                const int expectedWidth = capFrame.isNv12 ? ctx->encoder.GetOutWidth() : ctx->encoder.GetSrcWidth();
                const int expectedHeight = capFrame.isNv12 ? ctx->encoder.GetOutHeight() : ctx->encoder.GetSrcHeight();
                if (capFrame.width != expectedWidth || capFrame.height != expectedHeight ||
                    (ctx->encoder.IsPqHdrActive() != capFrame.isHdr10Pq) ||
                    (capFrame.isNv12 && !ctx->encoder.AcceptsNv12()) ||
                    (capFrame.nv12Texture && !ctx->encoder.GetD3dInputDevice()))
                {
                    continue;
                }


                const bool secureDesktop = ctx->capture.OnSecureDesktop();
                if (secureDesktop != lastEncodedSecureDesktop)
                {
                    lastEncodedSecureDesktop = secureDesktop;
                    ctx->encoder.ForceKeyFrame();
                    drainSkipFrames = 0;
                }

                bool skipForQueueDrain = false;
                if (drainSkipFrames > 0 && !ctx->idrRecoveryPending.load(std::memory_order_relaxed))
                {
                    drainSkipFrames--;
                    skipForQueueDrain = true;
                }
                if (!skipForQueueDrain && !capFrame.updated &&
                    !ctx->encoder.HasPendingForceKeyFrame() &&
                    !ctx->idrRecoveryPending.load(std::memory_order_relaxed))
                {
                    const int32_t congForIdle = ctx->congestionLevel.load(std::memory_order_relaxed);
                    const uint64_t idleKeepaliveMs =
                        (lanRoute || relayRoute)
                            ? 250ULL
                            : ((congForIdle >= 2) ? 250ULL : (congForIdle == 1 ? 125ULL : 80ULL));
                    const uint64_t idleNowMs = NowMillis();
                    if (lastIdleEncodeMs != 0 && idleNowMs >= lastIdleEncodeMs &&
                        (idleNowMs - lastIdleEncodeMs) < idleKeepaliveMs)
                    {
                        skipForQueueDrain = true;
                    }
                }

                if (!skipForQueueDrain)
                {
                    lastIdleEncodeMs = NowMillis();
                    uint64_t encStartUs = NowMicros();
                    const auto inputFormat = capFrame.isNv12
                                                 ? AV_PIX_FMT_NV12
                                                 : (capFrame.isHdr10Pq ? AV_PIX_FMT_X2BGR10LE : AV_PIX_FMT_BGRA);
                    const bool encoded = ctx->encoder.EncodeFrame(capFrame.pixels.data(), capFrame.stride,
                                                                  inputFormat, encodedPackets, capFrame.pixelRevision,
                                                                  capFrame.nv12Texture.Get());
                    const uint64_t sendStartUs = NowMicros();
                    encodeTiming.Record(sendStartUs - encStartUs);
                    if (encoded)
                    {
                        consecutiveEncodeErrors = 0;
                        double encMs = static_cast<double>(sendStartUs - encStartUs) / 1000.0;
                        avgEncodeMs = (avgEncodeMs * 0.85) + (encMs * 0.15);

                        uint8_t cFlags = 0;
                        if (ctx->encoder.IsPqHdrActive() && capFrame.isHdr10Pq) cFlags |= proto::kVideoFlagHdr;
                        if (ctx->encoder.IsYuv444Active()) cFlags |= proto::kVideoFlagYuv444;

                        const int32_t routeNow = ctx->transport->GetTransportRoute();
                        const bool isRelayRoute = (routeNow == static_cast<int32_t>(TransportRoute::CloudRelay));
                        const bool isLanRoute = (routeNow == static_cast<int32_t>(TransportRoute::LanIPv4));
                        const bool ipv6 = routeNow == static_cast<int32_t>(TransportRoute::PublicIPv6);
                        const int32_t congLevelNow = ctx->congestionLevel.load(std::memory_order_relaxed);
                        const uint32_t lossPermilleNow =
                            ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed);
                        const size_t wanChunkPayload =
                            (congLevelNow >= 2 && lossPermilleNow >= 80U)
                                ? proto::kMaxWanCongestedVideoChunkPayload
                                : proto::kMaxWanVideoChunkPayload;
                        const size_t maxChunkPayload = isRelayRoute
                                                           ? proto::kMaxRelayVideoChunkPayload
                                                           : (isLanRoute
                                                                  ? proto::kMaxLanVideoChunkPayload
                                                                  : wanChunkPayload);

                        bool sentAnyPacket = false;
                        for (const auto& ep : encodedPackets)
                        {
                            if (ctx->stopFlag.load(std::memory_order_relaxed)) break;
                            if (ep.data.empty()) continue;
                            uint32_t frameId = ctx->frameIdCounter.fetch_add(1);
                            size_t totalChunks = (ep.data.size() + maxChunkPayload - 1) / maxChunkPayload;
                            if (totalChunks > 65535) continue;

                            const int32_t congLevel = ctx->congestionLevel.load(std::memory_order_relaxed);


                            const bool useFec = !isRelayRoute &&
                                ctx->clientSupportsFec.load(std::memory_order_relaxed) &&
                                GetAdvancedTuning().hostFecMode.load(std::memory_order_relaxed) != 1;
                            const bool skipIdleCongestedFec =
                                !isLanRoute && !ep.isKeyFrame && !capFrame.updated &&
                                congLevel >= 2 && totalChunks == 1;
                            if (useFec && !skipIdleCongestedFec)
                            {
                                const uint32_t lossPermille =
                                    ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed);
                                const int fecPercent = ComputeFecPercent(isLanRoute, lossPermille, ep.isKeyFrame, congLevel);
                                const int minParity =
                                    (!isLanRoute && ep.isKeyFrame)
                                        ? 2
                                        : ((!isLanRoute && congLevel == 0 && lossPermille >= 15U) ? 2 : 1);
                                const size_t shardBytes = (totalChunks == 1) ? ep.data.size() : maxChunkPayload;
                                BuildFecParity(ep.data, totalChunks, shardBytes, fecPercent, minParity, fecPlan,
                                               fecPadScratch);
                                timingFecParity += static_cast<uint32_t>(fecPlan.parityTotal);
                            }
                            else
                            {
                                fecPlan.blocks.clear();
                                fecPlan.parityTotal = 0;
                            }
                            const size_t parityTotal = (useFec && !skipIdleCongestedFec) ? fecPlan.parityTotal : 0;


                            const bool paceWan = (!isRelayRoute && !isLanRoute);
                            const uint64_t wanRateKbps = paceWan
                                                             ? video::WanPacingRateKbps(effectiveBitrateKbps, congLevel)
                                                             : 0ULL;
                            const bool sendKeyRedundantPass = (!useFec && !isRelayRoute && ep.isKeyFrame &&
                                totalChunks <= 36 && congLevel <= 1 &&
                                ctx->idrRecoveryPending.exchange(false, std::memory_order_acq_rel));
                            if (ep.isKeyFrame && !sendKeyRedundantPass)
                            {
                                ctx->idrRecoveryPending.store(false, std::memory_order_relaxed);
                            }
                            const int passCount = sendKeyRedundantPass ? 2 : 1;

                            if (ep.isKeyFrame && !isRelayRoute)
                            {
                                // A NACK can arrive while the first pass is still being sent.
                                std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                                auto& key = ctx->lastKeyCache;
                                key.frameId = frameId;
                                key.codecId = ep.codecId;
                                key.width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                key.height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                key.colorFlags = cFlags;
                                key.captureTimeUs = capFrame.captureTimeUs;
                                key.maxChunkPayload = maxChunkPayload;
                                key.totalChunks = static_cast<uint16_t>(totalChunks);
                                key.totalRetransmittedChunks = 0;
                                if (totalChunks >= 2) key.data = ep.data;
                                else key.data.clear();
                                ctx->pendingKeyNacks.clear();
                                ctx->lastKeyFrameEmitMs.store(NowMillis(), std::memory_order_relaxed);
                            }

                            for (int pass = 0; pass < passCount && !ctx->stopFlag.load(std::memory_order_relaxed); ++pass)
                            {
                                for (size_t ci = 0; ci < totalChunks; ++ci)
                                {
                                    if (ctx->stopFlag.load(std::memory_order_relaxed)) break;
                                    size_t offset = ci * maxChunkPayload;
                                    size_t sliceLen = std::min(maxChunkPayload, ep.data.size() - offset);

                                    if (paceWan)
                                    {
                                        paceWanPacket(sizeof(proto::VideoChunkHeader) + sliceLen,
                                                      wanRateKbps, ipv6);
                                    }

                                    chunkBuf.resize(sizeof(proto::VideoChunkHeader) + sliceLen);
                                    auto* hdr = reinterpret_cast<proto::VideoChunkHeader*>(chunkBuf.data());
                                    memset(hdr, 0, sizeof(*hdr));
                                    hdr->frameId = frameId;
                                    hdr->chunkIndex = static_cast<uint16_t>(ci);
                                    hdr->totalChunks = static_cast<uint16_t>(totalChunks);
                                    hdr->codecId = static_cast<uint8_t>(ep.codecId);
                                    hdr->isKeyFrame = ep.isKeyFrame ? 1 : 0;
                                    hdr->width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                    hdr->height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                    hdr->colorFlags = cFlags;
                                    hdr->captureTimeUs = capFrame.captureTimeUs;
                                    memcpy(chunkBuf.data() + sizeof(proto::VideoChunkHeader), ep.data.data() + offset,
                                           sliceLen);

                                    sendVideoPacket(proto::AppPacketType::VideoChunk);
                                }

                                size_t pi = 0;
                                for (const auto& blk : fecPlan.blocks)
                                {
                                    if (pi >= parityTotal || ctx->stopFlag.load(std::memory_order_relaxed)) break;
                                    for (uint8_t j = 0; j < blk.parityCount; ++j, ++pi)
                                    {
                                        if (ctx->stopFlag.load(std::memory_order_relaxed)) break;
                                        const size_t shardBytes = fecPlan.shardBytes;
                                        if (paceWan)
                                        {
                                            paceWanPacket(sizeof(proto::VideoFecHeader) + shardBytes,
                                                          wanRateKbps, ipv6);
                                        }

                                        chunkBuf.resize(sizeof(proto::VideoFecHeader) + shardBytes);
                                        auto* fh = reinterpret_cast<proto::VideoFecHeader*>(chunkBuf.data());
                                        memset(fh, 0, sizeof(*fh));
                                        fh->frameId = frameId;
                                        fh->totalChunks = static_cast<uint16_t>(totalChunks);
                                        fh->blockStart = blk.start;
                                        fh->blockDataCount = blk.dataCount;
                                        fh->blockParityCount = blk.parityCount;
                                        fh->parityIndex = j;
                                        fh->codecId = static_cast<uint8_t>(ep.codecId);
                                        fh->isKeyFrame = ep.isKeyFrame ? 1 : 0;
                                        fh->colorFlags = cFlags;
                                        fh->width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                        fh->height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                        fh->shardBytes = static_cast<uint16_t>(shardBytes);
                                        fh->frameBytes = static_cast<uint32_t>(ep.data.size());
                                        fh->captureTimeUs = capFrame.captureTimeUs;
                                        memcpy(chunkBuf.data() + sizeof(proto::VideoFecHeader),
                                               fecPlan.parity.data() + pi * shardBytes, shardBytes);

                                        sendVideoPacket(proto::AppPacketType::VideoFecChunk);
                                    }
                                }
                                if (pass + 1 < passCount)
                                {
                                    const uint64_t passGapEndUs = NowMicros() + (isLanRoute ? 600ULL : 8000ULL);
                                    while (NowMicros() < passGapEndUs)
                                    {
                                        SwitchToThread();
                                    }
                                }
                            }

                            ctx->framesEncodedWindow.fetch_add(1);
                            ctx->totalEncodedFrames.fetch_add(1);
                            timingMaxFrameBytes = std::max(timingMaxFrameBytes, ep.data.size());
                            if (ep.isKeyFrame)
                            {
                                ++timingIdrCount;
                                timingMaxKeyBytes = std::max(timingMaxKeyBytes, ep.data.size());
                                ctx->lastKeyFrameEmitMs.store(NowMillis(), std::memory_order_relaxed);
                            }
                            sentAnyPacket = true;
                        }

                        if (sentAnyPacket)
                        {
                            sendTiming.Record(NowMicros() - sendStartUs);
                            consecutiveEmptyEncodes = 0;
                            lastEncodedPacketMs = NowMillis();
                        }
                        else
                        {
                            consecutiveEmptyEncodes++;
                        }
                    }
                    else
                    {
                        ctx->droppedFrames.fetch_add(1);
                        consecutiveEncodeErrors++;
                    }

                    uint64_t encNowMs = NowMillis();
                    bool encoderStalled = consecutiveEncodeErrors >= 8 ||
                        (consecutiveEmptyEncodes >= 15 && (encNowMs - lastEncodedPacketMs) >= 1000);
                    if (encoderStalled && (encNowMs - lastEncoderRecoverMs) >= 1500)
                    {
                        lastEncoderRecoverMs = encNowMs;
                        std::string stalledEnc = ctx->encoder.GetEncoderName();
                        OSM_LOG_WARN(
                            "Host video encoder %s stalled/failed (errors=%u, empty=%u); recovering pipeline",
                            stalledEnc.c_str(), consecutiveEncodeErrors, consecutiveEmptyEncodes);
                        if (ctx->encoder.GetD3dInputDevice())
                        {
                            allowGpuEncoderInput = false;
                        }
                        else if (ctx->encoder.IsHardwareEncoder() && ctx->config.encoderPreference != 1 && !stalledEnc.
                            empty())
                        {
                            ctx->encoder.ExcludeEncoderForSession(stalledEnc);
                        }
                        consecutiveEncodeErrors = 0;
                        consecutiveEmptyEncodes = 0;
                        lastEncodedPacketMs = encNowMs;
                        reconfigurePipeline(false);
                    }
                }
            }

            nowMs = NowMillis();
            if (nowMs - lastTimingMs >= 5000)
            {
                const double seconds = (nowMs - lastTimingMs) / 1000.0;
                const uint32_t encoded = ctx->totalEncodedFrames.load();
                const auto transportDiag = ctx->transport->GetDiagStats();
                OSM_LOG_INFO(
                    "Host video timing (%s, route=%d, eff=%dkbps, cong=%d): target=%d fps, fresh=%.1f fps, encoded=%.1f fps, "
                    "idr=%u, nackRetx=%u, sendErrors=%u, fec=%d/%u (on/parity), loss=%.1f%%, maxFrame=%zuB, maxKey=%zuB, "
                    "capture=%.2f/%.2f ms, convert+encode=%.2f/%.2f ms, send=%.2f/%.2f ms (avg/max), "
                    "udpTx=%llu/%lluB",
                    ctx->encoder.GetEncoderName().c_str(), ctx->transport->GetTransportRoute(),
                    effectiveBitrateKbps, ctx->congestionLevel.load(std::memory_order_relaxed),
                    activeFps, freshCaptureCount / seconds,
                    (encoded - lastTimingEncodedFrames) / seconds, timingIdrCount, timingKeyNackRetx, timingVideoSendFailures,
                    ctx->clientSupportsFec.load(std::memory_order_relaxed) ? 1 : 0, timingFecParity,
                    ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed) / 10.0,
                    timingMaxFrameBytes, timingMaxKeyBytes, captureTiming.MeanMs(),
                    captureTiming.MaxMs(), encodeTiming.MeanMs(), encodeTiming.MaxMs(),
                    sendTiming.MeanMs(), sendTiming.MaxMs(), transportDiag.udpTxDatagrams, transportDiag.udpTxBytes);
                lastTimingMs = nowMs;
                lastTimingEncodedFrames = encoded;
                freshCaptureCount = 0;
                timingIdrCount = 0;
                timingKeyNackRetx = 0;
                timingVideoSendFailures = 0;
                timingFecParity = 0;
                timingMaxFrameBytes = 0;
                timingMaxKeyBytes = 0;
                captureTiming = {};
                encodeTiming = {};
                sendTiming = {};
            }
            if (nowMs - lastStatsMs >= 1000)
            {
                double elapsedSec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
                lastStatsMs = nowMs;

                uint32_t fWin = ctx->framesEncodedWindow.exchange(0);
                uint64_t bWin = ctx->bytesSentWindow.exchange(0);

                if (ctx->callbacks.onStatsUpdated)
                {
                    OsmiumHostStats st{};
                    st.encodedFrames = ctx->totalEncodedFrames.load();
                    st.droppedFrames = ctx->droppedFrames.load();
                    st.fps = static_cast<double>(fWin) / elapsedSec;
                    st.bitrateMbps = (static_cast<double>(bWin) * 8.0) / (elapsedSec * 1000000.0);
                    st.encodeLatencyMs = avgEncodeMs;
                    st.rttMs = ctx->transport->GetLastRttMs();
                    st.captureWidth = ctx->encoder.GetOutWidth();
                    st.captureHeight = ctx->encoder.GetOutHeight();
                    st.transportRoute = ctx->transport->GetTransportRoute();
                    CopyStringSafe(st.codecName, sizeof(st.codecName), ctx->encoder.GetCodecName());
                    std::string encDisplay = ctx->encoder.GetEncoderName();
                    if (!ctx->encoder.GetGpuName().empty() && ctx->encoder.IsHardwareEncoder())
                    {
                        encDisplay += " (" + ctx->encoder.GetGpuName() + ")";
                    }
                    CopyStringSafe(st.encoderName, sizeof(st.encoderName), encDisplay);
                    CopyStringSafe(st.peerEndpoint, sizeof(st.peerEndpoint), ctx->transport->GetActiveEndpointString());
                    ctx->callbacks.onStatsUpdated(&st);
                }
            }


            nextFrameDeadlineUs += frameIntervalUs;
            const uint64_t afterFrameUs = NowMicros();
            if (nextFrameDeadlineUs + frameIntervalUs < afterFrameUs ||
                nextFrameDeadlineUs > loopStartUs + frameIntervalUs * 2ULL)
            {
                nextFrameDeadlineUs = afterFrameUs;
            }
            hiResTimer.WaitUntilUs(nextFrameDeadlineUs);
        }

        ctx->injector.ReleaseAllInputs();
        ctx->audio.Stop();
        ctx->encoder.Shutdown();
        ctx->capture.Shutdown();
        ctx->virtualUsb.StopAll();
        ctx->systemAgent.ResetOnDisconnect();
    }

    void HostRecvLoop(HostSessionContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<uint8_t> plain;
        uint64_t lastPeerRxMs = NowMillis();


        const uint64_t clientKeepaliveTimeoutMs = ctx->transport->GetTransportRoute() ==
                                                  static_cast<int32_t>(osmium::TransportRoute::CloudRelay)
                                                      ? 35000
                                                      : 15000;


        const bool inputSyncPeer = (ctx->transport->GetPeerCaps() & proto::kPeerCapInputStateSync) != 0;
        const bool rumblePeer = (ctx->transport->GetPeerCaps() & proto::kPeerCapGamepadRumble) != 0;
        struct RumbleFeedback
        {
            uint64_t nextRefreshMs = 0;
            uint32_t sequence = 0;
            uint16_t motors = 0;
        };
        RumbleFeedback rumbleFeedback[UsbIpVirtualDevices::kMaxVirtualGamepads]{};
        constexpr uint64_t kInputSyncSilenceReleaseMs = 3000;
        uint64_t lastInputSyncMs = lastPeerRxMs;
        bool hasAppliedSync = false;
        proto::InputStateSyncPayload appliedSync{};
        auto isPressAlreadyReleased = [&](proto::AppPacketType type, const std::vector<uint8_t>& pkt) -> bool
        {
            if (!hasAppliedSync) return false;
            const auto* h = reinterpret_cast<const proto::AppPacketHeader*>(pkt.data());
            if ((h->flags & proto::kAppFlagHasActionSeq) == 0 || h->reserved == 0) return false;
            if (static_cast<int16_t>(h->reserved - appliedSync.lastActionSeq) > 0) return false;


            if (type == proto::AppPacketType::InputMouseButton && pkt.size() >= sizeof(proto::InputMouseButtonPayload))
            {
                const auto* b = reinterpret_cast<const proto::InputMouseButtonPayload*>(pkt.data());
                return b->isDown && b->button >= 1 && b->button <= 8 &&
                    (appliedSync.mouseButtons & (1U << (b->button - 1))) == 0;
            }
            if (type == proto::AppPacketType::InputKey && pkt.size() >= sizeof(proto::InputKeyPayload))
            {
                const auto* k = reinterpret_cast<const proto::InputKeyPayload*>(pkt.data());
                return k->isDown && k->vkCode < 256 &&
                    (appliedSync.heldKeys[k->vkCode >> 3] & (1U << (k->vkCode & 7))) == 0;
            }
            return false;
        };

        while (!ctx->stopFlag.load())
        {
            if (ctx->desktopInputResetPending.exchange(false))
                ctx->injector.ReleaseAllInputs();

            if (rumblePeer)
            {
                const uint64_t nowMs = NowMillis();
                for (size_t slot = 0; slot < UsbIpVirtualDevices::kMaxVirtualGamepads; ++slot)
                {
                    auto& feedback = rumbleFeedback[slot];
                    const uint16_t motors = ctx->virtualUsb.GetGamepadRumble(slot);
                    if (motors == feedback.motors && (motors == 0 || nowMs < feedback.nextRefreshMs)) continue;
                    proto::HostGamepadRumblePayload pkt{};
                    pkt.sequence = ++feedback.sequence;
                    pkt.controllerIndex = static_cast<uint8_t>(slot);
                    pkt.leftMotor = static_cast<uint8_t>(motors);
                    pkt.rightMotor = static_cast<uint8_t>(motors >> 8);
                    ctx->transport->SendEncrypted(proto::AppPacketType::HostGamepadRumble, &pkt, sizeof(pkt));
                    feedback.motors = motors;
                    feedback.nextRefreshMs = nowMs + 200;
                }
            }
            if (inputSyncPeer)
            {
                const uint64_t syncNowMs = NowMillis();
                if (syncNowMs - lastInputSyncMs >= kInputSyncSilenceReleaseMs && ctx->injector.HasHeldInput())
                {
                    OSM_LOG_WARN("No input state sync for %llu ms; releasing held keys/buttons",
                                 syncNowMs - lastInputSyncMs);
                    ctx->injector.ReleaseHeldInput();
                    lastInputSyncMs = syncNowMs;
                }
            }

            int r = ctx->transport->ReceiveEncrypted(plain, 10);
            if (r < 0)
            {
                if (!ctx->stopFlag.load() && ctx->callbacks.onEnded)
                {
                    ctx->callbacks.onEnded(-1, "Transport closed");
                }
                break;
            }
            const uint64_t nowMs = NowMillis();
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader))
            {
                if (nowMs - lastPeerRxMs >= clientKeepaliveTimeoutMs)
                {
                    OSM_LOG_WARN("Client keepalive timeout (%llu ms); ending host session", clientKeepaliveTimeoutMs);
                    ctx->stopFlag.store(true);
                    if (ctx->callbacks.onEnded)
                    {
                        ctx->callbacks.onEnded(-2, "Client connection timed out");
                    }
                    break;
                }
                continue;
            }


            bool closed = false;
            for (int burst = 0; burst < 32 && !ctx->stopFlag.load(); ++burst)
            {
                if (burst > 0)
                {
                    r = ctx->transport->ReceiveEncrypted(plain, 0);
                    if (r < 0)
                    {
                        if (!ctx->stopFlag.load() && ctx->callbacks.onEnded)
                        {
                            ctx->callbacks.onEnded(-1, "Transport closed");
                        }
                        closed = true;
                        break;
                    }
                    if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                lastPeerRxMs = nowMs;
                const auto* appHdr = reinterpret_cast<const proto::AppPacketHeader*>(plain.data());
                auto type = static_cast<proto::AppPacketType>(plain[0]);
                if (type != proto::AppPacketType::Ping && type != proto::AppPacketType::Pong &&
                    (appHdr->flags & proto::kAppFlagHasActionSeq) != 0 && appHdr->reserved != 0)
                {
                    if (!ctx->actionDedup.Accept(appHdr->reserved))
                    {
                        continue;
                    }
                }

                if (type == proto::AppPacketType::VideoIdrRequest)
                {
                    const int32_t cong = ctx->congestionLevel.load(std::memory_order_relaxed);
                    const uint64_t peerRttMs = std::max<uint64_t>(
                        ctx->transport->GetLastRttMs(),
                        ctx->clientFeedbackRttMs.load(std::memory_order_relaxed));
                    const uint64_t baseCooldownMs = (cong >= 2) ? 800ULL : (cong == 1 ? 550ULL : 280ULL);
                    const uint64_t rttFloorMs = std::clamp<uint64_t>(peerRttMs + 160ULL, 280ULL, 900ULL);
                    const uint64_t cooldownMs = std::max(baseCooldownMs, rttFloorMs);
                    const uint64_t lastKeyMs = std::max(
                        ctx->lastKeyFrameEmitMs.load(std::memory_order_relaxed),
                        ctx->lastIdrReqAcceptedMs.load(std::memory_order_relaxed));
                    if (lastKeyMs == 0 || (nowMs >= lastKeyMs && nowMs - lastKeyMs >= cooldownMs))
                    {
                        ctx->lastIdrReqAcceptedMs.store(nowMs, std::memory_order_relaxed);
                        const uint64_t winStart = ctx->idrReqBurstWindowStartMs.load(std::memory_order_relaxed);
                        uint32_t burstCount = 1;
                        if (winStart == 0 || (nowMs - winStart) > 4000ULL)
                        {
                            ctx->idrReqBurstWindowStartMs.store(nowMs, std::memory_order_relaxed);
                            ctx->idrReqBurstCount.store(1, std::memory_order_relaxed);
                        }
                        else
                        {
                            burstCount = ctx->idrReqBurstCount.fetch_add(1, std::memory_order_relaxed) + 1;
                        }
                        const auto route = static_cast<TransportRoute>(ctx->transport->GetTransportRoute());
                        if ((route == TransportRoute::CloudRelay && burstCount >= 2) ||
                            ((route == TransportRoute::P2pIPv4 || route == TransportRoute::PublicIPv6) &&
                             burstCount == 2))
                        {
                            ctx->emergencyIdrShrinkPending.store(true, std::memory_order_release);
                        }
                        ctx->idrRecoveryPending.store(true, std::memory_order_release);
                        ctx->encoder.ForceKeyFrame();
                    }
                }
                else if (type == proto::AppPacketType::VideoKeyChunkNack &&
                    plain.size() >= proto::kVideoKeyChunkNackHeaderSize)
                {
                    const auto* nack = reinterpret_cast<const proto::VideoKeyChunkNackPayload*>(plain.data());
                    const uint16_t count = std::min<uint16_t>(nack->missingCount, proto::kMaxNackChunksPerPacket);
                    const size_t expectedBytes =
                        proto::kVideoKeyChunkNackHeaderSize + static_cast<size_t>(count) * sizeof(uint16_t);
                    if (count > 0 && plain.size() >= expectedBytes)
                    {
                        HostSessionContext::PendingKeyNackRequest req;
                        req.frameId = nack->frameId;
                        req.chunkIndices.assign(nack->missingIndices, nack->missingIndices + count);
                        std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                        if (ctx->lastKeyCache.frameId == req.frameId &&
                            ctx->lastKeyCache.totalChunks == nack->totalChunks && !ctx->lastKeyCache.data.empty())
                        {
                            if (ctx->pendingKeyNacks.size() >= 4)
                            {
                                ctx->pendingKeyNacks.pop_front();
                            }
                            ctx->pendingKeyNacks.push_back(std::move(req));
                        }
                    }
                }
                else if (type == proto::AppPacketType::Ping && plain.size() >= sizeof(proto::PingPongPayload))
                {
                    auto pong = *reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                    if ((pong.hdr.flags & proto::kPingFlagHasTelemetry) != 0)
                    {
                        const uint32_t rttMs = pong.hdr.reserved;
                        const uint32_t lossPermille = static_cast<uint32_t>((pong.hdr.flags >> 1) & 0x3FU) * 2U;
                        ctx->transport->RecordRttMs(rttMs);
                        ctx->clientFeedbackRttMs.store(rttMs, std::memory_order_relaxed);
                        ctx->clientFeedbackLossPermille.store(lossPermille, std::memory_order_relaxed);
                        ctx->clientFeedbackSeq.fetch_add(1, std::memory_order_release);
                    }
                    pong.hdr.flags = 0;
                    pong.hdr.reserved = 0;
                    pong.hostTimeUs = NowMicros();
                    ctx->transport->SendEncrypted(proto::AppPacketType::Pong, &pong, sizeof(pong));
                }
                else if (type == proto::AppPacketType::AudioControl && plain.size() >= sizeof(
                    proto::AudioControlPayload))
                {
                    const auto* ctrl = reinterpret_cast<const proto::AudioControlPayload*>(plain.data());
                    ctx->audio.SetPaused(ctrl->muted != 0);
                    ctx->audioQualityPreset.store(ctrl->qualityPreset, std::memory_order_relaxed);
                    ctx->audioRequestedBitrateKbps.store(ctrl->targetBitrateKbps, std::memory_order_relaxed);
                    if (ctrl->targetBitrateKbps >= 64)
                    {
                        ctx->audio.SetTargetBitrateKbps(ctrl->targetBitrateKbps);
                    }
                    else if (ctrl->qualityPreset == 1) ctx->audio.SetTargetBitrateKbps(128);
                    else if (ctrl->qualityPreset == 2) ctx->audio.SetTargetBitrateKbps(192);
                    else if (ctrl->qualityPreset == 3) ctx->audio.SetTargetBitrateKbps(256);
                }
                else if (type == proto::AppPacketType::AuthRequest)
                {
                    proto::AuthResponsePayload resp{};
                    resp.hdr.flags = proto::kLocalPeerCaps | proto::kPeerCapDirectRecovery;
                    resp.accepted = 1;
                    resp.errorCode = 0;
                    CopyStringSafe(resp.message, sizeof(resp.message), "Authenticated");
                    ctx->transport->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                }
                else if (type == proto::AppPacketType::ControlSwitchDisplay && plain.size() >= sizeof(
                    proto::ControlSwitchDisplayPayload))
                {
                    if (ctx->isExtendedDisplay)
                    {
                        continue;
                    }
                    const auto* p = reinterpret_cast<const proto::ControlSwitchDisplayPayload*>(plain.data());
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        if (ctx->activeDisplayIndex != p->displayIndex)
                        {
                            ctx->activeDisplayIndex = p->displayIndex;
                            changed = true;
                        }
                    }
                    if (changed)
                    {
                        ctx->reconfigNeeded.store(true);
                    }
                    NotifyHostStatusDirty(ctx, changed, false);
                }
                else if (type == proto::AppPacketType::ControlVideoParams && plain.size() >= sizeof(
                    proto::ControlVideoParamsPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlVideoParamsPayload*>(plain.data());
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    HostVideoSettings settings = ctx->requestedVideoSettings;
                    if (p->targetWidth >= 0) settings.width = p->targetWidth;
                    if (p->targetHeight >= 0) settings.height = p->targetHeight;
                    if (p->fps > 0) settings.fps = p->fps;
                    if (p->bitrateKbps > 0) settings.bitrateKbps = p->bitrateKbps;
                    settings.hdr = (p->enableHdr != 0);
                    settings.yuv444 = (p->enableYuv444 != 0);
                    ctx->requestedVideoSettings = settings;
                    settings = ApplyHostVideoLimits(ctx->config, settings, ctx->transport->GetTransportRoute());

                    if (settings != ctx->videoSettings)
                    {
                        auto previous = ctx->videoSettings;
                        previous.bitrateKbps = settings.bitrateKbps;
                        ctx->videoSettings = settings;
                        if (settings == previous) ctx->bitrateLimitChanged.store(true);
                        else ctx->reconfigNeeded.store(true);
                    }
                }
                else if (type == proto::AppPacketType::ControlMouseMode && plain.size() >= sizeof(
                    proto::ControlMouseModePayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlMouseModePayload*>(plain.data());
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->mouseMode = std::clamp(p->mouseMode, 0, 2);
                        ctx->hideHostCursorInHostMode = (p->hideHostCursor != 0);
                        ApplyHostMouseModeLocked(ctx);
                    }
                    NotifyHostStatusDirty(ctx);
                }
                else if (type == proto::AppPacketType::ControlVirtualAudio && plain.size() >= sizeof(
                    proto::ControlVirtualAudioPayload))
                {
                    if (ctx->isExtendedDisplay) continue;
                    const auto* p = reinterpret_cast<const proto::ControlVirtualAudioPayload*>(plain.data());
                    bool spkOk = ctx->virtualUsb.SetVirtualSpeakerEnabled(p->virtualSpeakerEnabled != 0);
                    bool micOk = ctx->virtualUsb.SetVirtualMicEnabled(p->virtualMicEnabled != 0);
                    const bool speakerFailed = p->virtualSpeakerEnabled && !spkOk;
                    const bool micFailed = p->virtualMicEnabled && !micOk;
                    const char* action = "AUDIO_UPDATED";
                    if (speakerFailed && ctx->virtualUsb.LastSpeakerRouteFailed())
                    {
                        action = "VIRTUAL_SPEAKER_ROUTE_FAILED";
                    }
                    else if (speakerFailed || micFailed)
                    {
                        action = UsbIpVirtualDevices::IsDriverAvailable()
                                     ? "VIRTUAL_AUDIO_ATTACH_FAILED"
                                     : "AUDIO_DRIVER_UNAVAILABLE";
                    }
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->lastActionMsg = action;
                        ++ctx->lastActionSeq;
                    }
                    NotifyHostStatusDirty(ctx);
                }
                else if (type == proto::AppPacketType::ControlSystemAction && plain.size() >= sizeof(
                    proto::ControlSystemActionPayload))
                {
                    if (ctx->isExtendedDisplay) continue;
                    const auto* p = reinterpret_cast<const proto::ControlSystemActionPayload*>(plain.data());
                    {
                        std::lock_guard<std::mutex> sl(ctx->sysActionMutex);
                        ctx->sysActionQueue.push_back(p->action);
                    }
                    ctx->sysActionCv.notify_one();
                }
                else if (type == proto::AppPacketType::ControlTextFocus && plain.size() >= sizeof(
                    proto::ControlTextFocusPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlTextFocusPayload*>(plain.data());
                    if (p->enabled != 0)
                    {
                        ctx->textFocus.Start([ctx](const HostTextFocus::State& s)
                        {
                            if (ctx->stopFlag.load() || !ctx->transport) return;
                            proto::HostTextFocusPayload pkt{};
                            pkt.active = s.active ? 1 : 0;
                            pkt.hasRect = s.hasRect ? 1 : 0;
                            pkt.serial = s.serial;
                            pkt.x = s.x;
                            pkt.y = s.y;
                            pkt.w = s.w;
                            pkt.h = s.h;
                            ctx->transport->SendEncrypted(proto::AppPacketType::HostTextFocus, &pkt, sizeof(pkt));
                        });
                    }
                    else
                    {
                        ctx->textFocus.Stop();
                    }
                }
                else if (type == proto::AppPacketType::ClientMicAudioFrame &&
                    plain.size() >= sizeof(proto::AudioFrameHeader))
                {
                    const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                    if (plain.size() >= sizeof(proto::AudioFrameHeader) + hdr->payloadBytes)
                    {
                        ctx->audio.PushClientMicOpus(
                            plain.data() + sizeof(proto::AudioFrameHeader),
                            hdr->payloadBytes,
                            hdr->sampleRate,
                            hdr->channels,
                            hdr->sampleCount);
                    }
                }
                else if (type == proto::AppPacketType::AudioControl &&
                    plain.size() >= sizeof(proto::AudioControlPayload))
                {
                    const auto* ctrl = reinterpret_cast<const proto::AudioControlPayload*>(plain.data());
                    ctx->audio.SetPaused(ctrl->muted != 0);
                }
                else if (type == proto::AppPacketType::AuxData && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    if (ctx->callbacks.onAuxData)
                    {
                        ctx->callbacks.onAuxData(
                            plain.data() + sizeof(proto::AppPacketHeader),
                            static_cast<int32_t>(plain.size() - sizeof(proto::AppPacketHeader)));
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    ctx->stopFlag.store(true);
                    if (ctx->callbacks.onEnded)
                    {
                        ctx->callbacks.onEnded(0, "Peer disconnected");
                    }
                    closed = true;
                    break;
                }
                else if (type == proto::AppPacketType::InputStateSync &&
                    plain.size() >= sizeof(proto::InputStateSyncPayload))
                {
                    const auto* sync = reinterpret_cast<const proto::InputStateSyncPayload*>(plain.data());
                    lastInputSyncMs = nowMs;
                    if (ctx->actionDedup.IsNotNewerThan(sync->lastActionSeq))
                    {
                        appliedSync = *sync;
                        hasAppliedSync = true;
                        ctx->injector.ReconcileHeldInput(sync->mouseButtons, sync->heldKeys);
                    }
                }
                else
                {
                    const bool replayAsTap = isPressAlreadyReleased(type, plain);
                    ctx->injector.InjectPacket(plain.data(), plain.size());
                    if (replayAsTap)
                    {
                        std::vector<uint8_t> up(plain);
                        if (type == proto::AppPacketType::InputMouseButton)
                        {
                            reinterpret_cast<proto::InputMouseButtonPayload*>(up.data())->isDown = 0;
                        }
                        else
                        {
                            reinterpret_cast<proto::InputKeyPayload*>(up.data())->isDown = 0;
                        }
                        ctx->injector.InjectPacket(up.data(), up.size());
                    }
                }
            }
            if (closed) break;
        }
    }

    void HostAudioRecvLoop(HostSessionContext* ctx, OsmiumTransport* audioTransport)
    {
        if (!ctx || !audioTransport) return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        std::vector<uint8_t> plain;
        uint32_t cleanWindows = 0;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            if (ctx->audioTransport.load(std::memory_order_acquire) != audioTransport) break;

            int r = audioTransport->ReceiveEncrypted(plain, 20);
            if (r < 0)
            {
                OSM_LOG_WARN("Host independent audio channel ended; video session remains unaffected");
                break;
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            auto type = static_cast<proto::AppPacketType>(plain[0]);
            if (type == proto::AppPacketType::ClientMicAudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
            {
                const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                if (plain.size() >= sizeof(proto::AudioFrameHeader) + hdr->payloadBytes)
                {
                    ctx->audio.PushClientMicOpus(
                        plain.data() + sizeof(proto::AudioFrameHeader),
                        hdr->payloadBytes,
                        hdr->sampleRate,
                        hdr->channels,
                        hdr->sampleCount);
                }
            }
            else if (type == proto::AppPacketType::AudioPing && plain.size() >= sizeof(proto::AudioPingPongPayload))
            {
                auto pong = *reinterpret_cast<const proto::AudioPingPongPayload*>(plain.data());
                if ((pong.hdr.flags & proto::kAudioPingFlagHasTelemetry) != 0)
                {
                    const uint16_t lossPermille = pong.audioLossPermille;
                    const uint16_t jitterMs = pong.hdr.reserved;
                    const bool isRelayAudio =
                        (audioTransport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));


                    const bool needRedundancy = !isRelayAudio || (lossPermille >= 3U) || (jitterMs >= 20U);
                    if (needRedundancy)
                    {
                        cleanWindows = 0;
                        ctx->audio.SetRedundancyEnabled(true);
                    }
                    else if (++cleanWindows >= 12)
                    {
                        ctx->audio.SetRedundancyEnabled(false);
                    }

                    const int expectedLossPct = std::clamp(static_cast<int>(lossPermille / 10U) + 4, 4, 25);
                    ctx->audio.SetExpectedLossPerc(expectedLossPct);

                    if (ctx->audioRequestedBitrateKbps.load(std::memory_order_relaxed) == 0 &&
                        ctx->audioQualityPreset.load(std::memory_order_relaxed) == 0)
                    {
                        int autoKbps = 192;
                        if (lossPermille >= 80U) autoKbps = 128;
                        else if (lossPermille >= 35U) autoKbps = 160;
                        ctx->audio.SetTargetBitrateKbps(autoKbps);
                    }
                }
                pong.hdr.flags = 0;
                pong.hdr.reserved = 0;
                pong.hostTimeUs = NowMicros();
                audioTransport->SendEncrypted(proto::AppPacketType::AudioPong, &pong, sizeof(pong));
            }
            else if (type == proto::AppPacketType::AudioControl && plain.size() >= sizeof(proto::AudioControlPayload))
            {
                const auto* ctrl = reinterpret_cast<const proto::AudioControlPayload*>(plain.data());
                ctx->audio.SetPaused(ctrl->muted != 0);
                ctx->audioQualityPreset.store(ctrl->qualityPreset, std::memory_order_relaxed);
                ctx->audioRequestedBitrateKbps.store(ctrl->targetBitrateKbps, std::memory_order_relaxed);
                if (ctrl->targetBitrateKbps >= 64)
                {
                    ctx->audio.SetTargetBitrateKbps(ctrl->targetBitrateKbps);
                }
                else if (ctrl->qualityPreset == 1) ctx->audio.SetTargetBitrateKbps(128);
                else if (ctrl->qualityPreset == 2) ctx->audio.SetTargetBitrateKbps(192);
                else if (ctrl->qualityPreset == 3) ctx->audio.SetTargetBitrateKbps(256);
            }
            else if (type == proto::AppPacketType::Disconnect)
            {
                break;
            }
        }
    }

    struct AssembledVideoFrame
    {
        uint32_t frameId = 0;
        proto::VideoCodecId codecId = proto::VideoCodecId::H264;
        bool isKeyFrame = false;
        int width = 0;
        int height = 0;
        uint8_t colorFlags = 0;
        uint64_t captureTimeUs = 0;
        std::vector<uint8_t> payload;
        uint64_t firstChunkUs = 0; // [osmium-diag]
        uint64_t assembledUs = 0;  // [osmium-diag]
    };

    // [osmium-diag] Client-side video latency per stage, averaged over one stats window.
    // captureTimeUs from a Mac host is stamped when SendFrame starts (after encode).
    struct DiagVideoLatency
    {
        struct Stage
        {
            double sum = 0.0;
            double max = 0.0;
            uint32_t count = 0;
            void Add(double ms)
            {
                sum += ms;
                if (ms > max) max = ms;
                ++count;
            }
            double Avg() const { return count ? sum / count : 0.0; }
        };

        // Frame-to-frame interval; gaps of 100 ms or more are idle screens, not pacing.
        struct Gap
        {
            double sum = 0.0;
            double sumSq = 0.0;
            double max = 0.0;
            uint32_t count = 0;
            uint32_t over16 = 0;
            void Add(uint64_t us)
            {
                if (us == 0 || us >= 100000) return;
                const double ms = us / 1000.0;
                sum += ms;
                sumSq += ms * ms;
                if (ms > max) max = ms;
                if (ms >= 16.0) ++over16;
                ++count;
            }
            double Avg() const { return count ? sum / count : 0.0; }
            double Sd() const
            {
                if (count < 2) return 0.0;
                const double mean = sum / count;
                return std::sqrt(std::max(0.0, sumSq / count - mean * mean));
            }
        };

        Stage net, reasm, queue, render, total;
        Gap sendGap, presentGap;
        uint64_t prevSendUs = 0;
        uint64_t prevDoneUs = 0;
        uint32_t frames = 0;
        uint32_t backlogFrames = 0;

        void Add(const AssembledVideoFrame& f, uint64_t popUs, uint64_t doneUs, bool hasOffset, int64_t offsetUs,
                 size_t queuedAfterPop)
        {
            ++frames;
            if (queuedAfterPop > 0) ++backlogFrames;
            if (f.firstChunkUs && f.assembledUs >= f.firstChunkUs) reasm.Add((f.assembledUs - f.firstChunkUs) / 1000.0);
            if (f.assembledUs && popUs >= f.assembledUs) queue.Add((popUs - f.assembledUs) / 1000.0);
            if (doneUs >= popUs) render.Add((doneUs - popUs) / 1000.0);
            if (prevSendUs && f.captureTimeUs > prevSendUs) sendGap.Add(f.captureTimeUs - prevSendUs);
            if (prevDoneUs && doneUs > prevDoneUs) presentGap.Add(doneUs - prevDoneUs);
            if (f.captureTimeUs) prevSendUs = f.captureTimeUs;
            prevDoneUs = doneUs;
            if (hasOffset && f.captureTimeUs && f.firstChunkUs)
            {
                const double sentUs = static_cast<double>(f.captureTimeUs) + static_cast<double>(offsetUs);
                net.Add((static_cast<double>(f.firstChunkUs) - sentUs) / 1000.0);
                total.Add((static_cast<double>(doneUs) - sentUs) / 1000.0);
            }
        }

        std::string Flush()
        {
            if (frames == 0) return {};
            char line[448];
            snprintf(line, sizeof(line),
                     "Lat ms avg/max  net %.1f/%.1f  asm %.1f/%.1f  queue %.1f/%.1f  dec+present %.1f/%.1f  "
                     "send->present %.1f/%.1f  (%u fr, backlog %u)  "
                     "gap ms avg/sd/max/>=16  send %.1f/%.1f/%.1f/%u  present %.1f/%.1f/%.1f/%u",
                     net.Avg(), net.max, reasm.Avg(), reasm.max, queue.Avg(), queue.max, render.Avg(), render.max,
                     total.Avg(), total.max, frames, backlogFrames,
                     sendGap.Avg(), sendGap.Sd(), sendGap.max, sendGap.over16,
                     presentGap.Avg(), presentGap.Sd(), presentGap.max, presentGap.over16);
            const uint64_t keepSendUs = prevSendUs;
            const uint64_t keepDoneUs = prevDoneUs;
            *this = DiagVideoLatency{};
            prevSendUs = keepSendUs;
            prevDoneUs = keepDoneUs;
            return line;
        }
    };

    struct PendingFrameChunks
    {
        struct FecBlock
        {
            uint16_t start = 0;
            uint8_t dataCount = 0;
            uint8_t parityCount = 0;
            uint8_t parityReceived = 0;
            std::vector<uint8_t> parityMask;
            std::vector<uint8_t> parity;
        };

        proto::VideoCodecId codecId = proto::VideoCodecId::H264;
        bool isKeyFrame = false;
        bool fecRepaired = false;
        int width = 0;
        int height = 0;
        uint8_t colorFlags = 0;
        uint64_t captureTimeUs = 0;
        uint64_t firstChunkUs = 0; // [osmium-diag]
        uint16_t totalChunks = 0;
        uint16_t receivedCount = 0;
        uint32_t chunkStride = 0;
        uint32_t lastChunkSize = 0;
        uint32_t frameBytes = 0;
        uint64_t createdMs = 0;
        uint64_t lastChunkMs = 0;
        uint64_t lastNackMs = 0;
        uint8_t nackAttempts = 0;
        std::vector<uint8_t> receivedMask;
        std::vector<uint8_t> flatBuf;
        std::vector<uint8_t> lastChunkBuf;
        std::vector<FecBlock> fecBlocks;
    };

    using SessionVideoDecodeGate = osmium::VideoDecodeGate<AssembledVideoFrame>;

    struct ReassemblyDiag
    {
        std::atomic<uint32_t> assembledKey{0};
        std::atomic<uint32_t> assembledP{0};
        std::atomic<uint32_t> invalidChunk{0};
        std::atomic<uint32_t> dupChunk{0};
        std::atomic<uint32_t> evictedKey{0};
        std::atomic<uint32_t> evictedP{0};
        std::atomic<uint32_t> fecParityRecv{0};
        std::atomic<uint32_t> fecRecoveredChunks{0};
        std::atomic<uint32_t> fecRecoveredFrames{0};
        uint64_t lastEvictKeyLogMs = 0;
    };


    struct CompletedFrameRing
    {
        uint32_t ids[512] = {};

        bool Contains(uint32_t id) const { return id != 0 && ids[id & 511U] == id; }
        void Add(uint32_t id) { ids[id & 511U] = id; }
    };

    PendingFrameChunks* AcquirePendingFrame(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t frameId,
        uint16_t totalChunks,
        uint8_t codecId,
        bool isKey,
        uint16_t width,
        uint16_t height,
        uint8_t colorFlags,
        uint64_t captureTimeUs,
        uint64_t nowMs,
        ReassemblyDiag* diag)
    {
        if (pending.find(frameId) == pending.end())
        {
            constexpr size_t kMaxPendingReasmFrames = 64;
            while (pending.size() >= kMaxPendingReasmFrames)
            {
                auto victim = pending.end();
                for (auto it = pending.begin(); it != pending.end(); ++it)
                {
                    if (!it->second.isKeyFrame)
                    {
                        victim = it;
                        break;
                    }
                }
                if (victim == pending.end())
                {
                    victim = pending.begin();
                }
                if (diag)
                {
                    if (victim->second.isKeyFrame)
                    {
                        const uint32_t evK = diag->evictedKey.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (evK <= 5 || (nowMs - diag->lastEvictKeyLogMs) >= 2000ULL)
                        {
                            diag->lastEvictKeyLogMs = nowMs;
                            OSM_LOG_WARN(
                                "Client reasm evicted IN-FLIGHT KEYFRAME frameId=%u (%u/%u chunks, age=%llums) for new frameId=%u (isKey=%d, evK=%u)",
                                victim->first, victim->second.receivedCount, victim->second.totalChunks,
                                nowMs >= victim->second.createdMs ? (nowMs - victim->second.createdMs) : 0ULL,
                                frameId, isKey ? 1 : 0, evK);
                        }
                    }
                    else
                    {
                        diag->evictedP.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                pending.erase(victim);
            }
        }

        auto& pf = pending[frameId];
        if (pf.receivedMask.empty())
        {
            pf.codecId = static_cast<proto::VideoCodecId>(codecId);
            pf.isKeyFrame = isKey;
            pf.width = width;
            pf.height = height;
            pf.colorFlags = colorFlags;
            pf.captureTimeUs = captureTimeUs;
            pf.firstChunkUs = NowMicros(); // [osmium-diag]
            pf.totalChunks = totalChunks;
            pf.receivedMask.assign(totalChunks, 0);
            pf.createdMs = nowMs;
            pf.lastChunkMs = nowMs;
            pf.lastNackMs = 0;
            pf.nackAttempts = 0;
        }
        else if (pf.totalChunks != totalChunks)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return &pf;
    }

    bool EnsurePendingStride(PendingFrameChunks& pf, uint32_t stride)
    {
        if (pf.chunkStride != 0) return pf.chunkStride == stride;
        if (stride == 0 || stride > 32768) return false;
        pf.chunkStride = stride;
        pf.flatBuf.resize(static_cast<size_t>(pf.totalChunks) * pf.chunkStride);
        if (!pf.lastChunkBuf.empty())
        {
            const size_t lastOff = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride;
            if (pf.lastChunkBuf.size() > pf.chunkStride)
            {
                pf.flatBuf.resize(lastOff + pf.lastChunkBuf.size());
            }
            memcpy(pf.flatBuf.data() + lastOff, pf.lastChunkBuf.data(), pf.lastChunkBuf.size());
            pf.lastChunkSize = static_cast<uint32_t>(pf.lastChunkBuf.size());
            pf.lastChunkBuf.clear();
            pf.lastChunkBuf.shrink_to_fit();
        }
        return true;
    }


    void TryRecoverFecBlock(PendingFrameChunks& pf, PendingFrameChunks::FecBlock& blk, ReassemblyDiag* diag)
    {
        if (pf.chunkStride == 0 || pf.frameBytes == 0) return;
        const int k = blk.dataCount;
        const int m = blk.parityCount;
        int missing = 0;
        for (int i = 0; i < k; ++i)
        {
            if (pf.receivedMask[blk.start + i] == 0) ++missing;
        }
        if (missing == 0 || blk.parityReceived < missing) return;

        const size_t stride = pf.chunkStride;
        const size_t fullBytes = static_cast<size_t>(pf.totalChunks) * stride;
        if (pf.flatBuf.size() != fullBytes) return;

        uint8_t* shards[fec::kMaxBlockShards];
        uint8_t present[fec::kMaxBlockShards];
        for (int i = 0; i < k; ++i)
        {
            shards[i] = pf.flatBuf.data() + static_cast<size_t>(blk.start + i) * stride;
            present[i] = pf.receivedMask[blk.start + i];
        }
        for (int j = 0; j < m; ++j)
        {
            shards[k + j] = blk.parity.data() + static_cast<size_t>(j) * stride;
            present[k + j] = blk.parityMask[j];
        }
        if (!fec::Reconstruct(shards, present, k, m, stride)) return;

        for (int i = 0; i < k; ++i)
        {
            const uint16_t ci = static_cast<uint16_t>(blk.start + i);
            if (pf.receivedMask[ci] != 0) continue;
            pf.receivedMask[ci] = 1;
            pf.receivedCount++;
            if (ci + 1 == pf.totalChunks)
            {
                pf.lastChunkSize = pf.frameBytes - static_cast<uint32_t>((pf.totalChunks - 1) * stride);
            }
        }
        pf.fecRepaired = true;
        if (diag) diag->fecRecoveredChunks.fetch_add(static_cast<uint32_t>(missing), std::memory_order_relaxed);
    }

    bool FinalizePendingFrame(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        uint32_t frameId,
        PendingFrameChunks& pf,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag,
        CompletedFrameRing* completed)
    {
        const size_t finalSize = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride + pf.lastChunkSize;
        pf.flatBuf.resize(finalSize);

        outFrame.frameId = frameId;
        outFrame.codecId = pf.codecId;
        outFrame.isKeyFrame = pf.isKeyFrame;
        outFrame.width = pf.width;
        outFrame.height = pf.height;
        outFrame.colorFlags = pf.colorFlags;
        outFrame.captureTimeUs = pf.captureTimeUs;
        outFrame.firstChunkUs = pf.firstChunkUs; // [osmium-diag]
        outFrame.payload = std::move(pf.flatBuf);

        if (completed) completed->Add(frameId);
        if (diag && pf.fecRepaired) diag->fecRecoveredFrames.fetch_add(1, std::memory_order_relaxed);

        if (outFrame.isKeyFrame)
        {
            if (diag) diag->assembledKey.fetch_add(1, std::memory_order_relaxed);
            lastCompletedKeyFrameId = frameId;
            for (auto it = pending.begin(); it != pending.end();)
            {
                if (it->first < frameId) it = pending.erase(it);
                else ++it;
            }
        }
        else if (diag)
        {
            diag->assembledP.fetch_add(1, std::memory_order_relaxed);
        }
        pending.erase(frameId);
        return true;
    }

    bool TryAssembleVideoChunk(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        const proto::VideoChunkHeader* hdr,
        const uint8_t* dataPtr,
        size_t dataBytes,
        uint64_t nowMs,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag = nullptr,
        CompletedFrameRing* completed = nullptr)
    {
        if (hdr->totalChunks == 0 || hdr->chunkIndex >= hdr->totalChunks)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const bool isKey = hdr->isKeyFrame != 0;


        if ((isKey && hdr->frameId <= lastCompletedKeyFrameId) || (completed && completed->Contains(hdr->frameId)))
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        if (hdr->totalChunks == 1)
        {
            outFrame.frameId = hdr->frameId;
            outFrame.codecId = static_cast<proto::VideoCodecId>(hdr->codecId);
            outFrame.isKeyFrame = isKey;
            outFrame.width = hdr->width;
            outFrame.height = hdr->height;
            outFrame.colorFlags = hdr->colorFlags;
            outFrame.captureTimeUs = hdr->captureTimeUs;
            outFrame.firstChunkUs = NowMicros(); // [osmium-diag]
            outFrame.payload.assign(dataPtr, dataPtr + dataBytes);
            if (completed) completed->Add(hdr->frameId);
            pending.erase(hdr->frameId);

            if (isKey)
            {
                if (diag) diag->assembledKey.fetch_add(1, std::memory_order_relaxed);
                lastCompletedKeyFrameId = hdr->frameId;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    if (it->first < hdr->frameId) it = pending.erase(it);
                    else ++it;
                }
            }
            else if (diag)
            {
                diag->assembledP.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }

        PendingFrameChunks* pfp = AcquirePendingFrame(
            pending, hdr->frameId, hdr->totalChunks, hdr->codecId, isKey, hdr->width, hdr->height,
            hdr->colorFlags, hdr->captureTimeUs, nowMs, diag);
        if (!pfp) return false;
        auto& pf = *pfp;

        if (pf.receivedMask[hdr->chunkIndex] != 0)
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pf.lastChunkMs = nowMs;

        const bool isLastChunk = (hdr->chunkIndex + 1 == pf.totalChunks);
        if (!isLastChunk)
        {
            if (dataBytes == 0 || !EnsurePendingStride(pf, static_cast<uint32_t>(std::min<size_t>(dataBytes, 65536))))
            {
                if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
                return false;
            }

            const size_t offset = static_cast<size_t>(hdr->chunkIndex) * pf.chunkStride;
            memcpy(pf.flatBuf.data() + offset, dataPtr, dataBytes);
        }
        else
        {
            if (pf.chunkStride == 0)
            {
                pf.lastChunkBuf.assign(dataPtr, dataPtr + dataBytes);
                pf.lastChunkSize = static_cast<uint32_t>(dataBytes);
            }
            else
            {
                const size_t lastOff = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride;
                if (dataBytes > pf.chunkStride)
                {
                    pf.flatBuf.resize(lastOff + dataBytes);
                }
                memcpy(pf.flatBuf.data() + lastOff, dataPtr, dataBytes);
                pf.lastChunkSize = static_cast<uint32_t>(dataBytes);
            }
        }

        pf.receivedMask[hdr->chunkIndex] = 1;
        pf.receivedCount++;

        if (pf.receivedCount != pf.totalChunks && !pf.fecBlocks.empty())
        {
            for (auto& blk : pf.fecBlocks)
            {
                if (hdr->chunkIndex >= blk.start && hdr->chunkIndex < blk.start + blk.dataCount)
                {
                    TryRecoverFecBlock(pf, blk, diag);
                    break;
                }
            }
        }

        if (pf.receivedCount != pf.totalChunks)
        {
            return false;
        }
        return FinalizePendingFrame(pending, lastCompletedKeyFrameId, hdr->frameId, pf, outFrame, diag, completed);
    }

    bool TryAssembleVideoFecChunk(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        const proto::VideoFecHeader* fh,
        const uint8_t* dataPtr,
        size_t dataBytes,
        uint64_t nowMs,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag = nullptr,
        CompletedFrameRing* completed = nullptr)
    {
        const int k = fh->blockDataCount;
        const int m = fh->blockParityCount;
        const size_t stride = fh->shardBytes;
        const size_t total = fh->totalChunks;
        if (total == 0 || !fec::IsValidBlock(k, m) || fh->parityIndex >= m ||
            static_cast<size_t>(fh->blockStart) + static_cast<size_t>(k) > total ||
            stride == 0 || stride > 32768 || dataBytes != stride ||
            fh->frameBytes <= (total - 1) * stride || fh->frameBytes > total * stride)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (diag) diag->fecParityRecv.fetch_add(1, std::memory_order_relaxed);


        const bool isKey = fh->isKeyFrame != 0;
        if ((isKey && fh->frameId <= lastCompletedKeyFrameId) || (completed && completed->Contains(fh->frameId)))
        {
            return false;
        }

        PendingFrameChunks* pfp = AcquirePendingFrame(
            pending, fh->frameId, fh->totalChunks, fh->codecId, isKey, fh->width, fh->height,
            fh->colorFlags, fh->captureTimeUs, nowMs, diag);
        if (!pfp) return false;
        auto& pf = *pfp;
        if (!EnsurePendingStride(pf, static_cast<uint32_t>(stride)) ||
            (pf.frameBytes != 0 && pf.frameBytes != fh->frameBytes))
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pf.frameBytes = fh->frameBytes;

        PendingFrameChunks::FecBlock* blk = nullptr;
        for (auto& b : pf.fecBlocks)
        {
            if (b.start == fh->blockStart)
            {
                blk = &b;
                break;
            }
        }
        if (!blk)
        {
            pf.fecBlocks.emplace_back();
            blk = &pf.fecBlocks.back();
            blk->start = fh->blockStart;
            blk->dataCount = static_cast<uint8_t>(k);
            blk->parityCount = static_cast<uint8_t>(m);
            blk->parityMask.assign(static_cast<size_t>(m), 0);
            blk->parity.assign(static_cast<size_t>(m) * stride, 0);
        }
        else if (blk->dataCount != k || blk->parityCount != m)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (blk->parityMask[fh->parityIndex] != 0)
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        memcpy(blk->parity.data() + static_cast<size_t>(fh->parityIndex) * stride, dataPtr, stride);
        blk->parityMask[fh->parityIndex] = 1;
        blk->parityReceived++;
        pf.lastChunkMs = nowMs;

        TryRecoverFecBlock(pf, *blk, diag);
        if (pf.receivedCount != pf.totalChunks)
        {
            return false;
        }
        return FinalizePendingFrame(pending, lastCompletedKeyFrameId, fh->frameId, pf, outFrame, diag, completed);
    }

    struct PendingUdpAction
    {
        proto::AppPacketType type = proto::AppPacketType::InputKey;
        std::vector<uint8_t> payload;
        uint64_t firstSendUs = 0;
        uint64_t nextSendUs = 0;
        int copiesSent = 0;
    };


    constexpr uint64_t kUdpActionRetxOffsetsUs[] = {4000ULL, 15000ULL, 45000ULL, 120000ULL};

    struct EmbeddedClientContext
    {
        OsmiumTransport* transport = nullptr;
        std::atomic<OsmiumTransport*> audioTransport{nullptr};
        std::mutex audioAttachMutex;
        std::atomic<bool> audioMuted{false};
        OsmiumClientConfig config{};
        std::string preferredDecoderGpuId;
        OsmiumClientCallbacks callbacks{};

        ClientVideoDecoder decoder;
        ClientAudioPlayer audioPlayer;
        ClientMicCapture micCapture;

        std::atomic<bool> stopFlag{false};
        std::atomic<bool> remoteEnded{false};
        std::mutex endReasonMutex;
        std::string remoteEndReason;

        std::mutex queueMutex;
        std::condition_variable queueCv;
        std::deque<AssembledVideoFrame> frameQueue;
        SessionVideoDecodeGate decodeGate;
        std::atomic<int64_t> diagClockOffsetUs{0};    // [osmium-diag] client clock - host clock
        std::atomic<bool> diagHasClockOffset{false};  // [osmium-diag]

        std::atomic<uint32_t> actionSeqCounter{1};
        std::mutex retxMutex;
        std::deque<PendingUdpAction> udpRetxQueue;


        std::mutex inputStateMutex;
        uint8_t heldMouseButtons = 0;
        uint8_t heldKeys[32] = {};
        uint16_t heldKeyScan[256] = {};
        uint8_t heldKeyExt[256] = {};
        uint64_t nextInputSyncMs = 0;
        uint8_t inputSyncBurst = 0;
        std::atomic<bool> hasLastAbsMouse{false};
        std::atomic<float> lastAbsMouseX{0.5f};
        std::atomic<float> lastAbsMouseY{0.5f};

        std::atomic<uint32_t> receivedFrames{0};
        std::atomic<uint32_t> droppedFrames{0};
        std::atomic<uint64_t> bytesRecvWindow{0};
        std::atomic<uint32_t> micSeqCounter{1};

        ReassemblyDiag reasmDiag;
        std::atomic<uint64_t> videoChunksRecv{0};
        std::atomic<uint64_t> videoKeyChunksRecv{0};
        std::atomic<uint32_t> lastVideoChunkFrameId{0};
        std::atomic<uint16_t> lastVideoChunkTotal{0};
        std::atomic<uint32_t> lastKeyChunkFrameId{0};
        std::atomic<uint16_t> lastKeyChunkTotal{0};
        std::atomic<uint32_t> reasmStalePurgedP{0};
        std::atomic<uint32_t> reasmStalePurgedKey{0};
        std::atomic<uint32_t> pendingSizeNow{0};
        std::atomic<uint32_t> gateQueueDropped{0};
        std::atomic<uint32_t> gateSelectDropped{0};
        std::atomic<uint32_t> idrReqSent{0};
        std::atomic<uint32_t> keyNackSent{0};
        std::atomic<uint64_t> activeKeyNackUntilMs{0};
        std::atomic<uint32_t> decodeOkCount{0};
        std::atomic<uint32_t> decodeFailCount{0};
        std::atomic<uint64_t> lastRecvAnyPktMs{0};
        std::atomic<uint64_t> lastRecvVideoChunkMs{0};
        std::atomic<uint64_t> lastRenderOkMs{0};
        std::atomic<uint64_t> pongRecvCount{0};
        std::atomic<uint64_t> statusJsonRecvCount{0};

        std::atomic<int32_t> nativeWidth{0};
        std::atomic<int32_t> nativeHeight{0};
        std::atomic<int32_t> activeDisplayIndex{0};
        std::atomic<int32_t> mouseMode{0};
        std::atomic<int32_t> virtualMouseEngaged{0};
        std::atomic<int32_t> enableHdr{0};
        std::atomic<int32_t> enableYuv444{0};

        SDL_Gamepad* gamepads[4]{};
        SDL_JoystickID gamepadIds[4]{};

        std::mutex callbackMutex;
        std::condition_variable callbackCv;
        bool hasPendingStatusJson = false;
        std::string pendingStatusJson;
        bool hasPendingCursorShape = false;
        int32_t pendingCursorShape = 32512;
        OsmiumClientCursorShapeCallback cursorShapeCallback = nullptr;
        std::deque<std::vector<uint8_t>> pendingAuxData;

        std::thread recvThread;
        std::thread audioRecvThread;
        std::thread renderThread;
        std::thread callbackThread;
    };

    void ParseStatusHintFields(EmbeddedClientContext* c, const std::string& json)
    {
        auto extractInt = [&](const char* key, int32_t& outVal)
        {
            std::string pat = std::string("\"") + key + "\":";
            size_t p = json.find(pat);
            if (p == std::string::npos) return;
            p += pat.size();
            outVal = atoi(json.c_str() + p);
        };
        auto extractBool = [&](const char* key, int32_t& outVal)
        {
            std::string pat = std::string("\"") + key + "\":";
            size_t p = json.find(pat);
            if (p == std::string::npos) return;
            p += pat.size();
            outVal = (json.compare(p, 4, "true") == 0) ? 1 : 0;
        };

        int32_t nw = 0, nh = 0, ad = 0, mm = 0, vm = 0, hdr = 0, y444 = 0;
        extractInt("nativeWidth", nw);
        extractInt("nativeHeight", nh);
        extractInt("activeDisplayIndex", ad);
        extractInt("mouseMode", mm);
        extractBool("virtualMouseEngaged", vm);
        extractBool("hdr", hdr);
        extractBool("yuv444", y444);

        if (nw > 0) c->nativeWidth.store(nw);
        if (nh > 0) c->nativeHeight.store(nh);
        c->activeDisplayIndex.store(ad);
        c->mouseMode.store(mm);
        c->virtualMouseEngaged.store(vm);
        c->enableHdr.store(hdr);
        c->enableYuv444.store(y444);
    }

    void SendReliableIdrRequest(OsmiumTransport* transport)
    {
        if (!transport) return;
        proto::AppPacketHeader idrReq{};
        transport->SendEncrypted(proto::AppPacketType::VideoIdrRequest, &idrReq, sizeof(idrReq));
        if (!transport->IsKcpActive() &&
            transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            transport->SendEncrypted(proto::AppPacketType::VideoIdrRequest, &idrReq, sizeof(idrReq));
        }
    }

    bool SendKeyframeNacksIfNeeded(
        OsmiumTransport* transport,
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t maxSeenFrameId,
        uint64_t nowMs,
        uint64_t rttMs,
        std::atomic<uint32_t>* nackSentCounter = nullptr,
        std::atomic<uint64_t>* activeKeyNackUntilMs = nullptr)
    {
        if (!transport ||
            transport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            return false;
        }
        const uint64_t reorderTriggerMs = std::clamp<uint64_t>(rttMs / 5ULL + 20ULL, 25ULL, 55ULL);
        const uint64_t stallTriggerMs = std::clamp<uint64_t>(rttMs / 2ULL + 75ULL, 90ULL, 220ULL);
        const uint64_t nackRetryMs = std::clamp<uint64_t>(rttMs + 80ULL, 120ULL, 380ULL);
        bool sentAny = false;

        for (auto it = pending.rbegin(); it != pending.rend(); ++it)
        {
            auto& pf = it->second;
            if (!pf.isKeyFrame || pf.totalChunks < 2 || pf.receivedCount >= pf.totalChunks) continue;


            if (pf.nackAttempts >= 5) break;
            const uint64_t idleMs = (nowMs >= pf.lastChunkMs) ? (nowMs - pf.lastChunkMs) : 0ULL;
            const bool newerFrameArrived = (maxSeenFrameId > it->first);
            const bool ready = (newerFrameArrived && idleMs >= reorderTriggerMs) || (idleMs >= stallTriggerMs);
            if (!ready) break;
            if (pf.lastNackMs != 0 && nowMs >= pf.lastNackMs && (nowMs - pf.lastNackMs) < nackRetryMs) break;

            proto::VideoKeyChunkNackPayload nack{};
            nack.frameId = it->first;
            nack.totalChunks = pf.totalChunks;
            uint16_t count = 0;
            for (uint16_t ci = 0; ci < pf.totalChunks && count < proto::kMaxNackChunksPerPacket; ++ci)
            {
                if (ci < pf.receivedMask.size() && pf.receivedMask[ci] == 0)
                {
                    nack.missingIndices[count++] = ci;
                }
            }
            if (count > 0)
            {
                nack.missingCount = count;
                const size_t pktSize =
                    proto::kVideoKeyChunkNackHeaderSize + static_cast<size_t>(count) * sizeof(uint16_t);
                transport->SendEncrypted(proto::AppPacketType::VideoKeyChunkNack, &nack, pktSize);
                pf.lastNackMs = nowMs;
                pf.nackAttempts++;
                if (nackSentCounter) nackSentCounter->fetch_add(1, std::memory_order_relaxed);


                if (activeKeyNackUntilMs && pf.nackAttempts == 1)
                {
                    activeKeyNackUntilMs->store(
                        nowMs + std::clamp<uint64_t>(rttMs + 220ULL, 260ULL, 650ULL),
                        std::memory_order_relaxed);
                }
                sentAny = true;
            }
            break;
        }
        return sentAny;
    }

    void EmbeddedClientCallbackLoop(EmbeddedClientContext* ctx)
    {
        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            std::string statusJson;
            bool hasStatus = false;
            int32_t cursorShape = 32512;
            bool hasCursorShape = false;
            OsmiumClientCursorShapeCallback cursorCb = nullptr;
            std::vector<uint8_t> auxPkt;
            bool hasAux = false;

            {
                std::unique_lock<std::mutex> lock(ctx->callbackMutex);
                ctx->callbackCv.wait(lock, [ctx]
                {
                    return ctx->stopFlag.load(std::memory_order_acquire) ||
                        ctx->hasPendingStatusJson ||
                        ctx->hasPendingCursorShape ||
                        !ctx->pendingAuxData.empty();
                });
                if (ctx->stopFlag.load(std::memory_order_acquire)) break;

                if (ctx->hasPendingCursorShape)
                {
                    cursorShape = ctx->pendingCursorShape;
                    cursorCb = ctx->cursorShapeCallback;
                    ctx->hasPendingCursorShape = false;
                    hasCursorShape = true;
                }
                else if (ctx->hasPendingStatusJson)
                {
                    statusJson = std::move(ctx->pendingStatusJson);
                    ctx->pendingStatusJson.clear();
                    ctx->hasPendingStatusJson = false;
                    hasStatus = true;
                }
                else if (!ctx->pendingAuxData.empty())
                {
                    auxPkt = std::move(ctx->pendingAuxData.front());
                    ctx->pendingAuxData.pop_front();
                    hasAux = true;
                }
            }

            if (hasCursorShape && cursorCb)
            {
                cursorCb(cursorShape);
            }
            if (hasStatus && ctx->callbacks.onStatusJson)
            {
                ctx->callbacks.onStatusJson(statusJson.c_str());
            }
            if (hasAux && ctx->callbacks.onAuxData && !auxPkt.empty())
            {
                ctx->callbacks.onAuxData(auxPkt.data(), static_cast<int32_t>(auxPkt.size()));
            }
        }
    }

    bool FlushPendingUdpActions(EmbeddedClientContext* ctx);
    void MaybeSendInputStateSync(EmbeddedClientContext* ctx, uint64_t nowMs);

    void EmbeddedClientRecvLoop(EmbeddedClientContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::map<uint32_t, PendingFrameChunks> pending;
        CompletedFrameRing completedFrames;
        uint32_t lastCompletedKeyFrameId = 0;
        uint32_t maxSeenFrameId = 0;
        uint64_t lastStalePurgeMs = NowMillis();
        uint64_t lastKeyNackCheckMs = lastStalePurgeMs;
        uint64_t lastStaleKeyLogMs = 0;
        uint64_t lastPingMs = 0;
        uint64_t lastReportedRttSeq = 0;
        std::vector<uint8_t> plain;

        while (!ctx->stopFlag.load())
        {
            uint64_t preNowMs = NowMillis();
            if (preNowMs - lastPingMs >= 250ULL)
            {
                lastPingMs = preNowMs;
                const uint32_t lossX100 = ctx->transport->GetRecentLossPercentX100();
                const uint8_t lossSteps = static_cast<uint8_t>(std::min<uint32_t>(63U, (lossX100 + 19U) / 20U));
                const uint64_t curRttSeq = ctx->transport->GetRttSampleSeq();
                const bool freshRtt = (curRttSeq != lastReportedRttSeq);
                if (freshRtt) lastReportedRttSeq = curRttSeq;
                proto::PingPongPayload ping{};
                if (freshRtt || lossSteps > 0)
                {
                    ping.hdr.flags = proto::kPingFlagHasTelemetry | static_cast<uint8_t>(lossSteps << 1);
                    ping.hdr.reserved = freshRtt
                                            ? static_cast<uint16_t>(std::clamp<uint32_t>(
                                                ctx->transport->GetLastRttMs(), 1U, 65535U))
                                            : 0U;
                }
                ping.timestampUs = NowMicros();
                ctx->transport->SendEncrypted(proto::AppPacketType::Ping, &ping, sizeof(ping));
            }

            int r = ctx->transport->ReceiveEncrypted(plain, 8);
            if (r < 0)
            {
                ctx->remoteEnded.store(true);
                ctx->queueCv.notify_all();
                break;
            }
            uint64_t nowMs = NowMillis();

            FlushPendingUdpActions(ctx);
            MaybeSendInputStateSync(ctx, nowMs);
            if (!pending.empty() && (nowMs - lastKeyNackCheckMs) >= 15ULL)
            {
                lastKeyNackCheckMs = nowMs;
                SendKeyframeNacksIfNeeded(
                    ctx->transport,
                    pending,
                    maxSeenFrameId,
                    nowMs,
                    ctx->transport->GetLastRttMs(),
                    &ctx->keyNackSent,
                    &ctx->activeKeyNackUntilMs);
            }
            if (!pending.empty() && (nowMs - lastStalePurgeMs) >= 40)
            {
                lastStalePurgeMs = nowMs;
                const uint64_t rtt = ctx->transport->GetLastRttMs();
                const bool isRelay =
                    (ctx->transport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const uint64_t pStaleTimeoutMs = std::clamp<uint64_t>(rtt * 3ULL + 100ULL, 150ULL, 650ULL);
                bool purged = false;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    const auto& frame = it->second;
                    const uint64_t deadlineMs = frame.isKeyFrame && !isRelay
                        ? video::KeyframeRepairDeadlineMs(frame.createdMs, frame.lastChunkMs, frame.lastNackMs, rtt)
                        : frame.createdMs + pStaleTimeoutMs;
                    if (nowMs > deadlineMs)
                    {
                        if (it->second.isKeyFrame)
                        {
                            const uint32_t spK = ctx->reasmStalePurgedKey.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (spK <= 5 || (nowMs - lastStaleKeyLogMs) >= 2000ULL)
                            {
                                lastStaleKeyLogMs = nowMs;
                                OSM_LOG_WARN(
                                    "Client reasm stale-purged IN-FLIGHT KEYFRAME frameId=%u (%u/%u chunks, nacks=%u, age=%llums, timeout=%llums, rtt=%llums, pending=%zu, spK=%u)",
                                    it->first, it->second.receivedCount, it->second.totalChunks,
                                    static_cast<unsigned>(it->second.nackAttempts),
                                    nowMs - frame.createdMs, deadlineMs - frame.createdMs, rtt, pending.size(), spK);
                            }
                        }
                        else
                        {
                            ctx->reasmStalePurgedP.fetch_add(1, std::memory_order_relaxed);
                        }
                        it = pending.erase(it);
                        purged = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                ctx->pendingSizeNow.store(static_cast<uint32_t>(pending.size()), std::memory_order_relaxed);
                if (purged)
                {
                    ctx->droppedFrames.fetch_add(1);
                }
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;


            bool ended = false;
            for (int burst = 0; burst < 32 && !ctx->stopFlag.load(); ++burst)
            {
                if (burst > 0)
                {
                    r = ctx->transport->ReceiveEncrypted(plain, 0);
                    if (r < 0)
                    {
                        ctx->remoteEnded.store(true);
                        ctx->queueCv.notify_all();
                        ended = true;
                        break;
                    }
                    if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                ctx->lastRecvAnyPktMs.store(nowMs, std::memory_order_relaxed);
                ctx->bytesRecvWindow.fetch_add(plain.size());
                auto type = static_cast<proto::AppPacketType>(plain[0]);

                const bool isVideoData =
                    (type == proto::AppPacketType::VideoChunk && plain.size() > sizeof(proto::VideoChunkHeader));
                const bool isVideoParity =
                    (type == proto::AppPacketType::VideoFecChunk && plain.size() > sizeof(proto::VideoFecHeader));
                if (isVideoData || isVideoParity)
                {
                    AssembledVideoFrame frame;
                    bool assembled = false;
                    ctx->lastRecvVideoChunkMs.store(nowMs, std::memory_order_relaxed);
                    if (isVideoData)
                    {
                        const auto* hdr = reinterpret_cast<const proto::VideoChunkHeader*>(plain.data());
                        if (hdr->frameId > maxSeenFrameId) maxSeenFrameId = hdr->frameId;
                        ctx->videoChunksRecv.fetch_add(1, std::memory_order_relaxed);
                        ctx->lastVideoChunkFrameId.store(hdr->frameId, std::memory_order_relaxed);
                        ctx->lastVideoChunkTotal.store(hdr->totalChunks, std::memory_order_relaxed);
                        if (hdr->isKeyFrame != 0)
                        {
                            ctx->videoKeyChunksRecv.fetch_add(1, std::memory_order_relaxed);
                            ctx->lastKeyChunkFrameId.store(hdr->frameId, std::memory_order_relaxed);
                            ctx->lastKeyChunkTotal.store(hdr->totalChunks, std::memory_order_relaxed);
                        }
                        assembled = TryAssembleVideoChunk(
                            pending,
                            lastCompletedKeyFrameId,
                            hdr,
                            plain.data() + sizeof(proto::VideoChunkHeader),
                            plain.size() - sizeof(proto::VideoChunkHeader),
                            nowMs,
                            frame,
                            &ctx->reasmDiag,
                            &completedFrames);
                    }
                    else
                    {
                        const auto* fh = reinterpret_cast<const proto::VideoFecHeader*>(plain.data());
                        if (fh->frameId > maxSeenFrameId) maxSeenFrameId = fh->frameId;
                        assembled = TryAssembleVideoFecChunk(
                            pending,
                            lastCompletedKeyFrameId,
                            fh,
                            plain.data() + sizeof(proto::VideoFecHeader),
                            plain.size() - sizeof(proto::VideoFecHeader),
                            nowMs,
                            frame,
                            &ctx->reasmDiag,
                            &completedFrames);
                    }
                    if (assembled)
                    {
                        ctx->receivedFrames.fetch_add(1);
                        frame.assembledUs = NowMicros(); // [osmium-diag]
                        uint32_t queueDropped;
                        {
                            std::lock_guard<std::mutex> ql(ctx->queueMutex);
                            queueDropped = ctx->decodeGate.Enqueue(ctx->frameQueue, std::move(frame));
                        }
                        if (queueDropped)
                        {
                            ctx->gateQueueDropped.fetch_add(queueDropped, std::memory_order_relaxed);
                            ctx->droppedFrames.fetch_add(queueDropped);
                        }
                        ctx->queueCv.notify_one();
                    }
                    ctx->pendingSizeNow.store(static_cast<uint32_t>(pending.size()), std::memory_order_relaxed);
                }
                else if (type == proto::AppPacketType::HostStatusJson && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    ctx->statusJsonRecvCount.fetch_add(1, std::memory_order_relaxed);
                    std::string json(
                        reinterpret_cast<const char*>(plain.data() + sizeof(proto::AppPacketHeader)),
                        plain.size() - sizeof(proto::AppPacketHeader));
                    ParseStatusHintFields(ctx, json);
                    if (ctx->callbacks.onStatusJson)
                    {
                        {
                            std::lock_guard<std::mutex> lock(ctx->callbackMutex);
                            ctx->pendingStatusJson = std::move(json);
                            ctx->hasPendingStatusJson = true;
                        }
                        ctx->callbackCv.notify_one();
                    }
                }
                else if (type == proto::AppPacketType::HostCursorShape &&
                    plain.size() >= sizeof(proto::HostCursorShapePayload))
                {
                    const auto* cp = reinterpret_cast<const proto::HostCursorShapePayload*>(plain.data());
                    bool shouldNotify = false;
                    {
                        std::lock_guard<std::mutex> lock(ctx->callbackMutex);
                        ctx->pendingCursorShape = static_cast<int32_t>(cp->shapeId);
                        if (ctx->cursorShapeCallback)
                        {
                            ctx->hasPendingCursorShape = true;
                            shouldNotify = true;
                        }
                    }
                    if (shouldNotify)
                    {
                        ctx->callbackCv.notify_one();
                    }
                }
                else if (type == proto::AppPacketType::Pong && plain.size() >= sizeof(proto::PingPongPayload))
                {
                    ctx->pongRecvCount.fetch_add(1, std::memory_order_relaxed);
                    const auto* pong = reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                    const uint64_t nowUs = NowMicros();
                    if (nowUs >= pong->timestampUs)
                    {
                        const uint64_t rttUs = nowUs - pong->timestampUs;
                        ctx->transport->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                        if (pong->hostTimeUs > 0)
                        {
                            const int64_t midClientUs = static_cast<int64_t>(pong->timestampUs + (rttUs / 2ULL));
                            ctx->audioPlayer.RecordClockOffset(
                                midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                                static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                            if (rttUs <= 5000ULL) // [osmium-diag] LAN pongs only: offset error <= rtt/2
                            {
                                ctx->diagClockOffsetUs.store(midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                                                             std::memory_order_relaxed);
                                ctx->diagHasClockOffset.store(true, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                else if (type == proto::AppPacketType::AudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
                {
                    const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                    const size_t primaryEnd = sizeof(proto::AudioFrameHeader) + hdr->payloadBytes;
                    if (plain.size() >= primaryEnd)
                    {
                        const uint8_t* redPtr = nullptr;
                        int redLen = 0;
                        if ((hdr->hdr.flags & proto::kAudioFlagHasPrevRedundant) != 0 &&
                            hdr->redundantBytes > 0 &&
                            plain.size() >= primaryEnd + hdr->redundantBytes)
                        {
                            redPtr = plain.data() + primaryEnd;
                            redLen = hdr->redundantBytes;
                        }
                        ctx->audioPlayer.PushOpusFrame(
                            plain.data() + sizeof(proto::AudioFrameHeader),
                            hdr->payloadBytes,
                            hdr->sampleRate,
                            hdr->channels,
                            hdr->sampleCount,
                            hdr->sequence,
                            hdr->captureTimeUs,
                            hdr->hdr.flags,
                            redPtr,
                            redLen);
                    }
                }
                else if (type == proto::AppPacketType::AuxData && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    if (ctx->callbacks.onAuxData)
                    {
                        {
                            std::lock_guard<std::mutex> lock(ctx->callbackMutex);
                            // Allow the eight file streams' receive windows plus control messages.
                            if (ctx->pendingAuxData.size() >= 12 * 1024)
                            {
                                ctx->pendingAuxData.pop_front();
                            }
                            ctx->pendingAuxData.emplace_back(
                                plain.data() + sizeof(proto::AppPacketHeader),
                                plain.data() + plain.size());
                        }
                        ctx->callbackCv.notify_one();
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    if (plain.size() > sizeof(proto::AppPacketHeader))
                    {
                        const size_t n = std::min<size_t>(plain.size() - sizeof(proto::AppPacketHeader), 256);
                        std::string payload(
                            reinterpret_cast<const char*>(plain.data() + sizeof(proto::AppPacketHeader)), n);
                        while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                        if (!payload.empty())
                        {
                            std::lock_guard<std::mutex> lock(ctx->endReasonMutex);
                            ctx->remoteEndReason = std::move(payload);
                        }
                    }
                    ctx->remoteEnded.store(true);
                    ctx->queueCv.notify_all();
                    ended = true;
                    break;
                }
            }
            if (ended) break;
        }
    }

    void EmbeddedClientAudioRecvLoop(EmbeddedClientContext* ctx, OsmiumTransport* audioTransport)
    {
        if (!ctx || !audioTransport) return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        std::vector<uint8_t> plain;
        uint64_t lastAudioPingMs = 0;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            if (ctx->audioTransport.load(std::memory_order_acquire) != audioTransport) break;

            const uint64_t preNowMs = NowMillis();
            if (preNowMs - lastAudioPingMs >= 300ULL)
            {
                lastAudioPingMs = preNowMs;
                uint16_t lossPermille = 0, jitterMs = 0, bufferMs = 0;
                ctx->audioPlayer.GetAudioTelemetry(lossPermille, jitterMs, bufferMs);

                proto::AudioPingPongPayload ping{};
                ping.hdr.flags = proto::kAudioPingFlagHasTelemetry;
                ping.hdr.reserved = jitterMs;
                ping.clientTimeUs = NowMicros();
                ping.hostTimeUs = 0;
                ping.audioLossPermille = lossPermille;
                ping.playoutBufferMs = bufferMs;
                audioTransport->SendEncrypted(proto::AppPacketType::AudioPing, &ping, sizeof(ping));
            }

            int r = audioTransport->ReceiveEncrypted(plain, 15);
            if (r < 0)
            {
                OSM_LOG_WARN("Client independent audio channel ended; video session remains unaffected");
                break;
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            for (int burst = 0; burst < 16 && !ctx->stopFlag.load(std::memory_order_acquire); ++burst)
            {
                if (burst > 0)
                {
                    r = audioTransport->ReceiveEncrypted(plain, 0);
                    if (r <= 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                auto type = static_cast<proto::AppPacketType>(plain[0]);
                if (type == proto::AppPacketType::AudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
                {
                    const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                    const size_t primaryEnd = sizeof(proto::AudioFrameHeader) + hdr->payloadBytes;
                    if (plain.size() >= primaryEnd)
                    {
                        const uint8_t* redPtr = nullptr;
                        int redLen = 0;
                        if ((hdr->hdr.flags & proto::kAudioFlagHasPrevRedundant) != 0 &&
                            hdr->redundantBytes > 0 &&
                            plain.size() >= primaryEnd + hdr->redundantBytes)
                        {
                            redPtr = plain.data() + primaryEnd;
                            redLen = hdr->redundantBytes;
                        }
                        ctx->audioPlayer.PushOpusFrame(
                            plain.data() + sizeof(proto::AudioFrameHeader),
                            hdr->payloadBytes,
                            hdr->sampleRate,
                            hdr->channels,
                            hdr->sampleCount,
                            hdr->sequence,
                            hdr->captureTimeUs,
                            hdr->hdr.flags,
                            redPtr,
                            redLen);
                    }
                }
                else if (type == proto::AppPacketType::AudioPong && plain.size() >= sizeof(proto::AudioPingPongPayload))
                {
                    const auto* pong = reinterpret_cast<const proto::AudioPingPongPayload*>(plain.data());
                    const uint64_t nowUs = NowMicros();
                    if (nowUs >= pong->clientTimeUs)
                    {
                        const uint64_t rttUs = nowUs - pong->clientTimeUs;
                        audioTransport->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                        if (pong->hostTimeUs > 0)
                        {
                            const int64_t midClientUs = static_cast<int64_t>(pong->clientTimeUs + (rttUs / 2ULL));
                            ctx->audioPlayer.RecordClockOffset(
                                midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                                static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                        }
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    return;
                }
            }
        }
    }

    uint16_t AllocateActionSeq(EmbeddedClientContext* ctx)
    {
        uint32_t v = ctx->actionSeqCounter.fetch_add(1, std::memory_order_relaxed);
        uint16_t s = static_cast<uint16_t>(v & 0xFFFFU);
        if (s == 0)
        {
            v = ctx->actionSeqCounter.fetch_add(1, std::memory_order_relaxed);
            s = static_cast<uint16_t>(v & 0xFFFFU);
            if (s == 0) s = 1;
        }
        return s;
    }

    void SendMustExecuteAction(EmbeddedClientContext* ctx, proto::AppPacketType type, void* payload, size_t payloadLen)
    {
        if (!ctx || !ctx->transport || !payload || payloadLen < sizeof(proto::AppPacketHeader)) return;

        auto* hdr = reinterpret_cast<proto::AppPacketHeader*>(payload);
        hdr->flags |= proto::kAppFlagHasActionSeq;
        hdr->reserved = AllocateActionSeq(ctx);

        ctx->transport->SendEncrypted(type, payload, payloadLen);

        if (!ctx->transport->IsKcpActive() &&
            ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            PendingUdpAction item;
            item.type = type;
            item.payload.assign(reinterpret_cast<const uint8_t*>(payload),
                                reinterpret_cast<const uint8_t*>(payload) + payloadLen);
            item.firstSendUs = NowMicros();
            item.nextSendUs = item.firstSendUs + kUdpActionRetxOffsetsUs[0];
            {
                std::lock_guard<std::mutex> rl(ctx->retxMutex);
                if (ctx->udpRetxQueue.size() >= 96)
                {
                    ctx->udpRetxQueue.pop_front();
                }
                ctx->udpRetxQueue.push_back(std::move(item));
            }
            ctx->queueCv.notify_one();
        }
    }

    bool FlushPendingUdpActions(EmbeddedClientContext* ctx)
    {
        if (!ctx || !ctx->transport) return false;
        const uint64_t nowUs = NowMicros();
        std::vector<PendingUdpAction> toSend;
        bool hasMore = false;
        {
            std::lock_guard<std::mutex> rl(ctx->retxMutex);
            for (auto it = ctx->udpRetxQueue.begin(); it != ctx->udpRetxQueue.end();)
            {
                if (nowUs >= it->nextSendUs)
                {
                    PendingUdpAction copy;
                    copy.type = it->type;
                    copy.payload = it->payload;
                    toSend.push_back(std::move(copy));
                    it->copiesSent++;
                    if (it->copiesSent >= static_cast<int>(std::size(kUdpActionRetxOffsetsUs)))
                    {
                        it = ctx->udpRetxQueue.erase(it);
                        continue;
                    }
                    it->nextSendUs = it->firstSendUs + kUdpActionRetxOffsetsUs[it->copiesSent];
                }
                ++it;
            }
            hasMore = !ctx->udpRetxQueue.empty();
        }
        for (const auto& pkt : toSend)
        {
            ctx->transport->SendEncrypted(pkt.type, pkt.payload.data(), pkt.payload.size());
        }
        return hasMore;
    }


    void ScheduleInputSyncBurstLocked(EmbeddedClientContext* ctx)
    {
        ctx->inputSyncBurst = 2;
        ctx->nextInputSyncMs = std::min(ctx->nextInputSyncMs, NowMillis() + 40ULL);
    }

    void MaybeSendInputStateSync(EmbeddedClientContext* ctx, uint64_t nowMs)
    {
        if (!ctx || !ctx->transport || (ctx->transport->GetPeerCaps() & proto::kPeerCapInputStateSync) == 0) return;
        proto::InputStateSyncPayload sync{};
        {
            std::lock_guard<std::mutex> il(ctx->inputStateMutex);
            if (nowMs < ctx->nextInputSyncMs) return;
            bool anyHeld = ctx->heldMouseButtons != 0;
            for (uint8_t b : ctx->heldKeys) anyHeld = anyHeld || b != 0;
            uint64_t intervalMs = anyHeld ? 250ULL : 1000ULL;
            if (ctx->inputSyncBurst > 0 && --ctx->inputSyncBurst > 0) intervalMs = 110ULL;
            ctx->nextInputSyncMs = nowMs + intervalMs;


            sync.lastActionSeq = static_cast<uint16_t>((ctx->actionSeqCounter.load(std::memory_order_relaxed) - 1U) &
                0xFFFFU);
            sync.mouseButtons = ctx->heldMouseButtons;
            memcpy(sync.heldKeys, ctx->heldKeys, sizeof(sync.heldKeys));
        }
        ctx->transport->SendEncrypted(proto::AppPacketType::InputStateSync, &sync, sizeof(sync));
    }

    void EmbeddedClientRenderLoop(EmbeddedClientContext* ctx)
    {
        ScopedHighResTimer hiResTimer;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        OsmiumClientStats stats{};
        stats.transportRoute = ctx->transport->GetTransportRoute();
        stats.localPort = static_cast<int32_t>(ctx->transport->GetLocalPort());
        CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint), ctx->transport->GetActiveEndpointString());
        CopyStringSafe(stats.localEndpoint, sizeof(stats.localEndpoint), ctx->transport->GetLocalEndpointString());

        uint32_t decodedTotal = 0;
        uint32_t renderedWindow = 0;
        double avgDecodeMs = 0.0;
        bool firedStarted = false;
        bool hasRenderedFirstFrame = false;
        uint64_t lastIdrReqMs = 0;
        uint64_t lastBacklogIdrMs = 0;
        uint64_t backlogSinceMs = 0;
        uint32_t idrRetryCount = 0;
        uint64_t lastStatsMs = NowMillis();
        uint64_t lastDiagMs = lastStatsMs;
        uint64_t lastWaitKeyLogMs = 0;
        uint32_t diagPrevDecoded = 0;
        bool prevGateWaiting = true;
        bool needsVideoAfterLinkGap = false;
        DiagVideoLatency diagLatency; // [osmium-diag]

        auto requestIdrBackoff = [&](uint64_t curMs, uint64_t curRttMs)
        {
            if (curMs < ctx->activeKeyNackUntilMs.load(std::memory_order_relaxed))
            {
                return;
            }
            uint64_t gapMs = 0;
            if (!hasRenderedFirstFrame)
            {
                const uint64_t initGap = std::clamp<uint64_t>(curRttMs + 90ULL, 140ULL, 600ULL);
                gapMs = (idrRetryCount == 0) ? initGap : std::min<uint64_t>(initGap * 2ULL, 900ULL);
            }
            else
            {
                const uint64_t minRttGap = std::clamp<uint64_t>(curRttMs + 140ULL, 220ULL, 900ULL);
                gapMs = (idrRetryCount == 0)
                            ? minRttGap
                            : (idrRetryCount == 1
                                   ? std::max<uint64_t>(450ULL, minRttGap + 200ULL)
                                   : std::max<uint64_t>(850ULL, minRttGap * 2ULL));
            }
            if (lastIdrReqMs == 0 || (curMs - lastIdrReqMs) >= gapMs)
            {
                lastIdrReqMs = curMs;
                idrRetryCount++;
                ctx->idrReqSent.fetch_add(1, std::memory_order_relaxed);
                SendReliableIdrRequest(ctx->transport);
            }
        };

        lastIdrReqMs = NowMillis();
        ctx->idrReqSent.fetch_add(1, std::memory_order_relaxed);
        SendReliableIdrRequest(ctx->transport);

        while (!ctx->stopFlag.load() && !ctx->remoteEnded.load())
        {
            bool hasPendingRetx = FlushPendingUdpActions(ctx);

            uint64_t nowMs = NowMillis();
            const uint64_t rttMs = ctx->transport->GetLastRttMs();
            const uint64_t reorderGraceMs = std::clamp<uint64_t>(rttMs / 2ULL + 25ULL, 25ULL, 140ULL);
            const uint64_t lastRx = ctx->lastRecvAnyPktMs.load(std::memory_order_relaxed);
            if (hasRenderedFirstFrame && lastRx != 0 && nowMs > lastRx && nowMs - lastRx >= 2000ULL)
            {
                needsVideoAfterLinkGap = true;
            }

            AssembledVideoFrame nextFrame;
            bool hasFrame = false;
            bool gateWaiting = false;
            uint32_t gateLastFed = 0;
            uint32_t headFrameId = 0;
            bool headIsKey = false;
            size_t queuedAfterPop = 0;
            uint64_t queueSpanMs = 0;
            uint64_t popUs = 0; // [osmium-diag]
            {
                std::unique_lock<std::mutex> ql(ctx->queueMutex);
                if (ctx->frameQueue.empty())
                {
                    ctx->queueCv.wait_for(ql, std::chrono::milliseconds(hasPendingRetx ? 3 : 8));
                }
                uint32_t gateDropped = 0;
                hasFrame = ctx->decodeGate.SelectNext(
                    ctx->frameQueue, NowMillis(), gateDropped, nextFrame, reorderGraceMs);
                popUs = NowMicros(); // [osmium-diag]
                queuedAfterPop = ctx->frameQueue.size();
                gateWaiting = ctx->decodeGate.waitingForKeyframe;
                gateLastFed = ctx->decodeGate.LastFedFrameId();
                if (!ctx->frameQueue.empty())
                {
                    headFrameId = ctx->frameQueue.front().frameId;
                    headIsKey = ctx->frameQueue.front().isKeyFrame;
                    if (ctx->frameQueue.size() >= 2 &&
                        ctx->frameQueue.back().captureTimeUs > ctx->frameQueue.front().captureTimeUs)
                    {
                        queueSpanMs =
                            (ctx->frameQueue.back().captureTimeUs - ctx->frameQueue.front().captureTimeUs) / 1000ULL;
                    }
                }
                if (gateDropped != 0)
                {
                    ctx->gateSelectDropped.fetch_add(gateDropped, std::memory_order_relaxed);
                    ctx->droppedFrames.fetch_add(gateDropped);
                }
            }

            if (hasRenderedFirstFrame && !prevGateWaiting && gateWaiting && (nowMs - lastWaitKeyLogMs) >= 1000ULL)
            {
                lastWaitKeyLogMs = nowMs;
                OSM_LOG_WARN(
                    "Client DecodeGate entered waitingForKeyframe (lastFed=%u, headId=%u, headKey=%d, q=%zu, rtt=%llums, grace=%llums, pending=%u)",
                    gateLastFed, headFrameId, headIsKey ? 1 : 0, queuedAfterPop, rttMs, reorderGraceMs,
                    ctx->pendingSizeNow.load(std::memory_order_relaxed));
            }
            prevGateWaiting = gateWaiting;

            FlushPendingUdpActions(ctx);


            const bool severeBacklog =
                !gateWaiting &&
                ((queueSpanMs >= 250ULL && queuedAfterPop >= 12) ||
                    queuedAfterPop >= (osmium::kVideoMaxQueuedFrames * 3) / 4);


            if (!severeBacklog) backlogSinceMs = 0;
            else if (backlogSinceMs == 0) backlogSinceMs = nowMs;
            const uint64_t backlogCooldownMs = std::max<uint64_t>(1500ULL, rttMs * 4ULL);
            if (severeBacklog && (nowMs - backlogSinceMs) >= 400ULL &&
                (lastBacklogIdrMs == 0 || (nowMs - lastBacklogIdrMs) >= backlogCooldownMs))
            {
                lastBacklogIdrMs = nowMs;
                requestIdrBackoff(nowMs, rttMs);
            }

            const bool reassemblyStalled = !hasFrame && video::IsVideoReassemblyStalled(
                nowMs, ctx->lastRenderOkMs.load(std::memory_order_relaxed),
                ctx->lastRecvVideoChunkMs.load(std::memory_order_relaxed), rttMs);
            ctx->transport->SetVideoReassemblyStalled(reassemblyStalled);
            if (!hasFrame)
            {
                ctx->decoder.RepaintIfResized();
                const bool linkIsBack = lastRx != 0 && lastRx <= nowMs && nowMs - lastRx < 1000ULL;
                if (!hasRenderedFirstFrame || gateWaiting || (needsVideoAfterLinkGap && linkIsBack) ||
                    reassemblyStalled)
                {
                    requestIdrBackoff(nowMs, rttMs);
                }


                if (queuedAfterPop > 0) Sleep(1);
            }
            else
            {
                if (!hasRenderedFirstFrame && !nextFrame.isKeyFrame)
                {
                    requestIdrBackoff(nowMs, rttMs);
                }
                else
                {
                    double decMs = 0.0;
                    stats.videoWidth = nextFrame.width;
                    stats.videoHeight = nextFrame.height;
                    stats.nativeWidth = ctx->nativeWidth.load() > 0 ? ctx->nativeWidth.load() : nextFrame.width;
                    stats.nativeHeight = ctx->nativeHeight.load() > 0 ? ctx->nativeHeight.load() : nextFrame.height;
                    stats.receivedFrames = ctx->receivedFrames.load();
                    stats.droppedFrames = ctx->droppedFrames.load();
                    stats.rttMs = ctx->transport->GetLastRttMs();

                    bool ok = ctx->decoder.DecodeAndRenderFrame(
                        nextFrame.codecId,
                        nextFrame.isKeyFrame,
                        nextFrame.width,
                        nextFrame.height,
                        nextFrame.colorFlags,
                        nextFrame.payload.data(),
                        nextFrame.payload.size(),
                        stats,
                        decMs,
                        queuedAfterPop > 0);

                    if (ok)
                    {
                        ctx->decodeOkCount.fetch_add(1, std::memory_order_relaxed);
                        ctx->lastRenderOkMs.store(NowMillis(), std::memory_order_relaxed);
                        needsVideoAfterLinkGap = false;
                        if (nextFrame.captureTimeUs > 0)
                        {
                            const uint64_t doneUs = NowMicros();
                            ctx->audioPlayer.NotifyVideoFrameRendered(nextFrame.captureTimeUs, doneUs);
                            diagLatency.Add(nextFrame, popUs, doneUs, // [osmium-diag]
                                            ctx->diagHasClockOffset.load(std::memory_order_relaxed),
                                            ctx->diagClockOffsetUs.load(std::memory_order_relaxed), queuedAfterPop);
                        }
                        hasRenderedFirstFrame = true;
                        if (nextFrame.isKeyFrame || (!gateWaiting && queuedAfterPop <= osmium::kVideoMaxOrderedBacklog))
                        {
                            idrRetryCount = 0;
                        }
                        ctx->enableHdr.store((nextFrame.colorFlags & proto::kVideoFlagHdr) != 0 ? 1 : 0);
                        ctx->enableYuv444.store((nextFrame.colorFlags & proto::kVideoFlagYuv444) != 0 ? 1 : 0);
                        decodedTotal++;
                        renderedWindow++;
                        avgDecodeMs = avgDecodeMs * 0.85 + decMs * 0.15;

                        if (!firedStarted)
                        {
                            firedStarted = true;
                            if (ctx->callbacks.onStarted)
                            {
                                ctx->callbacks.onStarted(
                                    nextFrame.width,
                                    nextFrame.height,
                                    ctx->decoder.GetCodecName().c_str(),
                                    ctx->decoder.GetDecoderName().c_str());
                            }
                        }
                    }
                    else
                    {
                        ctx->decodeFailCount.fetch_add(1, std::memory_order_relaxed);
                        requestIdrBackoff(nowMs, rttMs);
                    }
                }
            }

            nowMs = NowMillis();
            if (nowMs - lastStatsMs >= 500)
            {
                double sec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
                lastStatsMs = nowMs;
                uint64_t bytesWin = ctx->bytesRecvWindow.exchange(0);

                uint64_t rxPkts = 0, lostPkts = 0;
                ctx->transport->GetPacketStats(rxPkts, lostPkts);
                double lossPct = static_cast<double>(ctx->transport->GetRecentLossPercentX100()) / 100.0;

                stats.receivedFrames = ctx->receivedFrames.load();
                stats.decodedFrames = decodedTotal;
                stats.renderedFrames = decodedTotal;
                stats.droppedFrames = ctx->droppedFrames.load();
                stats.fps = static_cast<double>(renderedWindow) / sec;
                stats.bitrateMbps = (static_cast<double>(bytesWin) * 8.0) / (sec * 1000000.0);
                stats.decodeLatencyMs = avgDecodeMs;
                stats.rttMs = ctx->transport->GetLastRttMs();
                if (const std::string latencyLine = diagLatency.Flush(); !latencyLine.empty()) // [osmium-diag]
                {
                    OSM_LOG_INFO("[osmium-diag] %s", latencyLine.c_str());
                }
                stats.nativeWidth = ctx->nativeWidth.load() > 0 ? ctx->nativeWidth.load() : stats.videoWidth;
                stats.nativeHeight = ctx->nativeHeight.load() > 0 ? ctx->nativeHeight.load() : stats.videoHeight;
                stats.receivedPackets = rxPkts;
                stats.lostPackets = lostPkts;
                stats.packetLossPercent = lossPct;
                stats.activeDisplayIndex = ctx->activeDisplayIndex.load();
                stats.mouseMode = ctx->mouseMode.load();
                stats.virtualMouseEngaged = ctx->virtualMouseEngaged.load();
                stats.enableHdr = ctx->enableHdr.load();
                stats.enableYuv444 = ctx->enableYuv444.load();
                const uint64_t lastRxMs = ctx->lastRecvAnyPktMs.load(std::memory_order_relaxed);
                stats.linkSilentMs = (lastRxMs != 0 && nowMs > lastRxMs)
                                         ? static_cast<int32_t>(std::min<uint64_t>(nowMs - lastRxMs, 0x7FFFFFFFULL))
                                         : 0;
                stats.localPort = static_cast<int32_t>(ctx->transport->GetLocalPort());
                stats.transportRoute = ctx->transport->GetTransportRoute();
                CopyStringSafe(stats.codecName, sizeof(stats.codecName), ctx->decoder.GetCodecName());
                CopyStringSafe(stats.decoderName, sizeof(stats.decoderName), ctx->decoder.GetDecoderName());
                CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint),
                               ctx->transport->GetRemoteEndpointString());
                CopyStringSafe(stats.localEndpoint, sizeof(stats.localEndpoint),
                               ctx->transport->GetLocalEndpointString());
                renderedWindow = 0;

                if (ctx->callbacks.onStatsUpdated)
                {
                    ctx->callbacks.onStatsUpdated(&stats);
                }
            }

            if (nowMs - lastDiagMs >= 2000ULL)
            {
                const double diagSec = static_cast<double>(nowMs - lastDiagMs) / 1000.0;
                lastDiagMs = nowMs;
                const uint32_t diagRendered = decodedTotal - diagPrevDecoded;
                diagPrevDecoded = decodedTotal;
                const double diagFps = static_cast<double>(diagRendered) / std::max(0.1, diagSec);

                uint64_t rxPkts = 0, lostPkts = 0;
                ctx->transport->GetPacketStats(rxPkts, lostPkts);
                const auto txDiag = ctx->transport->GetDiagStats();
                const auto decDiag = ctx->decoder.GetDiagStats();

                const uint64_t lastAny = ctx->lastRecvAnyPktMs.load(std::memory_order_relaxed);
                const uint64_t lastVid = ctx->lastRecvVideoChunkMs.load(std::memory_order_relaxed);
                const uint64_t lastRen = ctx->lastRenderOkMs.load(std::memory_order_relaxed);
                const uint64_t idleAny = (lastAny > 0 && nowMs >= lastAny) ? (nowMs - lastAny) : 0ULL;
                const uint64_t idleVid = (lastVid > 0 && nowMs >= lastVid) ? (nowMs - lastVid) : 0ULL;
                const uint64_t idleRen = (lastRen > 0 && nowMs >= lastRen) ? (nowMs - lastRen) : 0ULL;

                const bool stalled = (diagRendered == 0);
                if (stalled)
                {
                    OSM_LOG_WARN(
                        "Client video diag [STALL] (route=%d, ep=%s): fps=%.1f, bw=%.2fMbps, rtt=%ums, loss=%.2f%% (rx=%llu lost=%llu seq=%llu), "
                        "chunks=%llu (keyCh=%llu lastF=%u/%uch lastK=%u/%uch), asm=(K:%u P:%u inv:%u dup:%u), pend=%u, "
                        "evict=(K:%u P:%u), stale=(K:%u P:%u), gate=(waitK=%d q=%zu lastFed=%u head=%u qDrop=%u selDrop=%u), "
                        "dec=(ok=%u fail=%u pres=%u eag=%u fl=%u needK=%d/%u hwF=%u swF=%u presF=%u presHr=0x%08X), "
                        "tx=(txE=%llu/%d rxE=%llu/%d decF=%llu/%d/0x%08X seqRej=%llu rDrop=%llu kcp=%llu/%llu), "
                        "udpRx=%llu/%lluB, "
                        "idrReq=%u keyNack=%u fec=(rx=%u rec=%u/%uf), idleMs=(any=%llu vid=%llu ren=%llu), pong=%llu status=%llu",
                        stats.transportRoute, stats.peerEndpoint, diagFps, stats.bitrateMbps, stats.rttMs,
                        stats.packetLossPercent, rxPkts, lostPkts, txDiag.maxRecvSeq,
                        ctx->videoChunksRecv.load(std::memory_order_relaxed),
                        ctx->videoKeyChunksRecv.load(std::memory_order_relaxed),
                        ctx->lastVideoChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastVideoChunkTotal.load(std::memory_order_relaxed)),
                        ctx->lastKeyChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastKeyChunkTotal.load(std::memory_order_relaxed)),
                        ctx->reasmDiag.assembledKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.assembledP.load(std::memory_order_relaxed),
                        ctx->reasmDiag.invalidChunk.load(std::memory_order_relaxed),
                        ctx->reasmDiag.dupChunk.load(std::memory_order_relaxed),
                        ctx->pendingSizeNow.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedP.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedKey.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedP.load(std::memory_order_relaxed),
                        gateWaiting ? 1 : 0, queuedAfterPop, gateLastFed, headFrameId,
                        ctx->gateQueueDropped.load(std::memory_order_relaxed),
                        ctx->gateSelectDropped.load(std::memory_order_relaxed),
                        ctx->decodeOkCount.load(std::memory_order_relaxed),
                        ctx->decodeFailCount.load(std::memory_order_relaxed),
                        decDiag.actualPresents, decDiag.eagainNoOutputs, decDiag.flushes,
                        decDiag.needsKeyframeNow ? 1 : 0, decDiag.needsKeyRejects,
                        decDiag.presentHwFails, decDiag.presentSwFails, decDiag.swapPresentFails, decDiag.lastPresentHr,
                        txDiag.txErrCount, txDiag.lastTxErr, txDiag.rxErrCount, txDiag.lastRxErr,
                        txDiag.decryptFailCount, txDiag.lastDecryptFailStage, txDiag.lastDecryptNtStatus,
                        txDiag.seqRejectCount, txDiag.relayQueueDropCount, txDiag.kcpTxSegs, txDiag.kcpRxSegs,
                        txDiag.udpRxDatagrams, txDiag.udpRxBytes,
                        ctx->idrReqSent.load(std::memory_order_relaxed),
                        ctx->keyNackSent.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecParityRecv.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredChunks.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredFrames.load(std::memory_order_relaxed), idleAny, idleVid, idleRen,
                        ctx->pongRecvCount.load(std::memory_order_relaxed),
                        ctx->statusJsonRecvCount.load(std::memory_order_relaxed));
                }
                else
                {
                    OSM_LOG_INFO(
                        "Client video diag (route=%d, ep=%s): fps=%.1f, bw=%.2fMbps, rtt=%ums, loss=%.2f%% (rx=%llu lost=%llu), "
                        "chunks=%llu (keyCh=%llu lastF=%u/%uch lastK=%u/%uch), asm=(K:%u P:%u), pend=%u, "
                        "evict=(K:%u P:%u), stale=(K:%u P:%u), gate=(waitK=%d q=%zu lastFed=%u qDrop=%u selDrop=%u), "
                        "dec=(ok=%u fail=%u pres=%u eag=%u fl=%u), idrReq=%u keyNack=%u fec=(rx=%u rec=%u/%uf), pong=%llu",
                        stats.transportRoute, stats.peerEndpoint, diagFps, stats.bitrateMbps, stats.rttMs,
                        stats.packetLossPercent, rxPkts, lostPkts,
                        ctx->videoChunksRecv.load(std::memory_order_relaxed),
                        ctx->videoKeyChunksRecv.load(std::memory_order_relaxed),
                        ctx->lastVideoChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastVideoChunkTotal.load(std::memory_order_relaxed)),
                        ctx->lastKeyChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastKeyChunkTotal.load(std::memory_order_relaxed)),
                        ctx->reasmDiag.assembledKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.assembledP.load(std::memory_order_relaxed),
                        ctx->pendingSizeNow.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedP.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedKey.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedP.load(std::memory_order_relaxed),
                        gateWaiting ? 1 : 0, queuedAfterPop, gateLastFed,
                        ctx->gateQueueDropped.load(std::memory_order_relaxed),
                        ctx->gateSelectDropped.load(std::memory_order_relaxed),
                        ctx->decodeOkCount.load(std::memory_order_relaxed),
                        ctx->decodeFailCount.load(std::memory_order_relaxed),
                        decDiag.actualPresents, decDiag.eagainNoOutputs, decDiag.flushes,
                        ctx->idrReqSent.load(std::memory_order_relaxed),
                        ctx->keyNackSent.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecParityRecv.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredChunks.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredFrames.load(std::memory_order_relaxed),
                        ctx->pongRecvCount.load(std::memory_order_relaxed));
                }
            }
        }

        if (ctx->callbacks.onEnded && ctx->remoteEnded.load())
        {
            std::string reason;
            {
                std::lock_guard<std::mutex> lock(ctx->endReasonMutex);
                reason = ctx->remoteEndReason;
            }
            ctx->callbacks.onEnded(0, reason.empty() ? "Host ended the session" : reason.c_str());
        }
    }
}

OSMIUM_API int32_t Osmium_Init(const char* gameControllerDbPath, OsmiumLogCallback logCallback)
{
    Logger::SetCallback(logCallback);
    if (g_Initialized) return 1;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        OSM_LOG_ERROR("WSAStartup failed");
        return 0;
    }

    av_log_set_callback(FfmpegLogBridge);

    if (!SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK | SDL_INIT_EVENTS))
    {
        OSM_LOG_WARN("SDL_Init partial failure: %s", SDL_GetError());
    }

    if (gameControllerDbPath && *gameControllerDbPath)
    {
        int added = SDL_AddGamepadMappingsFromFile(gameControllerDbPath);
        OSM_LOG_INFO("Loaded %d gamepad mappings from %s", added, gameControllerDbPath);
    }

    g_Initialized = true;
    OSM_LOG_INFO("Osmium native engine initialized (FFmpeg %s, SDL %d.%d.%d)",
                 av_version_info(), SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION);
    return 1;
}

OSMIUM_API void Osmium_Shutdown(void)
{
    if (!g_Initialized) return;
    VirtualDisplayManager::Instance().UnplugAll();
    SDL_Quit();
    WSACleanup();
    g_Initialized = false;
}

static bool SafeProbeHardwareEncoder(const char* name)
{
    const AVCodec* c = avcodec_find_encoder_by_name(name);
    if (!c) return false;

    AVCodecContext* ctx = avcodec_alloc_context3(c);
    if (!ctx) return false;

    ctx->width = 1280;
    ctx->height = 720;
    ctx->time_base = {1, 60};
    ctx->framerate = {60, 1};
    ctx->pix_fmt = AV_PIX_FMT_NV12;

    bool ok = false;
    __try
    {
        ok = (avcodec_open2(ctx, c, nullptr) >= 0);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }

    avcodec_free_context(&ctx);
    return ok;
}

static bool SafeProbeD3D11VideoDevice()
{
    bool supported = false;
    __try
    {
        ID3D11Device* d3dRaw = nullptr;
        D3D_FEATURE_LEVEL fl{};
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
            D3D11_SDK_VERSION, &d3dRaw, &fl, nullptr)) && d3dRaw)
        {
            ID3D11VideoDevice* vdevRaw = nullptr;
            if (SUCCEEDED(d3dRaw->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&vdevRaw))) &&
                vdevRaw)
            {
                supported = true;
                vdevRaw->Release();
            }
            d3dRaw->Release();
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        supported = false;
    }
    return supported;
}

OSMIUM_API int32_t Osmium_ProbeCapabilities(OsmiumCapabilities* outCaps)
{
    if (!outCaps) return 0;
    memset(outCaps, 0, sizeof(*outCaps));
    outCaps->maxWidth = 7680;
    outCaps->maxHeight = 4320;

    std::string chosenEnc;
    std::string chosenDec;
    std::thread probeThread([&]()
    {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        if (SafeProbeD3D11VideoDevice())
        {
            outCaps->hasHardwareDecoder = 1;
            chosenDec = "D3D11VA Hardware Decoder";
        }
        else
        {
            chosenDec = "FFmpeg Software Decoder";
        }

        outCaps->decoderSupportsH264 = avcodec_find_decoder(AV_CODEC_ID_H264) ? 1 : 0;
        outCaps->decoderSupportsHevc = avcodec_find_decoder(AV_CODEC_ID_HEVC) ? 1 : 0;
        outCaps->decoderSupportsAv1 = avcodec_find_decoder(AV_CODEC_ID_AV1) ? 1 : 0;

        const char* hwH264[] = {"h264_nvenc", "h264_amf", "h264_qsv", "h264_mf"};
        const char* hwHevc[] = {"hevc_nvenc", "hevc_amf", "hevc_qsv", "hevc_mf"};
        const char* hwAv1[] = {"av1_nvenc", "av1_amf", "av1_qsv", "av1_mf"};

        for (const char* n : hwHevc)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsHevc = 1;
                outCaps->hasHardwareEncoder = 1;
                if (chosenEnc.empty()) chosenEnc = n;
                break;
            }
        }
        for (const char* n : hwH264)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsH264 = 1;
                outCaps->hasHardwareEncoder = 1;
                if (chosenEnc.empty()) chosenEnc = n;
                break;
            }
        }
        for (const char* n : hwAv1)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsAv1 = 1;
                outCaps->hasHardwareEncoder = 1;
                break;
            }
        }

        if (!outCaps->encoderSupportsH264 && avcodec_find_encoder_by_name("libopenh264"))
        {
            outCaps->encoderSupportsH264 = 1;
            if (chosenEnc.empty()) chosenEnc = "libopenh264";
        }
        if (!outCaps->encoderSupportsAv1 && avcodec_find_encoder_by_name("libsvtav1"))
        {
            outCaps->encoderSupportsAv1 = 1;
        }
        outCaps->supportsHdr = (outCaps->encoderSupportsHevc || outCaps->encoderSupportsAv1) ? 1 : 0;

        if (SUCCEEDED(hrCom))
        {
            CoUninitialize();
        }
    });
    probeThread.join();

    CopyStringSafe(outCaps->preferredDecoderName, sizeof(outCaps->preferredDecoderName), chosenDec);
    CopyStringSafe(outCaps->preferredEncoderName, sizeof(outCaps->preferredEncoderName),
                   chosenEnc.empty() ? "libopenh264" : chosenEnc);

    return 1;
}

OSMIUM_API int32_t Osmium_EnumDisplays(OsmiumDisplayInfo* outDisplays, int32_t maxCount)
{
    if (!outDisplays || maxCount <= 0) return 0;
    auto list = HostCapture::EnumerateDisplays();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outDisplays[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_EnumMicDevices(OsmiumAudioDeviceInfo* outDevices, int32_t maxCount)
{
    if (!outDevices || maxCount <= 0) return 0;
    auto list = ClientMicCapture::EnumerateMicDevices();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outDevices[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_EnumGpus(OsmiumGpuInfo* outGpus, int32_t maxCount)
{
    if (!outGpus || maxCount <= 0) return 0;
    auto list = EnumerateGpuInfos();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outGpus[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_GetDriverStatus(int32_t* outHasUsbIp, int32_t* outIsElevated, int32_t* outIsSystem)
{
    bool usbRun = UsbIpVirtualDevices::IsDriverAvailable();

    if (outHasUsbIp) *outHasUsbIp = usbRun ? 1 : 0;
    if (outIsElevated) *outIsElevated = DriverSetupHelper::IsProcessElevated() ? 1 : 0;
    if (outIsSystem) *outIsSystem = DriverSetupHelper::IsRunningAsSystem() ? 1 : 0;
    return 1;
}

OSMIUM_API int32_t Osmium_InstallVirtualDrivers(void)
{
    const std::wstring usbInf = DriverSetupHelper::GetDriversBaseDir() + L"\\usbip2_ude\\usbip2_ude.inf";
    const bool hasUsbPkg = GetFileAttributesW(usbInf.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool usbOk = hasUsbPkg ? UsbIpVirtualDevices::EnsureDriverInstalled() : false;
    bool vddOk = VirtualDisplayManager::Instance().EnsureDriverInstalled();
    if (!hasUsbPkg) return vddOk ? 1 : 0;
    return (usbOk && vddOk) ? 1 : (usbOk ? 1 : 0);
}

OSMIUM_API int32_t Osmium_UninstallVirtualDrivers(void)
{
    bool usbOk = UsbIpVirtualDevices::UninstallDriver();
    bool vddOk = VirtualDisplayManager::Instance().UninstallDriver();
    return (usbOk || vddOk) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_GetVirtualDisplayDriverStatus(
    int32_t* outInstalled,
    int32_t* outReady,
    int32_t* outActiveCount)
{
    bool running = false;
    bool installed = VirtualDisplayManager::Instance().IsDriverInstalled(&running);
    uint32_t activeCount = 0;
    bool ready = VirtualDisplayManager::Instance().IsDriverReady(&activeCount);
    if (outInstalled) *outInstalled = installed ? 1 : 0;
    if (outReady) *outReady = ready ? 1 : 0;
    if (outActiveCount) *outActiveCount = static_cast<int32_t>(activeCount);
    return 1;
}

OSMIUM_API int32_t Osmium_InstallVirtualDisplayDriver(void)
{
    return VirtualDisplayManager::Instance().EnsureDriverInstalled() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_UninstallVirtualDisplayDriver(void)
{
    return VirtualDisplayManager::Instance().UninstallDriver() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_PlugVirtualDisplay(
    int32_t width,
    int32_t height,
    int32_t refreshHz,
    int32_t physicalWidthMm,
    int32_t physicalHeightMm,
    OsmiumVirtualDisplayInfo* outInfo)
{
    if (!outInfo) return 0;
    return VirtualDisplayManager::Instance().PlugDisplay(
        width, height, refreshHz, physicalWidthMm, physicalHeightMm, *outInfo)
        ? 1
        : 0;
}

OSMIUM_API int32_t Osmium_UnplugVirtualDisplay(uint32_t slotId)
{
    return VirtualDisplayManager::Instance().UnplugDisplay(slotId) ? 1 : 0;
}

OSMIUM_API void Osmium_UnplugAllVirtualDisplays(void)
{
    VirtualDisplayManager::Instance().UnplugAll();
}

OSMIUM_API int32_t Osmium_RunSystemService(void)
{
    return HostSystemAgent::RunSystemServiceMain();
}

OSMIUM_API int32_t Osmium_RunOneShotSasService(void)
{
    return HostSystemAgent::RunOneShotSasServiceMain();
}

OSMIUM_API int32_t Osmium_RunInputAgent(void)
{
    return HostSystemAgent::RunInputAgentMain();
}

OSMIUM_API int32_t Osmium_InstallSystemService(void)
{
    return HostSystemAgent::InstallSystemService() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_UninstallSystemService(void)
{
    return HostSystemAgent::UninstallSystemService() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_IsSystemServiceRunning(void)
{
    return HostSystemAgent::IsSystemServiceRunning() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_GetConnectedGamepads(OsmiumGamepadInfo* outGamepads, int32_t maxCount)
{
    if (!outGamepads || maxCount <= 0) return 0;
    SDL_PumpEvents();

    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (!ids) return 0;

    int written = 0;
    for (int i = 0; i < count && written < maxCount; ++i)
    {
        SDL_JoystickID jid = ids[i];
        OsmiumGamepadInfo info{};
        info.joystickIndex = i;
        info.instanceId = static_cast<int32_t>(jid);
        info.isGameController = SDL_IsGamepad(jid) ? 1 : 0;

        const char* name = SDL_GetJoystickNameForID(jid);
        CopyStringSafe(info.name, sizeof(info.name), name ? name : "Unknown Controller");

        SDL_GUID guid = SDL_GetJoystickGUIDForID(jid);
        SDL_GUIDToString(guid, info.guid, sizeof(info.guid));

        SDL_Joystick* joy = SDL_OpenJoystick(jid);
        if (joy)
        {
            info.buttonCount = SDL_GetNumJoystickButtons(joy);
            info.axisCount = SDL_GetNumJoystickAxes(joy);
            info.hatCount = SDL_GetNumJoystickHats(joy);
            SDL_CloseJoystick(joy);
        }

        outGamepads[written++] = info;
    }
    SDL_free(ids);
    return written;
}

OSMIUM_API int32_t Osmium_PollGamepadState(int32_t joystickIndex, OsmiumGamepadLiveState* outState)
{
    if (!outState) return 0;
    memset(outState, 0, sizeof(*outState));
    outState->lastPressedButton = -1;
    outState->lastMovedAxis = -1;

    SDL_PumpEvents();
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (!ids) return 0;

    if (joystickIndex < 0 || joystickIndex >= count)
    {
        SDL_free(ids);
        return 0;
    }

    SDL_Joystick* joy = SDL_OpenJoystick(ids[joystickIndex]);
    SDL_free(ids);
    if (!joy) return 0;

    outState->connected = 1;
    int nb = std::min(32, SDL_GetNumJoystickButtons(joy));
    for (int b = 0; b < nb; ++b)
    {
        if (SDL_GetJoystickButton(joy, b))
        {
            outState->buttonsMask |= (1 << b);
            outState->lastPressedButton = b;
        }
    }

    int na = std::min(8, SDL_GetNumJoystickAxes(joy));
    for (int a = 0; a < na; ++a)
    {
        int16_t val = SDL_GetJoystickAxis(joy, a);
        outState->axes[a] = val;
        if (abs(val) > 16000 && outState->lastMovedAxis == -1)
        {
            outState->lastMovedAxis = a;
            outState->lastMovedAxisDirection = val > 0 ? 1 : -1;
        }
    }

    int nh = std::min(4, SDL_GetNumJoystickHats(joy));
    for (int h = 0; h < nh; ++h)
    {
        outState->hats[h] = SDL_GetJoystickHat(joy, h);
    }

    SDL_CloseJoystick(joy);
    return 1;
}

OSMIUM_API int32_t Osmium_AddGamepadMapping(const char* mappingString)
{
    if (!mappingString || !*mappingString) return 0;
    return SDL_AddGamepadMapping(mappingString) >= 0 ? 1 : 0;
}

OSMIUM_API int32_t Osmium_CreateTransport(
    const char* stunHost,
    uint16_t stunPort,
    void** outTransport,
    char* outLocalCandidatesJson,
    int32_t jsonBufLen)
{
    if (!outTransport) return 0;
    auto* t = new OsmiumTransport();
    std::string candidates;
    if (!stunHost && stunPort == 0)
    {
        candidates = "[]";
    }
    else if (!t->InitializeAndProbeStun(stunHost, stunPort, candidates))
    {
        delete t;
        return 0;
    }
    CopyStringSafe(outLocalCandidatesJson, static_cast<size_t>(jsonBufLen), candidates);
    *outTransport = t;
    return 1;
}

OSMIUM_API int32_t Osmium_CreateLocalTransport(void** outTransport, char* outLocalCandidatesJson, int32_t jsonBufLen)
{
    if (!outTransport) return 0;
    auto transport = std::make_unique<OsmiumTransport>();
    std::string candidates;
    if (!transport->InitializeAndProbeStun(nullptr, 0, candidates, false)) return 0;
    CopyStringSafe(outLocalCandidatesJson, static_cast<size_t>(jsonBufLen), candidates);
    *outTransport = transport.release();
    return 1;
}

OSMIUM_API void Osmium_SetNatPunchConservative(int32_t enabled)
{
    osmium::natpunch::SetConservativePunchMode(enabled != 0);
}

OSMIUM_API void Osmium_SetAdvancedTuning(const OsmiumAdvancedTuning* tuning)
{
    auto& state = osmium::GetAdvancedTuning();
    if (!tuning)
    {
        state.kcpIntervalMs.store(10, std::memory_order_relaxed);
        state.kcpMinRtoMs.store(20, std::memory_order_relaxed);
        state.kcpWndSize.store(128, std::memory_order_relaxed);
        state.swapChainBufferCount.store(2, std::memory_order_relaxed);
        state.presentSyncMode.store(0, std::memory_order_relaxed);
        state.swDecodeThreads.store(4, std::memory_order_relaxed);
        state.hostGpuZeroCopyEncode.store(1, std::memory_order_relaxed);
        state.hostFecMode.store(0, std::memory_order_relaxed);
        state.hostCaptureMode.store(0, std::memory_order_relaxed);
        return;
    }

    state.kcpIntervalMs.store(std::clamp(tuning->kcpIntervalMs, 5, 40), std::memory_order_relaxed);
    state.kcpMinRtoMs.store(std::clamp(tuning->kcpMinRtoMs, 10, 100), std::memory_order_relaxed);
    state.kcpWndSize.store(std::clamp(tuning->kcpWndSize, 32, 512), std::memory_order_relaxed);
    state.swapChainBufferCount.store(std::clamp(tuning->swapChainBufferCount, 2, 3), std::memory_order_relaxed);
    state.presentSyncMode.store(std::clamp(tuning->presentSyncMode, 0, 2), std::memory_order_relaxed);
    state.swDecodeThreads.store(std::clamp(tuning->swDecodeThreads, 0, 16), std::memory_order_relaxed);
    state.hostGpuZeroCopyEncode.store(tuning->hostGpuZeroCopyEncode != 0 ? 1 : 0, std::memory_order_relaxed);
    state.hostFecMode.store(std::clamp(tuning->hostFecMode, 0, 1), std::memory_order_relaxed);
    state.hostCaptureMode.store(std::clamp(tuning->hostCaptureMode, 0, 1), std::memory_order_relaxed);
}

OSMIUM_API void Osmium_ConfigureTransportP2pUpgrade(
    void* transport, int32_t enabled, const char* stunHost, uint16_t stunPort,
    int32_t initialDelayMs, int32_t intervalMs)
{
    if (!transport) return;
    auto* t = static_cast<OsmiumTransport*>(transport);
    const int32_t initMs = initialDelayMs > 0 ? initialDelayMs : 38000;
    const int32_t ivMs = intervalMs > 0 ? intervalMs : 45000;
    t->ConfigureP2pUpgrade(enabled != 0, stunHost, stunPort, initMs, ivMs);
}

OSMIUM_API int32_t Osmium_GetTransportRoute(void* transport)
{
    if (!transport) return 0;
    return static_cast<OsmiumTransport*>(transport)->GetTransportRoute();
}

OSMIUM_API int32_t Osmium_GetDirectRecoveryState(void* transport)
{
    return transport ? static_cast<OsmiumTransport*>(transport)->GetDirectRecoveryState() : 0;
}

OSMIUM_API void Osmium_SetTransportPunchHint(
    void* transport, int32_t punchDelayMs, int32_t samePublicNetwork)
{
    if (!transport) return;
    static_cast<OsmiumTransport*>(transport)->SetPunchHint(punchDelayMs, samePublicNetwork != 0);
}

OSMIUM_API void Osmium_CloseTransport(void* transport)
{
    if (!transport) return;
    static_cast<OsmiumTransport*>(transport)->Close();
}

OSMIUM_API void Osmium_DestroyTransport(void* transport)
{
    if (!transport) return;
    auto* t = static_cast<OsmiumTransport*>(transport);
    t->Close();
    delete t;
}

OSMIUM_API int32_t Osmium_ConnectPeerP2P(
    void* transport,
    const uint8_t* sessionToken16,
    int32_t localRole,
    const char* peerCandidatesJson,
    int32_t punchTimeoutMs,
    int32_t* outTransportRoute,
    char* outActiveEndpoint,
    int32_t endpointBufLen)
{
    if (!transport || !sessionToken16) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);
    int32_t route = 0;
    std::string ep;
    auto role = (localRole == 2) ? proto::PeerRole::Host : proto::PeerRole::Client;
    if (!t->ConnectPeer(sessionToken16, role, peerCandidatesJson, punchTimeoutMs, route, ep))
    {
        return 0;
    }
    if (outTransportRoute) *outTransportRoute = route;
    CopyStringSafe(outActiveEndpoint, static_cast<size_t>(endpointBufLen), ep);
    return 1;
}

OSMIUM_API int32_t Osmium_EnableTransportRelay(
    void* transport,
    const uint8_t* sessionToken16,
    int32_t localRole,
    OsmiumRelaySendCallback onSendRelay,
    const char* relayEndpointLabel)
{
    if (!transport || !sessionToken16 || !onSendRelay) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);
    auto role = (localRole == 2) ? proto::PeerRole::Host : proto::PeerRole::Client;
    return t->EnableRelay(
               sessionToken16,
               role,
               [onSendRelay](const uint8_t* data, size_t len, int32_t dropGroupId) -> bool
               {
                   return onSendRelay(data, static_cast<int32_t>(len), dropGroupId) != 0;
               },
               relayEndpointLabel)
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_PushTransportRelayPacket(
    void* transport,
    const uint8_t* data,
    int32_t length)
{
    if (!transport || !data || length <= 0) return 0;
    return static_cast<OsmiumTransport*>(transport)->PushRelayPacket(data, static_cast<size_t>(length)) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_PushTransportRelayBatch(
    void* transport,
    const uint8_t* batchData,
    int32_t batchLength)
{
    if (!transport || !batchData || batchLength <= 0) return 0;
    return static_cast<OsmiumTransport*>(transport)->PushRelayBatch(batchData, static_cast<size_t>(batchLength))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_SetTransportKey(void* transport, const uint8_t* aesKey32)
{
    if (!transport || !aesKey32) return 0;
    return static_cast<OsmiumTransport*>(transport)->SetSessionKey(aesKey32) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_SetTransportEncryption(void* transport, int32_t enableEncryption)
{
    if (!transport) return 0;
    static_cast<OsmiumTransport*>(transport)->SetEncryptionEnabled(enableEncryption != 0);
    return 1;
}

OSMIUM_API int32_t Osmium_SetTransportKcpEnabled(void* transport, int32_t enableKcp)
{
    if (!transport) return 0;
    static_cast<OsmiumTransport*>(transport)->SetKcpEnabled(enableKcp != 0);
    return 1;
}

OSMIUM_API int32_t Osmium_TransportGetKcpWaitSnd(void* transport)
{
    if (!transport) return 0;
    return static_cast<OsmiumTransport*>(transport)->GetAuxKcpWaitSnd();
}

OSMIUM_API int32_t Osmium_TransportSendPacket(
    void* transport,
    uint8_t packetType,
    const uint8_t* payload,
    int32_t payloadLen)
{
    if (!transport || payloadLen < 0 || payloadLen > 128 * 1024) return 0;
    if (payloadLen > 0 && !payload) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);
    std::vector<uint8_t> buf(sizeof(proto::AppPacketHeader) + static_cast<size_t>(payloadLen));
    buf[0] = packetType;
    buf[1] = 0;
    buf[2] = 0;
    buf[3] = 0;
    if (payloadLen > 0)
    {
        memcpy(buf.data() + sizeof(proto::AppPacketHeader), payload, static_cast<size_t>(payloadLen));
    }
    return t->SendEncrypted(static_cast<proto::AppPacketType>(packetType), buf.data(), buf.size()) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_TransportReceivePacket(
    void* transport,
    uint8_t* outPacketType,
    uint8_t* outPayload,
    int32_t maxPayloadLen,
    int32_t timeoutMs,
    int32_t* outPayloadLen)
{
    if (!transport) return -1;
    auto* t = static_cast<OsmiumTransport*>(transport);
    std::vector<uint8_t> plain;
    const int n = t->ReceiveEncrypted(plain, timeoutMs);
    if (n <= 0) return n;
    if (plain.size() < sizeof(proto::AppPacketHeader)) return 0;
    const size_t bodyLen = plain.size() - sizeof(proto::AppPacketHeader);
    if (outPacketType) *outPacketType = plain[0];
    if (outPayloadLen) *outPayloadLen = static_cast<int32_t>(bodyLen);
    if (bodyLen > 0)
    {
        if (!outPayload || static_cast<int32_t>(bodyLen) > maxPayloadLen) return -2;
        memcpy(outPayload, plain.data() + sizeof(proto::AppPacketHeader), bodyLen);
    }
    return 1;
}

OSMIUM_API int32_t Osmium_AuthenticateClient(
    void* transport,
    const uint8_t* authTag32,
    const OsmiumClientConfig* requestedProfile,
    int32_t timeoutMs)
{
    if (!transport || !authTag32) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);

    proto::AuthRequestPayload req{};
    req.hdr.flags = proto::kLocalPeerCaps | proto::kPeerCapDirectRecovery;
    memcpy(req.authTag, authTag32, 32);
    if (requestedProfile)
    {
        req.desiredWidth = requestedProfile->targetWidth;
        req.desiredHeight = requestedProfile->targetHeight;
        req.desiredFps = requestedProfile->fps;
        req.desiredBitrateKbps = requestedProfile->bitrateKbps;
        req.codecPreference = requestedProfile->codecPreference;
        req.enableHdr = requestedProfile->enableHdr;
    }

    const uint64_t deadline = NowMillis() + static_cast<uint64_t>(std::max(1000, timeoutMs));
    uint64_t lastSend = 0;
    int sendCount = 0;
    std::vector<uint8_t> plain;

    while (NowMillis() < deadline)
    {
        uint64_t now = NowMillis();
        const uint64_t retryInterval = (sendCount < 5) ? 35ULL : 80ULL;
        if (lastSend == 0 || now - lastSend >= retryInterval)
        {
            lastSend = now;
            sendCount++;
            t->SendEncrypted(proto::AppPacketType::AuthRequest, &req, sizeof(req));
        }

        int r = t->ReceiveEncrypted(plain, 25);
        if (r > 0 && plain.size() >= sizeof(proto::AuthResponsePayload) &&
            static_cast<proto::AppPacketType>(plain[0]) == proto::AppPacketType::AuthResponse)
        {
            const auto* resp = reinterpret_cast<const proto::AuthResponsePayload*>(plain.data());
            if (resp->accepted)
            {
                t->SetPeerCaps(resp->hdr.flags);
                return 1;
            }
            OSM_LOG_WARN("Host rejected access code: %s", resp->message);
            return -1;
        }
    }

    return 0;
}

OSMIUM_API int32_t Osmium_WaitClientAuthHost(
    void* transport,
    const uint8_t* expectedTempTag32,
    const uint8_t* expectedFixedTag32,
    int32_t hasFixedCode,
    int32_t timeoutMs,
    OsmiumClientConfig* outNegotiatedProfile)
{
    if (!transport || !expectedTempTag32) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);

    const uint64_t deadline = NowMillis() + static_cast<uint64_t>(std::max(1000, timeoutMs));
    std::vector<uint8_t> plain;

    auto constantTimeEq = [](const uint8_t* a, const uint8_t* b)
    {
        uint8_t diff = 0;
        for (int i = 0; i < 32; ++i) diff |= (a[i] ^ b[i]);
        return diff == 0;
    };

    while (NowMillis() < deadline)
    {
        int r = t->ReceiveEncrypted(plain, 25);
        if (r < 0) return 0;
        if (r > 0 && plain.size() >= sizeof(proto::AuthRequestPayload) &&
            static_cast<proto::AppPacketType>(plain[0]) == proto::AppPacketType::AuthRequest)
        {
            const auto* req = reinterpret_cast<const proto::AuthRequestPayload*>(plain.data());

            bool matched = constantTimeEq(req->authTag, expectedTempTag32) ||
                (hasFixedCode && expectedFixedTag32 && constantTimeEq(req->authTag, expectedFixedTag32));

            proto::AuthResponsePayload resp{};
            if (matched)
            {
                t->SetPeerCaps(req->hdr.flags);
                resp.hdr.flags = proto::kLocalPeerCaps | proto::kPeerCapDirectRecovery;
                resp.accepted = 1;
                resp.errorCode = 0;
                CopyStringSafe(resp.message, sizeof(resp.message), "Authenticated");
                const bool isRelay = (t->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const int sendCount = isRelay ? 1 : 2;
                for (int i = 0; i < sendCount; ++i)
                {
                    if (i > 0) Sleep(2);
                    t->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                }
                if (outNegotiatedProfile)
                {
                    memset(outNegotiatedProfile, 0, sizeof(*outNegotiatedProfile));
                    outNegotiatedProfile->targetWidth = req->desiredWidth;
                    outNegotiatedProfile->targetHeight = req->desiredHeight;
                    outNegotiatedProfile->fps = req->desiredFps;
                    outNegotiatedProfile->bitrateKbps = req->desiredBitrateKbps;
                    outNegotiatedProfile->codecPreference = req->codecPreference;
                    outNegotiatedProfile->enableHdr = req->enableHdr;
                }
                return 1;
            }
            else
            {
                resp.accepted = 0;
                resp.errorCode = 403;
                CopyStringSafe(resp.message, sizeof(resp.message), "Invalid remote access code");
                t->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                return -1;
            }
        }
    }

    return 0;
}

OSMIUM_API int32_t Osmium_StartHostSession(
    void* transport,
    const OsmiumHostConfig* config,
    const OsmiumClientConfig* negotiatedClientProfile,
    const OsmiumHostCallbacks* callbacks,
    void** outHostHandle)
{
    if (!transport || !config || !outHostHandle) return 0;

    auto* ctx = new HostSessionContext();
    ctx->transport = static_cast<OsmiumTransport*>(transport);
    ctx->clientSupportsFec.store((ctx->transport->GetPeerCaps() & proto::kPeerCapVideoFec) != 0);
    ctx->config = *config;
    if (config->preferredEncoderGpuId)
    {
        ctx->preferredEncoderGpuId = config->preferredEncoderGpuId;
    }
    ctx->config.preferredEncoderGpuId = nullptr;
    ctx->isExtendedDisplay = (config->isExtendedDisplay != 0);
    if (config->targetDisplayDeviceName && config->targetDisplayDeviceName[0] != '\0')
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, config->targetDisplayDeviceName, -1, nullptr, 0);
        if (wlen > 1)
        {
            ctx->targetDisplayDeviceName.resize(static_cast<size_t>(wlen - 1));
            MultiByteToWideChar(CP_UTF8, 0, config->targetDisplayDeviceName, -1, ctx->targetDisplayDeviceName.data(), wlen);
        }
    }
    ctx->config.targetDisplayDeviceName = nullptr;
    if (ctx->isExtendedDisplay)
    {
        ctx->config.allowRemoteDriverMgmt = 0;
        ctx->config.captureAudio = 0;
    }
    if (negotiatedClientProfile)
    {
        ctx->clientProfile = *negotiatedClientProfile;
        ctx->clientProfile.windowTitle = nullptr;
        ctx->clientProfile.localMicDeviceId = nullptr;
        ctx->clientProfile.preferredDecoderGpuId = nullptr;
    }
    if (callbacks) ctx->callbacks = *callbacks;

    const auto& profile = ctx->clientProfile;
    ctx->activeDisplayIndex = ctx->config.displayIndex;
    ctx->requestedVideoSettings = {
        profile.targetWidth, profile.targetHeight, profile.fps, profile.bitrateKbps,
        profile.enableHdr != 0, profile.enableYuv444 != 0
    };
    ctx->videoSettings = ApplyHostVideoLimits(ctx->config, ctx->requestedVideoSettings,
                                             ctx->transport->GetTransportRoute());
    ctx->mouseMode = profile.mouseMode;
    ctx->hideHostCursorInHostMode = (ctx->mouseMode != 1);
    ctx->sessionLocked = HostSystemAgent::IsSessionLocked();
    ctx->secureDesktopActive = HostSystemAgent::IsInputDesktopSecure();

    ctx->sysActionThread = std::thread(HostSysActionLoop, ctx);
    ctx->statusThread = std::thread(HostStatusLoop, ctx);
    ctx->videoThread = std::thread(HostVideoLoop, ctx);
    ctx->recvThread = std::thread(HostRecvLoop, ctx);

    *outHostHandle = ctx;
    return 1;
}

OSMIUM_API int32_t Osmium_AttachHostAudioTransport(void* hostHandle, void* audioTransport)
{
    if (!hostHandle || !audioTransport) return 0;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    auto* at = static_cast<OsmiumTransport*>(audioTransport);
    std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
    if (ctx->stopFlag.load(std::memory_order_acquire)) return 0;

    OsmiumTransport* prev = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
    if (prev && prev != at)
    {
        prev->Close();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == std::this_thread::get_id()) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }

    at->SetKcpEnabled(false);
    ctx->audioTransport.store(at, std::memory_order_release);
    ctx->audioRecvThread = std::thread(HostAudioRecvLoop, ctx, at);
    OSM_LOG_INFO("Host independent audio transport attached (route=%d)", at->GetTransportRoute());
    return 1;
}

OSMIUM_API void Osmium_StopHostSession(void* hostHandle)
{
    if (!hostHandle) return;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    try
    {
        ctx->stopFlag.store(true, std::memory_order_release);
        ctx->sysActionCv.notify_all();
        ctx->statusCv.notify_all();


        ctx->textFocus.RequestStop();
        ctx->audio.RequestStop();

        {
            std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
            OsmiumTransport* at = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
            if (at)
            {
                proto::AppPacketHeader bye{};
                at->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
                at->Close();
            }
        }

        if (ctx->transport)
        {
            std::string fatalReason;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                fatalReason = ctx->fatalEndReason;
            }
            const size_t reasonLen = std::min<size_t>(fatalReason.size(), 256);
            std::vector<uint8_t> byePkt(sizeof(proto::AppPacketHeader) + reasonLen, 0);
            if (reasonLen > 0)
            {
                memcpy(byePkt.data() + sizeof(proto::AppPacketHeader), fatalReason.data(), reasonLen);
            }
            for (int i = 0; i < 4; ++i)
            {
                ctx->transport->SendEncrypted(proto::AppPacketType::Disconnect, byePkt.data(), byePkt.size());
                if (i < 3) Sleep(3);
            }
            ctx->transport->Close();
        }

        auto safeJoin = [](std::thread& t)
        {
            if (!t.joinable()) return;
            try
            {
                if (t.get_id() == std::this_thread::get_id()) t.detach();
                else t.join();
            }
            catch (const std::exception& ex)
            {
                OSM_LOG_WARN("Osmium_StopHostSession thread join warning: %s", ex.what());
            }
            catch (...)
            {
            }
        };

        safeJoin(ctx->videoThread);
        safeJoin(ctx->recvThread);
        {
            std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
            safeJoin(ctx->audioRecvThread);
        }
        safeJoin(ctx->statusThread);
        safeJoin(ctx->sysActionThread);


        ctx->textFocus.Stop();
        ctx->audio.Stop();
        delete ctx;
    }
    catch (const std::exception& ex)
    {
        OSM_LOG_ERROR("Osmium_StopHostSession caught exception: %s", ex.what());
    }
    catch (...)
    {
        OSM_LOG_ERROR("Osmium_StopHostSession caught unknown exception");
    }
}

OSMIUM_API void Osmium_HostAllowPrivacyScreen(void* hostHandle, const wchar_t* wallpaperPath)
{
    if (!hostHandle) return;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    if (!ctx->config.allowInputControl) return;
    {
        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
        ctx->privacyWallpaperPath = wallpaperPath ? wallpaperPath : L"";
    }
    ctx->allowPrivacyScreen.store(true);
    NotifyHostStatusDirty(ctx);
}

OSMIUM_API int32_t Osmium_HostSendAuxData(void* hostHandle, const uint8_t* data, int32_t length)
{
    if (!hostHandle || !data || length <= 0 ||
        static_cast<size_t>(length) > proto::kMaxAuxDataPayload)
    {
        return 0;
    }

    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    if (!ctx->transport || ctx->stopFlag.load(std::memory_order_acquire))
    {
        return 0;
    }

    uint8_t pkt[sizeof(proto::AppPacketHeader) + proto::kMaxAuxDataPayload];
    memset(pkt, 0, sizeof(proto::AppPacketHeader));
    memcpy(pkt + sizeof(proto::AppPacketHeader), data, static_cast<size_t>(length));
    return ctx->transport->SendEncrypted(
               proto::AppPacketType::AuxData,
               pkt,
               sizeof(proto::AppPacketHeader) + static_cast<size_t>(length))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_StartClientEmbedded(
    void* transport,
    void* swapChainPanelIUnknown,
    int32_t initialWidth,
    int32_t initialHeight,
    float dpiScale,
    const OsmiumClientConfig* config,
    const OsmiumClientCallbacks* callbacks,
    void** outClientHandle)
{
    if (!transport || !swapChainPanelIUnknown || !config || !outClientHandle) return 0;

    auto* ctx = new EmbeddedClientContext();
    ctx->transport = static_cast<OsmiumTransport*>(transport);
    ctx->config = *config;
    if (config->preferredDecoderGpuId)
    {
        ctx->preferredDecoderGpuId = config->preferredDecoderGpuId;
    }
    ctx->config.windowTitle = nullptr;
    ctx->config.localMicDeviceId = nullptr;
    ctx->config.preferredDecoderGpuId = nullptr;
    if (callbacks) ctx->callbacks = *callbacks;
    ctx->mouseMode.store(config->mouseMode);
    ctx->enableHdr.store(0);
    ctx->enableYuv444.store(config->enableYuv444);

    if (!ctx->decoder.InitializeCompositionRenderer(
        static_cast<IUnknown*>(swapChainPanelIUnknown),
        initialWidth, initialHeight, dpiScale,
        config->enableVsync != 0,
        config->decoderPreference,
        config->enableHdr != 0,
        ctx->preferredDecoderGpuId))
    {
        delete ctx;
        return 0;
    }

    ctx->decoder.SetOverlayVisible(config->showPerformanceOverlay != 0);


    ctx->callbackThread = std::thread(EmbeddedClientCallbackLoop, ctx);
    ctx->recvThread = std::thread(EmbeddedClientRecvLoop, ctx);
    ctx->renderThread = std::thread(EmbeddedClientRenderLoop, ctx);

    {
        proto::ControlVideoParamsPayload vp{};
        vp.targetWidth = config->targetWidth;
        vp.targetHeight = config->targetHeight;
        vp.fps = config->fps;
        vp.bitrateKbps = config->bitrateKbps;
        vp.enableHdr = config->enableHdr;
        vp.enableYuv444 = config->enableYuv444;
        SendMustExecuteAction(ctx, proto::AppPacketType::ControlVideoParams, &vp, sizeof(vp));

        proto::ControlMouseModePayload mp{};
        mp.mouseMode = config->mouseMode;
        mp.hideHostCursor = (config->mouseMode != 1) ? 1 : 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::ControlMouseMode, &mp, sizeof(mp));
    }

    ctx->audioPlayer.Initialize();

    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (ids)
    {
        int slot = 0;
        for (int i = 0; i < count && slot < 4; ++i)
        {
            if (SDL_IsGamepad(ids[i]))
            {
                ctx->gamepads[slot] = SDL_OpenGamepad(ids[i]);
                ctx->gamepadIds[slot] = ids[i];
                if (ctx->gamepads[slot]) slot++;
                if (!config->multiController) break;
            }
        }
        SDL_free(ids);
    }

    *outClientHandle = ctx;
    return 1;
}

OSMIUM_API int32_t Osmium_AttachClientAudioTransport(void* clientHandle, void* audioTransport)
{
    if (!clientHandle || !audioTransport) return 0;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    auto* at = static_cast<OsmiumTransport*>(audioTransport);
    std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
    if (ctx->stopFlag.load(std::memory_order_acquire)) return 0;

    OsmiumTransport* prev = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
    if (prev && prev != at)
    {
        prev->Close();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == std::this_thread::get_id()) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }

    at->SetKcpEnabled(false);
    ctx->audioTransport.store(at, std::memory_order_release);


    proto::AudioControlPayload ctrl{};
    ctrl.muted = ctx->audioMuted.load(std::memory_order_acquire) ? 1 : 0;
    at->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));

    ctx->audioRecvThread = std::thread(EmbeddedClientAudioRecvLoop, ctx, at);
    OSM_LOG_INFO("Client independent audio transport attached (route=%d)", at->GetTransportRoute());
    return 1;
}

OSMIUM_API void Osmium_StopClientEmbedded(void* clientHandle)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->stopFlag.store(true, std::memory_order_release);
    ctx->queueCv.notify_all();
    ctx->callbackCv.notify_all();

    ctx->micCapture.Stop();

    {
        std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
        OsmiumTransport* at = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
        if (at)
        {
            proto::AppPacketHeader bye{};
            at->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
            at->Close();
        }
    }

    if (ctx->transport)
    {
        proto::AppPacketHeader bye{};
        for (int i = 0; i < 4; ++i)
        {
            ctx->transport->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
            if (i < 3) Sleep(3);
        }
        ctx->transport->Close();
    }

    auto curTid = std::this_thread::get_id();
    if (ctx->recvThread.joinable())
    {
        if (ctx->recvThread.get_id() == curTid) ctx->recvThread.detach();
        else ctx->recvThread.join();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == curTid) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }
    if (ctx->renderThread.joinable())
    {
        if (ctx->renderThread.get_id() == curTid) ctx->renderThread.detach();
        else ctx->renderThread.join();
    }
    if (ctx->callbackThread.joinable())
    {
        if (ctx->callbackThread.get_id() == curTid) ctx->callbackThread.detach();
        else ctx->callbackThread.join();
    }

    for (int i = 0; i < 4; ++i)
    {
        if (ctx->gamepads[i])
        {
            SDL_CloseGamepad(ctx->gamepads[i]);
            ctx->gamepads[i] = nullptr;
            ctx->gamepadIds[i] = 0;
        }
    }

    ctx->audioPlayer.Shutdown();
    ctx->decoder.Shutdown();
    delete ctx;
}

OSMIUM_API void Osmium_ClientResize(void* clientHandle, int32_t width, int32_t height, float dpiScale)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->decoder.OnWindowResized(width, height, dpiScale);
    ctx->queueCv.notify_all();
}

OSMIUM_API void Osmium_ClientSetDisplayMode(void* clientHandle, int32_t mode)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->decoder.SetDisplayMode(mode);
    ctx->queueCv.notify_all();
}

OSMIUM_API void Osmium_ClientSetViewPan(void* clientHandle, float panX, float panY)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->decoder.SetViewPan(panX, panY);
    ctx->queueCv.notify_all();
}

OSMIUM_API void Osmium_ClientSwitchDisplay(void* clientHandle, int32_t displayIndex)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::ControlSwitchDisplayPayload pkt{};
    pkt.displayIndex = displayIndex;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlSwitchDisplay, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientUpdateVideoParams(
    void* clientHandle,
    int32_t targetWidth,
    int32_t targetHeight,
    int32_t fps,
    int32_t bitrateKbps,
    int32_t enableHdr,
    int32_t enableYuv444)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->enableYuv444.store(enableYuv444);
    ctx->decoder.SetHdrRequested(enableHdr != 0);
    if (!ctx->transport) return;

    proto::ControlVideoParamsPayload pkt{};
    pkt.targetWidth = targetWidth;
    pkt.targetHeight = targetHeight;
    pkt.fps = fps;
    pkt.bitrateKbps = bitrateKbps;
    pkt.enableHdr = enableHdr;
    pkt.enableYuv444 = enableYuv444;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlVideoParams, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSetMouseMode(void* clientHandle, int32_t mouseMode, int32_t hideHostCursor)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->mouseMode.store(mouseMode);
    if (!ctx->transport) return;
    proto::ControlMouseModePayload pkt{};
    pkt.mouseMode = mouseMode;
    pkt.hideHostCursor = hideHostCursor;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlMouseMode, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSetCursorShapeCallback(void* clientHandle, OsmiumClientCursorShapeCallback cb)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lock(ctx->callbackMutex);
        ctx->cursorShapeCallback = cb;
        if (cb)
        {
            ctx->hasPendingCursorShape = true;
            shouldNotify = true;
        }
    }
    if (shouldNotify)
    {
        ctx->callbackCv.notify_one();
    }
}

OSMIUM_API void Osmium_ClientSetVirtualAudio(
    void* clientHandle,
    int32_t virtualSpeaker,
    int32_t virtualMic,
    const char* localMicDeviceId)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;

    proto::ControlVirtualAudioPayload pkt{};
    pkt.virtualSpeakerEnabled = virtualSpeaker ? 1 : 0;
    pkt.virtualMicEnabled = virtualMic ? 1 : 0;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlVirtualAudio, &pkt, sizeof(pkt));

    if (virtualMic)
    {
        std::string micId = localMicDeviceId ? localMicDeviceId : "";
        ctx->micCapture.Start(micId, [ctx](const uint8_t* opusData, int bytes, int sampleCount)
        {
            if (ctx->stopFlag.load(std::memory_order_acquire) || bytes <= 0 || bytes > 1350) return;
            OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
            if (!audioTx || !audioTx->IsConnected())
            {
                audioTx = ctx->transport;
            }
            if (!audioTx || !audioTx->IsConnected()) return;
            std::vector<uint8_t> mpkt(sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes));
            auto* hdr = reinterpret_cast<proto::AudioFrameHeader*>(mpkt.data());
            memset(hdr, 0, sizeof(*hdr));
            hdr->sequence = ctx->micSeqCounter.fetch_add(1, std::memory_order_relaxed);
            hdr->captureTimeUs = NowMicros();
            hdr->sampleRate = 48000;
            hdr->channels = 2;
            hdr->sampleCount = static_cast<uint16_t>(sampleCount);
            hdr->payloadBytes = static_cast<uint16_t>(bytes);
            memcpy(mpkt.data() + sizeof(proto::AudioFrameHeader), opusData, static_cast<size_t>(bytes));
            audioTx->SendEncrypted(proto::AppPacketType::ClientMicAudioFrame, mpkt.data(), mpkt.size());
        });
    }
    else
    {
        ctx->micCapture.Stop();
    }
}

OSMIUM_API void Osmium_ClientSendSystemAction(void* clientHandle, int32_t action)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::ControlSystemActionPayload pkt{};
    pkt.action = action;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlSystemAction, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendKey(void* clientHandle, uint16_t vkCode, uint16_t scanCode, int32_t isDown,
                                     int32_t isExtended)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::InputKeyPayload pkt{};
    pkt.vkCode = vkCode;
    pkt.scanCode = scanCode;
    pkt.isDown = isDown ? 1 : 0;
    pkt.isExtended = isExtended ? 1 : 0;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    if (vkCode < 256)
    {
        uint8_t& byte = ctx->heldKeys[vkCode >> 3];
        const uint8_t bit = static_cast<uint8_t>(1U << (vkCode & 7));
        if (isDown)
        {
            byte |= bit;
            ctx->heldKeyScan[vkCode] = scanCode;
            ctx->heldKeyExt[vkCode] = pkt.isExtended;
        }
        else
        {
            if ((byte & bit) == 0) return;
            byte &= static_cast<uint8_t>(~bit);
            ScheduleInputSyncBurstLocked(ctx);
        }
    }
    SendMustExecuteAction(ctx, proto::AppPacketType::InputKey, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendMouseMove(void* clientHandle, int32_t isAbsolute, float xOrDeltaX, float yOrDeltaY)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    if (isAbsolute)
    {
        ctx->lastAbsMouseX.store(xOrDeltaX, std::memory_order_relaxed);
        ctx->lastAbsMouseY.store(yOrDeltaY, std::memory_order_relaxed);
        ctx->hasLastAbsMouse.store(true, std::memory_order_release);
    }
    else
    {
        ctx->hasLastAbsMouse.store(false, std::memory_order_release);
        if (xOrDeltaX == 0 && yOrDeltaY == 0) return;
    }
    proto::InputMouseMovePayload pkt{};
    pkt.isAbsolute = isAbsolute ? 1 : 0;
    pkt.xOrDeltaX = xOrDeltaX;
    pkt.yOrDeltaY = yOrDeltaY;
    ctx->transport->SendEncrypted(proto::AppPacketType::InputMouseMove, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendMouseButton(void* clientHandle, uint8_t button, int32_t isDown)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    if (button >= 1 && button <= 8)
    {
        const uint8_t bit = static_cast<uint8_t>(1U << (button - 1));
        if (isDown)
        {
            ctx->heldMouseButtons |= bit;
        }
        else
        {
            if ((ctx->heldMouseButtons & bit) == 0) return;
            ctx->heldMouseButtons &= static_cast<uint8_t>(~bit);
            ScheduleInputSyncBurstLocked(ctx);
        }
    }
    if (ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay) &&
        ctx->hasLastAbsMouse.load(std::memory_order_acquire))
    {
        proto::InputMouseMovePayload mv{};
        mv.isAbsolute = 1;
        mv.xOrDeltaX = ctx->lastAbsMouseX.load(std::memory_order_relaxed);
        mv.yOrDeltaY = ctx->lastAbsMouseY.load(std::memory_order_relaxed);
        ctx->transport->SendEncrypted(proto::AppPacketType::InputMouseMove, &mv, sizeof(mv));
    }
    proto::InputMouseButtonPayload pkt{};
    pkt.button = button;
    pkt.isDown = isDown ? 1 : 0;
    SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseButton, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientReleaseHeldInput(void* clientHandle, int32_t includeKeys)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    bool released = false;
    for (uint8_t button = 1; button <= 8; ++button)
    {
        const uint8_t bit = static_cast<uint8_t>(1U << (button - 1));
        if ((ctx->heldMouseButtons & bit) == 0) continue;
        ctx->heldMouseButtons &= static_cast<uint8_t>(~bit);
        proto::InputMouseButtonPayload pkt{};
        pkt.button = button;
        pkt.isDown = 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseButton, &pkt, sizeof(pkt));
        released = true;
    }
    for (uint16_t vk = 0; includeKeys && vk < 256; ++vk)
    {
        uint8_t& byte = ctx->heldKeys[vk >> 3];
        const uint8_t bit = static_cast<uint8_t>(1U << (vk & 7));
        if ((byte & bit) == 0) continue;
        byte &= static_cast<uint8_t>(~bit);
        proto::InputKeyPayload pkt{};
        pkt.vkCode = vk;
        pkt.scanCode = ctx->heldKeyScan[vk];
        pkt.isExtended = ctx->heldKeyExt[vk];
        pkt.isDown = 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::InputKey, &pkt, sizeof(pkt));
        released = true;
    }
    if (released) ScheduleInputSyncBurstLocked(ctx);
}

OSMIUM_API void Osmium_ClientSendMouseWheel(void* clientHandle, int16_t deltaX, int16_t deltaY)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::InputMouseWheelPayload pkt{};
    pkt.deltaX = deltaX;
    pkt.deltaY = deltaY;
    SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseWheel, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientPollInput(void* clientHandle, int32_t windowFocused)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;

    SDL_PumpEvents();
    if (!windowFocused && !ctx->config.backgroundGamepad) return;

    for (int i = 0; i < 4; ++i)
    {
        SDL_Gamepad* gp = ctx->gamepads[i];
        if (!gp) continue;

        uint16_t mask = 0;
        bool swapFace = ctx->config.swapFaceButtons != 0;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH)) mask |= 0x1000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST)) mask |= 0x2000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_NORTH : SDL_GAMEPAD_BUTTON_WEST)) mask |= 0x4000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_WEST : SDL_GAMEPAD_BUTTON_NORTH)) mask |= 0x8000;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP)) mask |= 0x0001;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) mask |= 0x0002;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) mask |= 0x0004;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) mask |= 0x0008;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START)) mask |= 0x0010;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK)) mask |= 0x0020;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK)) mask |= 0x0040;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK))mask |= 0x0080;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) mask |= 0x0100;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) mask |= 0x0200;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_GUIDE)) mask |= 0x0400;

        proto::InputGamepadPayload pkt{};
        pkt.controllerIndex = static_cast<uint8_t>(i);
        pkt.connected = 1;
        pkt.buttonsMask = mask;
        pkt.leftTrigger = static_cast<uint8_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
        pkt.rightTrigger = static_cast<uint8_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
        pkt.leftThumbX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
        pkt.leftThumbY = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
        pkt.rightThumbX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX);
        pkt.rightThumbY = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY);
        ctx->transport->SendEncrypted(proto::AppPacketType::InputGamepad, &pkt, sizeof(pkt));
    }
}

OSMIUM_API void Osmium_ClientSetOverlayVisible(void* clientHandle, int32_t visible)
{
    if (!clientHandle) return;
    static_cast<EmbeddedClientContext*>(clientHandle)->decoder.SetOverlayVisible(visible != 0);
}

OSMIUM_API void Osmium_ClientSetVsync(void* clientHandle, int32_t enableVsync)
{
    if (!clientHandle) return;
    static_cast<EmbeddedClientContext*>(clientHandle)->decoder.SetVsync(enableVsync != 0);
}

OSMIUM_API void Osmium_ClientSetOutputVolume(void* clientHandle, float volume)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    // Local playback gain only: the host keeps capturing and sending audio.
    ctx->audioPlayer.SetOutputVolume(volume);
}

OSMIUM_API void Osmium_ClientSetMute(void* clientHandle, int32_t muted)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    const bool isMuted = (muted != 0);
    ctx->audioMuted.store(isMuted, std::memory_order_release);
    ctx->audioPlayer.SetMuted(isMuted);

    proto::AudioControlPayload ctrl{};
    ctrl.muted = isMuted ? 1 : 0;
    OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
    if (audioTx && audioTx->IsConnected())
    {
        audioTx->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));
    }
    else if (ctx->transport)
    {
        ctx->transport->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));
    }
}

OSMIUM_API int32_t Osmium_ClientSendAuxData(void* clientHandle, const uint8_t* data, int32_t length)
{
    if (!clientHandle || !data || length <= 0 ||
        static_cast<size_t>(length) > proto::kMaxAuxDataPayload)
    {
        return 0;
    }

    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport || ctx->stopFlag.load(std::memory_order_acquire) ||
        ctx->remoteEnded.load(std::memory_order_acquire))
    {
        return 0;
    }

    uint8_t pkt[sizeof(proto::AppPacketHeader) + proto::kMaxAuxDataPayload];
    memset(pkt, 0, sizeof(proto::AppPacketHeader));
    memcpy(pkt + sizeof(proto::AppPacketHeader), data, static_cast<size_t>(length));
    return ctx->transport->SendEncrypted(
               proto::AppPacketType::AuxData,
               pkt,
               sizeof(proto::AppPacketHeader) + static_cast<size_t>(length))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_RunClientSession(
    void* transport,
    const OsmiumClientConfig* config,
    const OsmiumClientCallbacks* callbacks)
{
    if (!transport || !config) return -1;
    auto* t = static_cast<OsmiumTransport*>(transport);

    g_ClientStopRequested.store(false);
    g_ClientOverlayToggleRequested.store(false);

    if (!SDL_WasInit(SDL_INIT_VIDEO))
    {
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
        {
            OSM_LOG_ERROR("SDL_InitSubSystem(VIDEO) failed: %s", SDL_GetError());
            return -2;
        }
    }

    int initW = config->targetWidth > 0 ? std::min(config->targetWidth, 1600) : 1280;
    int initH = config->targetHeight > 0 ? std::min(config->targetHeight, 900) : 720;

    SDL_WindowFlags winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (config->windowMode == 0) winFlags |= SDL_WINDOW_FULLSCREEN;
    else if (config->windowMode == 1) winFlags |= SDL_WINDOW_BORDERLESS | SDL_WINDOW_MAXIMIZED;

    const char* title = (config->windowTitle && *config->windowTitle) ? config->windowTitle : "Osmium Remote Session";
    SDL_Window* window = SDL_CreateWindow(title, initW, initH, winFlags);
    if (!window) return -3;

    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                         SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd)
    {
        SDL_DestroyWindow(window);
        return -4;
    }

    if (config->keepAwake) SDL_DisableScreenSaver();

    ClientVideoDecoder decoder;
    const std::string preferredGpuId = config->preferredDecoderGpuId ? config->preferredDecoderGpuId : "";
    if (!decoder.InitializeRenderer(hwnd, config->enableVsync != 0, config->decoderPreference, preferredGpuId))
    {
        SDL_DestroyWindow(window);
        return -5;
    }
    decoder.SetOverlayVisible(config->showPerformanceOverlay != 0);

    ClientAudioPlayer audioPlayer;
    audioPlayer.Initialize();

    bool isFullscreen = (config->windowMode == 0);
    ClientInputCapture inputCapture;
    inputCapture.Initialize(window, t, *config, {
                                []() { g_ClientStopRequested.store(true); },
                                []() { g_ClientOverlayToggleRequested.store(true); },
                                [window, &isFullscreen]()
                                {
                                    isFullscreen = !isFullscreen;
                                    SDL_SetWindowFullscreen(window, isFullscreen);
                                }
                            });

    std::atomic<bool> recvStop{false};
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<AssembledVideoFrame> frameQueue;
    SessionVideoDecodeGate decodeGate;
    std::atomic<uint32_t> receivedFrames{0};
    std::atomic<uint32_t> droppedFrames{0};
    std::atomic<uint64_t> bytesRecvWindow{0};
    std::atomic<bool> remoteEnded{false};
    std::mutex remoteEndReasonMutex;
    std::string remoteEndReason;

    std::thread recvThread([&]()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::map<uint32_t, PendingFrameChunks> pending;
        CompletedFrameRing completedFrames;
        uint32_t lastCompletedKeyFrameId = 0;
        uint32_t maxSeenFrameId = 0;
        uint64_t lastStalePurgeMs = NowMillis();
        uint64_t lastKeyNackCheckMs = lastStalePurgeMs;
        uint64_t lastPingMs = 0;
        std::vector<uint8_t> plain;

        while (!recvStop.load() && !g_ClientStopRequested.load())
        {
            uint64_t preNowMs = NowMillis();
            if (preNowMs - lastPingMs >= 250ULL)
            {
                lastPingMs = preNowMs;
                const uint32_t lossX100 = t->GetRecentLossPercentX100();
                const uint8_t lossSteps = static_cast<uint8_t>(std::min<uint32_t>(63U, (lossX100 + 19U) / 20U));
                proto::PingPongPayload ping{};
                ping.hdr.flags = proto::kPingFlagHasTelemetry | static_cast<uint8_t>(lossSteps << 1);
                ping.hdr.reserved = static_cast<uint16_t>(std::min<uint32_t>(65535U, t->GetLastRttMs()));
                ping.timestampUs = NowMicros();
                t->SendEncrypted(proto::AppPacketType::Ping, &ping, sizeof(ping));
            }
            int r = t->ReceiveEncrypted(plain, 8);
            if (r < 0)
            {
                remoteEnded.store(true);
                break;
            }
            uint64_t nowMs = NowMillis();
            if (!pending.empty() && (nowMs - lastKeyNackCheckMs) >= 15ULL)
            {
                lastKeyNackCheckMs = nowMs;
                SendKeyframeNacksIfNeeded(t, pending, maxSeenFrameId, nowMs, t->GetLastRttMs());
            }
            if (!pending.empty() && (nowMs - lastStalePurgeMs) >= 40)
            {
                lastStalePurgeMs = nowMs;
                const uint64_t rtt = t->GetLastRttMs();
                const bool isRelay = (t->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const uint64_t pStaleTimeoutMs = std::clamp<uint64_t>(rtt * 3ULL + 100ULL, 150ULL, 650ULL);
                bool purged = false;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    const auto& frame = it->second;
                    const uint64_t deadlineMs = frame.isKeyFrame && !isRelay
                        ? video::KeyframeRepairDeadlineMs(frame.createdMs, frame.lastChunkMs, frame.lastNackMs, rtt)
                        : frame.createdMs + pStaleTimeoutMs;
                    if (nowMs > deadlineMs)
                    {
                        it = pending.erase(it);
                        purged = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                if (purged)
                {
                    droppedFrames.fetch_add(1);
                }
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            bytesRecvWindow.fetch_add(plain.size());
            auto type = static_cast<proto::AppPacketType>(plain[0]);

            const bool isVideoData =
                (type == proto::AppPacketType::VideoChunk && plain.size() > sizeof(proto::VideoChunkHeader));
            const bool isVideoParity =
                (type == proto::AppPacketType::VideoFecChunk && plain.size() > sizeof(proto::VideoFecHeader));
            if (isVideoData || isVideoParity)
            {
                AssembledVideoFrame frame;
                bool assembled = false;
                if (isVideoData)
                {
                    const auto* hdr = reinterpret_cast<const proto::VideoChunkHeader*>(plain.data());
                    if (hdr->frameId > maxSeenFrameId) maxSeenFrameId = hdr->frameId;
                    assembled = TryAssembleVideoChunk(
                        pending,
                        lastCompletedKeyFrameId,
                        hdr,
                        plain.data() + sizeof(proto::VideoChunkHeader),
                        plain.size() - sizeof(proto::VideoChunkHeader),
                        nowMs,
                        frame,
                        nullptr,
                        &completedFrames);
                }
                else
                {
                    const auto* fh = reinterpret_cast<const proto::VideoFecHeader*>(plain.data());
                    if (fh->frameId > maxSeenFrameId) maxSeenFrameId = fh->frameId;
                    assembled = TryAssembleVideoFecChunk(
                        pending,
                        lastCompletedKeyFrameId,
                        fh,
                        plain.data() + sizeof(proto::VideoFecHeader),
                        plain.size() - sizeof(proto::VideoFecHeader),
                        nowMs,
                        frame,
                        nullptr,
                        &completedFrames);
                }
                if (assembled)
                {
                    receivedFrames.fetch_add(1);
                    uint32_t queueDropped;
                    {
                        std::lock_guard<std::mutex> ql(queueMutex);
                        queueDropped = decodeGate.Enqueue(frameQueue, std::move(frame));
                    }
                    if (queueDropped) droppedFrames.fetch_add(queueDropped);
                    queueCv.notify_one();
                }
            }
            else if (type == proto::AppPacketType::AudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
            {
                const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                const size_t primaryEnd = sizeof(proto::AudioFrameHeader) + hdr->payloadBytes;
                if (plain.size() >= primaryEnd)
                {
                    const uint8_t* redPtr = nullptr;
                    int redLen = 0;
                    if ((hdr->hdr.flags & proto::kAudioFlagHasPrevRedundant) != 0 &&
                        hdr->redundantBytes > 0 &&
                        plain.size() >= primaryEnd + hdr->redundantBytes)
                    {
                        redPtr = plain.data() + primaryEnd;
                        redLen = hdr->redundantBytes;
                    }
                    audioPlayer.PushOpusFrame(
                        plain.data() + sizeof(proto::AudioFrameHeader),
                        hdr->payloadBytes, hdr->sampleRate, hdr->channels, hdr->sampleCount,
                        hdr->sequence, hdr->captureTimeUs, hdr->hdr.flags, redPtr, redLen);
                }
            }
            else if (type == proto::AppPacketType::Pong && plain.size() >= sizeof(proto::PingPongPayload))
            {
                const auto* pong = reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                const uint64_t nowUs = NowMicros();
                if (nowUs >= pong->timestampUs)
                {
                    const uint64_t rttUs = nowUs - pong->timestampUs;
                    t->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                    if (pong->hostTimeUs > 0)
                    {
                        const int64_t midClientUs = static_cast<int64_t>(pong->timestampUs + (rttUs / 2ULL));
                        audioPlayer.RecordClockOffset(
                            midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                            static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                    }
                }
            }
            else if (type == proto::AppPacketType::Disconnect)
            {
                if (plain.size() > sizeof(proto::AppPacketHeader))
                {
                    const size_t n = std::min<size_t>(plain.size() - sizeof(proto::AppPacketHeader), 256);
                    std::string payload(
                        reinterpret_cast<const char*>(plain.data() + sizeof(proto::AppPacketHeader)), n);
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    if (!payload.empty())
                    {
                        std::lock_guard<std::mutex> lock(remoteEndReasonMutex);
                        remoteEndReason = std::move(payload);
                    }
                }
                remoteEnded.store(true);
                break;
            }
        }
    });

    SendReliableIdrRequest(t);

    OsmiumClientStats stats{};
    stats.transportRoute = t->GetTransportRoute();
    CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint), t->GetActiveEndpointString());

    uint32_t decodedTotal = 0, renderedWindow = 0;
    double avgDecodeMs = 0.0;
    bool firedStarted = false, hasRenderedFirstFrame = false;
    uint64_t lastIdrReqMs = 0, lastStatsMs = NowMillis(), lastGamepadPollMs = 0;

    while (!g_ClientStopRequested.load() && !remoteEnded.load())
    {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
        {
            if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            {
                g_ClientStopRequested.store(true);
                break;
            }
            if (ev.type == SDL_EVENT_WINDOW_RESIZED) decoder.OnWindowResized(ev.window.data1, ev.window.data2);
            else if (ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
            {
                inputCapture.OnFocusChanged(true, isFullscreen);
                if (config->muteOnFocusLoss) audioPlayer.SetMuted(false);
            }
            else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST)
            {
                inputCapture.OnFocusChanged(false, isFullscreen);
                if (config->muteOnFocusLoss) audioPlayer.SetMuted(true);
            }
            inputCapture.ProcessSdlEvent(ev);
        }

        if (g_ClientOverlayToggleRequested.exchange(false)) decoder.ToggleOverlay();

        uint64_t nowMs = NowMillis();
        if (nowMs - lastGamepadPollMs >= 8)
        {
            lastGamepadPollMs = nowMs;
            inputCapture.PollGamepads();
        }

        const uint64_t curRttMs = t->GetLastRttMs();
        const uint64_t reorderGraceMs = std::clamp<uint64_t>(curRttMs / 2ULL + 25ULL, 25ULL, 140ULL);
        const uint64_t idrMinGapMs = std::clamp<uint64_t>(curRttMs + 140ULL, 220ULL, 900ULL);
        AssembledVideoFrame nextFrame;
        bool hasFrame = false;
        size_t queuedAfterPop = 0;
        {
            std::unique_lock<std::mutex> ql(queueMutex);
            if (frameQueue.empty()) queueCv.wait_for(ql, std::chrono::milliseconds(4));
            uint32_t gateDropped = 0;
            hasFrame = decodeGate.SelectNext(
                frameQueue, NowMillis(), gateDropped, nextFrame, reorderGraceMs);
            queuedAfterPop = frameQueue.size();
            if (gateDropped != 0) droppedFrames.fetch_add(gateDropped);
        }

        if (!hasFrame)
        {
            decoder.RepaintIfResized();
            if ((!hasRenderedFirstFrame || decodeGate.waitingForKeyframe) && (nowMs - lastIdrReqMs >= idrMinGapMs))
            {
                lastIdrReqMs = nowMs;
                SendReliableIdrRequest(t);
            }


            if (queuedAfterPop > 0) Sleep(1);
        }
        else
        {
            if (!hasRenderedFirstFrame && !nextFrame.isKeyFrame)
            {
                if (nowMs - lastIdrReqMs >= idrMinGapMs)
                {
                    lastIdrReqMs = nowMs;
                    SendReliableIdrRequest(t);
                }
            }
            else
            {
                double decMs = 0.0;
                stats.videoWidth = nextFrame.width;
                stats.videoHeight = nextFrame.height;
                stats.receivedFrames = receivedFrames.load();
                stats.droppedFrames = droppedFrames.load();
                stats.rttMs = t->GetLastRttMs();

                bool ok = decoder.DecodeAndRenderFrame(
                    nextFrame.codecId, nextFrame.isKeyFrame, nextFrame.width, nextFrame.height, nextFrame.colorFlags,
                    nextFrame.payload.data(), nextFrame.payload.size(), stats, decMs, queuedAfterPop > 0);

                if (ok)
                {
                    hasRenderedFirstFrame = true;
                    decodedTotal++;
                    renderedWindow++;
                    avgDecodeMs = avgDecodeMs * 0.85 + decMs * 0.15;
                    if (!firedStarted)
                    {
                        firedStarted = true;
                        if (callbacks && callbacks->onStarted)
                        {
                            callbacks->onStarted(nextFrame.width, nextFrame.height,
                                                 decoder.GetCodecName().c_str(), decoder.GetDecoderName().c_str());
                        }
                    }
                }
                else if (nowMs - lastIdrReqMs >= idrMinGapMs)
                {
                    lastIdrReqMs = nowMs;
                    SendReliableIdrRequest(t);
                }
            }
        }

        if (nowMs - lastStatsMs >= 500)
        {
            double sec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
            lastStatsMs = nowMs;
            uint64_t bytesWin = bytesRecvWindow.exchange(0);

            stats.receivedFrames = receivedFrames.load();
            stats.decodedFrames = decodedTotal;
            stats.renderedFrames = decodedTotal;
            stats.droppedFrames = droppedFrames.load();
            stats.fps = static_cast<double>(renderedWindow) / sec;
            stats.bitrateMbps = (static_cast<double>(bytesWin) * 8.0) / (sec * 1000000.0);
            stats.decodeLatencyMs = avgDecodeMs;
            stats.rttMs = t->GetLastRttMs();
            CopyStringSafe(stats.codecName, sizeof(stats.codecName), decoder.GetCodecName());
            CopyStringSafe(stats.decoderName, sizeof(stats.decoderName), decoder.GetDecoderName());
            renderedWindow = 0;

            if (callbacks && callbacks->onStatsUpdated) callbacks->onStatsUpdated(&stats);
        }
    }

    recvStop.store(true);
    proto::AppPacketHeader bye{};
    for (int i = 0; i < 4; ++i)
    {
        t->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
        if (i < 3) Sleep(3);
    }
    t->Close();
    if (recvThread.joinable()) recvThread.join();

    inputCapture.Shutdown();
    audioPlayer.Shutdown();
    decoder.Shutdown();
    if (config->keepAwake) SDL_EnableScreenSaver();
    SDL_DestroyWindow(window);

    if (callbacks && callbacks->onEnded)
    {
        std::string reason;
        if (remoteEnded.load())
        {
            std::lock_guard<std::mutex> lock(remoteEndReasonMutex);
            reason = remoteEndReason;
        }
        callbacks->onEnded(
            0,
            remoteEnded.load()
                ? (reason.empty() ? "Host ended the session" : reason.c_str())
                : "Session closed by user");
    }
    return 0;
}

OSMIUM_API void Osmium_StopClientSession(void)
{
    g_ClientStopRequested.store(true);
}

OSMIUM_API void Osmium_ToggleClientOverlay(void)
{
    g_ClientOverlayToggleRequested.store(true);
}
