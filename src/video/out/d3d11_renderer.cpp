// =====================================================================
// Direct3D11 渲染后端 —— 解码与渲染同一个 API
//
// 为什么要它（边界见相关记录，别读成"CPU 打赢 mpv"）：本机 mpv 默认走 gpu+d3d11
// （解码渲染同 API、纹理直接绑）总 CPU 4.7%，而我们 D3D11VA 解码 + GL 渲染要
// 9.8~11.3%；把 mpv 也按到同一条跨 API 路径（`--gpu-api=opengl`）它要 26~27%。
// ⇒ 那 ~5 个点是**跨 API 共享的结构性成本**，唯一能拿回它的路是别再跨 API。
// 本文件做的事：用**帧自带的那个设备**（`AVFrame->hw_frames_ctx`）给解码纹理建
// 平面 SRV 直接采样，画到 DXGI 交换链上——没有 WGL、没有 keyed mutex、
// 没有每帧一次全屏拷贝，也就不需要 `d3d11_interop.cpp` 那套厂商相关的脆弱面。
//
// 三处"猜了就等于埋雷"的地方，都按证据写：
// ① **直采路径不自建设备**。FFmpeg 的 D3D11VA 设备已在解码侧建好
//    （`AVD3D11VADeviceContext.device`）。换成自己的设备就又引入跨设备共享，
// 而且"解码卡即渲染卡"（那类静默画错的根因）就由构造保证了。
//    例外：软解帧/降级帧没有共享对象，这时自建设备是**正确**的（见 ensure_own_device）
//    ——不然 `--backend d3d11` 遇到软解就是一窗黑。
//  ② **平面/切片索引按实测定**（原 MNP_D3D11_PLANE_MODE 开关已删，开关的使命完成了）：
// D3D11VA 的纹理是 Texture2DArray（实测 1920x1088、array=24、DXGI 格式 103=NV12、
//    BindFlags=0x208）。两种候选里
//      · 候选①（现采用）`FirstArraySlice=帧切片号, PlaneSlice=平面号` ⇒ 出图，
//        且与 GL 路径**同 pts 比色**在 9 根色条内部逐字节一致
// （bench/tools/ppm_bars.py，见相关记录）；
//      · 候选② `PlaneSlice=平面*array_size+切片` ⇒ CreateShaderResourceView1
//        直接失败（"平面 SRV 创建失败 plane_mode=1"），连"颜色不对"都不是。
//    留开关就是留一个"另一个值也许能用"的假悬念 ⇒ 删。
// ③ **像素格式白名单**：只认 sw_format ∈ {NV12, P010LE, P010BE}；其余一律
//    init 失败 ⇒ 上层回退，不猜。
//
// 覆盖层（字幕/OSD/进度条/频谱）本阶段**不画**，并且明确打一行说明——
// 画不出来的东西必须让人看得见它不存在（静默最贵）。
// =====================================================================

#include "gpu_api.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "util/detached_thread.h"
#include "platform/mnp_gl_host.h"
#include "d3d11_renderer_internal.h"

#ifdef _WIN32

#include <windows.h>
#include <d3d11_1.h>   // 11.1 接口基线
#include <d3d11_3.h>   // ID3D11Device3::CreateShaderResourceView1 + D3D11_SHADER_RESOURCE_VIEW_DESC1（带 PlaneSlice 的那一版）
#include <d3d11_4.h>   // ID3D11Multithread
#include <dxgi1_3.h>
#include <dxgi1_6.h>   // IDXGIOutput6::GetDesc1（显示 HDR 能力探测）
#include <dwmapi.h>    // DwmGetCompositionTimingInfo：拿**精确**合成栅格周期
#include "video/out/present_sync.h" // 提交↔vblank 配对
#include "video/out/peak_estimator.h" // HDR 峰值估计（probe + 直方图）
#include "video/out/win_vsync_trace.h"   // DWM 栅格实现与 GL/Vulkan 共用

#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <atomic>
#include <memory>
#include <thread>
#include "pipeline/startup_probe.h"  // 首帧分解打点（只在 MNP_STARTUP_PROFILE 下打印）
#include <cstring>
#include <iostream>

