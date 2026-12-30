#include "decoder.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "hwdecoder.h"
#include "hw_fallback_policy.h"  // HW 回退决策（纯逻辑可单测）
#include "hw_adapter_match.h"    // --gpu-adapter 请求串匹配（纯逻辑可单测）
#include "cuda_gfx.h"
#include "vk_video_probe.h"   // Vulkan Video 能力探测
#include "pipeline/startup_probe_c.h"  // 【定靶】decoder_init 内部分段计时
#include "../predict/DecodePredictor.h"

extern "C" {
#include <libavutil/pixdesc.h>   // av_get_pix_fmt_name：降级日志要写格式名而不是数字
}

#include <cstring>
#include <cstdio>
#include <thread>
#include <iostream>
#include <chrono>
#include <mutex>
#include <set>
#include <vector>
#include <atomic>   // 【MEM 取证】get_buffer2 计数（解码线程并发自增）
#ifdef _WIN32
// 【解码路径可观测】取 DXGI 适配器名（回答"到底是哪块卡在解码"）。
// 只做 vtable 调用（GetAdapter/GetDesc），不 CoCreate、不查 IID ⇒ 不需要新的链接依赖。
// 顺序有讲究：d3d11.h 里 ID3D11Device::GetAdapter 需要 IDXGIAdapter 已可见 ⇒ dxgi 在前；
// 不额外 include windows.h（会拖进一整条宏链，实测会撞出 M_E/M_PI 重定义警告）。
#include <dxgi.h>
#include <d3d11.h>
extern "C" {
    #include <libavutil/hwcontext_d3d11va.h>
}
#endif

namespace jishi { namespace core {

// 【MEM 取证·MNP_MEM_DIAG】软解像素缓冲累计分配。口径：FFmpeg 的 AVBufferPool
// 空闲时复用、不够时才新建 ⇒ 累计分配字节 ≈ 池的峰值驻留（含队列引用中的帧）。
static std::atomic<long long> s_mem_alloc_bytes{0};
static std::atomic<long long> s_mem_alloc_count{0};

// 单帧解码像素上限（8192×8192）：解压炸弹/畸形流在解码库内被拒，
// 走既有的初始化或送包失败路径，不会按声明尺寸分配巨量内存。
static const int64_t kMaxDecodePixels = 8192LL * 8192LL;

long long Decoder::diagAllocBytes() {
    return s_mem_alloc_bytes.load(std::memory_order_relaxed);
}
long long Decoder::diagAllocCount() {
    return s_mem_alloc_count.load(std::memory_order_relaxed);
}
void Decoder::diagReset() {
    s_mem_alloc_bytes.store(0, std::memory_order_relaxed);
    s_mem_alloc_count.store(0, std::memory_order_relaxed);
}

int Decoder::countedGetBuffer2(AVCodecContext* ctx, AVFrame* frame, int flags) {
    const int ret = avcodec_default_get_buffer2(ctx, frame, flags);
    if (ret >= 0 && frame) {
        long long bytes = 0;
        for (int i = 0; i < AV_NUM_DATA_POINTERS && frame->buf[i]; ++i) {
            bytes += (long long)frame->buf[i]->size;
        }
        s_mem_alloc_bytes.fetch_add(bytes, std::memory_order_relaxed);
        s_mem_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    return ret;
}

// =====================================================================
// 按适配器建 D3D11VA 设备。
// 为什么必须自己建设备：d3d11va 的 av_hwdevice_ctx_create() **不认 device 串**
// （我们的 FFmpeg 头里该类型只文档了 "debug" 键），唯一的入口是自己
// D3d11CreateDevice(选定 adapter,…)，再把 ID3D11Device* 填进
// AVD3D11VADeviceContext.device 后 av_hwdevice_ctx_init()。
// 立项理由：RSS/CPU 的结论会随适配器整组翻转，而之前只能靠
// 写系统注册表（HKCU\...\UserGpuPreferences）去固定那张卡——那是一次性实验，
// 还会误删同键里别人的值（收尾事故）。产品内选卡才是可复现、可门禁的做法。
// =====================================================================
#ifdef _WIN32
static bool adapterMatches(const DXGI_ADAPTER_DESC1& d, const std::string& want, UINT idx) {
    // 匹配规则收进纯头 hw_adapter_match.h（可 logic 单测）：
    // #idx、厂商:设备 id（0x8086:0x5912 / 8086:0x5912 / 0x8086:5912 / 8086:5912 四种写法）、
    // 纯厂商 id（0x10de、10de）、卡名 UTF-8 子串（大小写不敏感）。
    char name[256] = "";
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
    return jishi::core::hwAdapterRequestMatches(d.VendorId, d.DeviceId, name, want, idx);
}

std::string listGpuAdapters() {
    std::string out;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        return "DXGI: CreateDXGIFactory1 失败（无法枚举适配器）\n";
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* ad = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &ad))) break;
        DXGI_ADAPTER_DESC1 d{};   // DESC1 才有 Flags（软件适配器判定）
        ad->GetDesc1(&d);
        char name[256] = "";
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
        char line[400];
        snprintf(line, sizeof(line), "#%u %s (0x%04x:0x%04x) software=%d vram=%lluMB\n",
                 i, name, d.VendorId, d.DeviceId,
                 (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? 1 : 0,
                 static_cast<unsigned long long>(d.DedicatedVideoMemory / 1048576));
        out += line;
        ad->Release();
    }
    factory->Release();
    return out;
}

AVBufferRef* createD3D11DeviceOnAdapter(const char* want, unsigned bind_flags) {
    if (!want || !*want) return nullptr;
    const std::string req = want;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        MNP_LOGW_STREAM_ERR("Decoder", "hwdec.adapter_fallback reason=dxgi_factory_failed -> 回退默认选卡");
        return nullptr;
    }
    ID3D11Device* dev = nullptr;
    IDXGIAdapter1* chosen = nullptr;
    DXGI_ADAPTER_DESC1 chosen_desc{};
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* ad = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &ad))) break;
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        // 软件适配器不参与：选它等于"硬解"名不副实（WARP 解码比 CPU 还慢）
        if (adapterMatches(d, req, i) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            // MSDN 硬规定：pAdapter 非空时 DriverType 必须是 D3D_DRIVER_TYPE_UNKNOWN，
            // 传 HARDWARE 直接 E_INVALIDARG(0x80070057)（实测第一版就栽在这里）。
            HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr);
            if (SUCCEEDED(hr) && dev) { chosen = ad; chosen_desc = d; break; }
            MNP_LOGW_STREAM_ERR("Decoder", "hwdec.adapter_fallback adapter=#" << i
                            << " reason=d3d11_create_failed hr=0x"
                            << std::hex << static_cast<unsigned>(hr) << std::dec
                            << " -> 回退默认选卡");
            ad->Release();
            break;
        }
        ad->Release();
    }
    factory->Release();
    if (!dev) {
        if (chosen) chosen->Release();
        MNP_LOGW_STREAM_ERR("Decoder", "hwdec.adapter_fallback reason=no_match request='"
                        << req << "'（--list-gpu-adapters 可看候选）-> 回退默认选卡");
        return nullptr;
    }
    std::string nm(256, '\0');
    WideCharToMultiByte(CP_UTF8, 0, chosen_desc.Description, -1, &nm[0], 255, nullptr, nullptr);
    MNP_LOGI_STREAM_OUT("Decoder", "hwdec.device_ready adapter=" << nm.c_str()
                    << " (0x" << std::hex << chosen_desc.VendorId << ":" << chosen_desc.DeviceId
                    << std::dec << ")");

    AVBufferRef* ref = nullptr;
    ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);   // 返回缓冲，不是出参
    if (!ref) {
        dev->Release(); if (chosen) chosen->Release();
        MNP_LOGW_STREAM_ERR("Decoder", "hwdec.adapter_fallback reason=hwdevice_alloc_failed -> 回退默认选卡");
        return nullptr;
    }
    AVHWDeviceContext* hc = reinterpret_cast<AVHWDeviceContext*>(ref->data);
    AVD3D11VADeviceContext* d3d = reinterpret_cast<AVD3D11VADeviceContext*>(hc->hwctx);
    d3d->device = dev;                      // FFmpeg 在 init 里 AddRef 并派生
                                            // device_context/video_device
    // 渲染端要直接采样解码纹理时，纹理必须带 SHADER_RESOURCE 绑定；
    // 设备级 BindFlags 会套到由此设备派生的每个 frames 上下文 ⇒ 必须在 init 前写。
    if (bind_flags) d3d->BindFlags = bind_flags;
    int rc = av_hwdevice_ctx_init(ref);
    dev->Release();                         // 交出我们这份引用
    if (chosen) chosen->Release();
    if (rc < 0) {
        MNP_LOGW_STREAM_ERR("Decoder", "hwdec.adapter_fallback reason=hwdevice_init_failed rc="
                        << rc << " -> 回退默认选卡");
        av_buffer_unref(&ref);
        return nullptr;
    }
    MNP_LOGI_STREAM_OUT("Decoder", "hwdec.device_active backend=D3D11VA -> FFmpeg"
                    "（后续 DECODE 结论行可核对适配器）");
    return ref;
}

