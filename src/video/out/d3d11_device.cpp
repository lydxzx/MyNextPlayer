// D3D11 设备、显示能力探测与交换链（自 d3d11_renderer.cpp 迁出）。
// 直采复用解码器设备；CPU 帧没有共享对象时才自建设备。
#ifdef _WIN32

#include "d3d11_renderer_internal.h"
#include "core/config/mnp_env.h"
#include "pipeline/startup_probe.h"
#include "util/log.h"
#include "video/out/win_vsync_trace.h"

#include <cstdio>
#include <cstring>
#include <iostream>

// d3d11_renderer_internal.h 已先包含 D3D11 头，避免 extern "C" 内的 C++ 重载冲突。
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
}

namespace {

int build_resources(D3D11Backend* b) {
    // 【启动分段打点·B8-11】只加一次性 tick，不改语义/顺序。三段分别给：
    //   res_state0→res_state1 = 采样器 + 两个 cbuffer 状态对象创建；
    //   res_compile0→res_compile1 = D3DCompile/CreateShader（命中缓存则跳过编译）；
    //   res_layer0→res_layer1 = 覆盖层 blend/rasterizer 状态对象。
    // 段耗时 = 相邻两 tick 的累计 ms 差；探针默认关闭，生产零开销。
    mnpStartupProbeTick("res_state0");
    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = (UINT)(((sizeof(PsParams) + 15) / 16) * 16);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC sbd;
    memset(&sbd, 0, sizeof(sbd));
    sbd.ByteWidth = 16;                      // 一个 float4（字幕颜色 rgb，a 不用）
    sbd.Usage = D3D11_USAGE_DEFAULT;
    sbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const bool ok = SUCCEEDED(b->dev->CreateSamplerState(&sd, &b->samp)) &&
                    SUCCEEDED(b->dev->CreateBuffer(&cbd, nullptr, &b->cb)) &&
                    SUCCEEDED(b->dev->CreateBuffer(&sbd, nullptr, &b->sub_cb));
    mnpStartupProbeTick("res_state1");
    dxbc_init(b);                       // 目录/开关在这里定，不进 compile_shaders 的计时
    mnpStartupProbeTick("res_compile0");
    const bool ok2 = ok && compile_shaders(b);
    mnpStartupProbeTick("res_compile1");
    mnpStartupProbeTick("res_layer0");
    const bool ok_final = ok2 && (build_layer_state(b) == 0);
    mnpStartupProbeTick("res_layer1");
    if (!ok_final) {
        MNP_LOGE_ERR("D3D11", "backend.resources_failed reason=shader_or_layer_state action=fallback_gl");
        b->failed = true;
    } else {
        b->resources_ready = true;   // 只有这条路才允许报"覆盖层不可用"
    }
    return ok_final ? 0 : -1;
}

void query_adapter(D3D11Backend* b) {
    IDXGIDevice* xd = nullptr;
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || !xd) return;
    IDXGIAdapter* ba = nullptr;
    if (SUCCEEDED(xd->GetAdapter(&ba)) && ba) {
        IDXGIAdapter1* a1 = nullptr;
        if (SUCCEEDED(ba->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&a1)) && a1) {
            DXGI_ADAPTER_DESC1 ad;
            memset(&ad, 0, sizeof(ad));
            if (SUCCEEDED(a1->GetDesc1(&ad))) {
                char nm[128] = { 0 };
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, nm,
                                    (int)sizeof(nm), nullptr, nullptr);
                b->adapter_name = nm;
            }
            a1->Release();
        }
        ba->Release();
    }
    xd->Release();
}