// FFmpeg 公共头没有 extern "C" 保护，仓库惯例是自行包住（见 hwdecoder.cpp），
// 否则 av_get_pix_fmt_name 会按 C++ 名字去找 ⇒ 链接期 LNK2019。
// 顺序有讲究：上面的 d3d11_*.h 必须**先**包含——hwcontext_d3d11va.h 自己会拉
// d3d11.h，而里面有 C++ 运算符重载，落在 extern "C" 块里直接 C2733；先包含一次
// 让它的 include guard 生效，块内那次 include 就成了空操作。
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>   // av_get_pix_fmt_name（把 sw_format 打成可读名字，别让人猜）
#include <ass/ass.h>             // ASS_Image 定义（字幕链表的形状）
}

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace {

// ── HLSL：无顶点输入的全屏三角形 + 双平面采样 ──────────────────────
// SRV 里 ArraySize=1 ⇒ 着色器那边数组维只剩一个元素，切片号恒 0。
//
// 【为什么用 cbuffer + 三行 float4，不用 ConstantBuffer<T> / float3x3】
//  ① FXC 在本机（Win11 自带 d3dcompiler_47）对 `ConstantBuffer<CbData>` 直接
//    X3000 语法错误——首帧实测；`cbuffer` 块所有版本都吃。
//  ② HLSL 里一个 float3x3 **按行补齐到 16 字节**（占 48 字节），而 C++ 侧
//    9 个连续 float 只有 36 字节 ⇒ 布局错位，矩阵会静默读到 padding。
//    显式三行 float4 把布局写死，两边一字节不差。


// ── 小工具 ─────────────────────────────────────────────────────────





// 平面/切片索引（候选与实测结论见文件头 ②）
HRESULT make_plane_srv_impl(D3D11Backend* b, ID3D11Texture2D* tex, int slice, int plane,
                       DXGI_FORMAT fmt, ID3D11ShaderResourceView** out) {
    if (!b->dev3) return E_NOINTERFACE;
    D3D11_SHADER_RESOURCE_VIEW_DESC1 d;
    memset(&d, 0, sizeof(d));
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray.MostDetailedMip = 0;
    d.Texture2DArray.MipLevels = 1;
    d.Texture2DArray.ArraySize = 1;
    // 一个 surface = 一个 array slice；NV12/P010 的两个平面走 PlaneSlice 选。
    // 这是实测定的（文件头 ②），不是猜的——另一种编法连 SRV 都建不出来。
    d.Texture2DArray.FirstArraySlice = (UINT)slice;
    d.Texture2DArray.PlaneSlice = (UINT)plane;
    // 输出接口只要 base（ID3D11ShaderResourceView）：管线绑定用的就是它，
    // 而 *View1 是它的派生 ⇒ 这里就地降一层，不留第二个句柄。
    ID3D11ShaderResourceView1* v1 = nullptr;
    HRESULT hr = b->dev3->CreateShaderResourceView1(tex, &d, &v1);
    if (SUCCEEDED(hr) && v1) {
        *out = static_cast<ID3D11ShaderResourceView*>(v1);
        return S_OK;
    }
    if (v1) v1->Release();
    *out = nullptr;
    return FAILED(hr) ? hr : E_FAIL;
}

// ── CPU 帧路径：自建纹理 ──────────────────────────────────────────

// ── #105 观察线程：把每一次真实 vsync 的时刻记下来 ───────────────────
// 为什么不 join：WaitForVBlank 没有超时，熄屏/驱动不再翻帧时它会一直卡住，
// join 就死在收尾（本仓库栽过"停在 join"那一类）。所以线程只持有自己 AddRef
// 的那个 IDXGIOutput 引用，收尾路径置停旗后不管它：它最多再阻塞一次
// vblank（≈16ms）就自行 Release 退出；进程已经结束时它连同一句告警都不欠。
void vblankLoop(IDXGIOutput* out, bool print,
                std::shared_ptr<std::atomic<bool>> stop) {
    LARGE_INTEGER freq{}, t{};
    QueryPerformanceFrequency(&freq);
    unsigned long long k = 0;
    if (print) MNP_LOGD_ERR("Decoder", "qpc_freq=%lld", (long long)freq.QuadPart);
    while (!stop->load(std::memory_order_relaxed)) {
        HRESULT hr = out->WaitForVBlank();
        QueryPerformanceCounter(&t);
        if (FAILED(hr)) {
            if (print) {
                MNP_LOGD_ERR("Decoder", "wait_failed hr=0x%08lx action=abort_grid_trace",
                             (unsigned long)hr);
            }
            break;
        }
        mnp_present_sync_vblank(t.QuadPart);
        if (print) MNP_LOGD_ERR("Decoder", "k=%llu q=%lld", k, (long long)t.QuadPart);
        ++k;
    }
    out->Release();
}

void start_vblank_trace(D3D11Backend* b, bool print) {
    IDXGIDevice* xd = nullptr;
    IDXGIAdapter* ad = nullptr;
    IDXGIOutput* out = nullptr;
    const char* why = "";
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || !xd) {
        why = "拿不到 IDXGIDevice";
    } else if (FAILED(xd->GetParent(__uuidof(IDXGIAdapter), (void**)&ad)) || !ad) {
        why = "拿不到 IDXGIAdapter";
    } else if (FAILED(ad->EnumOutputs(0, &out)) || !out) {
        // 屏接在另一张卡上时本设备就是 0 个输出（钉独显踩过这条），必须说明，
        // 不能让"没有 [MNPVBLK] 行"被读成"取证开关没进去"。
        why = "本设备没有输出（屏不在这张卡上）";
    }
    if (why[0]) {   // 判指针恒真："" 也是有效指针，第一版就是这样把取证吃掉的
        if (print) MNP_LOGD_ERR("D3D11", "present_trace.start_failed reason=%s", why);
        else MNP_LOGW_ERR("Sync", "vblank.observer_start_failed reason=%s", why);
        if (ad) ad->Release();
        if (xd) xd->Release();
        return;
    }
    ad->Release();
    xd->Release();
    auto stop = std::make_shared<std::atomic<bool>>(false);
    b->vb_stop = stop;
    // out 的引用由线程自己还
    jishi::util::DetachedThread::spawn(vblankLoop, out, print, std::move(stop));
    if (print) {
        MNP_LOGD_ERR("D3D11", "present_trace.started adapter=%s",
                     b->adapter_name.empty() ? "(未知)" : b->adapter_name.c_str());
    }
}