// 把"dec_dev 那 ~300ms 或 ~950ms 里到底落在哪儿"变成一行证据。
// 为什么只能报"结果设备的身份"：create 的 HRESULT 在 av_hwdevice_ctx_init 内部，外面拿不到。
// 所以这行的用法是**对照**——快慢两批如果这行不同（换了卡 / feature level 掉了 / 卡换了
// 枚举次序），分支就找到了；如果**逐字相同**，说明差异在驱动内部，得换观测点继续往下钻
// （两种结果都是答案，比现在"只知道有个 600ms 的二值事件"强）。
// 与 [STARTUP] 共用同一个开关（mnp_startup_c_enabled），不许出现"有耗时没身份"的半截现场。
void logD3d11DeviceIdentity(AVBufferRef* ctx, double ms, const char* path) {
    if (!ctx || !mnp_startup_c_enabled()) return;
    AVHWDeviceContext* hc = reinterpret_cast<AVHWDeviceContext*>(ctx->data);
    AVD3D11VADeviceContext* d3d = reinterpret_cast<AVD3D11VADeviceContext*>(hc->hwctx);
    ID3D11Device* dev = d3d ? d3d->device : nullptr;
    if (!dev) {
        MNP_LOGE_ERR("Decoder", "hwdec.device_identity failed elapsed_ms=%.1f path=%s",
                     ms, path);
        return;
    }
    char nm[128] = { 0 };
    unsigned luid_lo = 0, luid_hi = 0, vend = 0, dev_id = 0;
    int luid_ok = 0;
    IDXGIDevice* xd = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && xd) {
        IDXGIAdapter* ba = nullptr;
        if (SUCCEEDED(xd->GetAdapter(&ba)) && ba) {
            // 名字别凭记忆猜：这个字段叫 **AdapterLuid**（不是 `Luid`，那是 D3D12 的写法），
            // 而且 `DXGI_ADAPTER_DESC` 上就有；DESC1 多的只是 Flags、DESC2 多的只是抢占粒度
            // ⇒ 不需要 IDXGIAdapter2，也不用引 dxgi1_2.h（grep 头文件）。
            DXGI_ADAPTER_DESC ad;
            memset(&ad, 0, sizeof(ad));
            if (SUCCEEDED(ba->GetDesc(&ad))) {
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, nm, (int)sizeof(nm),
                                    nullptr, nullptr);
                luid_lo = ad.AdapterLuid.LowPart;
                luid_hi = ad.AdapterLuid.HighPart;
                vend = ad.VendorId;
                dev_id = ad.DeviceId;
                luid_ok = 1;
            }
            ba->Release();
        }
        xd->Release();
    }
    char lid[32] = { 0 };
    if (luid_ok) snprintf(lid, sizeof(lid), "%u:%u", luid_hi, luid_lo);
    else snprintf(lid, sizeof(lid), "(取不到)");   // 取不到就照实说，不许留 0:0 冒充真值
    MNP_LOGD_ERR("Decoder", "hwdec.device_identity elapsed_ms=%.1f path=%s adapter=%s "
                    "luid=%s vendor=0x%04x device_id=0x%04x feature_level=0x%x",
            ms, path, nm[0] ? nm : "(未知)", lid, vend, dev_id,
            (unsigned)dev->GetFeatureLevel());
}
#else
std::string listGpuAdapters() { return ""; }
AVBufferRef* createD3D11DeviceOnAdapter(const char*, unsigned) { return nullptr; }
#endif

// ─────────────────────────────────────────────────────
// 会话级 codec 硬解坏档记忆：运行期验证失败过的 codec_id，
// 本进程内后续 load 不再重试 HW（hwaccel 注册表与 GPU 代际不匹配的场景——
// 如 Pascal + AV1——每次 load 重付 open+失败探测）。
// ─────────────────────────────────────────────────────
static std::mutex s_hw_bad_mu;
static std::set<int> s_hw_bad_codecs;

// ─────────────────────────────────────────────────────
// 按分辨率选择解码线程数
// 标称：1080p→6、4K→8；小机器按 2×核数封顶避免过度线程化
// ─────────────────────────────────────────────────────
int Decoder::chooseThreadCount(int width, int height) {
    (void)width;
    // 【MEM】MNP_SW_THREADS=N：软解线程数硬覆盖（0/未设=按分辨率自动）。
    // 为什么需要它：FFmpeg 帧级多线程**每个线程各自持有一份帧池**，池不缩容，
    // 4K10bit 下实测 6 线程 ⇒ 解码侧常驻 ≈40 帧 ≈ 750MB（mpv 同源仅 510MB）。
    // 本开关只影响软解；硬解线程数另有 kHwFrameThreads 固定 2，不受影响。
    {
        const char* st = mnp_env("MNP_SW_THREADS");
        if (st && st[0]) {
            int v = atoi(st);
            if (v >= 1 && v <= 16) return v;
        }
    }
    int cores = (int)std::thread::hardware_concurrency();
    if (cores < 1) cores = 4;

    int by_res;
    if (height >= 2160) {
        by_res = 8;   // 4K
    } else if (height >= 1440) {
        by_res = 6;   // 1440p
    } else if (height >= 1080) {
        by_res = 6;   // 1080p
    } else if (height >= 720) {
        by_res = 4;   // 720p
    } else {
        by_res = 2;   // SD
    }

    int cap = cores * 2;
    if (by_res > cap) by_res = cap;
    if (by_res > 16) by_res = 16;
    if (by_res < 1) by_res = 1;
    return by_res;
}

// ─────────────────────────────────────────────────────
// 静态回调：get_format — 由 FFmpeg 在解码器初始化时调用
// 用于选择硬件像素格式（如果可用）
// ─────────────────────────────────────────────────────
AVPixelFormat Decoder::getHwFormat(AVCodecContext* ctx, const AVPixelFormat* pixFmts) {
    // 从 codec_ctx_->opaque 中获取 HW 设备类型
    // opaque 是我们自己塞进来的 AVHWDeviceType*（见 Decoder::get_format_hw_type_）。
    //   这两道判空不是因为"理论上可能为空"，而是这里真的会拿到失效值（回调发生在初始化
    //   函数的栈帧之外）。pix_fmts 按 FFmpeg 文档也可能为 NULL。判空时退回"第一个候选格式",
    //   即 FFmpeg 自己的默认行为，不改变选格式的结果。
    if (!pixFmts) return AV_PIX_FMT_NONE;
    if (!ctx || !ctx->opaque) return pixFmts[0];
    AVHWDeviceType hw_type = *(AVHWDeviceType*)ctx->opaque;

    // 遍历 FFmpeg 提供的候选格式列表
    for (const AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; p++) {
        // Check if this pixel format matches our HW device type
        switch (hw_type) {
            case AV_HWDEVICE_TYPE_VAAPI:
                if (*p == AV_PIX_FMT_VAAPI) return *p;
                break;
            case AV_HWDEVICE_TYPE_D3D11VA:
                if (*p == AV_PIX_FMT_D3D11) return *p;
                break;
            case AV_HWDEVICE_TYPE_CUDA:
                if (*p == AV_PIX_FMT_CUDA) return *p;
                break;
            case AV_HWDEVICE_TYPE_VULKAN:
                if (*p == AV_PIX_FMT_VULKAN) return *p;
                break;
            case AV_HWDEVICE_TYPE_DXVA2:
                if (*p == AV_PIX_FMT_DXVA2_VLD) return *p;
                break;
            case AV_HWDEVICE_TYPE_VDPAU:
                if (*p == AV_PIX_FMT_VDPAU) return *p;
                break;
            default:
                break;
        }
    }

    // 如果没有匹配的 HW 格式，返回第一个可用格式（软件解码用）
    return pixFmts[0];
}

// ─────────────────────────────────────────────────────

Decoder::Decoder()
    : codec_ctx_(nullptr) {
}

Decoder::~Decoder() {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    deferred_fallback_pkt_.reset();
    while (!pending_pkts_.empty()) {
        AVPacket* p = pending_pkts_.front();
        pending_pkts_.pop_front();
        if (p) av_packet_free(&p);
    }
    // 【POC 修复】收干式驱动的内部积压帧释放
    while (!out_frames_.empty()) {
        AVFrame* f = out_frames_.front();
        out_frames_.pop_front();
        if (f) av_frame_free(&f);
    }
    // 本解码器马上要 unref 掉自己持有的 CUDA 设备上下文（引用归零即销毁）。
    // 属于该上下文的 GL interop 资源、锁页环、自有 stream 必须在这之前归还：
    // 上下文一销毁，模块里留下的就是悬空句柄，下一次 init 再拿它去销毁/同步
    // 会直接把驱动层打崩（实测 cuStreamDestroy_v2 -> free(): invalid pointer）。
    if (!jishi::gfx::cuda_gfx_release_session()) return;
    if (hw_frames_ctx_) {
        av_buffer_unref(&hw_frames_ctx_);
    }
    if (hw_device_ctx_) {
        av_buffer_unref(&hw_device_ctx_);
    }
    if (hw_device_reuse_) {
        av_buffer_unref(&hw_device_reuse_);
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
    }
}

