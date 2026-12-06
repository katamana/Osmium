#pragma once

#include "OsmiumCommon.h"
#include "OsmiumProtocol.h"

#include <d3d11_4.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
}

#include <atomic>
#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace osmium
{
    class ClientVideoDecoder
    {
    public:
        ClientVideoDecoder() = default;
        ~ClientVideoDecoder();

        bool InitializeRenderer(HWND hwnd, bool enableVsync, int decoderPreference,
                                const std::string& preferredGpuId = {});

        bool InitializeCompositionRenderer(
            IUnknown* swapChainPanelUnk,
            int widthPx,
            int heightPx,
            float dpiScale,
            bool enableVsync,
            int decoderPreference,
            bool enableHdr,
            const std::string& preferredGpuId = {});

        void Shutdown();

        void OnWindowResized(int width, int height, float dpiScale = 1.0f);
        void RepaintIfResized();
        void SetVsync(bool enableVsync) { m_Vsync.store(enableVsync); }

        void SetHdrRequested(bool hdr)
        {
            if (m_WantHdr.exchange(hdr) != hdr)
            {
                m_ForceHdrRefresh.store(true);
                m_NeedsRepaint.store(true);
            }
        }

        void SetOverlayVisible(bool visible) { m_ShowOverlay.store(visible); }
        void SetDesktopPairViews(const OsmiumDesktopPairView* first, const OsmiumDesktopPairView* second);
        bool IsDesktopPairDisplayed() const { return m_DesktopPairDisplayed.load(std::memory_order_relaxed); }
        void ToggleOverlay() { m_ShowOverlay.store(!m_ShowOverlay.load()); }

        /// Picture placement from RemoteDisplayMode.
        void SetDisplayMode(int mode)
        {
            m_DisplayMode.store(mode >= 0 && mode <= 5 ? mode : 0, std::memory_order_relaxed);
            m_NeedsRepaint.store(true, std::memory_order_relaxed);
        }

        void SetViewRotation(int quarterTurns)
        {
            m_ViewQuarterTurns.store(quarterTurns >= 0 && quarterTurns < 4 ? quarterTurns : 0,
                std::memory_order_relaxed);
            m_NeedsRepaint.store(true, std::memory_order_relaxed);
        }

        /// Pan for the original-resolution mode, in [-1, 1] of the hidden overflow
        /// (0 keeps the picture centred, +/-1 pins it to either edge).
        void SetViewPan(float panX, float panY)
        {
            m_ViewPanX.store(panX < -1.0f ? -1.0f : (panX > 1.0f ? 1.0f : panX), std::memory_order_relaxed);
            m_ViewPanY.store(panY < -1.0f ? -1.0f : (panY > 1.0f ? 1.0f : panY), std::memory_order_relaxed);
            m_NeedsRepaint.store(true, std::memory_order_relaxed);
        }

        bool DecodeAndRenderFrame(
            proto::VideoCodecId codecId,
            bool isKeyFrame,
            int width,
            int height,
            uint8_t colorFlags,
            const uint8_t* data,
            size_t len,
            const OsmiumClientStats& statsSnapshot,
            double& outDecodeMs,
            bool& outVideoFailure,
            bool& outPresented,
            bool newerFrameQueued = false);

        void UpdateOverlayStats(const OsmiumClientStats& statsSnapshot);

        std::string GetDecoderName() const { return m_DecoderName; }
        std::string GetCodecName() const { return m_CodecName; }
        bool IsHardwareDecoding() const { return m_IsHardware; }
        int GetVideoWidth() const { return m_VideoWidth; }
        int GetVideoHeight() const { return m_VideoHeight; }

        struct DiagStats
        {
            uint32_t needsKeyRejects = 0;
            uint32_t sendPktErrors = 0;
            uint32_t recvFrameErrors = 0;
            uint32_t eagainNoOutputs = 0;
            uint32_t flushes = 0;
            uint32_t actualPresents = 0;
            uint32_t presentHwFails = 0;
            uint32_t presentSwFails = 0;
            uint32_t swapPresentFails = 0;
            int32_t lastSendErr = 0;
            int32_t lastRecvErr = 0;
            uint32_t lastPresentHr = 0;
            uint32_t lastResizeHr = 0;
            bool needsKeyframeNow = false;
        };

        DiagStats GetDiagStats() const;

    private:
        struct RenderDeviceCandidate
        {
            bool useDefaultAdapter = false;
            bool isUserPreferred = false;
            bool supportsHardwareDecode = false;
            LUID luid{};
            std::string id;
            std::string name;
        };

        std::vector<RenderDeviceCandidate> BuildRenderDeviceCandidates() const;
        bool CreateD3DDeviceForCandidate(const RenderDeviceCandidate& cand, bool requireVideoSupport);
        void ResetD3DDeviceResources();
        bool InitD3D11Hwnd(HWND hwnd);
        bool InitD3D11Composition(IUnknown* panelUnk);
        bool TryOpenHwDecoderOnDevice(const AVCodec* decoder, ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                      int width, int height);
        bool InitVideoProcessor(int srcW, int srcH, DXGI_FORMAT srcFmt, bool srcHdr, bool outputHdr,
                                bool useIntermediate = false);
        bool EnsureVideoIntermediate(int w, int h, DXGI_FORMAT format);
        bool InitQuadRenderer();
        bool EnsureDecoder(proto::VideoCodecId codecId, int width, int height, uint8_t colorFlags, bool isKeyFrame);
        bool PresentD3D11Frame(AVFrame* frame, bool srcHdr, const OsmiumClientStats& stats);
        bool PresentSoftwareFrame(AVFrame* frame, bool srcHdr, const OsmiumClientStats& stats);
        bool RenderHwSurfaceLocked(ID3D11Texture2D* srcTex, UINT subresource, int frameW, int frameH, bool srcHdr,
                                   bool fullRange, AVChromaLocation chromaLocation, UINT syncInterval,
                                   const OsmiumClientStats* stats);
        bool RenderYuvShaderLocked(ID3D11Texture2D* srcTex, UINT subresource, const D3D11_TEXTURE2D_DESC& srcDesc,
                                   int frameW, int frameH, bool srcHdr, bool fullRange, AVChromaLocation chromaLocation,
                                   UINT syncInterval, const OsmiumClientStats* stats);
        void ClearHwViewCaches();
        bool RenderQuadSrvLocked(ID3D11ShaderResourceView* srv, int fw, int fh, bool srcHdr, UINT syncInterval,
                                 const OsmiumClientStats* stats);
        bool RenderBgraQuadLocked(int fw, int fh, bool srcHdr, UINT syncInterval, const OsmiumClientStats* stats);
        D3D11_VIEWPORT ComputeVideoViewport(int frameW, int frameH, int quarterTurns) const;
        bool DrawVideoViewsLocked(const D3D11_VIEWPORT& viewport);
        void DrawOverlay(const OsmiumClientStats& stats);
        void ResizeSwapChainIfNeeded(bool srcHdr);
        void RefreshClientHdrState(bool force = false);

        static enum AVPixelFormat GetHwFormat(AVCodecContext* ctx, const enum AVPixelFormat* pixFmts);

        HWND m_Hwnd = nullptr;
        HWND m_AnchorHwnd = nullptr;
        bool m_IsComposition = false;
        float m_DpiScale = 1.0f;
        std::atomic<bool> m_Vsync{true};
        std::atomic<bool> m_WantHdr{false};
        std::atomic<bool> m_ForceHdrRefresh{false};
        bool m_SwapChainIsHdr = false;
        bool m_ClientOutputIsHdr = false;
        bool m_HdrOutputRejected = false;
        HMONITOR m_ClientHdrMonitor = nullptr;
        uint64_t m_NextSwapChainResizeMs = 0;
        float m_ClientSdrWhiteScale = 1.0f;
        uint64_t m_LastClientHdrQueryMs = 0;
        bool m_LastSrcHdr = false;
        int m_DecoderPref = 0;
        std::atomic<bool> m_ShowOverlay{false};

        Microsoft::WRL::ComPtr<IUnknown> m_PanelUnk;
        Microsoft::WRL::ComPtr<ID3D11Device> m_Device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_Context;
        Microsoft::WRL::ComPtr<ID3D11Device> m_HwDecodeDevice;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_HwDecodeContext;
        Microsoft::WRL::ComPtr<IDXGIFactory2> m_Factory;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> m_SwapChain;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_BackbufferRtv;
        std::string m_PreferredGpuId;
        LUID m_ActiveRenderGpuLuid{};
        std::string m_ActiveRenderGpuId;
        std::string m_ActiveRenderGpuName;
        std::string m_ActiveDecodeGpuName;
        bool m_DecodeOnSeparateGpu = false;

        Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_VideoDevice;
        Microsoft::WRL::ComPtr<ID3D11VideoContext> m_VideoContext;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_VpEnum;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessor> m_Vp;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> m_BackbufferVpOutView;
        int m_VpSrcW = 0;
        int m_VpSrcH = 0;
        DXGI_FORMAT m_VpSrcFmt = DXGI_FORMAT_UNKNOWN;
        bool m_VpSrcHdr = false;

        Microsoft::WRL::ComPtr<ID3D11VertexShader> m_VS;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> m_PS;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> m_YuvPS;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_QuadCb;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_FullViewCb;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_DesktopViewCb;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_YuvCb;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> m_Sampler;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_BgraTex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_BgraSrv;
        DXGI_FORMAT m_BgraTexFmt = DXGI_FORMAT_UNKNOWN;
        int m_BgraTexW = 0;
        int m_BgraTexH = 0;


        struct YuvSliceSrvs
        {
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ySrv;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uvSrv;
        };

        ID3D11Texture2D* m_CachedYuvTex = nullptr;
        std::map<UINT, YuvSliceSrvs> m_CachedYuvSrvs;
        ID3D11Texture2D* m_CachedVpTex = nullptr;
        std::map<UINT, Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>> m_CachedVpInViews;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_HdrIntermTex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_HdrIntermSrv;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> m_HdrIntermVpOutView;
        int m_HdrIntermW = 0;
        int m_HdrIntermH = 0;
        DXGI_FORMAT m_IntermFormat = DXGI_FORMAT_UNKNOWN;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_LastHwTex;
        int m_LastHwTexW = 0;
        int m_LastHwTexH = 0;
        int m_LastHwW = 0;
        int m_LastHwH = 0;
        DXGI_FORMAT m_LastHwFmt = DXGI_FORMAT_UNKNOWN;
        bool m_LastHwHdr = false;
        bool m_LastHwFullRange = false;
        AVChromaLocation m_LastHwChromaLocation = AVCHROMA_LOC_UNSPECIFIED;
        uint64_t m_LastHwSnapshotMs = 0;
        bool m_HasLastFrame = false;
        bool m_LastWasHw = false;
        bool m_VpOutputHdr = false;
        bool m_VpUsesIntermediate = false;

        Microsoft::WRL::ComPtr<ID2D1Factory> m_D2DFactory;
        Microsoft::WRL::ComPtr<ID2D1RenderTarget> m_D2DRenderTarget;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_BgBrush;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_TextBrush;
        Microsoft::WRL::ComPtr<IDWriteFactory> m_DWriteFactory;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> m_TextFormat;

        AVCodecContext* m_CodecCtx = nullptr;
        AVBufferRef* m_HwDeviceCtx = nullptr;
        AVFrame* m_Frame = nullptr;
        AVFrame* m_SwFrame = nullptr;
        AVPacket* m_Pkt = nullptr;
        SwsContext* m_SwsCtx = nullptr;
        int m_SwsW = 0;
        int m_SwsH = 0;
        AVPixelFormat m_SwsSrcFmt = AV_PIX_FMT_NONE;
        int m_SwsSrcRange = 0;
        int m_SwsSrcHdr = 0;

        proto::VideoCodecId m_CurrentCodec = proto::VideoCodecId::H264;
        uint8_t m_CurrentColorFlags = 0;
        int m_VideoWidth = 0;
        int m_VideoHeight = 0;
        int m_WindowWidth = 1280;
        int m_WindowHeight = 720;
        std::atomic<int> m_DisplayMode{0};
        std::atomic<int> m_ViewQuarterTurns{0};
        std::atomic<float> m_ViewPanX{0.0f};
        std::atomic<float> m_ViewPanY{0.0f};
        std::atomic<bool> m_NeedsRepaint{false};
        std::array<OsmiumDesktopPairView, 2> m_DesktopPairViews{};
        std::atomic<bool> m_DesktopPairDisplayed{false};
        bool m_DesktopPairViewsEnabled = false;
        bool m_RenderDesktopPair = false;
        bool m_NeedsResize = false;
        bool m_NeedsKeyframe = true;
        int m_ConsecutiveNoOutput = 0;
        bool m_IsHardware = false;
        std::string m_DecoderName = "Uninitialized";
        std::string m_CodecName = "H.264";

        std::atomic<uint32_t> m_DiagNeedsKeyRejects{0};
        std::atomic<uint32_t> m_DiagSendPktErrors{0};
        std::atomic<uint32_t> m_DiagRecvFrameErrors{0};
        std::atomic<uint32_t> m_DiagEagainNoOutputs{0};
        std::atomic<uint32_t> m_DiagFlushes{0};
        std::atomic<uint32_t> m_DiagActualPresents{0};
        std::atomic<uint32_t> m_DiagPresentHwFails{0};
        std::atomic<uint32_t> m_DiagPresentSwFails{0};
        std::atomic<uint32_t> m_DiagSwapPresentFails{0};
        std::atomic<int32_t> m_DiagLastSendErr{0};
        std::atomic<int32_t> m_DiagLastRecvErr{0};
        std::atomic<uint32_t> m_DiagLastPresentHr{0};
        std::atomic<uint32_t> m_DiagLastResizeHr{0};
        std::atomic<bool> m_DiagNeedsKeyframe{true};
        uint64_t m_LastErrLogMs = 0;

        std::mutex m_RenderMutex;
    };
}