// 把后端故障取走一次（管线在每帧开头调用；取走后清零，只报一次）。
static int d3d_take_fault(void* vctx, char* buf, int buflen) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || !b->device_lost) return 0;
    if (buf && buflen > 0) snprintf(buf, (size_t)buflen, "%s", b->fault);
    b->device_lost = false;
    return 1;
}

// Present 内部四段取证（默认关；`MNP_PRESENT_PROBE=1` 才计时，阈值 `MNP_PRESENT_PROBE_MS`，
// 默认 20ms）。这是每帧路径：未开时 `on=false`，每帧只做一次 bool 判定，不读时钟、不落日志；
// 开启后也只有本次 Present 总耗时 ≥ 阈值才落一行，避免稳态 18s 跑把门禁日志淹没。
// 四段口径：enter=进入→提交前准备；wait=等 fence/GPU（D3D11 立即上下文无显式预等待，
// 该段留作对照位，常态 0）；submit=Present 调用墙钟（含其内部 vblank/驱动阻塞）；
// ret=Present 返回后→函数返回的残余（故障判定/取证 mark/记账）。
struct MnpPresentProbeCfg { bool on; double thr_ms; };
const MnpPresentProbeCfg& mnpPresentProbeCfg() {
    static const MnpPresentProbeCfg cfg = [] {
        const char* s = mnp_env("MNP_PRESENT_PROBE");
        if (!s || !s[0] || s[0] == '0') return MnpPresentProbeCfg{false, 20.0};
        double thr = 20.0;
        const char* ms = mnp_env("MNP_PRESENT_PROBE_MS");
        if (ms && ms[0]) {
            char* e = nullptr;
            const double x = strtod(ms, &e);
            if (e != ms) thr = x;
        }
        return MnpPresentProbeCfg{true, thr};
    }();
    return cfg;
}