// ─────────────────────────────────────────────────────
// init(): 尝试 HW → SW 降级链路
// ─────────────────────────────────────────────────────
bool Decoder::init(int streamIndex, AVFormatContext* fmtCtx) {
    // 入参校验必须在释放旧解码器/清帧级状态之前：越界或非视频流直接拒绝，
    // 不得先置空 codec_ctx_ 或解引用非法 streams 项。
    if (!fmtCtx || !fmtCtx->streams || streamIndex < 0 ||
        streamIndex >= static_cast<int>(fmtCtx->nb_streams) ||
        !fmtCtx->streams[streamIndex] ||
        !fmtCtx->streams[streamIndex]->codecpar ||
        fmtCtx->streams[streamIndex]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
        MNP_LOGW_ERR("Decoder", "init rejected stream=%d nb_streams=%d",
                     streamIndex, fmtCtx ? static_cast<int>(fmtCtx->nb_streams) : -1);
        return false;
    }

    std::lock_guard<std::mutex> lock(codec_mutex_);
    mnp_startup_c_tick("dec_begin");   // 【定靶】decoder_init 内部拆解开始
    hw_path_engaged_ = false;          // 每场重新由帧判定
    hw_sw_frame_warned_ = false;

    // init 可重入（同管线换台）：旧实现只把新指针写进成员，既不释放
    // 上一场的 codec/设备，也不复位标志——泄漏之外，旧 D3D11 设备会一直活着，
    // 而渲染端绑的是它，新解码器却出在另一个设备上 ⇒ 首帧 Present 就 DEVICE_REMOVED。
    deferred_fallback_pkt_.reset();
    fallback_deferred_ = false;
    fallback_gl_shutdown_done_ = false;
    fallback_next_try_ = {};
    fallback_retry_shift_ = 0;
    while (!pending_pkts_.empty()) {
        AVPacket* p = pending_pkts_.front();
        pending_pkts_.pop_front();
        if (p) av_packet_free(&p);
    }
    while (!out_frames_.empty()) {
        AVFrame* f = out_frames_.front();
        out_frames_.pop_front();
        if (f) av_frame_free(&f);
    }
    if (!jishi::gfx::cuda_gfx_release_session()) {
        // 本次 init 已开始拆旧状态：失败返回时不能把旧 codec/设备引用留在成员里。
        if (codec_ctx_) avcodec_free_context(&codec_ctx_);
        if (hw_frames_ctx_) av_buffer_unref(&hw_frames_ctx_);
        if (hw_device_ctx_) av_buffer_unref(&hw_device_ctx_);
        active_hw_backend_ = HwBackend::NONE;
        return false;
    }
    if (codec_ctx_) avcodec_free_context(&codec_ctx_);
    if (hw_frames_ctx_) av_buffer_unref(&hw_frames_ctx_);
    if (hw_device_ctx_) av_buffer_unref(&hw_device_ctx_);   // 复用引用在 hw_device_reuse_ 上
    active_hw_backend_ = HwBackend::NONE;
    consecutive_hw_errors_ = 0;
    hw_decoded_frames_ = 0;
    transfer_mode_ = 0;
    interop_available_ = false;
    passthrough_target_ = 2;
    last_pts_ = AV_NOPTS_VALUE;
    video_start_pts_ = 0;
    hw_adapter_name_.clear();
    hw_adapter_queried_ = false;
    interop_neg_failed_ = false;
    transfer_mode_logged_ = false;

    // 获取编解码器参数
    AVCodecParameters* codecpar = fmtCtx->streams[streamIndex]->codecpar;
    width_ = codecpar->width;
    height_ = codecpar->height;

    // 策略 1：尝试硬件解码（用户未指定 NONE 时）
    // MNP_NO_HW=1 完全禁用硬解（SW 基线/对照实验）；
    // MNP_NO_CUDA=1 仅排除 CUDA（见 tryInitHwDecoder）
    if (preferred_hw_backend_ != HwBackend::NONE && !mnp_env("MNP_NO_HW")) {
        // 获取平台 HW 优先级列表
        int count = 0;
        const HwBackend* priority = getPlatformHwPriority(&count);

        if (tryInitHwDecoder(codecpar, fmtCtx, priority, count)) {
            time_base_ = fmtCtx->streams[streamIndex]->time_base;
            mnp_startup_c_tick("dec_hw_activated");
            MNP_LOGD_STREAM_OUT("Decoder", "HW decode activated: "
                            << hwBackendName(active_hw_backend_));
            return true;
        }
        MNP_LOGW_STREAM_ERR("Decoder", "HW decode unavailable, falling back to SW");
    }

    // 策略 2：回退软件解码（原有逻辑）
    active_hw_backend_ = HwBackend::NONE;
    bool sw_ok = tryInitSwDecoder(codecpar);
    mnp_startup_c_tick("dec_sw_done");
    if (sw_ok) {
        time_base_ = fmtCtx->streams[streamIndex]->time_base;
    }
    return sw_ok;
}

// ─────────────────────────────────────────────────────
// tryInitHwDecoder(): 尝试硬件解码初始化
// ─────────────────────────────────────────────────────
bool Decoder::tryInitHwDecoder(AVCodecParameters* codecpar, AVFormatContext* fmtCtx,
                              const HwBackend* priority, int count) {
    // 解码器候选列表：
    //   [0] = avcodec_find_decoder 默认——Ubuntu 等发行版构建里 AV1 会被外部
    //         SW 库 libdav1d 抢占（纯软解、无 hwaccel 注册，任何显卡都开不了
    //         硬解，实测 "Codec doesn't support cuda" 四连的根因）
    //   [1] = 原生同名解码器（avcodec_get_name，如 "av1"——带 nvdec/vaapi/
    //         vulkan hwaccel 注册），仅当与 [0] 不同名时补充
    // 候选顺序即尝试顺序：默认先行（行为兼容），原生兜底；能力不够的卡上
    // 由启动窗口首错判死兜底回退。
    std::vector<const AVCodec*> candidates;
    const AVCodec* def_codec = avcodec_find_decoder(codecpar->codec_id);
    if (!def_codec) return false;
    candidates.push_back(def_codec);
    const char* native_name = avcodec_get_name(codecpar->codec_id);
    const AVCodec* native_codec =
        native_name ? avcodec_find_decoder_by_name(native_name) : nullptr;
    if (native_codec && native_codec != def_codec &&
        strcmp(native_codec->name, def_codec->name) != 0) {
        candidates.push_back(native_codec);
    }

    // 会话级坏档记忆：该 codec 此前运行期验证失败过 → 跳过 HW
    // （每次 load 重付 open + 失败探测没有意义）
    {
        std::lock_guard<std::mutex> lk(s_hw_bad_mu);
        if (s_hw_bad_codecs.count((int)codecpar->codec_id)) {
            MNP_LOGD_STREAM_OUT("Decoder", "hwdec.known_bad codec_id=" << codecpar->codec_id
                            << " -> SW this session");
            return false;
        }
    }

    // 确定需要尝试的设备类型
    AVHWDeviceType target_types[8];
    int num_types = 0;

    // MNP_NO_CUDA=1 时排除 CUDA 后端（SW/HW A-B 对照实验用）
    const bool no_cuda = mnp_env("MNP_NO_CUDA") != nullptr;

    // Vulkan Video 探测**不再在这里无条件跑**：原实现只要优先级
    // 里出现 VULKAN 就探测，而 Windows 优先级是 D3D11VA→CUDA→DXVA2→VULKAN，
    // 前面任一成功就永远走不到 VULKAN —— 每次开播白付 0.3~1.5s（实测占
    // decoder_init 的 82~87%，见 OPTIMIZATION_RECORD）。探测下沉到
    // tryOpenHwWithCodec 里真正轮到 VULKAN 的那一次才做，并且**结果开始生效**
    // （原来 vk_usable 赋值后从未被消费，注释承诺的"不可用→剔除"是空的）。
    if (preferred_hw_backend_ == HwBackend::AUTO) {
        // 自动模式：使用传入的平台优先级列表
        for (int i = 0; i < count && i < 8; i++) {
            AVHWDeviceType t = hwBackendToAVType(priority[i]);
            if (t != AV_HWDEVICE_TYPE_NONE) {
                if (no_cuda && t == AV_HWDEVICE_TYPE_CUDA) {
                    MNP_LOGD_STREAM_OUT("Decoder", "backend.skip backend=cuda reason=mnp_no_cuda");
                    continue;
                }
                // CUDA 排在 Linux 优先级最前：没有 NVIDIA 内核模块的机器在这里
                // 直接剔除，不付 av_hwdevice_ctx_create 的驱动初始化开销。
                if (!hwBackendDriverPresent(priority[i])) {
                    MNP_LOGD_STREAM_OUT("Decoder", "backend.skip backend="
                                    << hwBackendName(priority[i])
                                    << " reason=driver_absent");
                    continue;
                }
                target_types[num_types++] = t;
            }
        }
    } else {
        // 用户指定了后端
        AVHWDeviceType t = hwBackendToAVType(preferred_hw_backend_);
        if (t != AV_HWDEVICE_TYPE_NONE) {
            target_types[num_types++] = t;
        }
    }

    if (num_types == 0) return false;

    // 遍历解码器候选 × 目标设备类型
    for (const AVCodec* codec : candidates) {
        MNP_LOGD_STREAM_OUT("Decoder", "HW candidate decoder: " << codec->name);
        if (tryOpenHwWithCodec(codecpar, codec, priority, count,
                               target_types, num_types)) {
            return true;
        }
    }

    return false;
}

// Vulkan 能力必须对得上**当前这颗 codec**：探测的 usable() 是
// "任一所支持 codec 有即可"的粗判，直接拿来放行会出现驱动只能 Vulkan 解 H.264、
// 却给 HEVC 片源选了 VULKAN —— FFmpeg 在首帧报
// "Device type d3d11va expected ... but got vulkan" 后悄悄退回软解，
// 而 OSD 仍显示 DEC: VULKAN（此前刚批评过的那类误导状态，别在这儿复发）。
// 四类已探测 codec 均按扩展标记显式匹配，未探测/未知 codec 一律拒绝。
static bool vkCapsFitCodec(const jishi::core::VkVideoCaps& caps, enum AVCodecID id) {
    using jishi::core::VkVideoCodec;
    switch (id) {
        case AV_CODEC_ID_H264: return jishi::core::vkCapsFitCodec(caps, VkVideoCodec::kH264);
        case AV_CODEC_ID_HEVC: return jishi::core::vkCapsFitCodec(caps, VkVideoCodec::kHevc);
        // AV1/VP9 探测补齐；其它 codec 显式拒绝——旧的 default 返回
        // caps.usable() 会让"设备只有 H.264/HEVC"时任意其它 codec 都通过 Vulkan
        // 门禁，FFmpeg 打开失败后再悄悄退软解，OSD 却已经写上了 VULKAN
        // （修过同一形状的 HEVC 分支）。
        case AV_CODEC_ID_AV1:  return jishi::core::vkCapsFitCodec(caps, VkVideoCodec::kAv1);
        case AV_CODEC_ID_VP9:  return jishi::core::vkCapsFitCodec(caps, VkVideoCodec::kVp9);
        default:               return false;
    }
}