// 显示 HDR 能力探测：HDR 直通的前提是**显示器输出**支持 HDR10
// （DXGI ColorSpace = RGB_FULL/STUDIO_G2084_NONE_P2020）。探测本身是只读的，
// 结果必须说出来——"HDR 没生效"与"显示器不支持"在日志里不能长得一样。
void log_display_hdr_caps(D3D11Backend* b, IDXGIAdapter* ad) {
    if (!b || !ad || b->hdr_caps_logged) return;
    b->hdr_caps_logged = 1;
    // 选包含窗口中心的输出（多显示器时输出 0 未必是当前这块屏）；找不到才退回 0
    IDXGIOutput* out = nullptr;
    {
        POINT pt = {0, 0};
        RECT wr;
        if (b->hwnd && GetClientRect(b->hwnd, &wr)) {
            pt.x = (wr.left + wr.right) / 2;
            pt.y = (wr.top + wr.bottom) / 2;
            ClientToScreen(b->hwnd, &pt);
        }
        for (UINT oi = 0;; ++oi) {
            IDXGIOutput* o = nullptr;
            if (ad->EnumOutputs(oi, &o) != S_OK || !o) break;
            DXGI_OUTPUT_DESC d;
            memset(&d, 0, sizeof(d));
            if (SUCCEEDED(o->GetDesc(&d)) && PtInRect(&d.DesktopCoordinates, pt)) {
                out = o;
                break;
            }
            o->Release();
        }
        if (!out && FAILED(ad->EnumOutputs(0, &out))) out = nullptr;
    }
    if (!out) {
        MNP_LOGW_ERR("D3D11", "display.hdr_probe_no_output action=assume_sdr");
        return;
    }
    DXGI_OUTPUT_DESC od;
    memset(&od, 0, sizeof(od));
    char name[64] = {0};
    if (SUCCEEDED(out->GetDesc(&od))) {
        WideCharToMultiByte(CP_UTF8, 0, od.DeviceName, -1, name, sizeof(name) - 1, nullptr, nullptr);
    }
    int cs = -1, hdr = 0;
    float maxL = 0.0f, minL = 0.0f;
    UINT bpc = 0;
    IDXGIOutput6* o6 = nullptr;
    if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), (void**)&o6)) && o6) {
        DXGI_OUTPUT_DESC1 d;
        memset(&d, 0, sizeof(d));
        if (SUCCEEDED(o6->GetDesc1(&d))) {
            cs = (int)d.ColorSpace;
            maxL = d.MaxLuminance;
            minL = d.MinLuminance;
            bpc = d.BitsPerColor;
            hdr = (d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                   d.ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020) ? 1 : 0;
        }
        o6->Release();
    }
    b->display_hdr_capable = hdr;
    MNP_LOGI_OUT("D3D11", "display.hdr_caps name=%s colorspace=%d max_lum=%.0f min_lum=%.4f "
                 "bits_per_color=%u hdr10=%s action=tone_map_sdr",
                 name[0] ? name : "?", cs, maxL, minL, (unsigned)bpc, hdr ? "yes" : "no");
    out->Release();
}