int d3d_swap(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !b->swap || b->device_lost) return -1;
    // 测试钩子：第 10 次提交伪造 DEVICE_REMOVED（不真拔卡也能走完故障路径）。
    static const bool fake_fault = [] {
        const char* s = mnp_env("MNP_FAKE_GPU_FAULT");
        return s && s[0] && s[0] != '0';
    }();
    // 计数改后端成员 fake_fault_count_：函数级 static 在后端重建后
    // 不重置（第二会话要么直接触发要么永不触发），语义漂移
    const MnpPresentProbeCfg& pp = mnpPresentProbeCfg();
    const double pp_t0 = pp.on ? mnpStartupProbeMs() : 0.0;
    // 首帧一次性点：进入 Present 调用本体；与 draw_current 内 first_draw_done 之间
    // 隔着管线侧字幕/OSD 叠加层合成，这一段不归 Present 本体。
    {
        static bool t_present_enter = false;
        if (!t_present_enter) { t_present_enter = true; mnpStartupProbeTick("first_present_enter"); }
    }
    HRESULT present_hr;
    double pp_t1 = 0.0, pp_t2 = 0.0;
    if (fake_fault && ++b->fake_fault_count_ == 10) {
        MNP_LOGE_ERR("ERROR", "fake Present failure (test only)");
        present_hr = DXGI_ERROR_DEVICE_REMOVED;
        pp_t1 = pp.on ? mnpStartupProbeMs() : 0.0;
        pp_t2 = pp_t1;
    } else {
        pp_t1 = pp.on ? mnpStartupProbeMs() : 0.0;
        present_hr = b->swap->Present(1, 0);   // vsync：与 GL 路径 SwapInterval(1) 同语义
        pp_t2 = pp.on ? mnpStartupProbeMs() : 0.0;
    }
    if (FAILED(present_hr)) {
        // 设备移除/TDR：记原因、置失败位、停止再提交；不静默冻结（此前这里直接丢 HRESULT）。
        const HRESULT reason = b->dev ? b->dev->GetDeviceRemovedReason() : (HRESULT)0;
        snprintf(b->fault, sizeof(b->fault),
                 "Present hr=0x%08lx removed_reason=0x%08lx",
                 (unsigned long)present_hr, (unsigned long)reason);
        b->device_lost = true;
        b->failed = true;
        MNP_LOGE_ERR("ERROR", "%s", b->fault);
        return -1;
    }
    const double pp_t3 = pp.on ? mnpStartupProbeMs() : 0.0;
    if (pp.on) {
        const double pp_enter = pp_t1 - pp_t0;
        const double pp_submit = pp_t2 - pp_t1;
        const double pp_ret = pp_t3 - pp_t2;
        const double pp_total = pp_t3 - pp_t0;
        if (pp_total >= pp.thr_ms) {
            MNP_LOGD_ERR("D3D11",
                "pprobe swap_ms=%.2f enter=%.3f wait=%.3f submit=%.3f ret=%.3f hr=0x%08lx",
                pp_total, pp_enter, 0.0, pp_submit, pp_ret, (unsigned long)present_hr);
        }
    }
    // 真呈现取证。为什么要另起一条而不继续用自己量的 lap：#103/#104 证明
    // lap 是"CPU 决定画"的间隔，连 30fps@60Hz 这种绝无歧义的场面都有 24% 的噪声地板
    // ⇒ 它不足以判"排布该不该改"。
    //
    // DWM 那条路在本机被**否证**了，两条口径都试过、都留了现场：
    //   DwmGetCompositionTimingInfo(hwnd) ⇒ E_INVALIDARG(0x80070057)，且与可见性无关
    //     （未显示时是这个码；显示之后 IsWindow=1 可见=1 客户区 1262x673 仍是这个码）。
    //     FLIP_DISCARD/MPO 下这个窗口没有重定向位图、DWM 不合成它 ⇒ "逐窗口呈现时刻"
    //     在这台机上压根不存在。第一版还把它误判成"仪器时序问题"，因为 warn-once 把
    //     结论锁在了第一次失败上——可见性 gate + 两条一次性状态行才把两者分开。
    //   DwmGetCompositionTimingInfo(NULL) ⇒ 调用成功但字段是坏的：24fps 内容、周期
    //     16.6694ms 的实测里 cFrame/cRefreshFrame/cRefresh 齐步 +1（本该 +2~3），
    //     qpcVBlank 落后 now 185~443ms 且越漂越远 ⇒ 它不按刷新走，当不了栅格。
    //     （另有单位坑：QPC_TIME 是 ULONGLONG，拿 LONGLONG 去减会绕成 1.8e15。）
    //
    // 于是换成显示器自己报的锚点：**IDXGIOutput::WaitForVBlank**（见 vblankLoop）。
    // 观察线程每次醒来就是一个真实 vsync 时刻 ⇒ 栅格不必拟合、相位不必猜。
    // 渲染线程这边只多打一条 QPC 时间戳；"这一帧落在哪个槽"由分析侧算，产品逻辑不动。
    // 【复审修复】按 0/1 约定解析：旧写法 getenv!=NULL ⇒ "=0" 反而打开取证
    const char* pt_env = mnp_env("MNP_PRESENT_TRACE");
    static const bool pres_trace = pt_env && pt_env[0] && pt_env[0] != '0';
    static const bool avdisp = mnp_present_sync_enabled() != 0;
    static const bool phase_lock = [] {
        const char* s = mnp_env("MNP_PACE_PHASE_LOCK");
        return !(s && s[0] == '0');
    }();
    if (!pres_trace && !avdisp && !phase_lock) return 0;
    if (!b->vb_trace_started) {
        b->vb_trace_started = true;
        start_vblank_trace(b, pres_trace);
    }
    if (!pres_trace) return 0;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    static unsigned long long pres_seq = 0;
    if (pres_seq == 0) {
        // QPC 频率必须落在日志里：换算成毫秒要用它，而"读日志的人的机器"和
        // "跑播放的机器"不是同一台时这个数没法事后补。
        MNP_LOGD_ERR("Renderer", "qpc_freq=%lld", (long long)freq.QuadPart);
    }
    MNP_LOGD_ERR("Renderer", "seq=%llu q=%lld", pres_seq++, (long long)now.QuadPart);
    return 0;
}

// ──：覆盖层（OSD 顶栏 / 进度条 / 频谱）────────────────────────
// LayerSlot / build_layer_state 的声明在 D3D11Backend 之前；这里只留实现。

// D3D11 的**默认混合态是 BlendEnable=FALSE（不混合）**，不是 GL 工程师直觉里的
// "默认 SRC_ALPHA/INV_SRC_ALPHA"。首版就是踩在这里：OSD 顶栏的半透明蒙层被当成
// 不透明黑画出来（实测顶栏整带 0,0,0，而 GL 是 0.294×视频色）。所以两层各用一个
// 显式状态：层=alpha 混合，视频=不混合（视频 PS 输出 alpha=1，本来也不需要混合）。
// 矩形由 overlay 壳（d3d11_draw_overlay_layer）按同一像素式算好；那一份数学与 GL 侧
// gl_render_osd/progress/spectrum 的 NDC 公式**逐式对应**，两后端才谈得上逐层比色。

