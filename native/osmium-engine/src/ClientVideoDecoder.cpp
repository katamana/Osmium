#include "ClientVideoDecoder.h"
#include "HostDisplaySettings.h"
#include "AdvancedTuning.h"
#include "GpuAdapterHelper.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace osmium
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        MIDL_INTERFACE("63aad0b8-7c24-40ff-85a8-640d944cc325")
            ISwapChainPanelNativeWinUI3 : public IUnknown
        {
        public:
            virtual HRESULT STDMETHODCALLTYPE SetSwapChain(IDXGISwapChain* swapChain) = 0;
        };

        const char* kQuadVsSource = R"(
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};
cbuffer CbView : register(b0) {
    float2 sourceOffset;
    float2 sourceScale;
};
VSOut main(uint vid : SV_VertexID) {
    VSOut o;
    float2 pos[4] = {
        float2(-1.0,  1.0),
        float2( 1.0,  1.0),
        float2(-1.0, -1.0),
        float2( 1.0, -1.0)
    };
    float2 uv[4] = {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(1.0, 1.0)
    };
    o.pos = float4(pos[vid], 0.0, 1.0);
    o.uv = sourceOffset + uv[vid] * sourceScale;
    return o;
}
)";

        const char* kQuadPsSource = R"(
cbuffer CbQuad : register(b0) {
    uint quadMode;
    float sdrRefNits;
    float2 tiles;
    uint quarterTurns;
    uint3 padding;
};
Texture2D tex0 : register(t0);
SamplerState samp0 : register(s0);

float3 SrgbToLinear(float3 s) {
    s = saturate(s);
    float3 lo = s / 12.92;
    float3 hi = pow((s + 0.055) / 1.055, 2.4);
    return lerp(lo, hi, step(0.04045, s));
}

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 PqToNits(float3 pq) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 clamped = saturate(pq);
    float3 p = pow(max(clamped, 1e-12), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    float3 nits = 10000.0 * pow(max(num / den, 1e-12), 1.0 / m1);
    return lerp(0.0, nits, step(1e-6, clamped));
}

float3 RollOffHighlights(float3 lin) {
    lin = max(lin, 0.0);
    const float knee = 0.85;
    float peak = max(lin.r, max(lin.g, lin.b));
    if (peak <= knee) {
        return lin;
    }
    float over = peak - knee;
    float newPeak = knee + (1.0 - knee) * (over / (over + 0.45));
    return saturate(lin * (newPeak / max(peak, 1e-6)));
}

float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
    uv = tiles.x > 0 ? frac(uv * tiles) : uv;
    if (quarterTurns == 1) uv = float2(uv.y, 1 - uv.x);
    if (quarterTurns == 2) uv = 1 - uv;
    if (quarterTurns == 3) uv = float2(1 - uv.y, uv.x);
    float3 raw = tex0.Sample(samp0, uv).rgb;
    if (quadMode == 1 || quadMode == 2) {
        float3 bt2020 = PqToNits(raw);
        float3 lin709;
        lin709.r = dot(bt2020, float3( 1.660491, -0.587641, -0.072850));
        lin709.g = dot(bt2020, float3(-0.124550,  1.132900, -0.008349));
        lin709.b = dot(bt2020, float3(-0.018151, -0.100579,  1.118730));
        if (quadMode == 1) return float4(lin709 / 80.0, 1.0);
        return float4(LinearToSrgb(RollOffHighlights(lin709 / 203.0)), 1.0);
    }
    if (quadMode == 3) {
        return float4(SrgbToLinear(raw) * (max(sdrRefNits, 80.0) / 80.0), 1.0);
    }
    return float4(raw, 1.0);
}
)";

        const char* kYuvPsSource = R"(
cbuffer CbYuv : register(b0) {
    uint quadMode;
    uint colorSpace;
    float sdrRefNits;
    float yOffset;
    float yScale;
    float uvOffset;
    float uvScale;
    uint quarterTurns;
    float2 uvMinY;
    float2 uvMaxY;
    float2 uvMinC;
    float2 uvMaxC;
    float2 uvScaleFrac;
    float2 tiles;
    float chromaOffsetX;
    float3 padding;
};
Texture2DArray texY : register(t0);
Texture2DArray texUV : register(t1);
SamplerState samp0 : register(s0);

float3 SrgbToLinear(float3 s) {
    s = saturate(s);
    float3 lo = s / 12.92;
    float3 hi = pow((s + 0.055) / 1.055, 2.4);
    return lerp(lo, hi, step(0.04045, s));
}

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 PqToNits(float3 pq) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 clamped = saturate(pq);
    float3 p = pow(max(clamped, 1e-12), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    float3 nits = 10000.0 * pow(max(num / den, 1e-12), 1.0 / m1);
    return lerp(0.0, nits, step(1e-6, clamped));
}

float3 RollOffHighlights(float3 lin) {
    lin = max(lin, 0.0);
    const float knee = 0.85;
    float peak = max(lin.r, max(lin.g, lin.b));
    if (peak <= knee) {
        return lin;
    }
    float over = peak - knee;
    float newPeak = knee + (1.0 - knee) * (over / (over + 0.45));
    return saturate(lin * (newPeak / max(peak, 1e-6)));
}