int ensure_swapchain_impl(D3D11Backend* b, int w, int h) {
    if (b->swap && b->swap_w == w && b->swap_h == h) return 0;
    // 同尺寸刚失败过 ⇒ 退避 250ms 再试（拖拽中尺寸每帧变化时，
    // 这里只会拦"同一个尺寸反复失败"的情况）。失败不再永久禁用后端。
    {
        const unsigned long long now = GetTickCount64();
        if (b->swap_fail_w == w && b->swap_fail_h == h &&
            now - b->swap_fail_tick_ms < 250) {
            return -1;
        }
        b->swap_fail_w = w;
        b->swap_fail_h = h;
        b->swap_fail_tick_ms = now;
    }
    if (b->rtv) { b->rtv->Release(); b->rtv = nullptr; }
    if (b->swap) { b->swap->Release(); b->swap = nullptr; }

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev))) return -1;
    IDXGIAdapter* ad = nullptr;
    HRESULT hr = dxgi_dev->GetAdapter(&ad);
    dxgi_dev->Release();
    if (FAILED(hr) || !ad) return -1;
    // 先探显示能力（只读），再建交换链：直通/降级的分支必须有依据
    log_display_hdr_caps(b, ad);
    IDXGIFactory2* f2 = nullptr;
    hr = ad->GetParent(__uuidof(IDXGIFactory2), (void**)&f2);
    ad->Release();
    if (FAILED(hr) || !f2) return -1;

    DXGI_SWAP_CHAIN_DESC1 sc;
    memset(&sc, 0, sizeof(sc));
    sc.Width = (UINT)w;
    sc.Height = (UINT)h;
    const bool want10 = b->hdr_passthrough_req &&
                        (b->display_hdr_capable || b->hdr_force_capable);
    if (b->hdr_passthrough_req && !b->display_hdr_capable && !b->hdr_force_capable) {
        MNP_LOGW_ERR("D3D11", "hdr.passthrough_denied reason=display_no_hdr10 action=tone_map_sdr");
    }
    sc.Format = want10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 2;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    // 可选：向 DXGI 要一个"上一帧已经上屏"的事件句柄。默认关（现状是
    // `Present(1,0)` 实测 0.4ms 就返回，上屏那 0~16.2ms 在 CPU 侧不可见，见 #97-a）。
    // **带该标志建不起来必须退回不带的那条路**：实验开关不许把播放弄没（黑屏比少一个
    // 锚点严重得多），而且退回要说出来——静默退回会让人以为量的是开启态。
    // 等到的那一刻＝"上一帧已送到显示"，是 #97-a 缺的那个锚点；同时把队列深度限成 1 帧，
    // 让 Present(1,0) 真的等到 vblank（不限的话 DXGI 可以在队列里提前收下，Present 立刻返回）。
    // #97-b 当时判它"对 A-V 残差无收益"
    // 是对的，但那场测量里没有确定性节拍。有了节拍之后它的角色变了：节拍器只能保证
    // **相邻两帧之间隔整数格**，保证不了"格子的第几相位"（锚点取自任意一个 now）。
    // 相位不对齐时 present 恰好贴着边界 ⇒ 醒来抖动 ±1.5ms 就翻面。实测同一个二进制、
    // 同一配置跑 8 场：节拍器+1ms 定时器 = 6 场 0~3.4%、**2 场 23.9%/39.7%**（双峰＝
    // 相位抽签）；加上本开关 = 8 场最差 5.97%、没有崩塌。所以它不是"另一种等待"，
    // 是把栅格相位钉住的那一颗螺丝。
    // 代价与退路：驱动若不再翻帧（最小化/睡眠），每次等待会走满 200ms 超时 ⇒ 画面变慢
    // 但不停；首帧看门狗与 `MNP_VSYNC_WAIT=0` 是两条出口。
    static const bool vsync_wait_req = [] {
        const char* s = mnp_env("MNP_VSYNC_WAIT");
        return !(s && s[0] == '0');
    }();
    sc.Flags = vsync_wait_req ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
    // two attempts: build the requested format (10-bit HDR10) first; if the
    // color space is not accepted, destroy it and rebuild BGRA8 (never keep 10-bit while
    // pretending SDR: SDR content would look dark on an HDR desktop).
    b->swap_10bit = 0;
    b->swap_hdr10 = 0;
    b->hdr_passthrough_active = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        sc.Format = (attempt == 0) ? (want10 ? DXGI_FORMAT_R10G10B10A2_UNORM
                                             : DXGI_FORMAT_B8G8R8A8_UNORM)
                                   : DXGI_FORMAT_B8G8R8A8_UNORM;
        hr = f2->CreateSwapChainForHwnd(b->dev, b->hwnd, &sc, nullptr, nullptr, &b->swap);
        if (FAILED(hr) && sc.Flags) {
            MNP_LOGW_ERR("D3D11", "swapchain.waitable_failed hr=0x%08lx action=retry_without_waitable",
                         (unsigned long)hr);
            sc.Flags = 0;
            hr = f2->CreateSwapChainForHwnd(b->dev, b->hwnd, &sc, nullptr, nullptr, &b->swap);
        }
        if (FAILED(hr) || !b->swap) {
            if (b->swap) { b->swap->Release(); b->swap = nullptr; }
            if (attempt == 0 && want10) {
                MNP_LOGW_ERR("D3D11", "swapchain.create_failed fmt=10bit action=fallback_bgra8");
                continue;
            }
            break;
        }
        if (sc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) break;
        IDXGISwapChain3* sc3 = nullptr;
        bool ok = false;
        UINT support = 0;
        if (SUCCEEDED(b->swap->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
            sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
            const bool can = (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0;
            HRESULT cs_hr = can ? sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                                : E_FAIL;
            if (SUCCEEDED(cs_hr)) {
                ok = true;
                b->swap_10bit = 1;
                b->swap_hdr10 = 1;
                b->hdr_passthrough_active = 1;
                MNP_LOGI_OUT("D3D11", "hdr.passthrough_active fmt=R10G10B10A2 colorspace=hdr10 "
                             "display_capable=%d forced=%d",
                             b->display_hdr_capable, b->hdr_force_capable);
            } else {
                MNP_LOGW_ERR("D3D11", "hdr.colorspace_rejected support=0x%x action=fallback_sdr",
                             support);
            }
            sc3->Release();
        } else {
            MNP_LOGW_ERR("D3D11", "swapchain.swapchain3_unavailable action=fallback_sdr");
        }
        if (ok) break;
        b->swap->Release();
        b->swap = nullptr;
    }
    f2->Release();
    if (FAILED(hr) || !b->swap) {
        // 可重试失败：只丢这一帧。日志 1s 节流，避免拖拽期间刷屏。
        const unsigned long long now = GetTickCount64();
        if (now - b->swap_fail_log_ms >= 1000) {
            b->swap_fail_log_ms = now;
            MNP_LOGW_ERR("D3D11", "swapchain.create_failed hr=0x%08lx w=%d h=%d action=drop_frame_retry",
                         (unsigned long)hr, w, h);
        }
        return -1;
    }
    ID3D11Texture2D* back = nullptr;
    if (FAILED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back)
        return -1;
    hr = b->dev->CreateRenderTargetView(back, nullptr, &b->rtv);
    back->Release();
    if (FAILED(hr)) return -1;
    b->swap_w = w;
    b->swap_h = h;
    b->swap_fail_w = 0;   // 重建成功：清掉退避记录
    b->swap_fail_h = 0;
    // 等到的那一刻＝"上一帧已送到显示"，是 #97-a 缺的那个锚点；同时把队列深度限成 1 帧，
    // 让 Present(1,0) 真的等到 vblank（不限的话 DXGI 可以在队列里提前收下，Present 立刻返回）。
    b->vsync_wait = nullptr;
    if (sc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(b->swap->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(1);
            b->vsync_wait = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
    }
    const long long gns = d3d_vsync_ns(nullptr);
    MNP_LOGD_OUT("D3D11", "交换链就绪 %dx%d FLIP_DISCARD vsync等待=%s 栅格=%.4fms%s", w, h,
                 b->vsync_wait ? "开(waitable,maxlatency=1)"
                               : "关(MNP_VSYNC_WAIT=0，或建链失败已退回)",
                 gns / 1e6, gns ? "" : "(DWM 拿不到，未知)");
    return 0;
}

}  // namespace