// ── vtable 实现 ────────────────────────────────────────────────────
int d3d_init(void* vctx, void* vhost, int width, int height) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    MnpGlHost* host = (MnpGlHost*)vhost;
    if (!b || !host) return -1;
    // 强制"后端建不起来"，用来证到 main 的
    // 初始化失败回退真的会换后端重开——没有它，那条回退只能等一台真的建不起 D3D11 的机器。
    if (mnp_env("MNP_D3D11_FAIL_INIT")) {
        MNP_LOGE_ERR("D3D11", "init.forced_fail reason=MNP_D3D11_FAIL_INIT action=fallback_gl");
        return -1;
    }
    b->host = host;
    b->video_w = width;
    b->video_h = height;
    // MNP_TONEMAP 的判定与 gl_renderer.c 里那段**逐字相同**（默认开；=0 关；
    // SDR 源不受影响，因为 mode 还要过 TRC）。两个后端在这件事上必须同一个默认值，
    // 否则"换了后端等于换了画质策略"。
    {
        const char* tm = mnp_env("MNP_TONEMAP");
        if (!tm || tm[0] == 0 || strcmp(tm, "0") != 0) b->tonemap_enabled = 1;
    }
    // MNP_SHARP：与 gl_renderer.c 的解析**逐字相同**（=1/on/true → 0.5；
    // 数值 0~2）。默认关；GL 与 D3D11 必须同一个默认与同一上限。
    {
        const char* sh = mnp_env("MNP_SHARP");
        if (sh && sh[0]) {
            if (strcmp(sh, "1") == 0 || strcmp(sh, "on") == 0 || strcmp(sh, "true") == 0) {
                b->sharpen_amount = 0.5f;
            } else {
                float v = (float)atof(sh);
                if (v < 0.0f) v = 0.0f;
                if (v > 2.0f) v = 2.0f;
                b->sharpen_amount = v;
            }
            if (b->sharpen_amount > 0.0f) {
                MNP_LOGI_OUT("D3D11", "luma unsharp enabled: amount=%.2f (MNP_SHARP)",
                             b->sharpen_amount);
            }
        }
    }
    // MNP_SCALE：与 GL 同解析（lanczos/1 开；bilinear/0/未设置关）
    {
        const char* sc = mnp_env("MNP_SCALE");
        if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
            b->scale_lanczos_enabled = 1;
            MNP_LOGI_OUT("D3D11", "lanczos2 scale enabled (MNP_SCALE)");
        }
    }
    // MNP_GAMUT：0=关（现状）1=2020->709 矩阵+裁剪（默认）2=矩阵+保亮度色域压缩
    {
        const char* gm = mnp_env("MNP_GAMUT");
        b->gamut_mode_enabled = (gm && gm[0]) ? atoi(gm) : 1;
        if (b->gamut_mode_enabled < 0 || b->gamut_mode_enabled > 2) {
            b->gamut_mode_enabled = 1;
        }
        MNP_LOGD_OUT("D3D11", "gamut mode %d (MNP_GAMUT)", b->gamut_mode_enabled);
    }
    // MNP_TONEMAP_CURVE：与 GL 同解析/同默认（bt2390）。只影响 HDR 源。
    {
        const char* tc = mnp_env("MNP_TONEMAP_CURVE");
        b->tm_curve = 0;
        if (tc && tc[0]) {
            if (strcmp(tc, "reinhard") == 0 || strcmp(tc, "1") == 0) b->tm_curve = 1;
            else if (strcmp(tc, "hable") == 0 || strcmp(tc, "2") == 0) b->tm_curve = 2;
            else if (strcmp(tc, "mobius") == 0 || strcmp(tc, "3") == 0) b->tm_curve = 3;
        }
        MNP_LOGD_OUT("D3D11", "tonemap curve %d (MNP_TONEMAP_CURVE)", b->tm_curve);
    }
    // MNP_PEAK_EST：无 MaxCLL 的 PQ 源用 64x36 probe + 直方图估峰值（默认开）
    {
        const char* pe = mnp_env("MNP_PEAK_EST");
        b->peak_est_enabled = !(pe && pe[0] == '0');
        mnp_peak_est_reset(&b->peak_est);
        MNP_LOGD_OUT("D3D11", "peak estimate %s (MNP_PEAK_EST)",
                     b->peak_est_enabled ? "on" : "off");
    }
    // MNP_SCALER=2pass：两遍可分离（亮度）替代单遍 lanczos2/lanczos3；默认单遍。
    {
        const char* sc = mnp_env("MNP_SCALER");
        b->scale_2pass_enabled = (sc && strcmp(sc, "2pass") == 0) ? 1 : 0;
        MNP_LOGD_OUT("D3D11", "scaler %s (MNP_SCALER)",
                     b->scale_2pass_enabled ? "2pass (luma only, opt-in)" : "single pass");
    }

    // MNP_SCALE=lanczos3：亮度 lanczos3（6x6 taps，仅放大）；MNP_SCALE_MAXH 管输出高度
    {
        const char* sc = mnp_env("MNP_SCALE");
        if (sc && strcmp(sc, "lanczos3") == 0) {
            b->scale_lanczos3_enabled = 1;
            b->scale_lanczos_enabled = 1;
        }
        const char* smh = mnp_env("MNP_SCALE_MAXH");
        b->scale_max_h = (smh && smh[0]) ? atoi(smh) : 1080;
    }
    // MNP_LINEAR_LIGHT：亮度域线性缩放，与 GL 同解析（默认关）
    {
        const char* ll = mnp_env("MNP_LINEAR_LIGHT");
        b->linear_light_enabled = (ll && ll[0] && ll[0] != '0');
        MNP_LOGD_OUT("D3D11", "linear-light scaling %s (MNP_LINEAR_LIGHT)",
                     b->linear_light_enabled ? "on" : "off");
    }
    // MNP_DEBAND：梯度门控抖动，与 GL 同解析（默认开；=0 关）
    {
        const char* db = mnp_env("MNP_DEBAND");
        b->deband_enabled = !(db && db[0] == '0');
        MNP_LOGD_OUT("D3D11", "deband %s (MNP_DEBAND)",
                     b->deband_enabled ? "on (gradient-gated dither)" : "off");
    }
    // MNP_CHROMA：色度上采样，与 GL 同解析（默认 Catmull-Rom；0/bilinear 关）
    {
        const char* cr = mnp_env("MNP_CHROMA");
        // 默认 Catmull-Rom；MNP_CHROMA=0/bilinear 强制关
        b->chroma_cr_enabled = !(cr && cr[0] &&
                                (strcmp(cr, "0") == 0 || strcmp(cr, "bilinear") == 0));
        const char* cm = mnp_env("MNP_CHROMA_MAXH");
        b->chroma_max_h = (cm && cm[0]) ? atoi(cm) : 1080;
        MNP_LOGD_OUT("D3D11", "chroma upsample %s (MNP_CHROMA)",
                     b->chroma_cr_enabled ? "catmull-rom" : "bilinear");
    }
    // MNP_DITHER：与 GL 同解析——默认开，=0 关（同轮 A/B / 回退）
    {
        const char* dt = mnp_env("MNP_DITHER");
        b->dither_enabled = !(dt && dt[0] == '0');
        MNP_LOGD_OUT("D3D11", "dither %s (MNP_DITHER)",
                     b->dither_enabled ? "on (8-bit output)" : "off");
    }
    b->hwnd = (HWND)host->native_handle;
    if (!b->hwnd) {
        MNP_LOGE_ERR("D3D11", "init.no_native_handle reason=native_handle_null action=backend_unavailable");
        return -1;
    }
    // HDR passthrough opt-in + capability injection (gate uses the latter)
    {
        const char* hp = mnp_env("MNP_HDR_PASSTHROUGH");
        const char* hf = mnp_env("MNP_HDR_FORCE_CAPABLE");
        b->hdr_passthrough_req = (hp && hp[0] == '1') ? 1 : 0;
        b->hdr_force_capable = (hf && hf[0] == '1') ? 1 : 0;
        MNP_LOGD_OUT("D3D11", "HDR passthrough %s (MNP_HDR_PASSTHROUGH)%s",
                     b->hdr_passthrough_req ? "requested" : "off (default)",
                     b->hdr_force_capable ? " + force-capable" : "");
    }
    // 有窗口句柄就能问显示 ICC（只读，结论落一行日志）
    log_display_icc(b);
    MNP_LOGD_OUT("D3D11", "init 完成（设备/交换链待首帧）。覆盖层：OSD/进度条/频谱 + ASS 字幕"
                   "均已接。");
    return 0;
}