// ─────────────────────────────────────────────────────
// tryOpenHwWithCodec(): 用指定解码器遍历目标设备类型建 HW 上下文
// ─────────────────────────────────────────────────────
bool Decoder::tryOpenHwWithCodec(AVCodecParameters* codecpar, const AVCodec* codec,
                                const HwBackend* priority, int count,
                                const AVHWDeviceType* target_types, int num_types) {
    // 探测命中的 vulkan 设备号（字符串形式，交给 av_hwdevice_ctx_create 的
    // device 参数解析：UUID → 十进制索引 → 设备名）；空串=不指定，沿用默认 0 号
    std::string vk_dev;
    for (int i = 0; i < num_types; i++) {
        AVHWDeviceType dev_type = target_types[i];
        const char* dev_arg = nullptr;

        // Vulkan Video 探测按需在这里执行（前面任一后端成功就不会
        // 走到这）。判据 vulkan_loaded && has_device && VK_KHR_video_queue &&
        // VK_KHR_video_decode_queue && 当前 codec 的 decode 扩展正是 FFmpeg
        // vulkan 解码的硬前提，所以"不可用即剔除"与 FFmpeg 自己的要求一致，
        // 不存在更严；probeVkVideo 内部按进程缓存，重复调用零成本。
        if (dev_type == AV_HWDEVICE_TYPE_VULKAN) {
            mnp_startup_c_tick("dec_vk_enter");
            const char* vkdbg = mnp_env("MNP_VKPROBE");
            const bool verbose = vkdbg && vkdbg[0] && vkdbg[0] != '0';
            auto caps = jishi::core::probeVkVideo(verbose);
            mnp_startup_c_tick("dec_vk_done");
            if (!caps.usable() || !vkCapsFitCodec(caps, codecpar->codec_id)) {
                MNP_LOGD_STREAM_OUT("Decoder", "backend.skip backend=vulkan reason=probe_failed detail="
                                << (caps.error.empty() ? caps.device_name : caps.error)
                                << " codec_id=" << (int)codecpar->codec_id
                                << " -> 剔除 VULKAN，继续下一后端/软解");
                continue;
            }
            // 把满足判据的那台设备交给 FFmpeg 选卡。命中 0 号时不传
            // device 串，保持单卡机器与历史逐字节一致的行为；非 0 号必须显式
            // 指定，否则"探测说独显可用"而 FFmpeg 仍绑 0 号集显＝白放行。
            if (caps.device_index != 0) {
                vk_dev = std::to_string(caps.device_index);
                MNP_LOGI_STREAM_OUT("Decoder", "backend.vulkan_selected device=#"
                                << caps.device_index << " (" << caps.device_name
                                << ") -> 显式选卡");
            }
            dev_arg = vk_dev.empty() ? nullptr : vk_dev.c_str();
        }

        // 检查该解码器是否支持此 HW 设备
        const AVCodecHWConfig* hw_config = findHwConfig(codec, dev_type);
        if (!hw_config) {
            MNP_LOGD_STREAM_OUT("Decoder", "backend.skip reason=codec_unsupported backend="
                            << av_hwdevice_get_type_name(dev_type));
            continue;
        }

        // 创建硬件设备上下文
        mnp_startup_c_tick("dec_dev_enter");
        const auto dev_t0 = std::chrono::steady_clock::now();
        bool pinned_ok = false;
        AVBufferRef* hw_dev_ctx = nullptr;
        // 渲染端是 D3D11 时，解码纹理要带 SHADER_RESOURCE 才能被直接采样；
        // 其它渲染后端维持 FFmpeg 默认（不加 flag ⇒ 行为与历史逐字一致）。
        const unsigned d3d_bind =
            (hw_tex_srv_bind_ && dev_type == AV_HWDEVICE_TYPE_D3D11VA)
                ? jishi::core::d3d11DecoderSrvBindFlags() : 0u;
        // 用户点了适配器：只有 D3D11VA 有"自己建设备"这条路（device 串不被
        // 该类型接受）。建不出来就照原路走，选卡失败绝不能变成播放失败。
        if (!gpu_adapter_.empty() && dev_type == AV_HWDEVICE_TYPE_D3D11VA) {
            hw_dev_ctx = createD3D11DeviceOnAdapter(gpu_adapter_.c_str(), d3d_bind);
            pinned_ok = (hw_dev_ctx != nullptr);
        }
        // 同管线换台：渲染端已绑定上一场的 D3D11 设备（AddRef 后一直
        // 活着），新解码器必须落在同一个设备上——另建一个设备会让渲染端拿
        // 旧 device 去 Present/采样新 device 的纹理，直接 DEVICE_REMOVED。
        // 钉卡路径优先（用户显式选择高于会话复用）。
        if (!hw_dev_ctx && dev_type == AV_HWDEVICE_TYPE_D3D11VA && hw_device_reuse_) {
            hw_dev_ctx = av_buffer_ref(hw_device_reuse_);
            if (hw_dev_ctx) {
                MNP_LOGD_OUT("Decoder", "复用会话 D3D11 设备（渲染端已绑定）");
            }
        }
        if (!hw_dev_ctx) hw_dev_ctx = createHwDeviceContext(dev_type, dev_arg);
        // 设备级 BindFlags 只能在 create **成功之后**改：
        // av_hwdevice_ctx_alloc + av_hwdevice_ctx_init 那条路不会跑 device_create，
        // 默认设备压根不存在，d3d11_device_init 解引用 device==NULL 直接段错误
        //（实测 exit=139）。而 frames 上下文是解码器首帧才建的，现在改照样生效
        // ——渲染端 bind 时会打出真实 BindFlags，0x208 才算成。
        if (hw_dev_ctx && d3d_bind) {
#ifdef _WIN32
            AVHWDeviceContext* hc = reinterpret_cast<AVHWDeviceContext*>(hw_dev_ctx->data);
            reinterpret_cast<AVD3D11VADeviceContext*>(hc->hwctx)->BindFlags = d3d_bind;
            MNP_LOGD_STREAM_OUT("Decoder", "D3D11VA 设备 BindFlags=0x" << std::hex << d3d_bind
                            << std::dec << "（渲染端要直接采样解码纹理）");
#endif
        }
        mnp_startup_c_tick("dec_dev_done");
#ifdef _WIN32
        // 标签要说清是哪条路：钉卡请求**失败会静默回退默认**，只按"用户给没给
        // --gpu-adapter"打标签就会把钉卡失败的那批读成"钉卡成功但很慢"——假标签比没标签更坏。
        if (dev_type == AV_HWDEVICE_TYPE_D3D11VA) {
            const double dev_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - dev_t0).count();
            logD3d11DeviceIdentity(hw_dev_ctx, dev_ms,
                                   pinned_ok ? "钉卡自建"
                                             : (gpu_adapter_.empty() ? "默认枚举"
                                                                     : "钉卡失败->回退默认"));
        }
#endif
        if (!hw_dev_ctx) {
            MNP_LOGD_STREAM_OUT("Decoder", "Failed to create device: "
                            << av_hwdevice_get_type_name(dev_type));
            continue;
        }

        // 分配解码器上下文
        codec_ctx_ = avcodec_alloc_context3(codec);
        // 测试钩子：伪造上下文分配失败（默认关），覆盖"设备上下文已持有、
        // context 未建"这条回收分支。
        if (const char* fk = mnp_env("MNP_FAKE_DEC_ALLOC_FAIL"); fk && fk[0] && fk[0] != '0') {
            avcodec_free_context(&codec_ctx_);
            codec_ctx_ = nullptr;
        }
        if (!codec_ctx_) {
            av_buffer_unref(&hw_dev_ctx);
            continue;
        }

        int ret = avcodec_parameters_to_context(codec_ctx_, codecpar);
        if (ret < 0) {
            avcodec_free_context(&codec_ctx_);
            av_buffer_unref(&hw_dev_ctx);
            continue;
        }
        codec_ctx_->max_pixels = kMaxDecodePixels;

        // 设置硬件设备上下文
        codec_ctx_->hw_device_ctx = av_buffer_ref(hw_dev_ctx);

        // 设置 get_format 回调，传递设备类型信息
        // 设备类型必须存在比本函数更长寿的地方：get_format 是解码时才回调的（#74）。
        get_format_hw_type_ = dev_type;
        codec_ctx_->opaque = &get_format_hw_type_;
        codec_ctx_->get_format = getHwFormat;

        // 设置多线程解码（HW 路径固定 2 个帧线程：NVDEC 不做 CPU 解码，
        // 线程数只影响 FFmpeg 的**帧级流水深度**）。
        // 【seek 时延】8 线程时 FF_THREAD_FRAME 把输出滞后 8 帧，
        // 4K 随机拖动实测 flush→首个解码帧 p50 61.5ms / K→T 64.8ms；
        // 降到 2 线程后为 41.4ms / 51.4ms（总 p50 180→161ms），
        // 4K30 稳态 12s drops=0（1/2/8 线程同样 0 丢帧）。高帧率/高码率
        // 需要更多并行时再按实测上调，不用核数盲配。
        constexpr int kHwFrameThreads = 2;
        codec_ctx_->thread_count = kHwFrameThreads;
        codec_ctx_->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;

        // 打开解码器
        mnp_startup_c_tick("dec_open_enter");
        ret = avcodec_open2(codec_ctx_, codec, nullptr);
        // 测试钩子：伪造打开失败（默认关），覆盖"context 已分配、设备上下文外层持有"
        // 的半程回收分支。
        if (const char* fk = mnp_env("MNP_FAKE_DEC_OPEN_FAIL"); fk && fk[0] && fk[0] != '0') ret = AVERROR(ENOMEM);
        mnp_startup_c_tick("dec_open_done");
        if (ret < 0) {
            MNP_LOGD_STREAM_OUT("Decoder", "codec.open_failed path=hw backend="
                            << av_hwdevice_get_type_name(dev_type));
            avcodec_free_context(&codec_ctx_);
            av_buffer_unref(&hw_dev_ctx);
            continue;
        }

        // 成功！保存 HW 设备上下文和激活的后端
        hw_device_ctx_ = hw_dev_ctx;
        // 留一份设备引用给下一次 init（同管线换台）：渲染端绑定的是这个设备
        if (dev_type == AV_HWDEVICE_TYPE_D3D11VA) {
            av_buffer_unref(&hw_device_reuse_);
            hw_device_reuse_ = av_buffer_ref(hw_dev_ctx);
        }
        for (int j = 0; j < count; j++) {
            if (hwBackendToAVType(priority[j]) == dev_type) {
                active_hw_backend_ = priority[j];
                break;
            }
        }
        if (active_hw_backend_ == HwBackend::NONE) {
            active_hw_backend_ = preferred_hw_backend_.load();
        }

        MNP_LOGD_STREAM_OUT("Decoder", "HW decode initialized: "
                        << av_hwdevice_get_type_name(dev_type)
                        << " (" << width_ << "x" << height_ << ")");

        return true;
    }

    return false;
}