float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
    uv = tiles.x > 0 ? frac(uv * tiles) : uv;
    if (quarterTurns == 1) uv = float2(uv.y, 1 - uv.x);
    if (quarterTurns == 2) uv = 1 - uv;
    if (quarterTurns == 3) uv = float2(1 - uv.y, uv.x);
    float2 uvScaled = uv * uvScaleFrac;
    float yRaw = texY.Sample(samp0, float3(clamp(uvScaled, uvMinY, uvMaxY), 0.0)).r;
    float2 uvChroma = float2(uvScaled.x + chromaOffsetX, uvScaled.y);
    float2 cbcrRaw = texUV.Sample(samp0, float3(clamp(uvChroma, uvMinC, uvMaxC), 0.0)).rg;

    float y = (yRaw - yOffset) * yScale;
    float cb = (cbcrRaw.x - uvOffset) * uvScale;
    float cr = (cbcrRaw.y - uvOffset) * uvScale;

    float3 raw;
    if (colorSpace == 1) {
        raw.r = y + 1.474600 * cr;
        raw.g = y - 0.164553 * cb - 0.571353 * cr;
        raw.b = y + 1.881400 * cb;
    } else {
        raw.r = y + 1.574800 * cr;
        raw.g = y - 0.187324 * cb - 0.468124 * cr;
        raw.b = y + 1.855600 * cb;
    }
    raw = saturate(raw);

    if (quadMode == 1 || quadMode == 2) {
        float3 bt2020 = PqToNits(raw);
        float3 lin709;
        lin709.r = dot(bt2020, float3( 1.660491, -0.587641, -0.072850));
        lin709.g = dot(bt2020, float3(-0.124550,  1.132900, -0.008349));
        lin709.b = dot(bt2020, float3(-0.018151, -0.100579,  1.118730));
        if (quadMode == 1) return float4(lin709 / 80.0, 1.0);
        return float4(LinearToSrgb(RollOffHighlights(lin709 / 203.0)), 1.0);
    }
    if (quadMode == 3) {
        return float4(SrgbToLinear(raw) * (max(sdrRefNits, 80.0) / 80.0), 1.0);
    }
    return float4(raw, 1.0);
}
)";

        struct CbQuadData
        {
            uint32_t quadMode;
            float sdrRefNits;
            float tiles[2];
            uint32_t quarterTurns;
            uint32_t padding[3];
        };

        struct CbYuvData
        {
            uint32_t quadMode;
            uint32_t colorSpace;
            float sdrRefNits;
            float yOffset;
            float yScale;
            float uvOffset;
            float uvScale;
            uint32_t quarterTurns;
            float uvMinY[2];
            float uvMaxY[2];
            float uvMinC[2];
            float uvMaxC[2];
            float uvScaleFrac[2];
            float tiles[2];
            float chromaOffsetX;
            float padding[3];
        };
        static_assert((sizeof(CbYuvData) % 16) == 0, "CbYuvData must be 16-byte aligned");

        const std::vector<uint8_t>& GetYuvPsBytecode()
        {
            static std::vector<uint8_t> bytecode;
            static std::once_flag once;
            std::call_once(once, []()
            {
                ComPtr<ID3DBlob> blob, err;
                if (SUCCEEDED(D3DCompile(kYuvPsSource, strlen(kYuvPsSource), nullptr, nullptr, nullptr,
                    "main", "ps_5_0", 0, 0, &blob, &err)) && blob)
                {
                    const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
                    bytecode.assign(p, p + blob->GetBufferSize());
                }
            });
            return bytecode;
        }

        const std::vector<uint8_t>& GetQuadVsBytecode()
        {
            static std::vector<uint8_t> bytecode;
            static std::once_flag once;
            std::call_once(once, []()
            {
                ComPtr<ID3DBlob> blob, err;
                if (SUCCEEDED(D3DCompile(kQuadVsSource, strlen(kQuadVsSource), nullptr, nullptr, nullptr,
                    "main", "vs_5_0", 0, 0, &blob, &err)) && blob)
                {
                    const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
                    bytecode.assign(p, p + blob->GetBufferSize());
                }
            });
            return bytecode;
        }

        const std::vector<uint8_t>& GetQuadPsBytecode()
        {
            static std::vector<uint8_t> bytecode;
            static std::once_flag once;
            std::call_once(once, []()
            {
                ComPtr<ID3DBlob> blob, err;
                if (SUCCEEDED(D3DCompile(kQuadPsSource, strlen(kQuadPsSource), nullptr, nullptr, nullptr,
                    "main", "ps_5_0", 0, 0, &blob, &err)) && blob)
                {
                    const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
                    bytecode.assign(p, p + blob->GetBufferSize());
                }
            });
            return bytecode;
        }

        DXGI_HDR_METADATA_HDR10 BuildStandardHdr10Metadata()
        {
            DXGI_HDR_METADATA_HDR10 meta{};
            meta.RedPrimary[0] = 35400;
            meta.RedPrimary[1] = 14600;
            meta.GreenPrimary[0] = 8500;
            meta.GreenPrimary[1] = 39850;
            meta.BluePrimary[0] = 6550;
            meta.BluePrimary[1] = 2300;
            meta.WhitePoint[0] = 15635;
            meta.WhitePoint[1] = 16450;
            meta.MaxMasteringLuminance = 1000;
            meta.MinMasteringLuminance = 50;
            meta.MaxContentLightLevel = 1000;
            meta.MaxFrameAverageLightLevel = 400;
            return meta;
        }

        HWND FindUiThreadAnchorWindow()
        {
            DWORD tid = GetCurrentThreadId();
            HWND active = GetActiveWindow();
            if (active && IsWindowVisible(active)) return active;
            HWND fg = GetForegroundWindow();
            if (fg && GetWindowThreadProcessId(fg, nullptr) == tid && IsWindowVisible(fg)) return fg;
            HWND best = nullptr;
            EnumThreadWindows(tid, [](HWND hwnd, LPARAM lp) -> BOOL
            {
                if (IsWindowVisible(hwnd))
                {
                    RECT rc{};
                    if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) > 200 && (rc.bottom - rc.top) > 150)
                    {
                        *reinterpret_cast<HWND*>(lp) = hwnd;
                        return FALSE;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&best));
            return best;
        }
    }

    ClientVideoDecoder::~ClientVideoDecoder()
    {
        Shutdown();
    }

    void ClientVideoDecoder::Shutdown()
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);

        if (m_SwsCtx)
        {
            sws_freeContext(m_SwsCtx);
            m_SwsCtx = nullptr;
        }
        if (m_Pkt) av_packet_free(&m_Pkt);
        if (m_SwFrame) av_frame_free(&m_SwFrame);
        if (m_Frame) av_frame_free(&m_Frame);
        ClearHwViewCaches();
        if (m_CodecCtx) avcodec_free_context(&m_CodecCtx);
        if (m_HwDeviceCtx) av_buffer_unref(&m_HwDeviceCtx);
        m_HwDecodeContext.Reset();
        m_HwDecodeDevice.Reset();
        m_DecodeOnSeparateGpu = false;
        m_ActiveDecodeGpuName.clear();
        m_ActiveRenderGpuId.clear();
        m_ActiveRenderGpuName.clear();
        m_ActiveRenderGpuLuid = {};

        m_BgBrush.Reset();
        m_TextBrush.Reset();
        m_D2DRenderTarget.Reset();
        m_TextFormat.Reset();
        m_DWriteFactory.Reset();
        m_D2DFactory.Reset();

        m_BgraSrv.Reset();
        m_BgraTex.Reset();
        m_BgraTexFmt = DXGI_FORMAT_UNKNOWN;
        m_BgraTexW = 0;
        m_BgraTexH = 0;
        m_HdrIntermVpOutView.Reset();
        m_HdrIntermSrv.Reset();
        m_HdrIntermTex.Reset();
        m_HdrIntermW = 0;
        m_HdrIntermH = 0;
        ClearHwViewCaches();
        m_LastHwTex.Reset();
        m_LastHwTexW = 0;
        m_LastHwTexH = 0;
        m_LastHwW = 0;
        m_LastHwH = 0;
        m_LastHwFmt = DXGI_FORMAT_UNKNOWN;
        m_LastHwHdr = false;
        m_LastHwFullRange = false;
        m_LastHwChromaLocation = AVCHROMA_LOC_UNSPECIFIED;
        m_LastHwSnapshotMs = 0;
        m_LastSrcHdr = false;
        m_HasLastFrame = false;
        m_LastWasHw = false;
        m_NeedsKeyframe = true;
        m_ConsecutiveNoOutput = 0;
        m_Sampler.Reset();
        m_YuvCb.Reset();
        m_QuadCb.Reset();
        m_FullViewCb.Reset();
        m_DesktopViewCb.Reset();
        m_YuvPS.Reset();
        m_PS.Reset();
        m_VS.Reset();
        m_SwapChainIsHdr = false;
        m_ClientOutputIsHdr = false;
        m_HdrOutputRejected = false;
        m_ClientHdrMonitor = nullptr;
        m_NextSwapChainResizeMs = 0;
        m_ClientSdrWhiteScale = 1.0f;
        m_LastClientHdrQueryMs = 0;
        m_AnchorHwnd = nullptr;

        m_BackbufferVpOutView.Reset();
        m_Vp.Reset();
        m_VpEnum.Reset();
        m_VideoContext.Reset();
        m_VideoDevice.Reset();

        m_BackbufferRtv.Reset();
        if (m_IsComposition && m_PanelUnk)
        {
            ComPtr<ISwapChainPanelNativeWinUI3> panelNative;
            if (SUCCEEDED(m_PanelUnk.As(&panelNative)) && panelNative)
            {
                panelNative->SetSwapChain(nullptr);
            }
        }
        m_PanelUnk.Reset();
        m_SwapChain.Reset();
        m_Factory.Reset();
        m_Context.Reset();
        m_Device.Reset();
    }

    std::vector<ClientVideoDecoder::RenderDeviceCandidate> ClientVideoDecoder::BuildRenderDeviceCandidates() const
    {
        std::vector<RenderDeviceCandidate> candidates;
        const auto compliantGpus = EnumerateCompliantGpus();
        const bool preferHwDecode = (m_DecoderPref != 2);
        const std::string trimmedPref = TrimAscii(m_PreferredGpuId);
        const bool hasCustomPref = !IsAutoGpuId(trimmedPref);

        auto appendGpu = [&](const GpuAdapterRecord& g, bool isUserPreferred)
        {
            const bool dup = std::any_of(candidates.begin(), candidates.end(), [&](const RenderDeviceCandidate& x)
            {
                return !x.useDefaultAdapter && LuidsEqual(x.luid, g.luid);
            });
            if (dup) return;
            RenderDeviceCandidate c{};
            c.useDefaultAdapter = false;
            c.isUserPreferred = isUserPreferred;
            c.supportsHardwareDecode = g.supportsHardwareDecode;
            c.luid = g.luid;
            c.id = g.id;
            c.name = g.name;
            candidates.push_back(std::move(c));
        };

        if (hasCustomPref)
        {
            if (!IsValidGpuIdFormat(trimmedPref))
            {
                OSM_LOG_WARN(
                    "ClientVideoDecoder: preferred GPU ID '%s' does not match valid specification; automatically falling back to available GPU",
                    trimmedPref.c_str());
            }
            else if (const GpuAdapterRecord* matched = FindGpuById(compliantGpus, trimmedPref))
            {
                if (preferHwDecode && !matched->supportsHardwareDecode)
                {
                    OSM_LOG_WARN(
                        "ClientVideoDecoder: preferred GPU '%s' (%s) does not support D3D11 hardware video decoding; trying compliant hardware decode GPUs first",
                        matched->name.c_str(), matched->id.c_str());
                    for (const auto& g : compliantGpus)
                    {
                        if (g.supportsHardwareDecode) appendGpu(g, false);
                    }
                    appendGpu(*matched, true);
                }
                else
                {
                    appendGpu(*matched, true);
                }
            }
            else
            {
                OSM_LOG_WARN(
                    "ClientVideoDecoder: preferred GPU '%s' is unavailable or non-compliant; automatically falling back to available GPU",
                    trimmedPref.c_str());
            }

            if (preferHwDecode)
            {
                for (const auto& g : compliantGpus)
                {
                    if (g.supportsHardwareDecode) appendGpu(g, false);
                }
            }
            for (const auto& g : compliantGpus)
            {
                appendGpu(g, false);
            }

            RenderDeviceCandidate fallbackDefault{};
            fallbackDefault.useDefaultAdapter = true;
            fallbackDefault.name = "System Default";
            candidates.push_back(std::move(fallbackDefault));
            return candidates;
        }

        // Auto mode: prioritize system default hardware GPU first, then other compliant GPUs if needed.
        RenderDeviceCandidate sysDefault{};
        sysDefault.useDefaultAdapter = true;
        sysDefault.name = "System Default";
        candidates.push_back(std::move(sysDefault));

        if (preferHwDecode)
        {
            for (const auto& g : compliantGpus)
            {
                if (g.supportsHardwareDecode) appendGpu(g, false);
            }
        }
        for (const auto& g : compliantGpus)
        {
            appendGpu(g, false);
        }
        return candidates;
    }

    void ClientVideoDecoder::ClearHwViewCaches()
    {
        m_CachedYuvTex = nullptr;
        m_CachedYuvSrvs.clear();
        m_CachedVpTex = nullptr;
        m_CachedVpInViews.clear();
    }

    void ClientVideoDecoder::ResetD3DDeviceResources()
    {
        ClearHwViewCaches();
        m_LastHwTex.Reset();
        m_LastHwTexW = 0;
        m_LastHwTexH = 0;
        m_YuvCb.Reset();
        m_YuvPS.Reset();
        m_BgBrush.Reset();
        m_TextBrush.Reset();
        m_D2DRenderTarget.Reset();
        m_TextFormat.Reset();
        m_DWriteFactory.Reset();
        m_D2DFactory.Reset();
        m_BackbufferVpOutView.Reset();
        m_Vp.Reset();
        m_VpEnum.Reset();
        m_VideoContext.Reset();
        m_VideoDevice.Reset();
        m_BackbufferRtv.Reset();
        if (m_IsComposition && m_PanelUnk)
        {
            ComPtr<ISwapChainPanelNativeWinUI3> panelNative;
            if (SUCCEEDED(m_PanelUnk.As(&panelNative)) && panelNative)
            {
                panelNative->SetSwapChain(nullptr);
            }
        }
        m_SwapChain.Reset();
        m_Factory.Reset();
        m_Context.Reset();
        m_Device.Reset();
        m_SwapChainIsHdr = false;
        m_ActiveRenderGpuLuid = {};
        m_ActiveRenderGpuId.clear();
        m_ActiveRenderGpuName.clear();
    }

    bool ClientVideoDecoder::CreateD3DDeviceForCandidate(const RenderDeviceCandidate& cand, bool requireVideoSupport)
    {
        ResetD3DDeviceResources();

        std::string resolvedName;
        LUID resolvedLuid{};
        bool ok = false;
        if (cand.useDefaultAdapter)
        {
            ok = CreateD3D11DeviceForDefaultHardware(
                requireVideoSupport, m_Device, m_Context, &resolvedLuid, &resolvedName);
        }
        else
        {
            ok = CreateD3D11DeviceForLuid(
                cand.luid, requireVideoSupport, m_Device, m_Context, &resolvedName);
            resolvedLuid = cand.luid;
        }
        if (!ok || !m_Device || !m_Context)
        {
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(m_Device.As(&dxgiDevice)) ||
            FAILED(dxgiDevice->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&m_Factory))))
        {
            ResetD3DDeviceResources();
            return false;
        }

        ComPtr<IDXGIDevice1> dxgiDevice1;
        if (SUCCEEDED(m_Device.As(&dxgiDevice1)) && dxgiDevice1)
        {
            dxgiDevice1->SetMaximumFrameLatency(1);
        }

        m_Device.As(&m_VideoDevice);
        m_Context.As(&m_VideoContext);
        m_ActiveRenderGpuLuid = resolvedLuid;
        m_ActiveRenderGpuId = cand.id;
        m_ActiveRenderGpuName = !resolvedName.empty() ? resolvedName : cand.name;

        // Embedded WinUI3 sessions render OSD in XAML; skip creating D2D/DWrite factories
        // and loading system fonts when running in Composition mode (~25-50ms faster startup).
        if (!m_IsComposition)
        {
            D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_D2DFactory.GetAddressOf());
            DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                reinterpret_cast<IUnknown**>(m_DWriteFactory.GetAddressOf()));
            if (m_DWriteFactory)
            {
                m_DWriteFactory->CreateTextFormat(
                    L"Consolas", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    13.0f, L"en-us", &m_TextFormat);
            }
        }
        return true;
    }

    bool ClientVideoDecoder::InitializeRenderer(HWND hwnd, bool enableVsync, int decoderPreference,
                                                const std::string& preferredGpuId)
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);
        m_Hwnd = hwnd;
        m_IsComposition = false;
        m_Vsync.store(enableVsync);
        m_DecoderPref = decoderPreference;
        m_PreferredGpuId = TrimAscii(preferredGpuId);

        RECT rc{};
        if (GetClientRect(hwnd, &rc))
        {
            m_WindowWidth = std::max(1L, rc.right - rc.left);
            m_WindowHeight = std::max(1L, rc.bottom - rc.top);
        }

        if (!InitD3D11Hwnd(hwnd))
        {
            return false;
        }
        InitQuadRenderer();

        m_Frame = av_frame_alloc();
        m_SwFrame = av_frame_alloc();
        m_Pkt = av_packet_alloc();

        if (m_BackbufferRtv && m_SwapChain)
        {
            const float black[4] = {0.04f, 0.04f, 0.06f, 1.0f};
            m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), black);
            m_SwapChain->Present(0, 0);
        }

        return true;
    }

    bool ClientVideoDecoder::InitializeCompositionRenderer(
        IUnknown* swapChainPanelUnk,
        int widthPx,
        int heightPx,
        float dpiScale,
        bool enableVsync,
        int decoderPreference,
        bool enableHdr,
        const std::string& preferredGpuId)
    {
        if (!swapChainPanelUnk) return false;
        std::lock_guard<std::mutex> lock(m_RenderMutex);

        m_Hwnd = nullptr;
        m_AnchorHwnd = FindUiThreadAnchorWindow();
        m_IsComposition = true;
        m_DpiScale = std::max(0.5f, dpiScale);
        m_WindowWidth = std::max(64, widthPx);
        m_WindowHeight = std::max(64, heightPx);
        m_Vsync.store(enableVsync);
        m_DecoderPref = decoderPreference;
        m_PreferredGpuId = TrimAscii(preferredGpuId);
        m_WantHdr.store(enableHdr);
        m_LastSrcHdr = false;
        RefreshClientHdrState(true);

        if (!InitD3D11Composition(swapChainPanelUnk))
        {
            return false;
        }
        InitQuadRenderer();

        m_Frame = av_frame_alloc();
        m_SwFrame = av_frame_alloc();
        m_Pkt = av_packet_alloc();

        if (m_BackbufferRtv && m_SwapChain)
        {
            const float black[4] = {0.043f, 0.051f, 0.071f, 1.0f};
            m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), black);
            m_SwapChain->Present(0, 0);
        }

        return true;
    }

    bool ClientVideoDecoder::InitD3D11Hwnd(HWND hwnd)
    {
        const auto candidates = BuildRenderDeviceCandidates();
        const bool hasCustomPref = !IsAutoGpuId(m_PreferredGpuId);
        const bool preferHw = (m_DecoderPref != 2);

        for (int pass = 0; pass < 2; ++pass)
        {
            const bool requireVideo = (pass == 0) && preferHw;
            if (pass == 1 && !preferHw) break;

            for (const auto& cand : candidates)
            {
                if (!CreateD3DDeviceForCandidate(cand, requireVideo))
                {
                    continue;
                }

                DXGI_SWAP_CHAIN_DESC1 scDesc{};
                scDesc.Width = static_cast<UINT>(m_WindowWidth);
                scDesc.Height = static_cast<UINT>(m_WindowHeight);
                scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scDesc.SampleDesc.Count = 1;
                scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scDesc.BufferCount = static_cast<UINT>(
                    std::clamp(GetAdvancedTuning().swapChainBufferCount.load(std::memory_order_relaxed), 2, 3));
                scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

                HRESULT hr = m_Factory->CreateSwapChainForHwnd(m_Device.Get(), hwnd, &scDesc, nullptr, nullptr,
                                                               &m_SwapChain);
                if (FAILED(hr))
                {
                    OSM_LOG_WARN("CreateSwapChainForHwnd failed on GPU '%s': 0x%08X; trying fallback",
                                 m_ActiveRenderGpuName.c_str(), hr);
                    ResetD3DDeviceResources();
                    continue;
                }

                m_Factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

                ComPtr<ID3D11Texture2D> backbuffer;
                if (FAILED(m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) ||
                    FAILED(m_Device->CreateRenderTargetView(backbuffer.Get(), nullptr, &m_BackbufferRtv)))
                {
                    ResetD3DDeviceResources();
                    continue;
                }

                if (hasCustomPref && !cand.isUserPreferred)
                {
                    OSM_LOG_WARN("ClientVideoDecoder fell back to GPU '%s' (preferred '%s' unavailable/unsupported)",
                                 m_ActiveRenderGpuName.c_str(), m_PreferredGpuId.c_str());
                }
                else
                {
                    OSM_LOG_INFO("ClientVideoDecoder HWND renderer initialized on GPU: %s",
                                 m_ActiveRenderGpuName.c_str());
                }
                return true;
            }
        }

        OSM_LOG_ERROR("ClientVideoDecoder failed to initialize HWND D3D11 renderer on any GPU");
        return false;
    }

    bool ClientVideoDecoder::InitD3D11Composition(IUnknown* panelUnk)
    {
        m_PanelUnk = panelUnk;
        ComPtr<ISwapChainPanelNativeWinUI3> panelNative;
        HRESULT hrQi = m_PanelUnk.As(&panelNative);
        if (FAILED(hrQi) || !panelNative)
        {
            OSM_LOG_ERROR("SwapChainPanel does not implement ISwapChainPanelNative (WinUI3): 0x%08X", hrQi);
            return false;
        }

        const auto candidates = BuildRenderDeviceCandidates();
        const bool hasCustomPref = !IsAutoGpuId(m_PreferredGpuId);
        const bool preferHw = (m_DecoderPref != 2);

        for (int pass = 0; pass < 2; ++pass)
        {
            const bool requireVideo = (pass == 0) && preferHw;
            if (pass == 1 && !preferHw) break;

            for (const auto& cand : candidates)
            {
                if (!CreateD3DDeviceForCandidate(cand, requireVideo))
                {
                    continue;
                }

                DXGI_SWAP_CHAIN_DESC1 scDesc{};
                scDesc.Width = static_cast<UINT>(m_WindowWidth);
                scDesc.Height = static_cast<UINT>(m_WindowHeight);
                scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scDesc.SampleDesc.Count = 1;
                scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scDesc.BufferCount = static_cast<UINT>(
                    std::clamp(GetAdvancedTuning().swapChainBufferCount.load(std::memory_order_relaxed), 2, 3));
                scDesc.Scaling = DXGI_SCALING_STRETCH;
                scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

                HRESULT hr = m_Factory->CreateSwapChainForComposition(m_Device.Get(), &scDesc, nullptr, &m_SwapChain);
                if (FAILED(hr) || !m_SwapChain)
                {
                    OSM_LOG_WARN("CreateSwapChainForComposition failed on GPU '%s': 0x%08X; trying fallback",
                                 m_ActiveRenderGpuName.c_str(), hr);
                    ResetD3DDeviceResources();
                    continue;
                }

                m_SwapChainIsHdr = false;

                ComPtr<IDXGISwapChain2> sc2;
                if (SUCCEEDED(m_SwapChain.As(&sc2)))
                {
                    DXGI_MATRIX_3X2_F scale{};
                    scale._11 = 1.0f / m_DpiScale;
                    scale._22 = 1.0f / m_DpiScale;
                    sc2->SetMatrixTransform(&scale);
                }

                hr = panelNative->SetSwapChain(m_SwapChain.Get());
                if (FAILED(hr))
                {
                    OSM_LOG_WARN("ISwapChainPanelNative::SetSwapChain failed on GPU '%s': 0x%08X; trying fallback",
                                 m_ActiveRenderGpuName.c_str(), hr);
                    ResetD3DDeviceResources();
                    continue;
                }

                ComPtr<ID3D11Texture2D> backbuffer;
                if (FAILED(m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) ||
                    FAILED(m_Device->CreateRenderTargetView(backbuffer.Get(), nullptr, &m_BackbufferRtv)))
                {
                    ResetD3DDeviceResources();
                    continue;
                }

                if (hasCustomPref && !cand.isUserPreferred)
                {
                    OSM_LOG_WARN(
                        "ClientVideoDecoder fell back to GPU '%s' (preferred '%s' unavailable/unsupported)",
                        m_ActiveRenderGpuName.c_str(), m_PreferredGpuId.c_str());
                }
                else
                {
                    OSM_LOG_INFO("ClientVideoDecoder Composition renderer initialized on GPU: %s",
                                 m_ActiveRenderGpuName.c_str());
                }
                return true;
            }
        }

        OSM_LOG_ERROR("ClientVideoDecoder failed to initialize Composition D3D11 renderer on any GPU");
        return false;
    }

    bool ClientVideoDecoder::InitQuadRenderer()
    {
        if (!m_Device) return false;
        const auto& vsBytes = GetQuadVsBytecode();
        const auto& psBytes = GetQuadPsBytecode();
        if (vsBytes.empty() || psBytes.empty())
        {
            return false;
        }
        if (FAILED(m_Device->CreateVertexShader(vsBytes.data(), vsBytes.size(), nullptr, &m_VS)) ||
            FAILED(m_Device->CreatePixelShader(psBytes.data(), psBytes.size(), nullptr, &m_PS)))
        {
            return false;
        }

        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        m_Device->CreateSamplerState(&sampDesc, &m_Sampler);

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(CbQuadData);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        m_Device->CreateBuffer(&cbd, nullptr, &m_QuadCb);

        D3D11_BUFFER_DESC viewDesc = cbd;
        viewDesc.ByteWidth = sizeof(float) * 4;
        if (FAILED(m_Device->CreateBuffer(&viewDesc, nullptr, &m_DesktopViewCb))) return false;
        viewDesc.Usage = D3D11_USAGE_IMMUTABLE;
        viewDesc.CPUAccessFlags = 0;
        const float fullView[]{0.0f, 0.0f, 1.0f, 1.0f};
        D3D11_SUBRESOURCE_DATA fullViewData{};
        fullViewData.pSysMem = fullView;
        if (FAILED(m_Device->CreateBuffer(&viewDesc, &fullViewData, &m_FullViewCb))) return false;

        const auto& yuvPsBytes = GetYuvPsBytecode();
        if (!yuvPsBytes.empty())
        {
            m_Device->CreatePixelShader(yuvPsBytes.data(), yuvPsBytes.size(), nullptr, &m_YuvPS);
            D3D11_BUFFER_DESC ycbd{};
            ycbd.ByteWidth = sizeof(CbYuvData);
            ycbd.Usage = D3D11_USAGE_DYNAMIC;
            ycbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            ycbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            m_Device->CreateBuffer(&ycbd, nullptr, &m_YuvCb);
        }
        return true;
    }

    void ClientVideoDecoder::RefreshClientHdrState(bool force)
    {
        if (m_ForceHdrRefresh.exchange(false))
        {
            force = true;
            m_HdrOutputRejected = false;
            m_NextSwapChainResizeMs = 0;
        }
        if (!force && !m_WantHdr.load(std::memory_order_relaxed) && !m_SwapChainIsHdr)
        {
            return;
        }
        uint64_t nowMs = NowMillis();
        if (!force && m_LastClientHdrQueryMs != 0 && (nowMs - m_LastClientHdrQueryMs) < 4000)
        {
            return;
        }
        m_LastClientHdrQueryMs = nowMs;

        HWND refHwnd = (m_Hwnd && IsWindow(m_Hwnd))
                           ? m_Hwnd
                           : ((m_AnchorHwnd && IsWindow(m_AnchorHwnd)) ? m_AnchorHwnd : nullptr);
        HMONITOR mon = refHwnd
                           ? MonitorFromWindow(refHwnd, MONITOR_DEFAULTTONEAREST)
                           : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (mon != m_ClientHdrMonitor)
        {
            m_ClientHdrMonitor = mon;
            m_HdrOutputRejected = false;
            m_NextSwapChainResizeMs = 0;
        }

        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!mon || !GetMonitorInfoW(mon, &mi))
        {
            m_ClientOutputIsHdr = false;
            m_ClientSdrWhiteScale = 1.0f;
            return;
        }

        bool hdrEnabled = false;
        float sdrScale = 1.0f;
        bool resolvedByDc = false;

        UINT32 numPaths = 0, numModes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) == ERROR_SUCCESS && numPaths > 0)
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) ==
                ERROR_SUCCESS)
            {
                for (UINT32 i = 0; i < numPaths; ++i)
                {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                    srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    srcName.header.size = sizeof(srcName);
                    srcName.header.adapterId = paths[i].sourceInfo.adapterId;
                    srcName.header.id = paths[i].sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;

                    if (_wcsicmp(srcName.viewGdiDeviceName, mi.szDevice) == 0)
                    {
                        const auto hdr = displaysettings::ReadHdr(paths[i].targetInfo);
                        if (hdr.known)
                        {
                            hdrEnabled = hdr.active;
                            resolvedByDc = true;
                        }

                        DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
                        whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                        whiteLevel.header.size = sizeof(whiteLevel);
                        whiteLevel.header.adapterId = paths[i].targetInfo.adapterId;
                        whiteLevel.header.id = paths[i].targetInfo.id;
                        if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel
                            >= 1000)
                        {
                            sdrScale = std::clamp(static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f, 1.0f, 12.5f);
                        }
                        else if (hdrEnabled)
                        {
                            sdrScale = 2.5f;
                        }
                        break;
                    }
                }
            }
        }

        if (!resolvedByDc && m_Factory)
        {
            for (UINT a = 0; !resolvedByDc; ++a)
            {
                ComPtr<IDXGIAdapter> adapter;
                if (m_Factory->EnumAdapters(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
                for (UINT o = 0;; ++o)
                {
                    ComPtr<IDXGIOutput> output;
                    if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
                    ComPtr<IDXGIOutput6> output6;
                    if (SUCCEEDED(output.As(&output6)) && output6)
                    {
                        DXGI_OUTPUT_DESC1 d1{};
                        if (SUCCEEDED(output6->GetDesc1(&d1)) && _wcsicmp(d1.DeviceName, mi.szDevice) == 0)
                        {
                            hdrEnabled = (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                            sdrScale = hdrEnabled ? std::max(1.0f, d1.MaxLuminance / 80.0f * 0.25f) : 1.0f;
                            resolvedByDc = true;
                            break;
                        }
                    }
                }
            }
        }

        if (m_ClientOutputIsHdr != hdrEnabled)
        {
            m_HdrOutputRejected = false;
            m_NextSwapChainResizeMs = 0;
        }
        m_ClientOutputIsHdr = hdrEnabled;
        m_ClientSdrWhiteScale = sdrScale;
    }

    bool ClientVideoDecoder::InitVideoProcessor(int srcW, int srcH, DXGI_FORMAT srcFmt, bool srcHdr,
                                                 bool outputHdr, bool useIntermediate)
    {
        if (!m_VideoDevice || !m_VideoContext) return false;
        if (m_Vp && m_VpSrcW == srcW && m_VpSrcH == srcH && m_VpSrcFmt == srcFmt &&
            m_VpSrcHdr == srcHdr && m_VpOutputHdr == outputHdr && m_VpUsesIntermediate == useIntermediate)
        {
            return true;
        }

        m_BackbufferVpOutView.Reset();
        m_HdrIntermVpOutView.Reset();
        m_CachedVpTex = nullptr;
        m_CachedVpInViews.clear();
        m_Vp.Reset();
        m_VpEnum.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = static_cast<UINT>(srcW);
        content.InputHeight = static_cast<UINT>(srcH);
        content.OutputWidth = static_cast<UINT>(std::max(1, useIntermediate ? srcW : m_WindowWidth));
        content.OutputHeight = static_cast<UINT>(std::max(1, useIntermediate ? srcH : m_WindowHeight));
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        if (FAILED(m_VideoDevice->CreateVideoProcessorEnumerator(&content, &m_VpEnum)) ||
            FAILED(m_VideoDevice->CreateVideoProcessor(m_VpEnum.Get(), 0, &m_Vp)))
        {
            return false;
        }

        m_VideoContext->VideoProcessorSetStreamAutoProcessingMode(m_Vp.Get(), 0, FALSE);

        ComPtr<ID3D11VideoContext1> vc1;
        m_VideoContext.As(&vc1);
        if (srcHdr)
        {
            ComPtr<ID3D11VideoProcessorEnumerator1> formats;
            BOOL supported = FALSE;
            if (!vc1 || FAILED(m_VpEnum.As(&formats)) ||
                FAILED(formats->CheckVideoProcessorFormatConversion(srcFmt,
                    DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020, DXGI_FORMAT_R10G10B10A2_UNORM,
                    DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &supported)) || !supported)
            {
                m_Vp.Reset();
                m_VpEnum.Reset();
                return false;
            }
        }
        if (vc1)
        {
            vc1->VideoProcessorSetStreamColorSpace1(
                m_Vp.Get(), 0,
                srcHdr ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
            vc1->VideoProcessorSetOutputColorSpace1(
                m_Vp.Get(),
                outputHdr
                    ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                    : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }

        ComPtr<ID3D11VideoContext2> vc2;
        if (SUCCEEDED(m_VideoContext.As(&vc2)))
        {
            DXGI_HDR_METADATA_HDR10 hdrMeta = BuildStandardHdr10Metadata();
            if (srcHdr)
            {
                vc2->VideoProcessorSetStreamHDRMetaData(m_Vp.Get(), 0, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdrMeta),
                                                        &hdrMeta);
            }
            else
            {
                vc2->VideoProcessorSetStreamHDRMetaData(m_Vp.Get(), 0, DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
            }

            if (outputHdr)
            {
                vc2->VideoProcessorSetOutputHDRMetaData(m_Vp.Get(), DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdrMeta),
                                                        &hdrMeta);
            }
            else
            {
                vc2->VideoProcessorSetOutputHDRMetaData(m_Vp.Get(), DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
            }
        }

        m_VpSrcW = srcW;
        m_VpSrcH = srcH;
        m_VpSrcFmt = srcFmt;
        m_VpSrcHdr = srcHdr;
        m_VpOutputHdr = outputHdr;
        m_VpUsesIntermediate = useIntermediate;
        return true;
    }

    bool ClientVideoDecoder::EnsureVideoIntermediate(int w, int h, DXGI_FORMAT format)
    {
        if (!m_Device || !m_VideoDevice || !m_VpEnum || w <= 0 || h <= 0) return false;
        const bool sameTexture = m_HdrIntermTex && m_HdrIntermSrv &&
                                 m_HdrIntermW == w && m_HdrIntermH == h && m_IntermFormat == format;
        if (sameTexture && m_HdrIntermVpOutView)
        {
            return true;
        }
        m_HdrIntermVpOutView.Reset();
        if (!sameTexture)
        {
            m_HdrIntermSrv.Reset();
            m_HdrIntermTex.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = format;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(m_Device->CreateTexture2D(&td, nullptr, &m_HdrIntermTex)) ||
                FAILED(m_Device->CreateShaderResourceView(m_HdrIntermTex.Get(), nullptr, &m_HdrIntermSrv)))
            {
                m_HdrIntermTex.Reset();
                m_HdrIntermSrv.Reset();
                m_HdrIntermW = 0;
                m_HdrIntermH = 0;
                return false;
            }
            m_HdrIntermW = w;
            m_HdrIntermH = h;
            m_IntermFormat = format;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
        ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        return SUCCEEDED(m_VideoDevice->CreateVideoProcessorOutputView(
            m_HdrIntermTex.Get(), m_VpEnum.Get(), &ovDesc, &m_HdrIntermVpOutView));
    }

    void ClientVideoDecoder::OnWindowResized(int width, int height, float dpiScale)
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);
        if (width <= 0 || height <= 0) return;
        float safeScale = std::max(0.5f, dpiScale);
        if (width != m_WindowWidth || height != m_WindowHeight || std::abs(safeScale - m_DpiScale) > 0.002f)
        {
            m_WindowWidth = width;
            m_WindowHeight = height;
            m_DpiScale = safeScale;
            m_NeedsResize = true;
        }
    }

    void ClientVideoDecoder::SetDesktopPairViews(const OsmiumDesktopPairView* first,
                                                 const OsmiumDesktopPairView* second)
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);
        m_DesktopPairViewsEnabled = first && second;
        if (m_DesktopPairViewsEnabled) m_DesktopPairViews = {*first, *second};
        m_NeedsRepaint.store(true, std::memory_order_relaxed);
    }

    void ClientVideoDecoder::RepaintIfResized()
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);
        const bool viewChanged = m_NeedsRepaint.exchange(false);
        if ((!m_NeedsResize && !viewChanged) || !m_SwapChain) return;
        ResizeSwapChainIfNeeded(m_LastSrcHdr);
        if (!m_BackbufferRtv || !m_SwapChain) return;

        if (m_HasLastFrame)
        {
            if (m_LastWasHw && m_LastHwTex && m_LastHwW > 0 && m_LastHwH > 0)
            {
                if (RenderHwSurfaceLocked(m_LastHwTex.Get(), 0, m_LastHwW, m_LastHwH, m_LastHwHdr,
                                          m_LastHwFullRange, m_LastHwChromaLocation, 0, nullptr))
                {
                    return;
                }
            }
            else if (m_BgraSrv && m_BgraTexW > 0 && m_BgraTexH > 0)
            {
                if (RenderBgraQuadLocked(m_BgraTexW, m_BgraTexH, m_LastSrcHdr, 0, nullptr))
                {
                    return;
                }
            }
        }

        const float bgSdr[4] = {0.043f, 0.051f, 0.071f, 1.0f};
        const float bgHdr[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), m_SwapChainIsHdr ? bgHdr : bgSdr);
        m_SwapChain->Present(0, 0);
    }

    void ClientVideoDecoder::ResizeSwapChainIfNeeded(bool srcHdr)
    {
        RefreshClientHdrState();
        const bool prevHdr = m_SwapChainIsHdr;
        bool wantHdr = srcHdr && m_WantHdr.load() && m_ClientOutputIsHdr && !m_HdrOutputRejected;
        if (!m_SwapChain || (!m_NeedsResize && wantHdr == prevHdr && m_BackbufferRtv)) return;
        const uint64_t nowMs = NowMillis();
        if (nowMs < m_NextSwapChainResizeMs) return;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (FAILED(m_SwapChain->GetDesc1(&desc)))
        {
            m_NextSwapChainResizeMs = nowMs + 500;
            return;
        }

        auto bufferFormat = desc.Format;
        const auto resizeBuffers = [&](DXGI_FORMAT format)
        {
            if (!m_NeedsResize && bufferFormat == format) return S_OK;
            m_Context->OMSetRenderTargets(0, nullptr, nullptr);
            m_BgBrush.Reset();
            m_TextBrush.Reset();
            m_D2DRenderTarget.Reset();
            m_BackbufferVpOutView.Reset();
            m_BackbufferRtv.Reset();
            const HRESULT hr = m_SwapChain->ResizeBuffers(0, static_cast<UINT>(m_WindowWidth),
                static_cast<UINT>(m_WindowHeight), format, desc.Flags);
            if (SUCCEEDED(hr)) bufferFormat = format;
            return hr;
        };

        ComPtr<IDXGISwapChain3> sc3;
        m_SwapChain.As(&sc3);
        const auto sdrFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        const auto hdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        HRESULT hr = resizeBuffers(wantHdr ? hdrFormat : sdrFormat);
        if (wantHdr && SUCCEEDED(hr))
        {
            UINT support = 0;
            const auto color = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
            hr = sc3 && SUCCEEDED(sc3->CheckColorSpaceSupport(color, &support)) &&
                (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
                ? sc3->SetColorSpace1(color) : DXGI_ERROR_UNSUPPORTED;
        }
        if (wantHdr && FAILED(hr))
        {
            OSM_LOG_WARN("ClientVideoDecoder scRGB output unavailable (hr=0x%08X); tone mapping to SDR",
                         static_cast<uint32_t>(hr));
            m_HdrOutputRejected = true;
            wantHdr = false;
            hr = resizeBuffers(sdrFormat);
        }
        if (!wantHdr && SUCCEEDED(hr) && sc3)
        {
            sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }

        m_DiagLastResizeHr.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
        if (FAILED(hr))
        {
            m_NextSwapChainResizeMs = nowMs + 500;
            OSM_LOG_WARN("ClientVideoDecoder display update failed: hr=0x%08X", static_cast<uint32_t>(hr));
            if (!prevHdr && bufferFormat == hdrFormat) return;
        }
        else
        {
            m_SwapChainIsHdr = wantHdr;
            m_NeedsResize = false;
        }

        if (m_IsComposition)
        {
            ComPtr<IDXGISwapChain2> sc2;
            if (SUCCEEDED(m_SwapChain.As(&sc2)))
            {
                DXGI_MATRIX_3X2_F scale{};
                scale._11 = 1.0f / m_DpiScale;
                scale._22 = 1.0f / m_DpiScale;
                sc2->SetMatrixTransform(&scale);
            }
        }

        if (!m_BackbufferRtv)
        {
            ComPtr<ID3D11Texture2D> backbuffer;
            if (SUCCEEDED(m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))))
            {
                m_Device->CreateRenderTargetView(backbuffer.Get(), nullptr, &m_BackbufferRtv);
            }
            if (!m_BackbufferRtv) m_NextSwapChainResizeMs = nowMs + 500;
        }

        if (m_SwapChainIsHdr != prevHdr)
        {
            m_Vp.Reset();
            m_VpEnum.Reset();
        }
    }

    enum AVPixelFormat ClientVideoDecoder::GetHwFormat(AVCodecContext*, const enum AVPixelFormat* pixFmts)
    {
        for (const enum AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p)
        {
            if (*p == AV_PIX_FMT_D3D11)
            {
                return *p;
            }
        }
        return pixFmts[0];
    }

    bool ClientVideoDecoder::TryOpenHwDecoderOnDevice(
        const AVCodec* decoder,
        ID3D11Device* dev,
        ID3D11DeviceContext* ctx,
        int width,
        int height)
    {
        if (!decoder || !dev || !ctx) return false;

        AVCodecContext* codecCtx = avcodec_alloc_context3(decoder);
        if (!codecCtx) return false;
        codecCtx->width = width;
        codecCtx->height = height;
        codecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
        codecCtx->flags2 |= AV_CODEC_FLAG2_FAST | AV_CODEC_FLAG2_SHOW_ALL;
        codecCtx->err_recognition = 0;

        AVBufferRef* hwDev = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!hwDev)
        {
            avcodec_free_context(&codecCtx);
            return false;
        }
        auto* hwCtx = reinterpret_cast<AVHWDeviceContext*>(hwDev->data);
        auto* d3dCtx = reinterpret_cast<AVD3D11VADeviceContext*>(hwCtx->hwctx);
        d3dCtx->device = dev;
        dev->AddRef();
        d3dCtx->device_context = ctx;
        ctx->AddRef();
        d3dCtx->BindFlags = D3D11_BIND_DECODER;

        if (av_hwdevice_ctx_init(hwDev) < 0)
        {
            av_buffer_unref(&hwDev);
            avcodec_free_context(&codecCtx);
            return false;
        }

        codecCtx->hw_device_ctx = av_buffer_ref(hwDev);
        codecCtx->get_format = ClientVideoDecoder::GetHwFormat;

        if (avcodec_open2(codecCtx, decoder, nullptr) < 0)
        {
            avcodec_free_context(&codecCtx);
            av_buffer_unref(&hwDev);
            return false;
        }

        m_CodecCtx = codecCtx;
        m_HwDeviceCtx = hwDev;
        return true;
    }

    bool ClientVideoDecoder::EnsureDecoder(proto::VideoCodecId codecId, int width, int height, uint8_t colorFlags,
                                           bool isKeyFrame)
    {
        bool streamChanged = (!m_CodecCtx || m_CurrentCodec != codecId || m_VideoWidth != width || m_VideoHeight !=
            height ||
            colorFlags != m_CurrentColorFlags);
        if (!streamChanged)
        {
            return true;
        }

        if (!isKeyFrame)
        {
            m_NeedsKeyframe = true;
            return false;
        }

        ClearHwViewCaches();
        if (m_CodecCtx) avcodec_free_context(&m_CodecCtx);
        if (m_HwDeviceCtx) av_buffer_unref(&m_HwDeviceCtx);
        m_HwDecodeContext.Reset();
        m_HwDecodeDevice.Reset();
        m_DecodeOnSeparateGpu = false;
        m_ActiveDecodeGpuName.clear();

        AVCodecID avCodecId = AV_CODEC_ID_H264;
        m_CodecName = "H.264";
        if (codecId == proto::VideoCodecId::HEVC)
        {
            avCodecId = AV_CODEC_ID_HEVC;
            m_CodecName = "HEVC";
        }
        else if (codecId == proto::VideoCodecId::AV1)
        {
            avCodecId = AV_CODEC_ID_AV1;
            m_CodecName = "AV1";
        }

        const AVCodec* hwDecoder = avcodec_find_decoder(avCodecId);
        const AVCodec* swDecoder = nullptr;
        if (avCodecId == AV_CODEC_ID_AV1)
        {
            swDecoder = avcodec_find_decoder_by_name("libdav1d");
        }
        if (!swDecoder)
        {
            swDecoder = hwDecoder;
        }
        if (!hwDecoder && !swDecoder)
        {
            OSM_LOG_ERROR("FFmpeg decoder not found for codec %s", m_CodecName.c_str());
            return false;
        }

        const bool useHw = (m_DecoderPref != 2);
        const bool isHdr10 = (colorFlags & proto::kVideoFlagHdr) != 0;
        const bool isYuv444 = (colorFlags & proto::kVideoFlagYuv444) != 0;
        m_IsHardware = false;
        const AVCodec* openedDecoder = nullptr;

        if (useHw && hwDecoder)
        {
            const bool primarySupportsCodec = m_Device && m_Context && m_VideoDevice &&
                (isYuv444 || CheckD3D11VideoDeviceDecodeSupport(m_VideoDevice.Get(), codecId, isHdr10));

            if (primarySupportsCodec &&
                TryOpenHwDecoderOnDevice(hwDecoder, m_Device.Get(), m_Context.Get(), width, height))
            {
                m_IsHardware = true;
                m_DecodeOnSeparateGpu = false;
                m_ActiveDecodeGpuName = m_ActiveRenderGpuName;
                openedDecoder = hwDecoder;
            }
            else if (!isYuv444)
            {
                // Primary GPU cannot hardware-decode this codec/bit-depth; automatically fall back
                // to any other compliant GPU that supports D3D11VA decoding for this stream.
                const auto compliantGpus = EnumerateCompliantGpus();
                for (const auto& gpu : compliantGpus)
                {
                    if (LuidsEqual(gpu.luid, m_ActiveRenderGpuLuid)) continue;
                    const bool gpuSupports =
                        (codecId == proto::VideoCodecId::H264 && !isHdr10 && gpu.supportsDecodeH264) ||
                        (codecId == proto::VideoCodecId::HEVC &&
                            (isHdr10 ? gpu.supportsDecodeHevc10 : gpu.supportsDecodeHevc)) ||
                        (codecId == proto::VideoCodecId::AV1 &&
                            (isHdr10 ? gpu.supportsDecodeAv1_10 : gpu.supportsDecodeAv1));
                    if (!gpuSupports) continue;

                    ComPtr<ID3D11Device> fbDev;
                    ComPtr<ID3D11DeviceContext> fbCtx;
                    if (!CreateD3D11DeviceForLuid(gpu.luid, true, fbDev, fbCtx)) continue;

                    if (TryOpenHwDecoderOnDevice(hwDecoder, fbDev.Get(), fbCtx.Get(), width, height))
                    {
                        m_HwDecodeDevice = fbDev;
                        m_HwDecodeContext = fbCtx;
                        m_DecodeOnSeparateGpu = true;
                        m_IsHardware = true;
                        m_ActiveDecodeGpuName = gpu.name;
                        openedDecoder = hwDecoder;
                        OSM_LOG_WARN(
                            "ClientVideoDecoder: render GPU '%s' does not support D3D11VA %s%s; automatically fell back to GPU '%s'",
                            m_ActiveRenderGpuName.c_str(), m_CodecName.c_str(), isHdr10 ? " 10-bit" : "",
                            gpu.name.c_str());
                        break;
                    }
                }
            }
        }

        if (!m_IsHardware)
        {
            const AVCodec* decoder = swDecoder ? swDecoder : hwDecoder;
            m_CodecCtx = avcodec_alloc_context3(decoder);
            if (!m_CodecCtx) return false;
            m_CodecCtx->width = width;
            m_CodecCtx->height = height;
            m_CodecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
            m_CodecCtx->flags2 |= AV_CODEC_FLAG2_FAST | AV_CODEC_FLAG2_SHOW_ALL;
            m_CodecCtx->err_recognition = 0;
            m_CodecCtx->thread_count = std::clamp(
                GetAdvancedTuning().swDecodeThreads.load(std::memory_order_relaxed), 0, 16);
            m_CodecCtx->thread_type = FF_THREAD_SLICE;

            if (avcodec_open2(m_CodecCtx, decoder, nullptr) < 0)
            {
                avcodec_free_context(&m_CodecCtx);
                return false;
            }
            openedDecoder = decoder;
        }

        m_CurrentCodec = codecId;
        m_CurrentColorFlags = colorFlags;
        m_VideoWidth = width;
        m_VideoHeight = height;
        m_NeedsKeyframe = false;
        m_DiagNeedsKeyframe.store(false, std::memory_order_relaxed);
        m_ConsecutiveNoOutput = 0;
        if (m_IsHardware)
        {
            m_DecoderName = !m_ActiveDecodeGpuName.empty()
                                ? (std::string(openedDecoder->name) + " (D3D11VA - " + m_ActiveDecodeGpuName + ")")
                                : (std::string(openedDecoder->name) + " (D3D11VA)");
        }
        else
        {
            m_DecoderName = std::string(openedDecoder->name) + " (Software)";
        }
        OSM_LOG_INFO("ClientVideoDecoder opened: %s (%dx%d, renderGpu=%s, crossGpuDecode=%d)",
                     m_DecoderName.c_str(), width, height,
                     m_ActiveRenderGpuName.empty() ? "Default" : m_ActiveRenderGpuName.c_str(),
                     m_DecodeOnSeparateGpu ? 1 : 0);
        return true;
    }

    bool ClientVideoDecoder::DecodeAndRenderFrame(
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
        bool newerFrameQueued)
    {
        std::lock_guard<std::mutex> lock(m_RenderMutex);
        outDecodeMs = 0.0;
        outVideoFailure = false;
        outPresented = false;
        const bool isH264 = codecId == proto::VideoCodecId::H264;
        const bool srcHdr = (colorFlags & proto::kVideoFlagHdr) != 0;
        const bool reportVideoFailure = isH264 || srcHdr;
        const uint32_t noOutputLimit = srcHdr ? 8 : 4;

        if (!EnsureDecoder(codecId, width, height, colorFlags, isKeyFrame))
        {
            outVideoFailure = reportVideoFailure && isKeyFrame;
            return false;
        }

        // After a decoder flush (or a stream change) the reference pictures
        // are gone. Feeding dependent frames here is exactly what logs the
        // repeating "Could not find ref with POC" warnings; wait for the IDR.
        if (m_NeedsKeyframe && !isKeyFrame)
        {
            m_DiagNeedsKeyframe.store(true, std::memory_order_relaxed);
            const uint32_t rej = m_DiagNeedsKeyRejects.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t nowMs = NowMillis();
            if (rej <= 3 || (nowMs - m_LastErrLogMs) >= 2000ULL)
            {
                m_LastErrLogMs = nowMs;
                OSM_LOG_WARN("ClientVideoDecoder waiting for keyframe (rejects=%u, pktLen=%zu)", rej, len);
            }
            return false;
        }

        uint64_t t0 = NowMicros();
        av_packet_unref(m_Pkt);
        m_Pkt->data = const_cast<uint8_t*>(data);
        m_Pkt->size = static_cast<int>(len);

        const auto flushDecoder = [&]()
        {
            avcodec_flush_buffers(m_CodecCtx);
            m_ConsecutiveNoOutput = 0;
            m_NeedsKeyframe = true;
            m_DiagNeedsKeyframe.store(true, std::memory_order_relaxed);
            return m_DiagFlushes.fetch_add(1, std::memory_order_relaxed) + 1;
        };
        int err = avcodec_send_packet(m_CodecCtx, m_Pkt);
        if (err < 0)
        {
            outVideoFailure = reportVideoFailure && err != AVERROR(EAGAIN);
            m_DiagLastSendErr.store(err, std::memory_order_relaxed);
            const uint32_t sErrs = m_DiagSendPktErrors.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t nowMs = NowMillis();
            if (sErrs <= 5 || (nowMs - m_LastErrLogMs) >= 2000ULL)
            {
                m_LastErrLogMs = nowMs;
                OSM_LOG_WARN("ClientVideoDecoder avcodec_send_packet failed: err=%d (count=%u, key=%d, len=%zu)",
                             err, sErrs, isKeyFrame ? 1 : 0, len);
            }
            m_ConsecutiveNoOutput++;
            if (outVideoFailure || m_ConsecutiveNoOutput >= noOutputLimit)
            {
                if (srcHdr) outVideoFailure = true;
                const uint32_t fl = flushDecoder();
                OSM_LOG_WARN("ClientVideoDecoder flushed after send errors (flushes=%u, lastErr=%d)", fl, err);
            }
            return false;
        }
        // The IDR is in the decoder now; dependent frames may follow even if
        // this call returns without an output frame (EAGAIN / delayed output).
        // Without this the decoder would keep rejecting P frames after a
        // same-config recovery and only resume on the next keyframe.
        if (isKeyFrame)
        {
            m_NeedsKeyframe = false;
            m_DiagNeedsKeyframe.store(false, std::memory_order_relaxed);
        }

        bool decodedAny = false;
        while (err >= 0)
        {
            err = avcodec_receive_frame(m_CodecCtx, m_Frame);
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF)
            {
                break;
            }
            if (err < 0)
            {
                m_DiagLastRecvErr.store(err, std::memory_order_relaxed);
                outVideoFailure = reportVideoFailure;
                const uint32_t rErrs = m_DiagRecvFrameErrors.fetch_add(1, std::memory_order_relaxed) + 1;
                const uint64_t nowMs = NowMillis();
                if (rErrs <= 5 || (nowMs - m_LastErrLogMs) >= 2000ULL)
                {
                    m_LastErrLogMs = nowMs;
                    OSM_LOG_WARN("ClientVideoDecoder avcodec_receive_frame failed: err=%d (count=%u, key=%d)",
                                 err, rErrs, isKeyFrame ? 1 : 0);
                }
                m_ConsecutiveNoOutput++;
                if (outVideoFailure || m_ConsecutiveNoOutput >= noOutputLimit)
                {
                    const uint32_t fl = flushDecoder();
                    OSM_LOG_WARN("ClientVideoDecoder flushed after receive errors (flushes=%u, lastErr=%d)", fl, err);
                }
                return outPresented;
            }

            if (reportVideoFailure && ((m_Frame->flags & AV_FRAME_FLAG_CORRUPT) != 0 ||
                                       m_Frame->decode_error_flags != 0))
            {
                const uint32_t failures = m_DiagRecvFrameErrors.fetch_add(1, std::memory_order_relaxed) + 1;
                if (failures <= 5 || (failures % 60) == 0)
                    OSM_LOG_WARN("Discarding damaged %s frame (%dx%d, decode flags=%d)",
                                 m_CodecName.c_str(), width, height, m_Frame->decode_error_flags);
                av_frame_unref(m_Frame);
                flushDecoder();
                outVideoFailure = true;
                return outPresented;
            }

            decodedAny = true;
            bool presented = false;
            m_LastSrcHdr = srcHdr;
            m_RenderDesktopPair = (colorFlags & proto::kVideoFlagDesktopPair) != 0;

            outDecodeMs = static_cast<double>(NowMicros() - t0) / 1000.0;
            ResizeSwapChainIfNeeded(srcHdr);

            // A newer frame is already queued. Decoding keeps the reference chain intact, but presenting this one
            // would block on the swap chain (frame latency 1) until the next refresh and delay every later frame,
            // so the backlog never drains when the host sends at or above the display rate.
            if (newerFrameQueued) return true;

            if (m_Frame->format == AV_PIX_FMT_D3D11)
            {
                if (m_DecodeOnSeparateGpu)
                {
                    av_frame_unref(m_SwFrame);
                    const int xferErr = av_hwframe_transfer_data(m_SwFrame, m_Frame, 0);
                    if (xferErr >= 0)
                    {
                        presented = PresentSoftwareFrame(m_SwFrame, srcHdr, statsSnapshot);
                        if (!presented)
                        {
                            const uint32_t swFails = m_DiagPresentSwFails.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (swFails <= 5 || (swFails % 60) == 0)
                            {
                                OSM_LOG_WARN("ClientVideoDecoder cross-GPU present failed (swFails=%u)", swFails);
                            }
                        }
                    }
                    else
                    {
                        const uint32_t hwFails = m_DiagPresentHwFails.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (hwFails <= 5 || (hwFails % 60) == 0)
                        {
                            OSM_LOG_WARN("ClientVideoDecoder cross-GPU hwframe_transfer failed (%d, hwFails=%u)",
                                         xferErr, hwFails);
                        }
                    }
                }
                else if (!(presented = PresentD3D11Frame(m_Frame, srcHdr, statsSnapshot)))
                {
                    const uint32_t hwFails = m_DiagPresentHwFails.fetch_add(1, std::memory_order_relaxed) + 1;
                    av_frame_unref(m_SwFrame);
                    const int xferErr = av_hwframe_transfer_data(m_SwFrame, m_Frame, 0);
                    if (xferErr >= 0)
                    {
                        presented = PresentSoftwareFrame(m_SwFrame, srcHdr, statsSnapshot);
                        if (!presented)
                        {
                            const uint32_t swFails = m_DiagPresentSwFails.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (swFails <= 5 || (swFails % 60) == 0)
                            {
                                OSM_LOG_WARN("ClientVideoDecoder SW fallback present failed (hwFails=%u, swFails=%u)",
                                             hwFails, swFails);
                            }
                        }
                    }
                    else if (hwFails <= 5 || (hwFails % 60) == 0)
                    {
                        OSM_LOG_WARN("ClientVideoDecoder PresentD3D11Frame failed and hwframe_transfer failed (%d, hwFails=%u)",
                                     xferErr, hwFails);
                    }
                }
            }
            else
            {
                presented = PresentSoftwareFrame(m_Frame, srcHdr, statsSnapshot);
                if (!presented)
                {
                    const uint32_t swFails = m_DiagPresentSwFails.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (swFails <= 5 || (swFails % 60) == 0)
                    {
                        OSM_LOG_WARN("ClientVideoDecoder PresentSoftwareFrame failed (swFails=%u, fmt=%d)",
                                     swFails, m_Frame->format);
                    }
                }
            }
            if (presented) m_DesktopPairDisplayed.store(m_RenderDesktopPair, std::memory_order_relaxed);
            outPresented = outPresented || presented;
            av_frame_unref(m_Frame);
        }

        if (decodedAny)
        {
            m_ConsecutiveNoOutput = 0;
            m_NeedsKeyframe = false;
            m_DiagNeedsKeyframe.store(false, std::memory_order_relaxed);
            outVideoFailure = srcHdr && !outPresented;
            return outPresented;
        }
        if (err == AVERROR(EAGAIN))
        {
            const uint32_t eag = m_DiagEagainNoOutputs.fetch_add(1, std::memory_order_relaxed) + 1;
            m_ConsecutiveNoOutput++;
            if (m_ConsecutiveNoOutput >= noOutputLimit)
            {
                const uint32_t fl = flushDecoder();
                outVideoFailure = srcHdr;
                OSM_LOG_WARN("ClientVideoDecoder flushed after %u no-output calls (flushes=%u, eagainTotal=%u, key=%d, len=%zu)",
                             noOutputLimit, fl, eag, isKeyFrame ? 1 : 0, len);
                return false;
            }
            return true;
        }
        outVideoFailure = srcHdr && err == AVERROR_EOF;
        return false;
    }

    bool ClientVideoDecoder::RenderYuvShaderLocked(
        ID3D11Texture2D* srcTex,
        UINT subresource,
        const D3D11_TEXTURE2D_DESC& srcDesc,
        int frameW,
        int frameH,
        bool srcHdr,
        bool fullRange,
        AVChromaLocation chromaLocation,
        UINT syncInterval,
        const OsmiumClientStats* stats)
    {
        if (!m_SwapChain || !m_BackbufferRtv || !m_VS || !m_YuvPS || !m_YuvCb || !m_Sampler || !srcTex)
        {
            return false;
        }
        if ((srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
            (srcDesc.BindFlags & D3D11_BIND_DECODER) != 0)
        {
            return false;
        }
        const bool isP010 = (srcDesc.Format == DXGI_FORMAT_P010);
        const bool isNv12 = (srcDesc.Format == DXGI_FORMAT_NV12);
        if (!isNv12 && !isP010)
        {
            return false;
        }

        const DXGI_FORMAT yFmt = isP010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        const DXGI_FORMAT uvFmt = isP010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

        auto createSliceSrvs = [&](YuvSliceSrvs& out) -> bool
        {
            const UINT slice = (srcDesc.ArraySize > 1) ? subresource : 0U;
            D3D11_SHADER_RESOURCE_VIEW_DESC yDesc{};
            yDesc.Format = yFmt;
            yDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            yDesc.Texture2DArray.MostDetailedMip = 0;
            yDesc.Texture2DArray.MipLevels = 1;
            yDesc.Texture2DArray.FirstArraySlice = slice;
            yDesc.Texture2DArray.ArraySize = 1;

            D3D11_SHADER_RESOURCE_VIEW_DESC uvDesc{};
            uvDesc.Format = uvFmt;
            uvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            uvDesc.Texture2DArray.MostDetailedMip = 0;
            uvDesc.Texture2DArray.MipLevels = 1;
            uvDesc.Texture2DArray.FirstArraySlice = slice;
            uvDesc.Texture2DArray.ArraySize = 1;

            return SUCCEEDED(m_Device->CreateShaderResourceView(srcTex, &yDesc, &out.ySrv)) &&
                   SUCCEEDED(m_Device->CreateShaderResourceView(srcTex, &uvDesc, &out.uvSrv));
        };

        if (m_CachedYuvTex != srcTex)
        {
            m_CachedYuvSrvs.clear();
            m_CachedYuvTex = srcTex;
        }
        auto [views, inserted] = m_CachedYuvSrvs.try_emplace(subresource);
        if (inserted)
        {
            if (!createSliceSrvs(views->second))
            {
                views->second = {};
                OSM_LOG_WARN("ClientVideoDecoder YUV shader views unavailable; falling back to video processor");
            }
            else if (srcTex == m_LastHwTex.Get())
            {
                OSM_LOG_INFO("ClientVideoDecoder presenting through reusable YUV shader texture");
            }
        }
        ID3D11ShaderResourceView* ySrvPtr = views->second.ySrv.Get();
        ID3D11ShaderResourceView* uvSrvPtr = views->second.uvSrv.Get();
        if (!ySrvPtr || !uvSrvPtr) return false;

        const bool pair = m_RenderDesktopPair && m_DesktopPairViewsEnabled;
        const int quarterTurns = pair ? 0 : m_ViewQuarterTurns.load(std::memory_order_relaxed);
        const D3D11_VIEWPORT vp = ComputeVideoViewport(frameW, frameH, quarterTurns);

        // Skip full-backbuffer ClearRenderTargetView when the quad already covers every pixel.
        const bool hasLetterbox =
            vp.TopLeftX > 0.5f || vp.TopLeftY > 0.5f ||
            vp.Width < static_cast<float>(m_WindowWidth) - 0.5f ||
            vp.Height < static_cast<float>(m_WindowHeight) - 0.5f;
        if (hasLetterbox || pair)
        {
            const float bgSdr[4] = {0.043f, 0.051f, 0.071f, 1.0f};
            const float bgHdr[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), m_SwapChainIsHdr ? bgHdr : bgSdr);
        }

        ID3D11RenderTargetView* rtv = m_BackbufferRtv.Get();
        m_Context->OMSetRenderTargets(1, &rtv, nullptr);

        uint32_t quadMode = 0;
        if (srcHdr && m_SwapChainIsHdr) quadMode = 1U;
        else if (srcHdr && !m_SwapChainIsHdr) quadMode = 2U;
        else if (!srcHdr && m_SwapChainIsHdr) quadMode = 3U;

        const float texW = static_cast<float>(std::max<UINT>(1, srcDesc.Width));
        const float texH = static_cast<float>(std::max<UINT>(1, srcDesc.Height));
        const float contentW = static_cast<float>(std::clamp(frameW, 1, static_cast<int>(srcDesc.Width)));
        const float contentH = static_cast<float>(std::clamp(frameH, 1, static_cast<int>(srcDesc.Height)));

        D3D11_MAPPED_SUBRESOURCE cbMap{};
        if (FAILED(m_Context->Map(m_YuvCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap))) return false;
        {
            auto* cb = static_cast<CbYuvData*>(cbMap.pData);
            cb->quadMode = quadMode;
            cb->colorSpace = srcHdr ? 1U : 0U;
            cb->sdrRefNits = std::clamp(m_ClientSdrWhiteScale * 80.0f, 80.0f, 480.0f);
            if (fullRange)
            {
                cb->yOffset = 0.0f;
                cb->yScale = isP010 ? (65535.0f / 65472.0f) : 1.0f;
                cb->uvOffset = isP010 ? (32768.0f / 65535.0f) : (128.0f / 255.0f);
                cb->uvScale = isP010 ? (65535.0f / 65472.0f) : 1.0f;
            }
            else if (isP010)
            {
                cb->yOffset = 4096.0f / 65535.0f;
                cb->yScale = 65535.0f / 56064.0f;
                cb->uvOffset = 32768.0f / 65535.0f;
                cb->uvScale = 65535.0f / 57344.0f;
            }
            else
            {
                cb->yOffset = 16.0f / 255.0f;
                cb->yScale = 255.0f / 219.0f;
                cb->uvOffset = 128.0f / 255.0f;
                cb->uvScale = 255.0f / 224.0f;
            }
            cb->quarterTurns = static_cast<uint32_t>(quarterTurns);
            cb->uvMinY[0] = 0.5f / texW;
            cb->uvMinY[1] = 0.5f / texH;
            cb->uvMaxY[0] = (contentW - 0.5f) / texW;
            cb->uvMaxY[1] = (contentH - 0.5f) / texH;
            cb->uvMinC[0] = 1.0f / texW;
            cb->uvMinC[1] = 1.0f / texH;
            cb->uvMaxC[0] = std::max(cb->uvMinC[0], (contentW - 1.0f) / texW);
            cb->uvMaxC[1] = std::max(cb->uvMinC[1], (contentH - 1.0f) / texH);
            cb->uvScaleFrac[0] = contentW / texW;
            cb->uvScaleFrac[1] = contentH / texH;
            const bool tiled = !pair && m_DisplayMode.load(std::memory_order_relaxed) == 5;
            const bool swapAxes = (quarterTurns & 1) != 0;
            cb->tiles[0] = tiled ? vp.Width / (swapAxes ? frameH : frameW) : 0.0f;
            cb->tiles[1] = tiled ? vp.Height / (swapAxes ? frameW : frameH) : 0.0f;
            const bool alignLeftChroma =
                isNv12 && quadMode == 0 && !pair && chromaLocation == AVCHROMA_LOC_LEFT;
            cb->chromaOffsetX = alignLeftChroma ? 0.5f / texW : 0.0f;
            m_Context->Unmap(m_YuvCb.Get(), 0);
        }

        m_Context->IASetInputLayout(nullptr);
        m_Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        m_Context->VSSetShader(m_VS.Get(), nullptr, 0);
        m_Context->PSSetShader(m_YuvPS.Get(), nullptr, 0);
        ID3D11Buffer* cbPtr = m_YuvCb.Get();
        m_Context->PSSetConstantBuffers(0, 1, &cbPtr);
        ID3D11ShaderResourceView* srvs[2] = {ySrvPtr, uvSrvPtr};
        m_Context->PSSetShaderResources(0, 2, srvs);
        ID3D11SamplerState* samp = m_Sampler.Get();
        m_Context->PSSetSamplers(0, 1, &samp);
        const bool drawn = DrawVideoViewsLocked(vp);

        ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
        m_Context->PSSetShaderResources(0, 2, nullSrvs);
        if (!drawn) return false;

        if (stats && !m_IsComposition && m_ShowOverlay.load())
        {
            DrawOverlay(*stats);
        }

        const int32_t syncMode = GetAdvancedTuning().presentSyncMode.load(std::memory_order_relaxed);
        const UINT effectiveSyncInterval = (syncMode == 1) ? 0U : (syncMode == 2 ? 1U : syncInterval);
        const HRESULT presentHr = m_SwapChain->Present(effectiveSyncInterval, 0);
        m_DiagLastPresentHr.store(static_cast<uint32_t>(presentHr), std::memory_order_relaxed);
        if (FAILED(presentHr))
        {
            const uint32_t pf = m_DiagSwapPresentFails.fetch_add(1, std::memory_order_relaxed) + 1;
            if (pf <= 5 || (pf % 60) == 0)
            {
                OSM_LOG_WARN("ClientVideoDecoder YUV-Shader SwapChain::Present failed: hr=0x%08X (fails=%u, sync=%u)",
                             static_cast<uint32_t>(presentHr), pf, syncInterval);
            }
        }
        else
        {
            m_DiagActualPresents.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    bool ClientVideoDecoder::RenderHwSurfaceLocked(
        ID3D11Texture2D* srcTex,
        UINT subresource,
        int frameW,
        int frameH,
        bool srcHdr,
        bool fullRange,
        AVChromaLocation chromaLocation,
        UINT syncInterval,
        const OsmiumClientStats* stats)
    {
        if (!m_SwapChain || !m_BackbufferRtv || !srcTex) return false;

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);

        // Fast path: direct NV12/P010 pixel shader (single 3D draw call, zero VideoProcessorBlt,
        // avoids AMD RDNA2/3 VideoProcessor overhead and cross-engine synchronization).
        if (RenderYuvShaderLocked(srcTex, subresource, srcDesc, frameW, frameH, srcHdr, fullRange,
                                  chromaLocation, syncInterval, stats))
        {
            return true;
        }

        if (!m_VideoDevice || !m_VideoContext) return false;

        const bool needsHdrConversion = srcHdr || m_SwapChainIsHdr;
        const bool hasQuad = m_VS && m_PS && m_Sampler && m_QuadCb;
        if (needsHdrConversion && !hasQuad) return false;
        const bool useQuad = needsHdrConversion || (m_RenderDesktopPair && m_DesktopPairViewsEnabled) ||
            m_ViewQuarterTurns.load(std::memory_order_relaxed) != 0 ||
            (m_DisplayMode.load(std::memory_order_relaxed) != 0 && hasQuad);
        const bool vpOutHdr = useQuad && srcHdr;

        if (!InitVideoProcessor(static_cast<int>(srcDesc.Width), static_cast<int>(srcDesc.Height), srcDesc.Format,
                                srcHdr, vpOutHdr, useQuad))
        {
            return false;
        }

        auto acquireInputView = [&](ID3D11VideoProcessorInputView** outView, ComPtr<ID3D11VideoProcessorInputView>& tempHolder) -> bool
        {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
            ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivDesc.Texture2D.ArraySlice = subresource;
            if (srcTex != m_LastHwTex.Get())
            {
                if (m_CachedVpTex != srcTex)
                {
                    m_CachedVpInViews.clear();
                    m_CachedVpTex = srcTex;
                }
                auto it = m_CachedVpInViews.find(subresource);
                if (it == m_CachedVpInViews.end())
                {
                    ComPtr<ID3D11VideoProcessorInputView> created;
                    if (FAILED(m_VideoDevice->CreateVideoProcessorInputView(srcTex, m_VpEnum.Get(), &ivDesc, &created)))
                    {
                        return false;
                    }
                    it = m_CachedVpInViews.emplace(subresource, std::move(created)).first;
                }
                *outView = it->second.Get();
                return true;
            }
            if (FAILED(m_VideoDevice->CreateVideoProcessorInputView(srcTex, m_VpEnum.Get(), &ivDesc, &tempHolder)))
            {
                return false;
            }
            *outView = tempHolder.Get();
            return true;
        };

        ID3D11VideoProcessorInputView* inputViewPtr = nullptr;
        ComPtr<ID3D11VideoProcessorInputView> tempInputView;
        if (!acquireInputView(&inputViewPtr, tempInputView))
        {
            m_BackbufferVpOutView.Reset();
            m_HdrIntermVpOutView.Reset();
            m_CachedVpTex = nullptr;
            m_CachedVpInViews.clear();
            m_Vp.Reset();
            m_VpEnum.Reset();
            if (!InitVideoProcessor(static_cast<int>(srcDesc.Width), static_cast<int>(srcDesc.Height), srcDesc.Format,
                                    srcHdr, vpOutHdr, useQuad) ||
                !acquireInputView(&inputViewPtr, tempInputView))
            {
                return false;
            }
        }

        if (useQuad)
        {
            const auto format = srcHdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
            if (!EnsureVideoIntermediate(frameW, frameH, format)) return false;
            RECT srcRect{0, 0, frameW, frameH};
            m_VideoContext->VideoProcessorSetStreamSourceRect(m_Vp.Get(), 0, TRUE, &srcRect);
            m_VideoContext->VideoProcessorSetStreamDestRect(m_Vp.Get(), 0, TRUE, &srcRect);
            m_VideoContext->VideoProcessorSetOutputTargetRect(m_Vp.Get(), TRUE, &srcRect);
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = inputViewPtr;
            if (SUCCEEDED(m_VideoContext->VideoProcessorBlt(m_Vp.Get(), m_HdrIntermVpOutView.Get(), 0, 1, &stream)))
            {
                return RenderQuadSrvLocked(m_HdrIntermSrv.Get(), frameW, frameH, srcHdr, syncInterval, stats);
            }
            m_HdrIntermVpOutView.Reset();
            return false;
        }

        auto ensureOutputView = [&]() -> bool
        {
            if (m_BackbufferVpOutView) return true;
            ComPtr<ID3D11Texture2D> backbuffer;
            if (FAILED(m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
            ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            return SUCCEEDED(m_VideoDevice->CreateVideoProcessorOutputView(
                backbuffer.Get(), m_VpEnum.Get(), &ovDesc, &m_BackbufferVpOutView));
        };

        if (!ensureOutputView())
        {
            m_BackbufferVpOutView.Reset();
            m_HdrIntermVpOutView.Reset();
            m_CachedVpTex = nullptr;
            m_CachedVpInViews.clear();
            m_Vp.Reset();
            m_VpEnum.Reset();
            if (!InitVideoProcessor(static_cast<int>(srcDesc.Width), static_cast<int>(srcDesc.Height), srcDesc.Format,
                                    srcHdr, m_SwapChainIsHdr) ||
                !acquireInputView(&inputViewPtr, tempInputView) ||
                !ensureOutputView())
            {
                return false;
            }
        }

        double srcAspect = static_cast<double>(frameW) / std::max(1, frameH);
        double dstAspect = static_cast<double>(m_WindowWidth) / std::max(1, m_WindowHeight);
        RECT dstRect{0, 0, m_WindowWidth, m_WindowHeight};
        if (srcAspect > dstAspect)
        {
            int h = static_cast<int>(m_WindowWidth / srcAspect);
            int top = (m_WindowHeight - h) / 2;
            dstRect = {0, top, m_WindowWidth, top + h};
        }
        else
        {
            int w = static_cast<int>(m_WindowHeight * srcAspect);
            int left = (m_WindowWidth - w) / 2;
            dstRect = {left, 0, left + w, m_WindowHeight};
        }
        RECT srcRect{0, 0, frameW, frameH};

        if (dstRect.left > 0 || dstRect.top > 0 || dstRect.right < m_WindowWidth || dstRect.bottom < m_WindowHeight)
        {
            const float bgSdr[4] = {0.043f, 0.051f, 0.071f, 1.0f};
            const float bgHdr[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), m_SwapChainIsHdr ? bgHdr : bgSdr);
        }

        m_VideoContext->VideoProcessorSetStreamSourceRect(m_Vp.Get(), 0, TRUE, &srcRect);
        m_VideoContext->VideoProcessorSetStreamDestRect(m_Vp.Get(), 0, TRUE, &dstRect);
        m_VideoContext->VideoProcessorSetOutputTargetRect(m_Vp.Get(), TRUE, &dstRect);

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inputViewPtr;

        if (FAILED(m_VideoContext->VideoProcessorBlt(m_Vp.Get(), m_BackbufferVpOutView.Get(), 0, 1, &stream)))
        {
            m_BackbufferVpOutView.Reset();
            m_HdrIntermVpOutView.Reset();
            m_CachedVpTex = nullptr;
            m_CachedVpInViews.clear();
            m_Vp.Reset();
            m_VpEnum.Reset();
            if (!InitVideoProcessor(static_cast<int>(srcDesc.Width), static_cast<int>(srcDesc.Height), srcDesc.Format,
                                    srcHdr, m_SwapChainIsHdr) ||
                !acquireInputView(&inputViewPtr, tempInputView) ||
                !ensureOutputView())
            {
                return false;
            }
            m_VideoContext->VideoProcessorSetStreamSourceRect(m_Vp.Get(), 0, TRUE, &srcRect);
            m_VideoContext->VideoProcessorSetStreamDestRect(m_Vp.Get(), 0, TRUE, &dstRect);
            m_VideoContext->VideoProcessorSetOutputTargetRect(m_Vp.Get(), TRUE, &dstRect);
            stream.pInputSurface = inputViewPtr;
            const HRESULT retryBltHr =
                m_VideoContext->VideoProcessorBlt(m_Vp.Get(), m_BackbufferVpOutView.Get(), 0, 1, &stream);
            if (FAILED(retryBltHr))
            {
                OSM_LOG_WARN("ClientVideoDecoder VideoProcessorBlt failed after reinit: hr=0x%08X",
                             static_cast<uint32_t>(retryBltHr));
                m_BackbufferVpOutView.Reset();
                return false;
            }
        }

        if (stats && !m_IsComposition && m_ShowOverlay.load())
        {
            DrawOverlay(*stats);
        }

        const int32_t syncMode = GetAdvancedTuning().presentSyncMode.load(std::memory_order_relaxed);
        const UINT effectiveSyncInterval = (syncMode == 1) ? 0U : (syncMode == 2 ? 1U : syncInterval);
        const HRESULT presentHr = m_SwapChain->Present(effectiveSyncInterval, 0);
        m_DiagLastPresentHr.store(static_cast<uint32_t>(presentHr), std::memory_order_relaxed);
        if (FAILED(presentHr))
        {
            const uint32_t pf = m_DiagSwapPresentFails.fetch_add(1, std::memory_order_relaxed) + 1;
            if (pf <= 5 || (pf % 60) == 0)
            {
                OSM_LOG_WARN("ClientVideoDecoder HW SwapChain::Present failed: hr=0x%08X (fails=%u, sync=%u)",
                             static_cast<uint32_t>(presentHr), pf, syncInterval);
            }
        }
        else
        {
            m_DiagActualPresents.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    bool ClientVideoDecoder::PresentD3D11Frame(AVFrame* frame, bool srcHdr, const OsmiumClientStats& stats)
    {
        auto* srcTex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        UINT subresource = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
        if (!srcTex) return false;

        const bool fullRange = (frame->color_range == AVCOL_RANGE_JPEG);
        const AVChromaLocation chromaLocation = frame->chroma_location;
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        const bool planar = srcDesc.Format == DXGI_FORMAT_NV12 || srcDesc.Format == DXGI_FORMAT_P010;
        if (m_LastHwTexW != static_cast<int>(srcDesc.Width) ||
            m_LastHwTexH != static_cast<int>(srcDesc.Height) || m_LastHwFmt != srcDesc.Format)
        {
            ClearHwViewCaches();
            m_LastHwTex.Reset();
            m_LastHwTexW = static_cast<int>(srcDesc.Width);
            m_LastHwTexH = static_cast<int>(srcDesc.Height);
            m_LastHwFmt = srcDesc.Format;
            m_LastHwSnapshotMs = 0;

            D3D11_TEXTURE2D_DESC copyDesc = srcDesc;
            copyDesc.ArraySize = 1;
            copyDesc.MipLevels = 1;
            copyDesc.Usage = D3D11_USAGE_DEFAULT;
            copyDesc.CPUAccessFlags = 0;
            copyDesc.MiscFlags = 0;
            copyDesc.BindFlags = planar ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_DECODER;
            m_Device->CreateTexture2D(&copyDesc, nullptr, &m_LastHwTex);
        }

        // Decoder-bound arrays cannot expose SRVs. Reuse a shader-readable copy as the resize snapshot.
        const auto views = m_CachedYuvSrvs.find(0);
        const bool shaderViewsFailed = m_CachedYuvTex == m_LastHwTex.Get() &&
            views != m_CachedYuvSrvs.end() && !views->second.ySrv;
        const bool canPresentCopy = m_LastHwTex && planar && m_YuvPS && m_YuvCb && !shaderViewsFailed;
        const uint64_t nowMs = NowMillis();
        if (m_LastHwTex && (canPresentCopy || m_LastHwSnapshotMs == 0 ||
            (nowMs - m_LastHwSnapshotMs) >= 500ULL || m_LastHwW != frame->width || m_LastHwH != frame->height))
        {
            m_Context->CopySubresourceRegion(m_LastHwTex.Get(), 0, 0, 0, 0, srcTex, subresource, nullptr);
            m_LastHwSnapshotMs = nowMs;
            m_LastHwW = frame->width;
            m_LastHwH = frame->height;
            m_LastHwHdr = srcHdr;
            m_LastHwFullRange = fullRange;
            m_LastHwChromaLocation = chromaLocation;
        }

        const UINT syncInterval = m_Vsync.load() ? 1U : 0U;
        bool presented = false;
        if (canPresentCopy)
        {
            D3D11_TEXTURE2D_DESC copyDesc{};
            m_LastHwTex->GetDesc(&copyDesc);
            presented = RenderYuvShaderLocked(m_LastHwTex.Get(), 0, copyDesc, frame->width, frame->height, srcHdr,
                                              fullRange, chromaLocation, syncInterval, &stats);
        }
        if (!presented && !RenderHwSurfaceLocked(srcTex, subresource, frame->width, frame->height, srcHdr, fullRange,
                                                chromaLocation, syncInterval, &stats))
        {
            return false;
        }

        m_HasLastFrame = true;
        m_LastWasHw = true;
        return true;
    }

    bool ClientVideoDecoder::RenderBgraQuadLocked(int fw, int fh, bool srcHdr, UINT syncInterval,
                                                  const OsmiumClientStats* stats)
    {
        return RenderQuadSrvLocked(m_BgraSrv.Get(), fw, fh, srcHdr, syncInterval, stats);
    }

    D3D11_VIEWPORT ClientVideoDecoder::ComputeVideoViewport(int frameW, int frameH, int quarterTurns) const
    {
        if ((quarterTurns & 1) != 0) std::swap(frameW, frameH);
        const float winW = static_cast<float>(std::max(1, m_WindowWidth));
        const float winH = static_cast<float>(std::max(1, m_WindowHeight));
        const float srcW = static_cast<float>(std::max(1, frameW));
        const float srcH = static_cast<float>(std::max(1, frameH));
        D3D11_VIEWPORT vp{};
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        const int mode = m_DisplayMode.load(std::memory_order_relaxed);
        if (mode == 1 || mode == 5)
        {
            // Stretch: fill the surface, the host aspect is intentionally ignored.
            vp.Width = winW;
            vp.Height = winH;
            vp.TopLeftX = 0.0f;
            vp.TopLeftY = 0.0f;
            return vp;
        }

        const float fit = std::min(winW / srcW, winH / srcH);
        const float zoom = mode == 2 ? 1.0f
            : mode == 3 ? std::max(winW / srcW, winH / srcH)
            : mode == 4 ? std::max(1.0f, fit) : fit;
        vp.Width = srcW * zoom;
        vp.Height = srcH * zoom;
        const float overflowX = std::max(0.0f, vp.Width - winW);
        const float overflowY = std::max(0.0f, vp.Height - winH);
        vp.TopLeftX = (winW - vp.Width - m_ViewPanX.load(std::memory_order_relaxed) * overflowX) * 0.5f;
        vp.TopLeftY = (winH - vp.Height - m_ViewPanY.load(std::memory_order_relaxed) * overflowY) * 0.5f;
        if (mode == 2)
        {
            vp.TopLeftX = std::ceil(vp.TopLeftX - 0.5f);
            vp.TopLeftY = std::ceil(vp.TopLeftY - 0.5f);
        }
        return vp;
    }

    bool ClientVideoDecoder::DrawVideoViewsLocked(const D3D11_VIEWPORT& viewport)
    {
        if (!m_FullViewCb) return false;
        if (!m_RenderDesktopPair || !m_DesktopPairViewsEnabled)
        {
            ID3D11Buffer* view = m_FullViewCb.Get();
            m_Context->VSSetConstantBuffers(0, 1, &view);
            m_Context->RSSetViewports(1, &viewport);
            m_Context->Draw(4, 0);
            return true;
        }
        if (!m_DesktopViewCb) return false;
        ID3D11Buffer* viewBuffer = m_DesktopViewCb.Get();
        m_Context->VSSetConstantBuffers(0, 1, &viewBuffer);
        for (const auto& view : m_DesktopPairViews)
        {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(m_Context->Map(viewBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
            const float source[]{view.sourceX, view.sourceY, view.sourceWidth, view.sourceHeight};
            memcpy(mapped.pData, source, sizeof(source));
            m_Context->Unmap(viewBuffer, 0);
            const D3D11_VIEWPORT destination{view.destinationX * m_WindowWidth, view.destinationY * m_WindowHeight,
                view.destinationWidth * m_WindowWidth, view.destinationHeight * m_WindowHeight, 0.0f, 1.0f};
            m_Context->RSSetViewports(1, &destination);
            m_Context->Draw(4, 0);
        }
        return true;
    }

    bool ClientVideoDecoder::RenderQuadSrvLocked(ID3D11ShaderResourceView* srv, int fw, int fh, bool srcHdr,
                                                 UINT syncInterval, const OsmiumClientStats* stats)
    {
        if (!m_SwapChain || !m_BackbufferRtv || !m_VS || !m_PS || !m_QuadCb || !srv) return false;

        const float bgSdr[4] = {0.043f, 0.051f, 0.071f, 1.0f};
        const float bgHdr[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        m_Context->ClearRenderTargetView(m_BackbufferRtv.Get(), m_SwapChainIsHdr ? bgHdr : bgSdr);
        ID3D11RenderTargetView* rtv = m_BackbufferRtv.Get();
        m_Context->OMSetRenderTargets(1, &rtv, nullptr);

        uint32_t quadMode = 0;
        if (srcHdr && m_SwapChainIsHdr) quadMode = 1U;
        else if (srcHdr && !m_SwapChainIsHdr) quadMode = 2U;
        else if (!srcHdr && m_SwapChainIsHdr) quadMode = 3U;

        const bool pair = m_RenderDesktopPair && m_DesktopPairViewsEnabled;
        const int quarterTurns = pair ? 0 : m_ViewQuarterTurns.load(std::memory_order_relaxed);
        const D3D11_VIEWPORT vp = ComputeVideoViewport(fw, fh, quarterTurns);
        D3D11_MAPPED_SUBRESOURCE cbMap{};
        if (FAILED(m_Context->Map(m_QuadCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap))) return false;
        {
            auto* cb = static_cast<CbQuadData*>(cbMap.pData);
            cb->quadMode = quadMode;
            cb->sdrRefNits = std::clamp(m_ClientSdrWhiteScale * 80.0f, 80.0f, 480.0f);
            const bool tiled = !pair && m_DisplayMode.load(std::memory_order_relaxed) == 5;
            const bool swapAxes = (quarterTurns & 1) != 0;
            cb->tiles[0] = tiled ? vp.Width / (swapAxes ? fh : fw) : 0.0f;
            cb->tiles[1] = tiled ? vp.Height / (swapAxes ? fw : fh) : 0.0f;
            cb->quarterTurns = static_cast<uint32_t>(quarterTurns);
            m_Context->Unmap(m_QuadCb.Get(), 0);
        }

        m_Context->IASetInputLayout(nullptr);
        m_Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        m_Context->VSSetShader(m_VS.Get(), nullptr, 0);
        m_Context->PSSetShader(m_PS.Get(), nullptr, 0);
        ID3D11Buffer* cbPtr = m_QuadCb.Get();
        m_Context->PSSetConstantBuffers(0, 1, &cbPtr);
        m_Context->PSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* samp = m_Sampler.Get();
        m_Context->PSSetSamplers(0, 1, &samp);
        const bool drawn = DrawVideoViewsLocked(vp);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        m_Context->PSSetShaderResources(0, 1, &nullSrv);
        if (!drawn) return false;

        if (stats && !m_IsComposition && m_ShowOverlay.load())
        {
            DrawOverlay(*stats);
        }

        const int32_t syncMode = GetAdvancedTuning().presentSyncMode.load(std::memory_order_relaxed);
        const UINT effectiveSyncInterval = (syncMode == 1) ? 0U : (syncMode == 2 ? 1U : syncInterval);
        const HRESULT presentHr = m_SwapChain->Present(effectiveSyncInterval, 0);
        m_DiagLastPresentHr.store(static_cast<uint32_t>(presentHr), std::memory_order_relaxed);
        if (FAILED(presentHr))
        {
            const uint32_t pf = m_DiagSwapPresentFails.fetch_add(1, std::memory_order_relaxed) + 1;
            if (pf <= 5 || (pf % 60) == 0)
            {
                OSM_LOG_WARN("ClientVideoDecoder SW SwapChain::Present failed: hr=0x%08X (fails=%u, sync=%u)",
                             static_cast<uint32_t>(presentHr), pf, syncInterval);
            }
        }
        else
        {
            m_DiagActualPresents.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    bool ClientVideoDecoder::PresentSoftwareFrame(AVFrame* frame, bool srcHdr, const OsmiumClientStats& stats)
    {
        if (!m_SwapChain || !m_BackbufferRtv || !m_VS || !m_PS) return false;

        int fw = frame->width;
        int fh = frame->height;
        auto fmt = static_cast<AVPixelFormat>(frame->format);
        int srcRange = (frame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        int srcHdrInt = srcHdr ? 1 : 0;
        AVPixelFormat dstSwsFmt = srcHdr ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_BGRA;
        DXGI_FORMAT dstTexFmt = srcHdr ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

        if (!m_SwsCtx || m_SwsW != fw || m_SwsH != fh || m_SwsSrcFmt != fmt ||
            m_SwsSrcRange != srcRange || m_SwsSrcHdr != srcHdrInt)
        {
            if (m_SwsCtx) sws_freeContext(m_SwsCtx);
            m_SwsCtx = sws_getContext(fw, fh, fmt, fw, fh, dstSwsFmt, SWS_POINT, nullptr, nullptr, nullptr);
            if (m_SwsCtx)
            {
                const int* coeff = sws_getCoefficients(srcHdr ? SWS_CS_BT2020 : SWS_CS_ITU709);
                sws_setColorspaceDetails(m_SwsCtx, coeff, srcRange, coeff, 1, 0, 1 << 16, 1 << 16);
            }
            m_SwsW = fw;
            m_SwsH = fh;
            m_SwsSrcFmt = fmt;
            m_SwsSrcRange = srcRange;
            m_SwsSrcHdr = srcHdrInt;
        }
        if (!m_SwsCtx) return false;

        if (!m_BgraTex || m_BgraTexFmt != dstTexFmt || m_BgraTexW != fw || m_BgraTexH != fh)
        {
            m_BgraSrv.Reset();
            m_BgraTex.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(fw);
            td.Height = static_cast<UINT>(fh);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = dstTexFmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DYNAMIC;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(m_Device->CreateTexture2D(&td, nullptr, &m_BgraTex)) ||
                FAILED(m_Device->CreateShaderResourceView(m_BgraTex.Get(), nullptr, &m_BgraSrv)))
            {
                m_BgraTexFmt = DXGI_FORMAT_UNKNOWN;
                return false;
            }
            m_BgraTexFmt = dstTexFmt;
            m_BgraTexW = fw;
            m_BgraTexH = fh;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_Context->Map(m_BgraTex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        uint8_t* dstSlices[4] = {static_cast<uint8_t*>(mapped.pData), nullptr, nullptr, nullptr};
        int dstLinesizes[4] = {static_cast<int>(mapped.RowPitch), 0, 0, 0};
        const int rows = sws_scale(m_SwsCtx, frame->data, frame->linesize, 0, fh, dstSlices, dstLinesizes);
        m_Context->Unmap(m_BgraTex.Get(), 0);
        if (rows != fh) return false;

        const UINT syncInterval = m_Vsync.load() ? 1U : 0U;
        if (!RenderBgraQuadLocked(fw, fh, srcHdr, syncInterval, &stats))
        {
            return false;
        }
        m_HasLastFrame = true;
        m_LastWasHw = false;
        return true;
    }

    void ClientVideoDecoder::DrawOverlay(const OsmiumClientStats& stats)
    {
        if (!m_D2DFactory || !m_TextFormat || !m_SwapChain) return;

        if (!m_D2DRenderTarget)
        {
            ComPtr<IDXGISurface> surface;
            if (FAILED(m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) return;
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (FAILED(m_D2DFactory->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &m_D2DRenderTarget)))
            {
                return;
            }
            m_D2DRenderTarget->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.78f), &m_BgBrush);
            m_D2DRenderTarget->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.85f, 1.0f, 1.0f), &m_TextBrush);
        }

        if (!m_D2DRenderTarget || !m_BgBrush || !m_TextBrush) return;

        const wchar_t* routeLabel =
            stats.transportRoute == 1 ? L"LAN IPv4" : (stats.transportRoute == 2 ? L"IPv6" : L"Direct");
        wchar_t hud[512];
        swprintf_s(
            hud,
            L"Osmium Stream  |  %dx%d  %.1f FPS  |  %.2f Mbps\n"
            L"Decoder: %S (%S)  |  Decode: %.2f ms  |  RTT: %u ms\n"
            L"Transport: %s (%S)  |  Dropped: %u  |  Ctrl+Alt+Shift+Q Exit",
            stats.videoWidth, stats.videoHeight, stats.fps, stats.bitrateMbps,
            m_CodecName.c_str(), m_DecoderName.c_str(), stats.decodeLatencyMs, stats.rttMs,
            routeLabel, stats.peerEndpoint, stats.droppedFrames);

        m_D2DRenderTarget->BeginDraw();
        D2D1_ROUNDED_RECT bgRect = D2D1::RoundedRect(D2D1::RectF(14.0f, 14.0f, 590.0f, 78.0f), 8.0f, 8.0f);
        m_D2DRenderTarget->FillRoundedRectangle(&bgRect, m_BgBrush.Get());
        D2D1_RECT_F textRect = D2D1::RectF(24.0f, 20.0f, 582.0f, 74.0f);
        m_D2DRenderTarget->DrawTextW(hud, static_cast<UINT32>(wcslen(hud)), m_TextFormat.Get(), &textRect,
                                     m_TextBrush.Get());
        m_D2DRenderTarget->EndDraw();
    }

    void ClientVideoDecoder::UpdateOverlayStats(const OsmiumClientStats&)
    {
    }

    ClientVideoDecoder::DiagStats ClientVideoDecoder::GetDiagStats() const
    {
        DiagStats d{};
        d.needsKeyRejects = m_DiagNeedsKeyRejects.load(std::memory_order_relaxed);
        d.sendPktErrors = m_DiagSendPktErrors.load(std::memory_order_relaxed);
        d.recvFrameErrors = m_DiagRecvFrameErrors.load(std::memory_order_relaxed);
        d.eagainNoOutputs = m_DiagEagainNoOutputs.load(std::memory_order_relaxed);
        d.flushes = m_DiagFlushes.load(std::memory_order_relaxed);
        d.actualPresents = m_DiagActualPresents.load(std::memory_order_relaxed);
        d.presentHwFails = m_DiagPresentHwFails.load(std::memory_order_relaxed);
        d.presentSwFails = m_DiagPresentSwFails.load(std::memory_order_relaxed);
        d.swapPresentFails = m_DiagSwapPresentFails.load(std::memory_order_relaxed);
        d.lastSendErr = m_DiagLastSendErr.load(std::memory_order_relaxed);
        d.lastRecvErr = m_DiagLastRecvErr.load(std::memory_order_relaxed);
        d.lastPresentHr = m_DiagLastPresentHr.load(std::memory_order_relaxed);
        d.lastResizeHr = m_DiagLastResizeHr.load(std::memory_order_relaxed);
        d.needsKeyframeNow = m_DiagNeedsKeyframe.load(std::memory_order_relaxed);
        return d;
    }
}