void d3d_destroy(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b) return;
    if (b->vb_stop) b->vb_stop->store(true, std::memory_order_relaxed);  // 只发停旗，不 join
    release_views(b);
    release_cpu_textures(b);
    for (int i = 0; i < kMaxLayers; ++i) {
        if (b->lay[i].srv) { b->lay[i].srv->Release(); b->lay[i].srv = nullptr; }
        if (b->lay[i].tex) { b->lay[i].tex->Release(); b->lay[i].tex = nullptr; }
    }
#define REL(p) do { if (b->p) { b->p->Release(); b->p = nullptr; } } while (0)
    for (int i = 0; i < kDqSlots; ++i) {
        REL(dq_[i].dis); REL(dq_[i].t0); REL(dq_[i].t1);
    }
    REL(blend_layer); REL(blend_opaque); REL(rs_scissor); REL(cb); REL(samp); REL(ps_layer); REL(ps_sub);
    REL(ps); REL(sub_cb);
    if (b->sub_srv) { b->sub_srv->Release(); b->sub_srv = nullptr; }
    if (b->sub_tex) { b->sub_tex->Release(); b->sub_tex = nullptr; }
    // 峰值估计 probe 资源
    if (b->probe_stage) { b->probe_stage->Release(); b->probe_stage = nullptr; }
    if (b->probe_rtv) { b->probe_rtv->Release(); b->probe_rtv = nullptr; }
    if (b->probe_tex) { b->probe_tex->Release(); b->probe_tex = nullptr; }
    // 两遍 scaler 资源
    if (b->h_srv) { b->h_srv->Release(); b->h_srv = nullptr; }
    if (b->h_rtv) { b->h_rtv->Release(); b->h_rtv = nullptr; }
    if (b->h_tex) { b->h_tex->Release(); b->h_tex = nullptr; }
    if (b->h_cb) { b->h_cb->Release(); b->h_cb = nullptr; }
    if (b->ps_hscale) { b->ps_hscale->Release(); b->ps_hscale = nullptr; }
    REL(vs); REL(rtv); REL(swap); REL(ctx); REL(dev3); REL(dev);
#undef REL
    delete b;
}