// ─────────────────────────────────────────────────────
// fallbackToSw(): HW 判死回退公共实现
// 记录会话坏档 + 释放 HW 上下文 + 复用 tryInitSwDecoder 重建（线程数调优
// 与 HEVC 特判与正常 SW 路径一致）。调用方须持有 codec_mutex_。
// ─────────────────────────────────────────────────────
bool Decoder::fallbackToSw() {
    if (!codec_ctx_) return false;
    const bool was_deferred = fallback_deferred_;
    // GL interop 只在进入延迟回退的首轮清理一次；后续重试只非阻塞检查 pinned 槽，
    // 不再每次重拆 GL 资源，也不在 codec_mutex_ 里每次 wait_for 2 秒。
    if (!fallback_gl_shutdown_done_) {
        jishi::gfx::cuda_gfx_shutdown_gl();
        fallback_gl_shutdown_done_ = true;
    }
    fallback_deferred_ = false;
    if (!jishi::gfx::cuda_gfx_try_release_session()) {
        fallback_deferred_ = true;
        if (!was_deferred) {
            MNP_LOGW_ERR("Decoder", "fallback deferred reason=cuda_slots_active");
        }
        return false;
    }
    fallback_gl_shutdown_done_ = false;
    fallback_retry_shift_ = 0;
    fallback_next_try_ = {};
    MNP_LOGW_STREAM_ERR("Decoder", "fallbackToSw: codec="
                    << avcodec_get_name(codec_ctx_->codec_id) << " backend="
                    << (int)active_hw_backend_.load() << " decoded_ok=" << hw_decoded_frames_
                    << " consecutive_err=" << consecutive_hw_errors_);

    // 会话级坏档（同 codec 本进程后续 load 跳过 HW 重试）
    {
        std::lock_guard<std::mutex> lk(s_hw_bad_mu);
        s_hw_bad_codecs.insert((int)codec_ctx_->codec_id);
    }

    // 保存编解码器参数
    AVCodecParameters* codecpar = avcodec_parameters_alloc();
    if (!codecpar) return false;
    avcodec_parameters_from_context(codecpar, codec_ctx_);

    // 清理当前 HW 上下文
    avcodec_free_context(&codec_ctx_);
    if (hw_device_ctx_) {
        av_buffer_unref(&hw_device_ctx_);
    }
    if (hw_frames_ctx_) {
        av_buffer_unref(&hw_frames_ctx_);
    }

    // 复用 tryInitSwDecoder 重建
    if (tryInitSwDecoder(codecpar)) {
        active_hw_backend_ = HwBackend::NONE;
        hw_path_engaged_ = false;   // 回退之后"在硬解"这个断言不再成立
        MNP_LOGI_STREAM_OUT("Decoder", "fallback.to_sw state=done");
    } else {
        // SW 重建失败：置空避免半初始化 ctx 被 decode() 误用
        avcodec_free_context(&codec_ctx_);
        MNP_LOGE_STREAM_ERR("Decoder", "fallback.to_sw state=failed reason=sw_rebuild");
    }
    avcodec_parameters_free(&codecpar);
    return active_hw_backend_ == HwBackend::NONE && codec_ctx_ != nullptr;
}

void Decoder::cachePendingPacket(AVPacket* packet) {
    if (!packet) return;
    AVPacket* cached = av_packet_alloc();
    if (cached && av_packet_ref(cached, packet) >= 0) {
        pending_pkts_.push_back(cached);
    } else {
        av_packet_free(&cached);
        MNP_LOGW_ERR("Decoder", "packet cache failed reason=packet_ref");
    }
}

void Decoder::promoteDeferredFallbackPacket() {
    AVPacket* packet = deferred_fallback_pkt_.release();
    if (packet) pending_pkts_.push_front(packet);
    fallback_deferred_ = false;
}

void Decoder::fallbackAndCachePacket(AVPacket* packet) {
    if (fallbackToSw()) {
        promoteDeferredFallbackPacket();
        cachePendingPacket(packet);
    } else if (fallback_deferred_) {
        if (deferred_fallback_pkt_.empty()) {
            if (packet && !deferred_fallback_pkt_.stash(packet)) {
                MNP_LOGW_ERR("Decoder", "packet cache failed reason=deferred_ref");
            }
        } else {
            cachePendingPacket(packet);
        }
    }
}

// ─────────────────────────────────────────────────────
// tryInitSwDecoder(): 纯软件解码初始化（原有逻辑 + 优化）
// ─────────────────────────────────────────────────────
bool Decoder::tryInitSwDecoder(AVCodecParameters* codecpar) {
    const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) {
        MNP_LOGE_STREAM_ERR("Decoder", "codec.not_found codec_id=" << codecpar->codec_id);
        return false;
    }

    codec_ctx_ = avcodec_alloc_context3(codec);
    // 测试钩子：伪造软解上下文分配失败（默认关）。
    if (const char* fk = mnp_env("MNP_FAKE_DEC_ALLOC_FAIL"); fk && fk[0] && fk[0] != '0') {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }
    if (!codec_ctx_) return false;

    int ret = avcodec_parameters_to_context(codec_ctx_, codecpar);
    if (ret < 0) return false;
    codec_ctx_->max_pixels = kMaxDecodePixels;

    // 多线程解码配置（按分辨率选择线程数）
    int thread_count = chooseThreadCount(width_, height_);
    codec_ctx_->thread_count = thread_count;
    codec_ctx_->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;

    MNP_LOGD_STREAM_OUT("Decoder", "SW decode: " << thread_count << " threads");

    // 针对不同编码器的优化
    if (codecpar->codec_id == AV_CODEC_ID_HEVC || codecpar->codec_id == AV_CODEC_ID_H265) {
        // 【诊断开关】MNP_NO_FAST=1 禁用 FAST 标志（CLI 对照实验变量）
        if (!mnp_env("MNP_NO_FAST")) {
            codec_ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
            MNP_LOGD_OUT("Decoder", "HEVC optimize: fast=ON");
        }
    }
    // 不手动设置 refs 和 max_b_frames，让 FFmpeg 根据视频流自动检测
    // 不设置 AV_CODEC_FLAG_LOW_DELAY，避免帧重排序问题

    // 【MEM 取证·MNP_MEM_DIAG】软解才装计数回调：行为与默认一致（转发给
    // avcodec_default_get_buffer2），只在开关打开时增加一次 buf 字节累加。
    if (mnp_env("MNP_MEM_DIAG")) {
        codec_ctx_->get_buffer2 = &Decoder::countedGetBuffer2;
    }

    ret = avcodec_open2(codec_ctx_, codec, nullptr);
    // 测试钩子：伪造软解打开失败（默认关）；失败必须释放已分配的 context。
    if (const char* fk = mnp_env("MNP_FAKE_DEC_OPEN_FAIL"); fk && fk[0] && fk[0] != '0') ret = AVERROR(ENOMEM);
    if (ret < 0) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
        return false;
    }

    if (mnp_env("MNP_MEM_DIAG")) {
        MNP_LOGD_ERR("MEM", "swdec.alloc w=%d h=%d threads=%d active_type=%d "
                     "has_b_frames=%d refs=%d",
                     width_, height_, codec_ctx_->thread_count,
                     codec_ctx_->active_thread_type,
                     codec_ctx_->has_b_frames, codec_ctx_->refs);
    }

    MNP_LOGD_STREAM_OUT("Decoder", "SW decode ready (" << width_ << "x" << height_ << ")");
    return true;
}

// ─────────────────────────────────────────────────────
// decode(): 解码 + HW→CPU 自动传输
// 【收干式驱动】与 ffplay/CLI 驱动模式等价：每次调用都 send 当前包
// （EAGAIN 时缓存），然后循环 receive 到 EAGAIN/EOF 收干解码器输出，
// 返回积压帧队首（FIFO），余帧缓存在 out_frames_ 由后续调用逐次返回。
// 【丢包铁律】decode() 的任何返回路径都必须让 pkt 进入 send 或 pending：
// 曾因"消费积压帧时提前 return"与"补发 EAGAIN 时 return"两个同构 bug
// 静默丢弃当前包（demuxLoop 随后 unref），造成 4K 10-bit HEVC 每 GOP
// 参考链断裂，海量 "Could not find ref with POC" + 内容快进 + 音画失步。
// ─────────────────────────────────────────────────────
bool Decoder::decodeBackpressured() const {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    // 延迟回退且内部待补发包积压超过 24 个时通知上游稍缓供包（软上限背压）。
    return fallback_deferred_ && pending_pkts_.size() >= 24;
}