// 第一帧才拿得到 hw_frames_ctx ⇒ 设备、着色器、采样器都在这里建。
int attach_decoder_device(D3D11Backend* b, AVFrame* f) {
    if (b->failed) return -1;
    if (b->dev) return 0;
    if (!f->hw_frames_ctx) {
        MNP_LOGE_ERR("D3D11", "frame.no_hw_frames_ctx reason=cannot_reuse_decoder_device");
        b->failed = true;
        return -1;
    }
    AVHWFramesContext* fw = (AVHWFramesContext*)f->hw_frames_ctx->data;
    AVHWDeviceContext* dc = fw->device_ctx;
    if (!dc || dc->type != AV_HWDEVICE_TYPE_D3D11VA || !dc->hwctx) {
        MNP_LOGE_ERR("D3D11", "frame.hw_device_type_mismatch expected=D3D11VA action=fallback");
        b->failed = true;
        return -1;
    }
    const AVPixelFormat swf = fw->sw_format;
    if (swf != AV_PIX_FMT_NV12 && swf != AV_PIX_FMT_P010LE && swf != AV_PIX_FMT_P010BE) {
        MNP_LOGE_ERR("D3D11", "frame.sw_format_rejected fmt=%s whitelist=NV12,P010 action=fallback",
                     av_get_pix_fmt_name(swf));
        b->failed = true;
        return -1;
    }
    AVD3D11VADeviceContext* dh = (AVD3D11VADeviceContext*)dc->hwctx;
    if (!dh->device) { b->failed = true; return -1; }

    if (dh->lock) dh->lock(dh->lock_ctx);
    b->dev = dh->device;
    b->dev->AddRef();
    // NV12/P010 的 plane 要经 **CreateShaderResourceView1**（带 PlaneSlice 的 _DESC1）
    // 才能选到；老 D3D11_TEX2D_ARRAY_SRV 根本没有这个字段。这个方法挂在
    // **ID3D11Device3**（不是 Device1 —— 编译期撞过）上。拿不到就是这条路走不通
    // ⇒ 明确失败并交回上层降级，不做"试试看不带 plane 行不行"。
    if (FAILED(b->dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&b->dev3)) || !b->dev3) {
        b->dev3 = nullptr;
        if (dh->unlock) dh->unlock(dh->lock_ctx);
        MNP_LOGE_ERR("D3D11", "device.no_id3d11device3 reason=planeslice_srv_unavailable action=fallback_gl");
        b->failed = true;
        return -1;
    }
    b->dev->GetImmediateContext(&b->ctx);
    // 解码线程与本线程共用同一个 immediate context ⇒ 必须开保护
    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(b->ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    b->ten_bit = (swf == AV_PIX_FMT_P010LE || swf == AV_PIX_FMT_P010BE);
    b->uv_swap = (swf == AV_PIX_FMT_NV21);
    if (dh->unlock) dh->unlock(dh->lock_ctx);
    {   // 【启动分段计时】解码器设备链接完成（锁/AddRef/QI/上下文/多线程保护），与 build_resources 定界
        static bool t_link = false;
        if (!t_link) { t_link = true; mnpStartupProbeTick("hw_dev_linked"); }
    }
    if (build_resources(b) != 0) { b->failed = true; return -1; }
    query_adapter(b);
    MNP_LOGD_OUT("D3D11", "后端就绪：复用解码器设备，sw_format=%s ten_bit=%d pool=%d",
                 av_get_pix_fmt_name(swf), (int)b->ten_bit, fw->initial_pool_size);
    return 0;
}