int d3d_present_hw_frame(void* vctx, void* vframe) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    AVFrame* f = (AVFrame*)vframe;
    if (!b || !f) return -1;
    if (attach_decoder_device(b, f) != 0) return -1;
    {   // 【启动分段计时】设备复用/资源+着色器构建完成，与 bind_frame 定界
        static bool t_attach = false;
        if (!t_attach) { t_attach = true; mnpStartupProbeTick("hw_attach_done"); }
    }
    if (bind_frame(b, f) != 0) return -1;
    {   // 【启动分段计时】首帧 SRV 绑定完成，draw_current 入口之前的最后一段
        static bool t_bind = false;
        if (!t_bind) { t_bind = true; mnpStartupProbeTick("hw_bind_done"); }
    }
    return draw_current(b);
}

int d3d_render(void* vctx, int, int, int, int) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed) return -1;
    return draw_current(b);
}

// 【CPU 帧路径】软解帧 / 直采不可用时的降级帧：上传到自建纹理，绘制仍走同一条 shader。
// 只上传不绘制（与 GL 后端同契约，管线随后调 render()）。
int d3d_upload_frame(void* vctx, const GpuVideoFrame* fr) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !fr || !fr->planes[0]) return -1;
    if (ensure_own_device(b) != 0) return -1;
    const bool ten = (fr->format == MNP_PIX_FMT_P010 || fr->format == MNP_PIX_FMT_YUV420P10);
    const bool two = (fr->format == MNP_PIX_FMT_NV12 || fr->format == MNP_PIX_FMT_NV21 ||
                      fr->format == MNP_PIX_FMT_P010);
    // 三平面（YUV420P / YUV420P10LE）：Y/U/V 原样直传，色度不再 CPU 交错。
    const bool three = (fr->format == MNP_PIX_FMT_YUV420P ||
                        fr->format == MNP_PIX_FMT_YUV420P10);
    if (!two && !three) return -1;   // 未知布局：宁可不画，也不按猜的步长上传
    if (three && (!fr->planes[1] || !fr->planes[2])) return -1;
    b->csp = fr->color_space;
    b->range = fr->color_range;
    b->trc = fr->color_trc;
    b->ten_bit = ten;
    b->uv_swap = (fr->format == MNP_PIX_FMT_NV21);
    b->u_scale = 1.0f;
    b->v_scale = 1.0f;
    b->video_w = fr->width;
    b->video_h = fr->height;
    // 【软解直传】低位 10-bit（YUV420P10LE）的 0..1023 在 shader 里乘 bit_scale=64
    // 对齐到 P010 的归一化域；与旧的"CPU 左移 6 位"逐位等价（R16_UNORM 分母都是 65535）。
    // 两平面 P010 已是高位对齐 ⇒ 1。
    b->bit_scale = (fr->format == MNP_PIX_FMT_YUV420P10) ? 64.0f : 1.0f;
    b->three_plane = three ? 1 : 0;
    if (ensure_cpu_textures(b, fr->width, fr->height, ten ? 1 : 0, three ? 1 : 0) != 0) return -1;
    const int ybpp = ten ? 2 : 1;
    // 亮度面：三平面与两平面的 Y 都是单平面，直接按帧的行距上传（行距 16 对齐时零拷贝）。
    upload_box(b->ctx, b->cpu_ty, (const unsigned char*)fr->planes[0],
               (size_t)fr->stride[0], (size_t)fr->width * ybpp,
               (size_t)fr->height, b->stage);
    if (three) {
        const int cw = (fr->width + 1) / 2, ch = (fr->height + 1) / 2;
        upload_box(b->ctx, b->cpu_tu, (const unsigned char*)fr->planes[1],
                   (size_t)fr->stride[1], (size_t)cw * ybpp, (size_t)ch, b->stage);
        upload_box(b->ctx, b->cpu_tv, (const unsigned char*)fr->planes[2],
                   (size_t)fr->stride[2], (size_t)cw * ybpp, (size_t)ch, b->stage);
    } else {
        upload_box(b->ctx, b->cpu_tc, (const unsigned char*)fr->planes[1],
                   (size_t)fr->stride[1], (size_t)fr->width * ybpp,
                   (size_t)((fr->height + 1) / 2), b->stage);
    }
    b->direct_view = false;
    return 0;
}


void d3d_set_colorspace(void* vctx, int csp, int range, int trc) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b) return;
    // TRC 变了 ⇒ 旧峰值估计作废（PQ↔HLG↔SDR 的峰值语义不同）
    if (trc != b->trc) mnp_peak_est_reset(&b->peak_est);
    b->csp = csp;
    b->range = range;
    b->trc = trc;
    // HDR 分支的唯一自证：GL 那边有 "TRC: PQ" 这行日志，这边原来一声不响，
    // 于是"tone mapping 没生效"与"生效但算得不一样"两种情况在日志里长得一模一样。
    // 只在 (csp,range,trc) 真的变化时打一行，避免每帧刷屏。
    if (b->csp_logged != (csp * 100000 + range * 100 + trc)) {
        b->csp_logged = csp * 100000 + range * 100 + trc;
        MNP_LOGD_OUT("D3D11", "色彩: csp=%d range=%d trc=%d tonemap_mode=%d peak=%.3f ",
                     csp, range, trc, tonemap_mode_of(b), b->tonemap_peak);
    }
}