AVFrame* Decoder::popDeferredOutputFrame() {
    // 调用方须持 codec_mutex_：把回退延迟前已收干进 out_frames_ 的帧继续交付下游。
    if (out_frames_.empty()) return nullptr;
    AVFrame* f = out_frames_.front();
    out_frames_.pop_front();
    if (!f) return nullptr;
    if (isHwPixelFormat((AVPixelFormat)f->format)) {
        AVFrame* cpu = transferHwFrame(f);
        av_frame_free(&f);
        return cpu;
    }
    return f;
}

AVFrame* Decoder::decode(AVPacket* pkt) {
    std::lock_guard<std::mutex> lock(codec_mutex_);

    if (!codec_ctx_) return nullptr;

    if (fallback_deferred_) {
        const auto now = std::chrono::steady_clock::now();
        bool ready_sw = false;
        if (now >= fallback_next_try_) {
            if (fallbackToSw() && !fallback_deferred_) {
                promoteDeferredFallbackPacket();
                ready_sw = true;
            } else if (fallback_deferred_) {
                // 20ms → 40ms → 80ms → 160ms → 200ms 封顶退避；重试间隔内不再碰释放逻辑。
                const int shift = std::min(fallback_retry_shift_, 3);
                const long long interval_ms = 20LL << shift;
                fallback_retry_shift_ = std::min(fallback_retry_shift_ + 1, 4);
                fallback_next_try_ = now + std::chrono::milliseconds(interval_ms);
            }
        }
        if (!ready_sw) {
            // 暂存本包保持码流顺序（绝不丢包）；同时继续吐出已收干帧供下游消费与释放引用。
            if (pkt) cachePendingPacket(pkt);
            return popDeferredOutputFrame();
        }
    }

    // 1. 按码流顺序补发缓存队列（send EAGAIN 时停止）
    while (!pending_pkts_.empty()) {
        int pret = avcodec_send_packet(codec_ctx_, pending_pkts_.front());
        if (pret == AVERROR(EAGAIN)) {
            break;
        }
        AVPacket* p = pending_pkts_.front();
        pending_pkts_.pop_front();
        av_packet_free(&p);
        if (pret < 0) {
            // 真正的解码错误，放弃该缓存包（打印便于诊断）
            MNP_LOGW_STREAM_ERR("Decoder", "packet.send_failed reason=cached_packet ret=" << pret);
        }
    }

    // 2. 发送当前 packet。绝不允许跳过 pending 队列（码流顺序不可破坏，
    //    否则 HEVC 参考链断裂 → 持续 "Could not find ref with POC"）：
    //    - pending 已清空才 send 当前包
    //    - send EAGAIN（或 pending 未清空）时当前包追加到队尾等待补发
    // 【丢包铁律】decode() 的任何返回路径都必须让 pkt 进入 send 或
    //    pending——绝不丢弃（曾因提前 return 丢包导致每 GOP 参考链断裂）
    int ret = AVERROR(EAGAIN);
    bool current_sent = false;
    if (pending_pkts_.empty()) {
        ret = avcodec_send_packet(codec_ctx_, pkt);
        current_sent = ret >= 0;
    }
    if (ret == AVERROR(EAGAIN)) {
        // 输入队列满（或 pending 未清空）：缓存当前 packet，绝不丢弃
        cachePendingPacket(pkt);
    } else if (ret < 0) {
        // 真正的解码错误：不 return，输出端可能还有帧可收
        MNP_LOGW_STREAM_ERR("Decoder", "packet.send_failed reason=current_packet ret=" << ret);
        // send 阶段判死（实测 NVDEC 拒绝 AV1 的形态：
        // get_format 协商失败 → send EINVAL，receive 永远到不了——旧判定
        // 只挂在 receive 上导致空转到 EOF）。回退前缓存当前包：SW ctx
        // 需要它续上码流位置（丢包铁律：pkt 必须进 send 或 pending）。
        if (active_hw_backend_ != HwBackend::NONE) {
            consecutive_hw_errors_++;
            char errbuf[160] = {0};
            av_strerror(ret, errbuf, sizeof(errbuf));
            MNP_LOGW_STREAM_ERR("Decoder", "HW send error #" << consecutive_hw_errors_
                            << " ret=" << ret << " (" << errbuf << ") decoded_ok="
                            << hw_decoded_frames_);
            if (hwFallbackNow(consecutive_hw_errors_, hw_decoded_frames_,
                              HW_ERROR_THRESHOLD)) {
                MNP_LOGW_STREAM_ERR("Decoder", "fallback.to_sw trigger=hw_send_failed errors="
                                << consecutive_hw_errors_ << " decoded_ok=" << hw_decoded_frames_);
                fallbackAndCachePacket(pkt);
            }
        }
    }

    // 3. 收干解码器输出（循环 receive 到 EAGAIN/EOF），余帧入 out_frames_
    while (true) {
        AVFrame* f = receiveDecodedFrame(current_sent ? pkt : nullptr);
        if (!f) break;  // EAGAIN/EOF 或传输失败
        out_frames_.push_back(f);
    }

    // 4. 返回队首帧（【方案 d】HW→CPU 转换延迟到此刻：槽位只被即将可见的帧
    //    占用——至多 1 帧在途转换 + 队列/渲染端可见帧，渲染端 pop/release 始终
    //    能归还槽位 → 不可能死锁。postProcessHwFrame 全路径接管 first 的
    //    所有权：转换成功释放原始 HW 帧；失败返回 nullptr 时同样已释放。）
    if (out_frames_.empty()) return nullptr;
    AVFrame* first = out_frames_.front();
    out_frames_.pop_front();
    if (isHwPixelFormat((AVPixelFormat)first->format)) {
        first = postProcessHwFrame(first);
        if (!first) return nullptr;
    }

    // 解码耗时计量已移至管线 demuxLoop 的窗口法（recordDecodeWindow）：
    // 帧线程解码的真实成本发生在线程池，按 decode() 调用计量会被积压返回稀释
    // （实测 EAGAIN 空转/积压返回占 88%，EWMA 被稀释到 0.18ms，性能等级失真）。
    // 窗口法测"解码线程忙碌时间/产出帧数"，对同步/异步解码均鲁棒。
    return first;
}

// ─────────────────────────────────────────────────────
// receiveDecodedFrame(): 收帧 + HW 回退判定 + 预测记录（HW 后处理见 decode() step 4）
// ─────────────────────────────────────────────────────
AVFrame* Decoder::receiveDecodedFrame(AVPacket* current_sent_packet) {
    AVFrame* frame = av_frame_alloc();
    if (!frame) return nullptr;

    int ret = avcodec_receive_frame(codec_ctx_, frame);

    // 智能HW回退：
    // - 启动窗口（HW 上下文 0 出帧）：首个真实解码错误即判死——hwaccel 注册
    //   表不校验 GPU 代际（Pascal+AV1：open 成功运行期必败），等满稳态阈值
    //   只多白付失败解码 + 片头停顿
    // - 稳态（已成功出帧）：保持连续 5 次阈值，容忍瞬态位流/DPB 错误不脱硬解
    if (ret < 0 && active_hw_backend_ != HwBackend::NONE) {
        // 忽略正常的错误码（EAGAIN、EOF等）
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            consecutive_hw_errors_++;
            char errbuf[160] = {0};
            av_strerror(ret, errbuf, sizeof(errbuf));
            MNP_LOGW_STREAM_ERR("Decoder", "HW receive error #" << consecutive_hw_errors_
                            << " ret=" << ret << " (" << errbuf << ") decoded_ok="
                            << hw_decoded_frames_);
            if (hwFallbackNow(consecutive_hw_errors_, hw_decoded_frames_,
                              HW_ERROR_THRESHOLD)) {
                fallbackAndCachePacket(current_sent_packet);
                MNP_LOGW_STREAM_ERR("Decoder", "fallback.to_sw trigger=hw_decode_failed errors="
                                << consecutive_hw_errors_ << " decoded_ok=" << hw_decoded_frames_);
                av_frame_free(&frame);
                return nullptr;
            }
        }
        // 正常错误，返回nullptr让调用方继续
        av_frame_free(&frame);
        return nullptr;
    }

    // 成功解码一帧，重置错误计数
    if (ret == 0) {
        consecutive_hw_errors_ = 0;
        if (active_hw_backend_ != HwBackend::NONE) {
            // 只有帧真的挂着 hw_frames_ctx 才算"硬解出了一帧"。
            // profile 不支持时 FFmpeg 在首帧 get_format 后自己退回软件格式，正常出帧、
            // 没有错误码 ⇒ 旧代码把这些软件帧计成硬解成功，既骗了 [DECODE] 的措辞，
            // 也骗了 hwFallbackNow 的"启动窗口/稳态"之分（判死锚）。
            if (frame->hw_frames_ctx != nullptr) {
                hw_path_engaged_ = true;
                hw_decoded_frames_++;  // 启动窗口判定锚（0=启动窗口）
            } else if (!hw_sw_frame_warned_) {
                // HW 上下文还活着却出了无 hw_frames_ctx 的帧：
                // FFmpeg 在 get_format 协商阶段自己退回了软件格式（驱动拒绝/设备忙）。
                // 这时 active backend 仍是 D3D11VA、没有任何错误码，旧日志只会写
                // "软件(CPU)·请求过…"，看不出是 FFmpeg 内部回退。
                hw_sw_frame_warned_ = true;
                MNP_LOGW_STREAM_ERR("Decoder", "HW 通道未生效：帧无 hw_frames_ctx；"
                                "FFmpeg 在 get_format 协商阶段回退软解（backend="
                                << (int)active_hw_backend_.load() << " codec="
                                << avcodec_get_name(codec_ctx_->codec_id)
                                << "）——不是解码错误，是首帧协商失败");
            }
        }
    }

    if (ret == 0) {
        last_pts_ = frame->pts;

        // 【槽位死锁修复（方案 d）】接收路径不做 HW→CPU 转换，直接返回原始帧。
        // 原因：转换会立即消耗锁页槽位，而转换后的帧存入 out_frames_ FIFO 后
        // 对渲染端不可见——FIFO 积压多帧 + 视频队列 + last_video_frame_ 可占满
        // 4 槽环，队列空后渲染无可释放帧 → acquire_slot 永久等待 → demux 卡死。
        // HW→CPU 转换延迟到 decode() 返回队首时进行（见 decode() step 4），
        // 槽位只被"即将可见"的帧占用，渲染端 pop/release 始终能推进。
        return frame;
    } else {
        av_frame_free(&frame);
        return nullptr;
    }
}