// 【软解 / 降级帧路径】没有解码器设备可复用时要自建一个。
// "不自建设备"那条规矩管的是**直采**（跨设备共享就是那类"解码卡即渲染卡"
// 静默画错的根因）；CPU 帧没有共享对象，不建设备就连这一帧都画不出来。
int ensure_own_device(D3D11Backend* b) {
    if (b->failed) return -1;
    if (b->dev) return 0;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;   // 交换链是 B8G8R8，必须带
    ID3D11Device* dev = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &b->ctx);
    if (FAILED(hr) || !dev) {
        MNP_LOGE_ERR("D3D11", "device.create_failed hr=0x%08lx action=backend_unavailable",
                     (unsigned long)hr);
        b->failed = true;
        return -1;
    }
    b->dev = dev;
    if (FAILED(b->dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&b->dev3)) || !b->dev3) {
        b->dev3 = nullptr;   // 自建纹理非平面，PlaneSlice 用不上；直采另有报错
    }
    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(b->ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    if (build_resources(b) != 0) return -1;
    query_adapter(b);
    MNP_LOGI_OUT("D3D11", "device.self_built_ready path=cpu_frames adapter=%s",
                 b->adapter_name.empty() ? "(未知)" : b->adapter_name.c_str());
    return 0;
}

// 合成栅格周期（纳秒），拿不到返回 0。
// 为什么非得问 DWM：#103 之后想把"每帧停 2 还是 3 个 vsync"变成确定排布，第一件事
// 是要有一个**权威**的栅格周期。三条不行的路：
//   · EnumDisplaySettings 的 dmDisplayFrequency 是**整数**（59/60），差 0.003Hz 就是
//     每 40s 差 0.12 帧——比我们要测的不规则性还大；
//   · 从观测到的帧间隔里"拟合"栅格：本轮实测拟合出 16.075ms（62.2Hz），一个不存在的
//     刷新率——两簇数据任何周期都能拟合上，这是假栅格，据此算出的"错位 48%"不可用；
//   · 标称值写死：换屏幕/换刷新率就错。
// DWM 的 rateRefresh 是有理数（UNSIGNED_RATIO{uiNumerator,uiDenominator}，
// 值就是 Hz），正是合成节拍本身。
long long d3d_vsync_ns(void* /*vctx*/) {
    // 实现搬到 win_vsync_trace.cpp：GL/Vulkan 也用同一个 DWM 合成周期（B-4），
    // 两后端问到的必须是同一个数，否则"换后端节拍就变"会变成新的测量陷阱。
    return mnp_win_vsync_ns(nullptr);
}