void d3d_set_paused(void*, int) {}   // 本后端不做与绘制时序相关的暂停切换（后续再谈）
void d3d_ensure_config(void*, int, int, int, int, int) {}
void d3d_get_video_textures(void*, unsigned*, unsigned*, unsigned*, unsigned*) {}
void d3d_set_view_mode(void* vctx, int mode) {   // 三档取景，几何在 video_geometry
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || mode < 0 || mode > 2) return;
    if (b->view_mode == mode) return;
    b->view_mode = mode;
    MNP_LOGI_OUT("D3D11", "view_mode.set mode=%d (0=fit 1=fill 2=stretch)", mode);
}
void d3d_set_tonemap_peak(void* vctx, float peak) {   // MaxCLL/203，0=按 TRC 默认
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (b) b->tonemap_peak = peak;
}
// D3D11 未实现半分辨率 pass：不提供能力槽（不留空实现）
// ──：ASS 字幕层 ──────────────────────────────────────────────
// D3D11 的 UpdateSubresource 对**源行距**有 16 字节对齐要求（libass 的 stride、
// 奇数宽位图的 w*4 都不保证满足），所以行距不合规矩时先搬进一个补齐过的暂存行。
// 这不是"防御性编程"：不搬就是上传失败/错位，而失败点离症状很远，最难查。


// 链上每个碎片 = 一张单通道覆盖度位图 + 一个颜色，逐个上传逐个画。
// 语义逐式照抄 gl_render_subtitles（含丢弃 alpha 字节与 ps_sub 里的 a<0.01 discard）。
// 几何：GL 用 `left = 2·dst_x/priv->width - 1` 那套 NDC，除的是**解码帧尺寸**。
// 不变量（#59）：这个除数必须与 libass 的 ass_set_frame_size **同一个值**，否则字幕
// 按比例朝左上错位（实测不同源时画在上半屏、字号 1/3）。pipeline 在流几何已知处调
// SubtitleRenderer::setSubtitleFrameSize 来保证它，后端不需要知道那个字段。

// 渲染侧适配器名。这条路径上"渲染设备就是解码设备"（attach 里 AddRef 的就是帧自带的
// 那个 device），所以这里查出来的卡必然与 [DECODE] 那行一致——**但管线的校验要拿到
// 两个可比字符串**，不能听我说"构造上相同"（就是这么漏掉的）。
const char* d3d_adapter_name(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    return b->adapter_name.empty() ? "" : b->adapter_name.c_str();
}

const char* d3d_name(void) { return "Direct3D11"; }

GpuApi* gpu_api_create_d3d11_impl(void) {
    D3D11Backend* b = new D3D11Backend();
    GpuApi* a = (GpuApi*)calloc(1, sizeof(GpuApi));
    if (!a) { delete b; return nullptr; }
    a->init = d3d_init;
    a->upload_frame = d3d_upload_frame;
    a->render = d3d_render;
    a->render_subtitles = d3d_render_subtitles;
    a->set_paused = d3d_set_paused;
    a->ensure_config = d3d_ensure_config;
    a->get_video_textures = d3d_get_video_textures;
    a->set_colorspace = d3d_set_colorspace;
    a->set_view_mode = d3d_set_view_mode;
    a->set_tonemap_peak = d3d_set_tonemap_peak;
    a->set_render_scale = nullptr;   // 无实现；能力槽为 NULL
    a->save_screenshot = d3d_save_screenshot;
    a->interop_present = nullptr;         // 本后端不需要跨 API 共享（这正是它的目的）
    a->present_hw_frame = d3d_present_hw_frame;
    a->adapter_name = d3d_adapter_name;
    a->vsync_ns = d3d_vsync_ns;      // 问 DWM 要精确合成栅格；GL/Vulkan 后端不设此槽
    a->video_pass_ms = d3d_video_pass_ms;   // 本后端自己量，不再让 GL 的 getter 读我的 priv
    a->swap = d3d_swap;                   // present 归后端，由管线在 dump/截图之后调
    a->take_fault = d3d_take_fault;       // Present 失败（设备移除/TDR）上报
    a->draw_rgba_layer = d3d_draw_rgba_layer;   // OSD/进度条/频谱
    a->draw_overlay_layer = d3d11_draw_overlay_layer;  // 覆盖层合成统一入口（D3D11 分派到既有叠加层）
    a->destroy = d3d_destroy;
    a->get_name = d3d_name;
    a->priv = b;
    return a;
}

}  // namespace

// 视频 pass 在独立 TU，需要这个入口的外部链接；实现仍在匿名命名空间内。
HRESULT make_plane_srv(D3D11Backend* b, ID3D11Texture2D* tex, int slice, int plane,
                       DXGI_FORMAT fmt, ID3D11ShaderResourceView** out) {
    return make_plane_srv_impl(b, tex, slice, plane, fmt, out);
}

extern "C" GpuApi* gpu_api_create_d3d11(void) { return gpu_api_create_d3d11_impl(); }

#else   // 非 Windows：符号要有，但恒 NULL ⇒ 上层按"能力不在"回退

extern "C" GpuApi* gpu_api_create_d3d11(void) { return nullptr; }

#endif  // _WIN32