// ─────────────────────────────────────────────────────
// 查询 HW 帧池 SW 像素格式（NV12/P010...， 供管线协商传输模式）
AVPixelFormat Decoder::getHwSwFormat() const {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    // 成员 hw_frames_ctx_ 从未赋值；FFmpeg 在 avcodec_open2 后于 codec_ctx_ 上
    // 挂载帧池引用，从那里读取
    AVBufferRef* frames_ref = hw_frames_ctx_ ? hw_frames_ctx_
                                             : (codec_ctx_ ? codec_ctx_->hw_frames_ctx : nullptr);
    if (frames_ref) {
        AVHWFramesContext* fw = (AVHWFramesContext*)frames_ref->data;
        return fw->sw_format;
    }
    return AV_PIX_FMT_NONE;
}

// transferHwFrame(): HW → CPU 帧传输
// ─────────────────────────────────────────────────────
AVFrame* Decoder::transferHwFrame(AVFrame* hw_frame) {
    // 态 B：帧缺帧池 ctx（软解帧 / 池摘挂 / 异常帧）优雅返空，不解引用空
    // hw_frames_ctx。与"解码器未打开 codec_ctx_ 空"是两条不同分支，勿合并。
    if (!hw_frame || !hw_frame->hw_frames_ctx) return nullptr;

    AVFrame* cpu_frame = av_frame_alloc();
    if (!cpu_frame) return nullptr;

    AVHWFramesContext* hw_frames_ctx_data = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
    enum AVPixelFormat cpu_format = hw_frames_ctx_data->sw_format;

    cpu_frame->width  = hw_frame->width;
    cpu_frame->height = hw_frame->height;
    cpu_frame->format = cpu_format;

    int ret = av_frame_get_buffer(cpu_frame, 0);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    ret = av_frame_copy_props(cpu_frame, hw_frame);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    ret = av_hwframe_transfer_data(cpu_frame, hw_frame, 0);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    return cpu_frame;
}

// ─────────────────────────────────────────────────────
// ─────────────────────────────────────────────────────
// 【解码路径可观测】解码侧适配器名（只查一次并缓存）
// ─────────────────────────────────────────────────────
std::string Decoder::hwAdapterName() {
    // hw_adapter_queried_ 是懒查缓存，可能被协商期主线程与渲染/诊断线程
    // 并发读取；与 decode()/init() 同一把 codec_mutex_ 保护。按值返回拷贝，
    // 调用方不再持有成员引用。
    std::lock_guard<std::mutex> lock(codec_mutex_);
    // CUDA 后端（Linux/嵌入式）没有 DXGI 可查：用当前 CUDA 上下文的
    // 设备名。上下文尚未就绪时返回空（不缓存），由上层下次再问或退回显示侧名字。
    if (active_hw_backend_ == HwBackend::CUDA && hw_adapter_name_.empty()) {
        const char* n = jishi::gfx::cuda_gfx_device_name();
        if (n && *n) {
            hw_adapter_name_ = n;
            hw_adapter_queried_ = true;
        }
        return hw_adapter_name_;
    }
    // Vulkan Video 后端从探测缓存取实际命中的物理设备名，供「解码路径结论」
    // 日志的适配器字段显示真实硬解卡（此前该后端恒为空）。
    if (active_hw_backend_ == HwBackend::VULKAN) {
        const auto caps = jishi::core::probeVkVideo(false);
        if (!caps.device_name.empty()) hw_adapter_name_ = caps.device_name;
        hw_adapter_queried_ = true;
        return hw_adapter_name_;
    }
    if (hw_adapter_queried_) return hw_adapter_name_;
    hw_adapter_queried_ = true;
#ifdef _WIN32
    if (active_hw_backend_ != HwBackend::D3D11VA || !hw_device_ctx_) return hw_adapter_name_;
    AVHWDeviceContext* dev = (AVHWDeviceContext*)hw_device_ctx_->data;
    if (!dev || !dev->hwctx) return hw_adapter_name_;
    AVD3D11VADeviceContext* d3d = (AVD3D11VADeviceContext*)dev->hwctx;
    ID3D11Device* device = d3d->device;
    if (!device) return hw_adapter_name_;
    // 该上下文自带锁：FFmpeg 内部与我们的线程可能同时碰同一设备
    if (d3d->lock) d3d->lock(device);
    // 注意走 IDXGIDevice::GetAdapter，而不是 ID3D11Device::GetAdapter——后者在这个
    // SDK（10.0.26100）的 d3d11.h 里根本没声明（实测 C2039），而前者是 dxgi.h 的正式成员。
    // QueryInterface 的 IID 由 dxgi.h 的 DECLARE_INTERFACE_IID_ 内联提供，不需要额外库。
    IDXGIDevice* dxgi_dev = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice),
                                         reinterpret_cast<void**>(&dxgi_dev))) && dxgi_dev) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                const int wlen = lstrlenW(desc.Description);
                const int utf8 = WideCharToMultiByte(CP_UTF8, 0, desc.Description, wlen,
                                                     nullptr, 0, nullptr, nullptr);
                if (utf8 > 0) {
                    hw_adapter_name_.resize((size_t)utf8);
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, wlen,
                                        &hw_adapter_name_[0], utf8, nullptr, nullptr);
                }
                char vend[24];
                snprintf(vend, sizeof(vend), " (0x%04x)", desc.VendorId);
                hw_adapter_name_ += vend;   // 0x8086=Intel 0x10de=NVIDIA 0x1002=AMD/ATI
            }
            adapter->Release();
        }
        dxgi_dev->Release();
    }
    if (d3d->unlock) d3d->unlock(device);
#endif
    return hw_adapter_name_;
}

// postProcessHwFrame(): 按传输模式后处理 HW 帧
//   2 = GL interop 零拷贝：HW 帧直接直通（data[] 为 CUdeviceptr），
//       由渲染线程经 CUDA interop 写入 GL 纹理
//   1 = pinned 异步：cuMemcpy2DAsync 下载到锁页内存环，渲染线程事件同步
//   0 = 同步 CPU：av_hwframe_transfer_data（原有路径）
// 任一高阶模式失败自动降级到低阶模式，并保证始终返回可用帧或 nullptr
// ─────────────────────────────────────────────────────
// 运行期挂接/摘除 GL 零拷贝：与 decode() 共用同一把锁；
// 下一帧 postProcessHwFrame 看到 transfer_mode_==0 时按 target 升级。
void Decoder::enableInteropPassthrough(int target) {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    interop_available_ = true;
    passthrough_target_ = target;
    transfer_mode_logged_ = false;
    // CUDA headless 起步通常是 pinned(1)；挂接 sink 后先归 0，让下一帧
    // postProcessHwFrame 按 target 做能力校验再升到零拷贝。
    if (transfer_mode_ != 2 && transfer_mode_ != 3) {
        transfer_mode_ = 0;
    }
    MNP_LOGI_STREAM_OUT("Decoder", "render.sink_attached next_frame=zero_copy target_mode="
                    << target);
}

void Decoder::disableInteropPassthrough() {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    interop_available_ = false;
    transfer_mode_ = 0;
    transfer_mode_logged_ = false;
    MNP_LOGI_STREAM_OUT("Decoder", "render.sink_detached transfer=sync_cpu");
}