// 显示 ICC 探测（只读）：Windows 的 SDR 桌面默认按 sRGB 假设合成，
// 窗口应用不做色彩管理。这里只回答两件事：有没有绑定 ICC、它是不是非 sRGB 的矩阵/TRC 档
// （后者才值得做"ICC → 目标色域"一步；没有 profile 或就是 sRGB 时任何变换都是空转）。
void log_display_icc(D3D11Backend* b) {
    if (!b || !b->hwnd || b->icc_logged) return;
    b->icc_logged = 1;
    HDC dc = GetDC(b->hwnd);
    if (!dc) {
        MNP_LOGW_ERR("D3D11", "icc.probe_failed step=GetDC action=skip_transform");
        return;
    }
    char path[MAX_PATH] = {0};
    DWORD n = (DWORD)sizeof(path);
    int have = 0;
    if (GetICMProfileA(dc, &n, path)) {
        char desc[128] = {0};
        FILE* f = fopen(path, "rb");
        int mntr = 0, xyz = 0, trc = 0;
        if (f) {
            unsigned char hdr[128];
            if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && hdr[36] == 'a' && hdr[37] == 'c') {
                // 只做**类型判定**：矩阵/TRC 档才有一致的 rXYZ/gXYZ/bXYZ + rTRC/gTRC/bTRC。
                // 偏移纪律：128 字节头之后是 4 字节 tag 数，条目从 132 开始（不是 128）。
                unsigned char cnt[4];
                unsigned long ntags = 0;
                if (fread(cnt, 1, 4, f) == 4) {
                    ntags = (unsigned long)cnt[0]<<24 | cnt[1]<<16 | cnt[2]<<8 | cnt[3];
                }
                if (ntags > 200) ntags = 200;
                unsigned char tag[12];
                for (unsigned long ti = 0; ti < ntags && fread(tag, 1, sizeof(tag), f) == sizeof(tag); ++ti) {
                    if (tag[0]=='r'&&tag[1]=='X'&&tag[2]=='Y'&&tag[3]=='Z') xyz++;
                    else if (tag[0]=='r'&&tag[1]=='T'&&tag[2]=='R'&&tag[3]=='C') trc++;
                    else if (tag[0]=='m'&&tag[1]=='n'&&tag[2]=='t'&&tag[3]=='r') mntr++;
                    else if (tag[0]=='d'&&tag[1]=='e'&&tag[2]=='s'&&tag[3]=='c') {
                        unsigned long off = (unsigned long)tag[4]<<24 | tag[5]<<16 | tag[6]<<8 | tag[7];
                        unsigned long sz  = (unsigned long)tag[8]<<24 | tag[9]<<16 | tag[10]<<8 | tag[11];
                        long back = ftell(f);
                        if (sz > 12 && sz < 200) {
                            unsigned char d[200];
                            fseek(f, (long)off, SEEK_SET);
                            if (fread(d, 1, sz, f) == sz) {
                                if (d[8]=='d' && d[9]=='e' && d[10]=='s' && d[11]=='c') {
                                    unsigned long alen = (unsigned long)d[12]<<24 | d[13]<<16 | d[14]<<8 | d[15];
                                    if (alen > 0 && alen < 120) {
                                        memcpy(desc, d + 16, alen);
                                        desc[alen] = 0;
                                    }
                                } else if (sz > 16) {
                                    unsigned long alen = (unsigned long)d[8]<<24 | d[9]<<16 | d[10]<<8 | d[11];
                                    if (alen > 0 && alen < 120) {
                                        memcpy(desc, d + 12, alen);
                                        desc[alen] = 0;
                                    }
                                }
                            }
                        }
                        fseek(f, back, SEEK_SET);
                    }
                }
            }
            fclose(f);
            have = 1;
        }
        MNP_LOGI_OUT("D3D11", "icc.profile path=%s desc=\"%s\" matrix_trc=%s mntr=%d xyz=%d trc=%d action=%s",
               path, desc[0] ? desc : "?",
               (xyz >= 3 && trc >= 3) ? "yes" : "no",
               mntr, xyz, trc,
               (xyz >= 3 && trc >= 3) ? "available_not_enabled" : "skip_transform");
    } else {
        MNP_LOGW_ERR("D3D11", "icc.probe_failed step=GetICMProfile reason=no_bound_profile action=assume_srgb");
    }
    if (!have && path[0]) MNP_LOGW_ERR("D3D11", "icc.profile_unreadable action=skip_transform");
    ReleaseDC(b->hwnd, dc);
}

int ensure_swapchain(D3D11Backend* b, int w, int h) {
    return ensure_swapchain_impl(b, w, h);
}

#endif  // _WIN32