AVFrame* Decoder::postProcessHwFrame(AVFrame* hw_frame) {
    // 态 B：帧缺帧池 ctx 优雅返空（同 transferHwFrame）；不碰 codec_ctx_。
    // 接管所有权：空 ctx 分支同样释放 hw_frame，避免早退泄漏。
    if (!hw_frame) return nullptr;
    if (!hw_frame->hw_frames_ctx) {
        av_frame_free(&hw_frame);
        return nullptr;
    }

    AVHWFramesContext* fw = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
    enum AVPixelFormat sw_format = fw->sw_format;

    // 【interop 协商下沉·真机修复】load 阶段的协商读不到
    // sw_format（FFmpeg 的 hw_frames_ctx 首帧协商才挂载，getHwSwFormat
    // 返回 NONE 实证 → transfer mode 恒落 0）。每帧必经此处：首帧时
    // hw_frames_ctx 已就绪，把 load 传入的 interop_available_ 补完成
    // 0→2 升级；sw_format 不支持则永久关闭（不反复重试）。
    const bool sink_frame =
        hw_frame->format == AV_PIX_FMT_D3D11 ||
        (hw_frame->format == AV_PIX_FMT_CUDA && passthrough_target_ == 2) ||
        // Linux VAAPI：帧原样交给 GL 渲染端，由 EGLImage 直接采样 DRM_PRIME 平面
        (hw_frame->format == AV_PIX_FMT_VAAPI && passthrough_target_ == 2);
    if (transfer_mode_ == 0 && interop_available_ && sink_frame &&
        !interop_neg_failed_) {
        const bool swfmt_ok = (sw_format == AV_PIX_FMT_NV12 ||
                               sw_format == AV_PIX_FMT_P010LE ||
                               sw_format == AV_PIX_FMT_P010BE);
        if (swfmt_ok) {
            transfer_mode_ = passthrough_target_.load();   // 2=GL interop / 3=同 API 直采
            transfer_mode_logged_ = false;  // 让模式日志按新模式重打
            const char* swfmt_name = av_get_pix_fmt_name(sw_format);
            if (hw_frame->format == AV_PIX_FMT_VAAPI) {
                MNP_LOGD_STREAM_OUT("Decoder", "VAAPI negotiation deferred to first frame"
                                << " -> mode " << transfer_mode_ << " zero-copy ("
                                << (sw_format == AV_PIX_FMT_NV12 ? "NV12" : "P010") << ")");
            } else if (hw_frame->format == AV_PIX_FMT_CUDA) {
                MNP_LOGD_STREAM_OUT("Decoder", "CUDA negotiation confirmed on first frame"
                                << " -> mode " << transfer_mode_ << " zero-copy ("
                                << (swfmt_name ? swfmt_name : "unknown") << ")");
            } else {
                MNP_LOGD_STREAM_OUT("Decoder", "D3D11 negotiation deferred to first frame"
                                << " -> mode " << transfer_mode_ << " zero-copy ("
                                << (sw_format == AV_PIX_FMT_NV12 ? "NV12" : "P010") << ")");
            }
        } else {
            interop_neg_failed_ = true;
            const char* swfmt_name = av_get_pix_fmt_name(sw_format);
            const int reg_ret = jishi::gfx::cuda_gfx_last_gl_interop_error();
            if (hw_frame->format == AV_PIX_FMT_VAAPI) {
                MNP_LOGD_STREAM_OUT("Decoder", "VAAPI sw_format " << (int)sw_format
                                << " not interop-capable -> keep SYNC-CPU");
            } else if (hw_frame->format == AV_PIX_FMT_CUDA) {
                // 同卡探测成功但真实 sw_format 不能零拷贝：一次性降到 pinned（不再重试），
                // 降级原因必须带格式名与探测/注册返回码。
                const bool pinned_ok = jishi::gfx::cuda_gfx_pinned_available();
                transfer_mode_ = pinned_ok ? 1 : 0;
                transfer_mode_logged_ = false;
                MNP_LOGW_STREAM_ERR("Decoder", "cuda.interop state=downgraded"
                                << " reason=sw_format_unsupported"
                                << " swfmt=" << (swfmt_name ? swfmt_name : "unknown")
                                << " swfmt_id=" << (int)sw_format
                                << " ret=" << reg_ret
                                << " -> " << (pinned_ok ? "pinned 异步 DtoH" : "同步 DtoH"));
            } else {
                MNP_LOGD_STREAM_OUT("Decoder", "D3D11 sw_format " << (int)sw_format
                                << " not interop-capable -> keep SYNC-CPU");
            }
        }
    }

    // 模式 2/3：零拷贝直通（2=GL interop，3=D3D11 后端同 API 直采；
    // 两者对帧的处理相同——原样交出，区别只在渲染侧怎么用它）
    if (transfer_mode_ == 2 || transfer_mode_ == 3) {
        if (sw_format == AV_PIX_FMT_NV12 ||
            sw_format == AV_PIX_FMT_P010LE || sw_format == AV_PIX_FMT_P010BE) {
            if (!transfer_mode_logged_) {
                transfer_mode_logged_ = true;
                // 措辞通用化：模式 2 直通对 CUDA 与 D3D11VA 同语义
                //（Windows 启动时由管线按 D3D11VA 后端协商 setTransferMode(2)）
                const char* sink_label =
                    (transfer_mode_ == 3) ? "same-API D3D11 sampling"
                    : (hw_frame->format == AV_PIX_FMT_VAAPI) ? "GL interop/EGLImage"
                                                             : "GL interop";
                MNP_LOGD_STREAM_OUT("Decoder", "zero-copy passthrough: HW frames -> "
                                  << sink_label << " ("
                                  << (sw_format == AV_PIX_FMT_NV12 ? "NV12" : "P010") << ")");
            }
            return hw_frame;  // 所有权移交调用方
        }
        // 运行中 sw_format 变了且不再可零拷贝：CUDA 一次性降到 pinned（而非同步回读），
        // 与首帧确认失败同一套降级口径。
        const char* swfmt_name = av_get_pix_fmt_name(sw_format);
        if (hw_frame->format == AV_PIX_FMT_CUDA && jishi::gfx::cuda_gfx_pinned_available()) {
            transfer_mode_ = 1;
            transfer_mode_logged_ = false;
            MNP_LOGW_STREAM_ERR("Decoder", "cuda.interop state=downgraded"
                            << " reason=sw_format_unsupported"
                            << " swfmt=" << (swfmt_name ? swfmt_name : "unknown")
                            << " swfmt_id=" << (int)sw_format
                            << " ret=" << jishi::gfx::cuda_gfx_last_gl_interop_error()
                            << " -> pinned 异步 DtoH");
        } else {
            MNP_LOGD_STREAM_OUT("Decoder", "sw_format " << (int)sw_format
                            << " not interop-capable, downgrading interop -> sync transfer");
            transfer_mode_ = 0;
        }
    }

    // 模式 1：pinned 异步 DtoH
    if (transfer_mode_ == 1) {
        AVFrame* cpu_frame = jishi::gfx::cuda_gfx_pinned_transfer(hw_frame);
        if (cpu_frame) {
            if (!transfer_mode_logged_) {
                transfer_mode_logged_ = true;
                MNP_LOGD_OUT("Decoder", "pinned async DtoH active (pinned ring + event sync)");
            }
            av_frame_free(&hw_frame);
            return cpu_frame;
        }
        MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned state=downgraded reason=transfer_failed -> sync transfer");
        transfer_mode_ = 0;
    }

    // 模式 0：同步 CPU 拷贝
    if (!transfer_mode_logged_) {
        transfer_mode_logged_ = true;
        MNP_LOGI_STREAM_OUT("Decoder", "sync DtoH active (av_hwframe_transfer_data)");
    }
    AVFrame* cpu_frame = transferHwFrame(hw_frame);
    av_frame_free(&hw_frame);
    return cpu_frame;
}

// ─────────────────────────────────────────────────────
// transferHwToCpu(): 供管线在 interop 运行期失败时手动降级（渲染线程调用）
// ─────────────────────────────────────────────────────
AVFrame* Decoder::transferHwToCpu(AVFrame* hw_frame) {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    if (!hw_frame || !hw_frame->hw_frames_ctx) return nullptr;
    if (!isHwPixelFormat((AVPixelFormat)hw_frame->format)) return nullptr;

    // 【双重释放修复】**不**释放 hw_frame：所有权在调用方。该帧是
    // VideoFrameQueue 的 FramePool 外壳，调用方须用 releaseFrame 归还；
    // 旧代码在此 av_frame_free 会①销毁池外壳（池损坏 → 后续取到归零外壳，
    // 表现为 "Frame config changed: 3840x2160 P010 -> 0x0 YUV420P"）
    // ②只把本地形参置空，调用方指针仍悬垂 → 再 releaseFrame 即双重释放
    // （实测 interop 运行期降级路径 segfault）。
    return transferHwFrame(hw_frame);
}

// ─────────────────────────────────────────────────────
// 弱机降级：跳过非参考帧的环路滤波（AVDISCARD_NONREF）
// 解码提速明显，仅非参考帧画质略降；由管线按 DecodePredictor 性能等级触发
// ─────────────────────────────────────────────────────
void Decoder::setSkipLoopFilterNonRef(bool enable) {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    if (!codec_ctx_ || codec_ctx_->active_thread_type != FF_THREAD_SLICE) {
        return;
    }
    int want = enable ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    if (codec_ctx_->skip_loop_filter == want) {
        return;
    }
    codec_ctx_->skip_loop_filter = (AVDiscard)want;
    MNP_LOGI_STREAM_OUT("Decoder", "decoder.skip_loop_filter value=" << (enable ? "NONREF" : "DEFAULT")
                    << " reason=performance_driven");
}

// 【seek 追赶】trim 追赶段跳过非参考帧（mpv hr-seek framedrop 同策略）。
// 语义前提：被跳过的帧本来就不上屏，且非参考帧不被后续帧引用 ⇒ 不影响落点帧。
// 只在硬解路径使用：active_thread_type 为 SLICE，解码发生在 send_packet 内，
// 在本线程逐包切换 skip_frame 不存在帧线程并发读该字段的问题。
void Decoder::setSkipNonRef(bool on) {
    std::lock_guard<std::mutex> lock(codec_mutex_);
    if (!codec_ctx_ || codec_ctx_->active_thread_type != FF_THREAD_SLICE) return;
    int want = on ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    if (codec_ctx_->skip_frame == want) return;
    codec_ctx_->skip_frame = (AVDiscard)want;
}

// ─────────────────────────────────────────────────────
// flush(): 刷新解码器缓冲区
// ─────────────────────────────────────────────────────
bool Decoder::flush() {
    std::lock_guard<std::mutex> lock(codec_mutex_);

    if (!codec_ctx_) return false;

    // seek/flush 后缓存的 packet 已属于旧序列，必须丢弃
    deferred_fallback_pkt_.reset();
    fallback_next_try_ = {};
    fallback_retry_shift_ = 0;
    while (!pending_pkts_.empty()) {
        AVPacket* p = pending_pkts_.front();
        pending_pkts_.pop_front();
        if (p) av_packet_free(&p);
    }
    // 【POC 修复】收干式驱动的内部积压帧同步清空
    while (!out_frames_.empty()) {
        AVFrame* f = out_frames_.front();
        out_frames_.pop_front();
        if (f) av_frame_free(&f);
    }

    avcodec_flush_buffers(codec_ctx_);

    last_pts_ = AV_NOPTS_VALUE;
    video_start_pts_ = 0;

    return true;
}

}} // namespace jishi::core