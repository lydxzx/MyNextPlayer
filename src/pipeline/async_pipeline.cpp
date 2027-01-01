#include "async_pipeline.h"
#include "core/config/mnp_env.h"
#include "pipeline/live_start_align.h"
#include "pipeline/live_pause_policy.h"
#include "pipeline/live_duration_policy.h"
#include "pipeline/seek_clamp.h"
#include "util/log.h"
#include "util/mnp_home.h"
#include "pipeline/startup_probe.h"
#include "pipeline/sync_windows.h"
#include "subtitle/osd_manager.h"
#include "core/subtitle/embedded_text_subtitle.h"

// 【启动分段计时】C 编译单元（gl_renderer.c）的打点入口，与 C++ 侧共享原点
//（须 extern "C"：gl_renderer.c 按 C 符号引用，缺了会 undefined reference）
extern "C" void mnp_startup_c_tick(const char* phase) { mnpStartupProbeTick(phase); }
extern "C" int mnp_startup_c_enabled(void) { return mnpStartupProbeEnabled() ? 1 : 0; }
#include "control/player_controller.h"
#include "control/mnp_control.h"   // C ABI 控制接口（宿主侧）
#include "control/mnp_control_internal.h"
#include "control/track_list.h"
#include "control/media_meta.h"
#include "core/plugin/plugin_manager.h"
#include "core/config/config.h"

// 控制命令文本上限（mnp_ctl_pump 缓冲区大小）
#define MNP_CTL_CMD_MAX 256
#include <iostream>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <algorithm>
#include <limits>
#include <cstdio>

// OpenGL 字幕支持
extern "C" {
    #include "../video/out/gpu_renderer.h"
    #include <ass/ass.h>
    #include <libavutil/mastering_display_metadata.h>
    #include <libavutil/hwcontext.h>     // AVHWFramesContext：解码表面池自报
    #include <libavutil/imgutils.h>     // av_image_get_buffer_size：表面字节数必须
                                        // 按色度子采样算，不能把分量位深直接相加
    #include <libavutil/pixdesc.h>      // av_get_pix_fmt_name：降级日志写格式名
}
// GL 覆盖层/探测函数的 extern 声明原来就写在这个文件里（上面那段），
// 管线因此能直接拿 GL 私件当 ctx 调用。声明已收进 include/render/gl_overlay.h，
// 而**调用**改走 IRenderer（见 gpuPathActive/drawOsd 等），本文件不再需要那些原型。
#include "render/gl_overlay.h"
#include "render/image_encode.h"
#include "render/render_backend.h"   // "哪个后端在合成"的唯一判
#include "video/out/present_sync.h" // 提交↔vblank 显示时刻误差
#include "pipeline/firstframe_shape.h"  // 首帧停摆的形状判据（抽成纯函数，可单元测试）据
#include "pipeline/present_count.h"     // 呈现记账的唯一口径（失败帧不许计数）
#include "pipeline/path_tag.h"          // 顶栏解码路径标签的映射（纯函数，可单元测试）
#include "pipeline/stats_line.h"        // 顶栏统计行文本组装（纯函数，可单元测试）
#include "pipeline/stall_attribution.h"  // 丢帧归因（纯函数，可单元测试）
#include "pipeline/vsync_pacer.h"       // 确定性 vsync 节拍的整数式（纯函数）
#include "pipeline/render_loop_driver.h" // 渲染主循环驱动
#include "pipeline/diag_ring.h"          // 【常开自诊断】环形链路记录/停摆落盘
#include "util/mnp_home.h"               // 家目录唯一入口（遥测默认路径）
#include "util/utf8_file.h"              // removeFileUtf8：与 UTF-8 临时文件写入配对
#include "pipeline/sync_diag.h"          // 同步诊断共享量（mnpUiNowMs/g_dbg_*）

#include "../core/decoder/cuda_gfx.h"

#ifndef _WIN32
#include <unistd.h>   // 【MEM 取证】sysconf(_SC_PAGESIZE)：/proc/self/statm 页数换算
#endif


#ifdef _WIN32
#include <mmsystem.h>   // timeBeginPeriod/timeEndPeriod（winmm 由 SDL 的接口库带进来）
#include <dbghelp.h>    // 停摆看门狗写 minidump（线程栈）
                        // 必须放在平台守卫里：上一版把它塞进上面那个 `extern "C" {}` 块，
                        // Windows 侧编得过、Linux 直接 fatal error: No such file（同一文件
                        // 两侧都要编这条规矩，本仓库已经栽过第三次了）
// 本会话是否真的请求过高精度定时器：只有请求过才许 timeEndPeriod，
// 否则会把别的进程设的粒度也一起撤掉——那才是真·影响系统。
static bool g_timer_res_armed = false;
#endif

// 厂商判据：解码卡与 GL 卡不同厂商时，WGL_NV_DX_interop2 可能
// "成功映射但内容错"（#46 实测），零拷贝必须按厂商拒绝。解码/渲染共用。
// → 实现收口到解码侧（core/decoder/hw_decoder_factory.cpp 的 gpuVendorTag），
//   本文件各调用点改用导出函数（含上面的传输模式协商）。
static std::string gpuVendorOf(const std::string& s) {
    return jishi::core::gpuVendorTag(s);
}

static std::string formatTime(double seconds) {
    int total_seconds = static_cast<int>(seconds);
    int hours = total_seconds / 3600;
    int minutes = (total_seconds % 3600) / 60;
    int secs = total_seconds % 60;
    std::ostringstream oss;
    if (hours > 0) {
        oss << std::setfill('0') << std::setw(2) << hours << ":";
    }
    oss << std::setfill('0') << std::setw(2) << minutes << ":"
        << std::setfill('0') << std::setw(2) << secs;
    return oss.str();
}

namespace jishi { namespace pipeline {


// 【联合起播】松手后等待最终 settle 落点帧的上限（毫秒）。到点即恢复呈现，
// 绝不把"等音频"变成无限冻屏；实测 Linux 4K K→T 落点 P95≈0.68s，取 700ms
// 覆盖绝大多数样本，超出的走"先呈现、音频随后"的旧路径。
static constexpr int kJointPresentBudgetMs = 700;

// 【全屏光标自动隐藏】全屏下无键鼠操作多久后隐藏光标。取 3000ms 与控制栏
// hold（ControlBar::show 默认续 3s）同窗：光标与控制栏一起淡出，不会出现
// "控制栏还在、光标已消失"的割裂感。非全屏恒显示。
static constexpr long long kCursorIdleHideMs = 3000;
// 全屏实际态轮询节流：fullscreen_ 为 true 时最多每 500ms 查询一次
// renderer_.isWindowFullscreen()（X11 下是 XGetWindowProperty 往返），缓存结果
// 供光标可见性判定；WM 拒绝全屏时不能继续按期望态隐藏光标。
static constexpr long long kFullscreenProbeIntervalMs = 500;



// ===================================================================
// 构造 / 析构
// ===================================================================

AsyncPipeline::AsyncPipeline(jishi::subtitle::OsdManager* osd_manager,
                             bool headless)
    : video_decoder_(),
      headless_(headless),
      controller_(std::make_unique<jishi::control::PlayerController>(this, osd_manager)) {

    video_queue_ = std::make_unique<VideoFrameQueue>(30);  // 最大 30 帧缓冲
    // `MNP_VQ_CAP=N`：只改视频队列深度。
    // 用它否证了"多留几张解码表面"的 RSS 假设：4K 硬解下默认臂实际 6 张 vs cap3 臂 3 张，
    // 两臂 [POOL] 都是 pool_size=24（显存），RSS 差在 ±2MB 内，丢帧同为 0~1。
    // 保留给后续内存实验；不设时容量仍走原本的动态策略（30 → ）。
    if (const char* vqc = mnp_env("MNP_VQ_CAP")) {
        const int v = atoi(vqc);
        if (v > 0 && v <= 30) {
            video_queue_->setCapacity((size_t)v);
            MNP_LOGD_OUT("MEM", "视频队列容量被 MNP_VQ_CAP 覆盖为 %d（实验用）", v);
        }
    }
    audio_packet_queue_ = std::make_unique<jishi::audio::AudioPacketQueue>(50);  // 音频包队列
    // 【复审修复】IoWorker 用 shared_ptr 自持：被 abandon 的 detached 线程捕获一份
    // 引用，对象活到线程真正退出，析构不再与线程竞速（旧实现 detach + 成员析构 = UAF）。
    io_worker_ = std::make_shared<jishi::pipeline::IoWorker>();

    // 渲染主循环驱动只存本对象引用，此处即建
    // （start() 前必须可用；handlePausedState 的按需 tick 也经它转发）。
    // 六个接口引用：o / observer / view / services / bar / overlay
    loop_driver_ = std::make_unique<RenderLoopDriver>(*this, *this, *this, *this,
                                                      *this, *this);

    // 控制条文字：用 OSD 同源字体（libass）渲染，和顶栏观感一致；
    // headless（Qt render API 宿主）不初始化字幕/字体栈，回退点阵字体。
    control_host_.bar().setTextRenderer(
        [this](const std::string& text, int px, std::vector<unsigned char>* rgba,
               int* w, int* h) {
            if (headless_) return false;
            return subtitle_renderer_.renderTextImage(text, px, rgba, w, h);
        });

    // MNP_DEINT=0 关闭去隔行（默认 blend：interlaced_frame 自动启用）
    {
        const char* de = mnp_env("MNP_DEINT");
        if (de && strcmp(de, "0") == 0) {
            deint_mode_ = 0;
        }
    }

    // TCP 预探测最小间隔只在启动期读一次：断流期间 reconnectLiveStream
    // 每秒进入 ~90 次，热路径读成员，不再每次 getenv。空=500ms，负数=0（关闭）。
    {
        const char* v = mnp_env("MNP_PROBE_MIN_INTERVAL_MS");
        if (!v || !*v) {
            probe_min_interval_ms_ = 500;
        } else {
            const int n = atoi(v);
            probe_min_interval_ms_ = n < 0 ? 0 : n;
        }
    }

    // 门控放行时按"音频锚点−当前视频钟"做超前补偿；默认开，
    // MNP_A2_LEAD_FIX=0 回退旧判据（anchor−请求目标，0.5s 窗口）
    {
        const char* a2 = mnp_env("MNP_A2_LEAD_FIX");
        a2_lead_fix_ = !(a2 && strcmp(a2, "0") == 0);
    }

    // 【联合起播·测试开关】MNP_JOINT_PRESENT=0 关闭松手联合保持（A/B 对照用）
    {
        const char* jp = mnp_env("MNP_JOINT_PRESENT");
        joint_present_enabled_ = !(jp && strcmp(jp, "0") == 0);
    }

    // 门控参考落点/基线对齐修复：默认开，MNP_G_FIX=0 回退旧口径
    {
        const char* g = mnp_env("MNP_G_FIX");
        gate_ref_fix_ = !(g && strcmp(g, "0") == 0);
        if (!gate_ref_fix_) {
            MNP_LOGI_STREAM_OUT("Pipeline",
                                "gate landing-ref/baseline fix DISABLED (MNP_G_FIX=0)");
        }
    }

    // 冷启动基线钉帧开关：默认开，MNP_F6_PIN_RELEASE=0 回退
    {
        const char* f6 = mnp_env("MNP_F6_PIN_RELEASE");
        f6_pin_release_ = !(f6 && strcmp(f6, "0") == 0);
        if (!f6_pin_release_) {
            MNP_LOGI_STREAM_OUT("Pipeline",
                                "pin release baseline DISABLED (MNP_F6_PIN_RELEASE=0)");
        }
    }

    // 【seek 取证】MNP_SEEK_PROF=1 打开分段计时（默认关，零行为变化）
    {
        const char* sp = mnp_env("MNP_SEEK_PROF");
        seek_prof_enabled_ = (sp && strcmp(sp, "1") == 0);
        if (seek_prof_enabled_) {
            MNP_LOGI_STREAM_OUT("Seek", "enabled (MNP_SEEK_PROF=1)");
        }
        // 【控制面】A/B 取证旋钮：MNP_SEEK_WAITABLE=0 回到 sleep_for(10ms)
        const char* sw = mnp_env("MNP_SEEK_WAITABLE");
        seek_waitable_ = !(sw && strcmp(sw, "0") == 0);
    }

    // 【MEM 取证·MNP_MEM_DIAG=1】周期打印 RSS 与三块组成（默认关，只读）
    {
        const char* md = mnp_env("MNP_MEM_DIAG");
        mem_diag_ = (md && md[0] && md[0] != '0');
        if (mem_diag_) {
            MNP_LOGI_STREAM_OUT("MEM", "diag enabled (MNP_MEM_DIAG=1)");
        }
    }

    // MNP_LOWLAT=1 低延迟模式：3 帧小队列 + 禁自动扩容 + 短预取 lead
    {
        const char* ll = mnp_env("MNP_LOWLAT");
        if (ll && strcmp(ll, "1") == 0) {
            lowlat_ = true;
            video_queue_->setCapacity(3);
            // 渲染直通默认随低延迟模式开启；MNP_LOWLAT_OSD=1 保留合成层
            const char* lo = mnp_env("MNP_LOWLAT_OSD");
            lowlat_passthrough_ = !(lo && strcmp(lo, "1") == 0);
            MNP_LOGI_OUT("Pipeline", "lowlat.enabled queue=3 demux_lead=0.3 "
                         "skip_loop_filter=nonref passthrough=%d",
                         lowlat_passthrough_ ? 1 : 0);
        }
    }

    // 遥测（MNP_TELEMETRY=1 启用；MNP_TELEMETRY_PATH 覆盖路径）
    {
        const char* tm = mnp_env("MNP_TELEMETRY");
        if (tm && strcmp(tm, "1") == 0) {
            const char* p = mnp_env("MNP_TELEMETRY_PATH");
            std::string path;
            if (p && *p) {
                path = p;
            } else {
                const std::string home = jishi::util::homeDirUtf8();
                if (!home.empty()) {
                    path = home + "/.jishi_player_telemetry.jsonl";
                }
            }
            if (telemetry_.enable(path)) {
                MNP_LOGI_STREAM_OUT("IPC", "telemetry -> " << path);
            }
        }
    }

    decode_predictor_ = std::make_unique<jishi::core::DecodePredictor>();
    // FrameDropManager/ThreadScheduler 切除：FrameDropManager 决策函数
    // 全仓零调用（丢帧实际走渲染循环的 PTS 对齐逻辑），ThreadScheduler 仅构造
    // 从未使用——均为死重，连同 platform/shader 等孤岛一并移除。

    // OSD 渲染器必须在管线构造时就接到 controller，不能依赖
    // loadSubtitle("/dev/null")：没有字幕的 MKV 以前靠这个占位调用顺手接线，
    // 删掉占位后 OSD 整层静默消失（两个平台），而 libass 级 test_osd_font
    // 仍然全绿——这是 OSD 门禁没有覆盖到的断链。
    controller_->setOsdRenderer(&subtitle_renderer_);
    MNP_LOGD_OUT("Config", "OSD renderer wired to controller (no subtitle required)");

    MNP_LOGD_OUT("Pipeline", "Initialized with demux thread + render loop separation");
}

AsyncPipeline::~AsyncPipeline() {
    if (plugins_) plugins_->unbindController(controller_.get());
    stop();
    {
        std::lock_guard<std::mutex> lk(display_mutex_);
        if (display_frame_) {
            av_frame_free(&display_frame_);
            display_frame_ = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lk(last_frame_mu_);
        if (last_video_frame_) {
            if (video_queue_) {
                video_queue_->releaseFrame(last_video_frame_);
            } else {
                av_frame_free(&last_video_frame_);
            }
            last_video_frame_ = nullptr;
        }
    }
    // 【联合起播】会话结束仍暂存着落点帧（异常收尾）：归还池/释放。
    if (joint_held_frame_) {
        if (video_queue_) {
            video_queue_->releaseFrame(joint_held_frame_);
        } else {
            av_frame_free(&joint_held_frame_);
        }
        joint_held_frame_ = nullptr;
    }
    // dash_mpd_path_ 由 writeDashMpd 以 UTF-8 路径经宽字符 API 写入；析构删除
    // 也必须走 UTF-8 删除（std::remove 按 ANSI 解码，中文家目录下删不掉会残留）。
    if (!dash_mpd_path_.empty()) jishi::util::removeFileUtf8(dash_mpd_path_);
    plugins_ = nullptr;   // 析构完成后不再向宿主 PluginManager 投递任何事件
}

// ===================================================================
// 加载
// ===================================================================

bool AsyncPipeline::load(const std::string& path) {
    // 会话级状态复位（停止闩/ABR/DASH/seek/暂停两段显示/渲染器会话态）。
    resetSessionForLoad();
    // 换源：外挂 VobSub 位图字幕与内嵌文本字幕属于上一个片的辅助轨，随会话清除
    clearExternalBitmapSubtitle();
    clearEmbeddedTextSubtitle();

    // HLS/DASH 清单预解析、初始选档（结果写入 open_url）。
    const std::string open_url = prepareStreamUrl(path);

    if (!demuxer_.open(open_url)) {
        return false;
    }
    mnpStartupProbeTick("demux_open");
    setupBitmapSubtitles();   // 内嵌位图字幕流（PGS/VobSub）
    setupEmbeddedTextSubtitles(path);   // 内嵌文本字幕（本地文件，合成 ASS）

    video_stream_index_ = demuxer_.getVideoStreamIndex();
    // 【复审重构】整个 load 期间持有会话快照（句柄续命），同步 init 都用它
    jishi::core::Demuxer::SessionView demux_sess = demuxer_.lockSession();
    AVFormatContext* fmt_ctx = demux_sess.fmt;

    if (video_stream_index_ < 0) {
        return false;
    }

    AVCodecParameters* codecpar = fmt_ctx->streams[video_stream_index_]->codecpar;

    if (!initRendererWithDecoder(codecpar, fmt_ctx)) {
        return false;
    }
    time_base_ = video_decoder_.get_time_base();

    // 同适配器硬解复核（GL 厂商与解码卡不同时切 VAAPI/CUDA）。
    if (!recheckSameAdapterHwDecode(fmt_ctx)) {
        return false;
    }

    if (!initVideoDecoderRest(fmt_ctx)) {
        return false;
    }
    mnpStartupProbeTick("decoder_init");

    // 软解 4K10 队列收紧（MNP_SW_PREFILL）。
    applySoftwarePrefillCap(codecpar);

    // HW 帧传输模式协商（CUDA/VAAPI/D3D11VA）。
    negotiateHwTransferMode();

    initAudioDecoder(fmt_ctx);
    if (!headless_) {
        initSubtitleRenderer();
    }
    detectLiveStream(path, fmt_ctx);
    forceLiveSpeedOneX();

    recordLoadedSource(path);

    return true;
}

// ===================================================================
// 播放控制
// ===================================================================

#ifdef _WIN32
// 进程内请求 1ms 定时器粒度（原 start() 段原样迁出）。
static void armHighResTimerResolution() {
    // 节拍器算出的目标格是准的（resid≈0），但实际醒来晚了
    // **0.8 / 8.4 / 15.5ms 三档阶梯**——正好是 Windows 默认定时器粒度 15.6ms 的整数倍。
    // 也就是"算得准、睡不准"：晚过一格就把帧推到下一个 vsync。实测三开关组合里
    // 单独节拍器只能到 16~35%，节拍器+本项就到 0.0~0.9% ⇒ 这一项是落地精度的必要条件。
    // timeBeginPeriod 是**进程内请求**（不改用户系统设置，stop() 里配平 timeEndPeriod），
    // 播放器常规做法；不放心可以用 `MNP_TIMER_RES=0` 关掉。
    static const bool tres_off = [] {
        const char* s = mnp_env("MNP_TIMER_RES");
        return s && s[0] == '0';
    }();
    if (!tres_off && !g_timer_res_armed) {
        if (timeBeginPeriod(1) == TIMERR_NOERROR) {
            g_timer_res_armed = true;
            MNP_LOGD_ERR("Diag", "timeBeginPeriod(1) 已请求（默认开，MNP_TIMER_RES=0 可关）");
        } else {
            MNP_LOGW_ERR("Diag", "timeBeginPeriod(1) 请求失败 ⇒ 定时器粒度不变");
        }
    } else if (tres_off) {
        MNP_LOGD_ERR("Diag", "关（MNP_TIMER_RES=0）⇒ 用系统默认粒度");
    }
}
#else
static void armHighResTimerResolution() {}
#endif
void AsyncPipeline::start() {
    mnpStartupProbeTick("start_enter");
    // 【内核 API v1】宿主经 mnp_ctl_get_state/mnp_player_get_state 读状态时
    // 直读本管线（新鲜值），而不是等 500ms 状态快照。stop() 清除。
    armHighResTimerResolution();
    readAnchorWaitBudget();
    // 新会话状态复位（结局标志/时钟原点/队列 reopen/设备 flush）。
    resetStartSession();
    if (!beginSessionRun()) {
        return;
    }
    // 【内核 API v1】会话真正启动后才注册状态提供者，避免早退把全局
    // provider 留在已失败的实例上。stop() 只清除属于本实例的注册。
    mnp_ctl_set_state_provider(mnp_ctl_default(),
                               &AsyncPipeline::stateProviderThunk, this);
    // 会话时间轴/音频门控/首关键帧门复位。
    beginSessionTimeline();

    controller_->setState(jishi::control::PlaybackState::PLAYING);
    synchronizer_.resetAudioClock();

    // 顶栏统计/频谱/用户设置恢复与音频立即起播判定。
    applySessionSettings();

    prepareStartupOsd();

    // 跨进程控制通道与可抛弃 IO worker。
    startIpcAndIoWorker();

    startSessionThreads();

    // ---- 主线程渲染循环 ----
    AVPacket* pkt = nullptr;
    if (!allocateRenderPacket(&pkt)) {
        return;   // 失败路径已按正常顺序关闭队列/回收线程并置 start_alloc_failed_
    }

    resetRenderSessionFlags();

    // 渲染线程接管 GL 上下文：宿主把 start() 放到新线程时，main 已在
    // spawn 之前 releaseCurrent()；这里在进入渲染循环前 makeCurrent 一次。
    // 单线程旧路径（X11/SDL/no-split 宿主）上下文本来就在本线程，等价 no-op。
    renderer_.takeGlCurrent();

    // 【seek 时序台账】登记渲染线程 ID：release（KeyUp）是否跑在本线程、
    // 是否被本线程的同步等待拖延，直接由 same_render 判定。
    seektrace::setRenderTid(seektrace::threadId());
    seektrace::log("loop.start", seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   0, "");

    // 渲染主循环（十七支 + 圈尾 1ms）已整体
    // 搬至 RenderLoopDriver::run()：本函数只保留循环前后的会话准备与收尾，
    // 不再持有任何循环分支（“两个循环主人”消失）。语义冻结（逐支原顺序/原条件），
    // 三处硬约束（故障检查先于 GPU、控制栏 tick 先于 seek/暂停、headless 门控先于取帧）随搬。
    // 退出原因收敛为返回值：循环只报告"为什么结束"，
    // 既有公开标志在这里按值落地（getter 语义与读取时机一字不变）。
    const LoopOutcome outcome = loop_driver_->run();
    seektrace::log("loop.exit", seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   0, "");
    applyLoopOutcome(outcome);

    // 驻留延迟与 AVFrame 外壳池口径（bench/verify_t4_metrics.sh 判据）。
    logSessionMetrics();

    translateSignalQuit();

    finishSessionAfterLoop(&pkt);
}

// 停摆看门狗：主循环心跳 stall_sec 秒不动（且非暂停/seek/EOF）
// ⇒ 打一行现场并写一张 minidump（线程栈）；恢复后补一行 recovered。
// 这不是 #63 的根因修复：#63 在 200 次复跑里 0/200（上界 ≤3%），这里只是把
// 下一次真的挂起变成可诊断的证据，而不是让窗口永远停在那里。
#ifdef _WIN32
static bool mnp_write_stall_dump(const char* path) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo);
    const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
                                      h, type, nullptr, nullptr, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}
#endif

void AsyncPipeline::stallWatchdogLoop() {
    int stall_sec = 15;
    int exit_sec = 60;
    if (!readStallWatchdogConfig(&stall_sec, &exit_sec)) {
        return;
    }
    auto last_change = std::chrono::steady_clock::now();
    unsigned long long last_hb = loop_driver_->heartbeat();   // 随字段迁驱动
    bool reported = false;
    while (!stall_watchdog_stop_.load() && running_.load()) {
        for (int i = 0; i < 10; ++i) {   // 1s 采样，但能快速响应 stop
            if (stall_watchdog_stop_.load() || !running_.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (stall_watchdog_stop_.load() || !running_.load()) break;
        const auto now = std::chrono::steady_clock::now();
        // 暂停/seek/自然 EOF 时主循环本来就可能不产出帧：不算停摆。
        if (pause_.paused_.load() || is_seeking_.load() || eof_reached_.load()) {
            last_change = now;
            last_hb = loop_driver_->heartbeat();
            reported = false;
            continue;
        }
        const unsigned long long hb = loop_driver_->heartbeat();
        if (hb != last_hb) {
            if (reported) {
                const double idle = std::chrono::duration<double>(now - last_change).count();
                MNP_LOGI_OUT("Pipeline", "render.heartbeat_recovered idle_ms=%d hb=%llu",
                             (int)(idle * 1000.0), (unsigned long long)hb);
            }
            last_hb = hb;
            last_change = now;
            reported = false;
            continue;
        }
        const double idle = std::chrono::duration<double>(now - last_change).count();
        if (!reported && idle >= (double)stall_sec) {
            reported = true;
            MNP_LOGW_ERR("Pipeline", "no render heartbeat for %.1fs "
                             "(hb=%llu paused=%d seeking=%d eof=%d)",
                    idle, (unsigned long long)hb, (int)pause_.paused_.load(),
                    (int)is_seeking_.load(), (int)eof_reached_.load());
            jishi::log::dumpRing("stall");
#ifdef _WIN32
            char path[512];
            snprintf(path, sizeof(path), "%s/mnp_stall_%lu.dmp",
                     mnp_temp_dir(), (unsigned long)GetCurrentProcessId());
            const bool ok = mnp_write_stall_dump(path);
            // 写盘成功/失败是不同结局：分开两条，不给确定原因留合并空间
            if (ok) {
                MNP_LOGI_OUT("Pipeline", "stall.minidump_written path=%s", path);
            } else {
                MNP_LOGE_ERR("Pipeline", "stall.minidump_failed path=%s", path);
            }
#endif
        }
        abortOnLongStall(reported, idle, exit_sec);
    }
}

void AsyncPipeline::stop() {
    // 【stop 幂等】渲染线程收尾（start() 尾部）与宿主 mnp_render_gl_stop
    // 可能同时进入；串行化后第二次直接返回，避免双重 join watchdog。
    std::lock_guard<std::mutex> stop_lk(stop_mutex_);
    if (stop_done_) {
        return;
    }
    stop_done_ = true;
    stop_requested_ = true;
    jishi::pipeline::diag::set_session_active(false);
    // 停止后不再让宿主读本管线；仅当当前注册者仍是本实例时清除，
    // 避免多实例场景下误清另一个活跃实例的 provider。
    jishi::control::clearStateProviderIf(mnp_ctl_default(), this);
    running_ = false;
    pause_.paused_ = false;
    stall_watchdog_stop_ = true;
    paceStatLine();   // 最后一场不到 300 帧也要留下自己的账
#ifdef _WIN32
    // 请求过才还，且只在**第一次** stop 时还（stop 可能被回退路径调多次，
    // timeEndPeriod 配平即可，多调会把粒度打回默认——那是行为变化不是清理）
    if (g_timer_res_armed) {
        g_timer_res_armed = false;
        timeEndPeriod(1);
    }
#endif

    // 运行时资源收尾（IO worker/配置落盘/音频/队列/解码器/watchdog）。
    stopSessionRuntime();
    teardownBitmapSubtitles();
}

void AsyncPipeline::pausePlayback() {
    if (is_seeking_) return;

    // 冻结位置必须在置 paused_ 之前取：getCurrentTime() 在暂停态读的是上一次
    // 冻结下来的值，先置位会读到旧位置。
    const double pause_pos = getCurrentTime();
    pause_.paused_ = true;
    pause_.paused_rendered_once_ = false;   // 进入暂停：第一帧必须真画一次

    pause_.pause_wall_start_ = std::chrono::steady_clock::now();
    // 暂停位置必须是**绝对媒体秒**：旧代码取 synchronizer_
    // 墙钟（自锚点起算的相对秒），与 EOF 分支的 getDuration()、PLAY 分支的
    // getCurrentTime() 三种口径混用 ⇒ 宿主/OSD 收到 PAUSE 时位置从 1975.9s
    // 跳回 17.0s（用户现场日志可证），且暂停态 seek 后位置错得更多。
    pause_.paused_media_time_ = pause_pos;
    // 暂停态冻住设备时钟是正确行为，停走守卫必须让位，否则外推会
    // 让进度条在暂停中自己往前走。
    aclk_.guard_off.store(true, std::memory_order_relaxed);

    // 判据交 gpuPathActive()：D3D11 后端同样要收到暂停标志（GL 的暂停
    // 语义是"清屏行为"，D3D11 后端目前是空实现，但**不能**因为后端名是 d3d11
    // 就连调用都不发——那是第三条"哪些后端算 GPU"的私表）。
    if (renderer_.gpuPathActive()) {
        // 走接口；方法内部仍是"env 门控 + GPU 渲染器存在"两层判断
        renderer_.setOverlayPausedFlag(true);
    }

    synchronizer_.pause();
    if (audio_queue_) {
        audio_output_.stop();
    }
    // 【暂停/恢复统一语义】在设备真正停住之后冻结"已播秒"（audioClockSeconds
    // 口径，位置/delivered 两种模式都适用）。恢复时用它重建锚点，屏蔽
    // Windows Start 位置跳变与 Pulse trigger 预填的差异。
    pause_.paused_clock_epoch_ = clock_epoch_.load(std::memory_order_acquire);
    pause_.paused_audio_elapsed_valid_ = audio_output_.audioClockValid();
    pause_.paused_audio_elapsed_ = pause_.paused_audio_elapsed_valid_
                                ? audio_output_.audioClockSeconds() : 0.0;

    // 广播 PAUSE
    dispatchPluginEvent(MNP_EVENT_PAUSE, pause_.paused_media_time_, nullptr);
}

void AsyncPipeline::resumePlayback() {
    // 恢复语义必须幂等：播放态重复调用不得重锚音频钟。
    // 播放态下 `paused_audio_elapsed_valid_` 恒为假，起播补偿会退化成 frozen=0，
    // `resumeAudioClockAfterPause(0)` 把设备已播秒归零 ⇒ 媒体钟回退（实测
    // 2.767s→−0.015s，随后 gate_cap_drop 连丢、PCM 环抽干、demux 背压，8s 无 PCM/无上屏）。
    // 产品调用点（PlayerController::play）本来就以 state_==PAUSED 为门；这里补上
    // 管线侧前置条件，保证宿主/测试的重复调用是空操作（EOF 重播走 headless 的
    // paused_=true 路径，不受影响）。
    if (!pause_.paused_.load(std::memory_order_relaxed)) {
        return;
    }
    if (is_seeking_) {
        // seek 未收口：不丢弃恢复请求，记下来等本圈收口后补执行
        resume_pending_.store(true, std::memory_order_relaxed);
        return;
    }

    auto now = std::chrono::steady_clock::now();
    // 旧实现 duration_cast<chrono::seconds> 整秒截断后再比 5.0s，
    // 暂停 5.0~5.999s 被截成 5s ⇒ 不触发直播长暂停清场（门槛实际被抬到 6s）。
    // 改毫秒精度直接比 SEEK_THRESHOLD（判据抽到 live_pause_policy.h，可单测）。
    const long long pause_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - pause_.pause_wall_start_).count();

    if (is_live_stream_ && mnpLivePauseNeedsSmartSeek(pause_ms, SEEK_THRESHOLD)) {
        resetForLiveSmartSeek();
    }

    first_pause_rendered_ = false;

    if (renderer_.gpuPathActive()) {
        renderer_.setOverlayPausedFlag(false);   // 接口下沉
    }

    synchronizer_.resume();

    if (pause_.eof_during_pause_) {
        pause_.eof_during_pause_ = false;
        eof_reached_ = false;
    }

    // 音频设备/时钟按门控状态恢复。
    restoreAudioAfterResume();
    // 恢复瞬间重置音频钟采样与拖动静音。
    resetResumeSampling();

    // 广播 PLAY（恢复播放）——插件事件带绝对媒体位置
    dispatchPluginEvent(MNP_EVENT_PLAY, getCurrentTime(), nullptr);
}

void AsyncPipeline::stopPlayback() {
    running_ = false;
    pause_.paused_ = false;
    jishi::pipeline::diag::set_session_active(false);
    audio_output_.stop();
    resetBitmapSubtitleState();
}

void AsyncPipeline::setVolume(int volume) {
    volume_ = volume;
    audio_output_.setVolume(volume_);
    // 用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setInt("volume", volume_);
}

void AsyncPipeline::setMuted(bool muted) {
    // 静音/音量是两个独立属性（同 mpv）：静音只把输出增益切到 0 / 恢复当前
    // volume_，不改 volume_，也不写配置 volume。旧实现由 PlayerController::mute
    // 调 setVolume(0)，会把配置写成 0：静音后换台/重启音量就归零。
    audio_output_.setVolume(muted ? 0 : volume_);
}

void AsyncPipeline::toggleStats() {
    const bool enabled = !stats_enabled_.load(std::memory_order_relaxed);
    stats_enabled_.store(enabled, std::memory_order_relaxed);
    std::string line;
    {
        std::lock_guard<std::mutex> lk(stats_text_mu_);
        line = last_stats_text_;
    }
    // 关闭时立刻清空文本；打开时复用上次结算的统计，暂停中也能立即显示。
    subtitle_renderer_.setStatsText(enabled ? line : std::string());
    requestImmediateRender();
    MNP_LOGD_OUT("OSD", "stats.toggle enabled=%d", enabled ? 1 : 0);
}

// ──────────────────────────────────────────────────────────
// 音频输出设备
// ──────────────────────────────────────────────────────────

std::vector<std::string> AsyncPipeline::listAudioDevices() {
    return AudioOutput::listDevices();
}

bool AsyncPipeline::setAudioDevice(const std::string& name) {
    // 切换前采样当前绝对位置与原钟状态：AudioOutput::setDevice 重开设备时
    // openDevice() 会无条件 invalidateAudioClock()，而本路径不经过门控/首帧
    // 锚定，切完不补锚会让 audioClockValid 在本会话恒 false，mediaClock 退回
    // 墙钟导致音画漂移。这里按切换前位置无缝续接新设备时钟。
    const bool was_clock_valid = audio_output_.audioClockValid();
    const bool was_paused = pause_.paused_.load(std::memory_order_relaxed);
    const double abs_pos = getCurrentTime();
    const bool ok = audio_output_.setDevice(name);
    if (ok) {
        // 用户设置入内存配置（stop() 时统一落盘）
        jishi::config::ConfigManager::getInstance().setString("audio-device", name);
        if (was_clock_valid) {
            if (was_paused) {
                // 暂停中换设备：setDevice 只关旧后端，不在此时打开新设备；
                // 恢复播放时 start()->openDevice() 会重建后端并 invalidateAudioClock()。
                // 这里预登记待生效锚点（新后端打开时生效），让 restoreAudioAfterResume()
                // 能走 resumeAudioClockAfterPause() 还原暂停时的冻结秒数。
                // 不能改 clock_offset_：否则冻结秒会叠加在新偏移上造成位置前跳。
                // 同名 no-op 时后端仍然打开，无需也不应动锚点。
                if (!audio_output_.isOpen()) {
                    audio_output_.anchorAudioClock(abs_pos);
                    MNP_LOGI_OUT("Audio", "audio.clock_reanchored after_device_switch "
                                 "paused=1 pos_s=%.3f", abs_pos);
                }
            } else if (!audio_output_.audioClockValid()) {
                // 绝对位置 = clock_offset_ + 设备钟秒数；锚定后设备钟从 0 起算，
                // 把 clock_offset_ 对齐到切换前位置即位置连续、不回跳也不前跳。
                clock_offset_.store(abs_pos, std::memory_order_relaxed);
                audio_output_.anchorAudioClock(abs_pos);
                MNP_LOGI_OUT("Audio", "audio.clock_reanchored after_device_switch "
                             "paused=0 pos_s=%.3f", abs_pos);
            }
        }
    }
    return ok;
}

std::string AsyncPipeline::currentAudioDevice() const {
    return audio_output_.deviceName();
}

void AsyncPipeline::requestImmediateRender() {
    // 字段已迁入 RenderLoopDriver（atomic）；入口保持公开、语义不变。
    loop_driver_->requestImmediateRender();
}

void AsyncPipeline::setSeekStress(int n) {
    // 字段已迁入 RenderLoopDriver（count 原子化）；入口只转发。
    loop_driver_->setSeekStress(n);
}

void AsyncPipeline::wait() {
    // start() 在主线程阻塞，wait() 无需操作
}

// ===================================================================
// 字幕
// ===================================================================

namespace {

// 路径扩展名（小写，含点）；无扩展名返回空串。
std::string lowerExtOf(const std::string& p) {
    const size_t slash = p.find_last_of("/\\");
    const size_t dot = p.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return std::string();
    }
    std::string e = p.substr(dot);
    for (char& c : e) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return e;
}

bool fileExistsUtf8(const std::string& p) {
    FILE* f = jishi::util::openCFileUtf8(p, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

// .idx 直接是 VobSub 索引；.sub 若同目录有同名 .idx 也按 VobSub 处理。
std::string vobSubIdxFor(const std::string& path) {
    const std::string ext = lowerExtOf(path);
    if (ext == ".idx") return path;
    if (ext == ".sub" && path.size() > 4) {
        const std::string idx = path.substr(0, path.size() - 4) + ".idx";
        if (fileExistsUtf8(idx)) return idx;
    }
    return std::string();
}

// 配置 subtitle.language（逗号/分号/空白分隔）→ 首选语言列表
std::vector<std::string> subtitleLanguagePrefs() {
    std::vector<std::string> preferred;
    jishi::config::ConfigManager& cfg = jishi::config::ConfigManager::getInstance();
    if (!cfg.isLoaded()) return preferred;
    const std::string raw = cfg.getString("subtitle.language", "");
    std::string cur;
    for (char c : raw) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t') {
            if (!cur.empty()) {
                preferred.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) preferred.push_back(cur);
    return preferred;
}

}  // namespace

bool AsyncPipeline::loadExternalBitmapSubtitle(const std::string& idx_path,
                                               bool activate) {
    std::vector<jishi::subtitle::BitmapSubEvent> evs;
    if (!jishi::subtitle::decodeVobSubFile(idx_path, &evs)) {
        MNP_LOGW_ERR("Subtitle", "vobsub.open_failed path=%s", idx_path.c_str());
        return false;
    }
    auto track = std::make_unique<jishi::subtitle::BitmapSubtitleTrack>();
    for (auto& ev : evs) track->push(std::move(ev));
    const size_t count = track->size();
    external_bitmap_track_ = std::move(track);
    external_bitmap_path_ = idx_path;
    bitmap_sub_canvas_gen_ = 0;
    bitmap_sub_canvas_dirty_ = true;
    bitmap_sub_canvas_ext_ = false;
    if (activate) {
        // 成为当前字幕轨：停文本轨（activateSubtitleIndex(-1) 只释放文本轨，
        // 不改 subtitles_visible_，外挂位图仍可见）。
        subtitle_renderer_.activateSubtitleIndex(-1);
        external_bitmap_selected_ = true;
        embedded_text_selected_ = false;
        subtitle_renderer_.setSubtitlesVisible(true);
    }
    MNP_LOGI_OUT("Subtitle", "vobsub.loaded events=%zu path=%s selected=%d",
                 count, idx_path.c_str(), external_bitmap_selected_ ? 1 : 0);
    return true;
}

void AsyncPipeline::clearExternalBitmapSubtitle() {
    if (external_bitmap_track_) {
        MNP_LOGI_OUT("Subtitle", "vobsub.cleared path=%s",
                     external_bitmap_path_.c_str());
    }
    external_bitmap_track_.reset();
    external_bitmap_path_.clear();
    external_bitmap_selected_ = false;
    bitmap_sub_canvas_gen_ = 0;
    bitmap_sub_canvas_dirty_ = true;
    bitmap_sub_canvas_ext_ = false;
}

bool AsyncPipeline::loadSubtitle(const std::string& filepath) {
    // 外挂 VobSub（.idx 或带同名 .idx 的 .sub）：预解码为位图事件表并选中。
    const std::string idx = vobSubIdxFor(filepath);
    if (!idx.empty()) {
        if (loadExternalBitmapSubtitle(idx, true)) return true;
        // .idx 解码失败直接报错；.sub 保留按文本字幕（MicroDVD/SRT）尝试的机会
        if (lowerExtOf(filepath) == ".idx") return false;
    }
    // OSD 渲染器已在构造函数里接线；这里只管字幕文件本身。
    // MicroDVD 帧号字幕需要视频帧率换算时间；每次加载前刷新（换片/重开后可变化）。
    subtitle_renderer_.setVideoFps(demuxer_.getVideoFps());
    const bool ok = subtitle_renderer_.loadSubtitleFile(filepath);
    if (ok) {
        // 外挂文本字幕优先于内嵌文本与 VobSub
        external_bitmap_selected_ = false;
        embedded_text_selected_ = false;
    }
    return ok;
}

// 注册外挂字幕（不激活；供多字幕场景先收集后加载）
bool AsyncPipeline::addSubtitle(const std::string& filepath) {
    const std::string idx = vobSubIdxFor(filepath);
    if (!idx.empty()) {
        if (loadExternalBitmapSubtitle(idx, false)) return true;
        if (lowerExtOf(filepath) == ".idx") return false;
    }
    subtitle_renderer_.setVideoFps(demuxer_.getVideoFps());
    return subtitle_renderer_.addSubtitleFile(filepath);
}

// 统一字幕轨表（下标顺序）：
//   0..T-1           文本外挂字幕（SubtitleRenderer 注册表）
//   T                外挂 VobSub（若已加载）
//   T+(ext?1:0)      内嵌文本字幕（若容器内提取成功）
size_t AsyncPipeline::getSubtitleTrackCount() const {
    return subtitle_renderer_.subtitleFileCount() +
           (external_bitmap_track_ ? 1u : 0u) +
           (embedded_text_loaded_ ? 1u : 0u);
}

std::string AsyncPipeline::getSubtitleTrackName(int index) const {
    if (index < 0) return std::string();
    if (static_cast<size_t>(index) < subtitle_renderer_.subtitleFileCount()) {
        return subtitle_renderer_.subtitleFileName(static_cast<size_t>(index));
    }
    size_t slot = subtitle_renderer_.subtitleFileCount();
    if (external_bitmap_track_) {
        if (static_cast<size_t>(index) == slot) {
            const std::string& p = external_bitmap_path_;
            const size_t slash = p.find_last_of("/\\");
            return (slash == std::string::npos) ? p : p.substr(slash + 1);
        }
        ++slot;
    }
    if (embedded_text_loaded_ && static_cast<size_t>(index) == slot) {
        return embedded_text_name_;
    }
    return std::string();
}

int AsyncPipeline::getActiveSubtitleIndex() const {
    const int text_active = subtitle_renderer_.activeSubtitleIndex();
    if (text_active >= 0) return text_active;
    size_t slot = subtitle_renderer_.subtitleFileCount();
    if (external_bitmap_track_) {
        if (external_bitmap_selected_) return static_cast<int>(slot);
        ++slot;
    }
    if (embedded_text_loaded_ && embedded_text_selected_) {
        return static_cast<int>(slot);
    }
    return -1;
}

// 循环切换外挂字幕（T 键；OSD 显示轨道名）
void AsyncPipeline::nextSubtitleTrack() {
    const size_t total = getSubtitleTrackCount();
    if (total == 0) {
        MNP_LOGI_OUT("Subtitle", "no external subtitle to switch");
        return;
    }
    const int cur = getActiveSubtitleIndex();
    const int next =
        (cur < 0) ? 0 : static_cast<int>((static_cast<size_t>(cur) + 1) % total);
    switchSubtitle(next);
    showOsd("字幕: " + getSubtitleTrackName(next), 1500, 1);
}

void AsyncPipeline::switchSubtitle(int track_index) {
    if (track_index < 0) {
        // 关闭字幕：停文本轨、取消外挂位图/内嵌文本选中并隐藏全部字幕
        external_bitmap_selected_ = false;
        embedded_text_selected_ = false;
        subtitle_renderer_.activateSubtitleIndex(-1);
        subtitle_renderer_.setSubtitlesVisible(false);
        return;
    }
    size_t slot = subtitle_renderer_.subtitleFileCount();
    if (static_cast<size_t>(track_index) < slot) {
        external_bitmap_selected_ = false;
        embedded_text_selected_ = false;
        subtitle_renderer_.setSubtitlesVisible(true);
        subtitle_renderer_.activateSubtitleIndex(track_index);
        return;
    }
    if (external_bitmap_track_ && static_cast<size_t>(track_index) == slot) {
        // 选中外挂 VobSub：停文本轨（不关可见性），独占位图层
        embedded_text_selected_ = false;
        subtitle_renderer_.activateSubtitleIndex(-1);
        external_bitmap_selected_ = true;
        subtitle_renderer_.setSubtitlesVisible(true);
        return;
    }
    if (external_bitmap_track_) ++slot;
    if (embedded_text_loaded_ && static_cast<size_t>(track_index) == slot) {
        // 选中内嵌文本字幕：停外挂文本/VobSub，装载合成 ASS 轨
        external_bitmap_selected_ = false;
        subtitle_renderer_.activateSubtitleIndex(-1);
        embedded_text_selected_ = true;
        subtitle_renderer_.setSubtitlesVisible(true);
        subtitle_renderer_.loadSubtitleMemory(embedded_text_ass_, embedded_text_name_);
        return;
    }
    // 越界：保持原选择
}

void AsyncPipeline::toggleSubtitle(bool show) {
    // 字幕开关落到真正渲染字幕的那一层（文本与位图共用 visible 标志）。
    subtitle_renderer_.setSubtitlesVisible(show);
}

// ===================================================================
// 状态查询
// ===================================================================

double AsyncPipeline::getCurrentTime() const {
    if (seek_coord_.just_seeked_.load(std::memory_order_relaxed)) {
        return seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    }
    // 【暂停冻结】暂停态没有"媒体在走"这回事：音频设备已 stop，mediaClock 会
    // 回退到墙钟口径（原点在首帧/上次 seek），进度条因此自己往前跑（门禁实测
    // 暂停 4s 漂 +3.9s）。暂停位置由 pausePlayback/落点弹出冻结在这里。
    if (pause_.paused_.load(std::memory_order_relaxed)) {
        return pause_.paused_media_time_.load(std::memory_order_relaxed);
    }
    // 媒体时间 = 参考时钟 × 倍速
    // 【修复】seek 后 flush 重锚 first_video_pts_ 且时钟归零 → 时钟只计
    // "seek 后经过时间"；加回 clock_offset_（= seek 目标）得绝对媒体位置。
    // （否则 seek 后进度条/OSD/A-B/续播位置全部从 0 重计——既有 bug。
    //   demux 节流/同步 diff 用相对锚点口径，不走此处，无需偏移。）
    return clock_offset_.load(std::memory_order_relaxed) + mediaClock();
}

// 【修复】统一参考时钟：音频已启动→音频时钟；未启动（无音频流/冷启动门控期）
// →墙钟回退（原点=首帧基线锚定时刻）。旧行为两处缺陷：
// - 时钟恒 0（冻结修复后）→ 无音频文件同步等待循环每帧等满 0.8s stall 逃逸
// - 门控期时钟走墙钟但原点=start() → 首帧呈现初始化期先行 1.4s
double AsyncPipeline::wallMediaClock() const {
    const long long origin = demux_wall_origin_ms_.load(std::memory_order_relaxed);   // 原子化
    if (origin <= 0) {
        return 0.0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return (double)(now - origin) / 1000.0;
}

// 音频设备时钟"停走"判定窗口：正常播放时设备已交付位置每 10~30ms
// 前进一次（Pulse 写回调）或每帧一次（WASAPI 位置查询），200ms 不动就已经
// 不可能是正常抖动，而视频调度等到它回来的代价是每帧 0.8s stall 逃逸。
static constexpr long long kAudioClockStallMs = 200;

double AsyncPipeline::mediaClock() const {
    // 音频端点失效：设备时钟已不可用，回退墙钟让视频继续（无声），
    // 而不是拿一个冻住的设备位置把画面也卡住。
    if (audio_output_.deviceLost()) {
        return wallMediaClock() * speed_;
    }
    // 【真机修复】设备已播样本驱动优先：
    // 旧实现（Synchronizer 墙钟流逝 / wallMediaClock）隐含"音频设备从锚定
    // 时刻即时标称起播"。Windows SDL WASAPI 的设备初始化与内部缓冲使实际
    // 起播滞后于锚定 → audio_time 与视频 PTS 恒定偏移（1.mkv 4K 实测
    // +0.46s 不收敛；Linux ALSA/Pulse 后端偏差小故从未暴露）。
    // 设备已消费样本数 = 真实播出进度，天然免疫起播延迟与缓冲差异；
    // 倍速下与旧公式语义一致（墙钟×speed ≈ 样本秒×speed）。
    // 无音频流或设备未启动时回退原路径（行为不变：无音频文件同步本走墙钟）。
    // 【纪元修复】本函数是**相对锚点口径**（自 clock_offset_ 起算的已播秒），
    // 绝对媒体位置由 getCurrentTime() = clock_offset_ + mediaClock() 提供——这既是
    // 同步 diff 与 demux 节流的基准（两者都拿"相对 first_video_pts_ 的帧时间"来比），
    // 也是 flush()/seek 后 `first_video_pts_` 重锚到"落点后第一帧"所依赖的口径。
    // 2026-10-18 引入设备时钟分支时把**绝对** anchorPts() 加了进来，于是每次 seek 后
    // diff ≡ −落点（实测 -61s）、BatchDrop 风暴、renders=0，且 demux 节流同时失效；
    // 启动时 anchorPts≈0 所以从未暴露。anchorPts() 只用于诊断打印，不再进时钟。
    // display-tempo：音频按 tempo 倍消费（swr 重采样），所以设备输出
    // 1 秒对应的**媒体**秒数也是 tempo。只有音频在播的两条分支乘它；无音频时
    // 墙钟回退分支不乘（没有重采样，媒体仍按 1× 走）。
    if (audio_output_.audioClockValid()) {
        // 音频延迟补偿：正值=音频延后于视频 ⇒ 同一设备样本位置对应更靠后的
        // 视频媒体时间，视频帧因此晚 d 秒上屏，与音频错开 d 秒。
        // 负值时相反（提前）。同步判定、进度条与字幕时间轴都取本函数，
        // 一处补偿即可保持三者与画面一致。
        const double rel = (audio_output_.audioClockSeconds() +
                            audio_delay_sec_.load(std::memory_order_relaxed)) *
                           speed_ * display_tempo_.load();
        // 停走守卫：设备位置 200ms 不推进 ⇒ 当欠载/起播滞后处理，
        // 以上次推进时刻为原点按墙钟外推，直到设备真的再交付样本（rel 前进）
        // 或纪元重置（rel 后退 = seek/换轨/变速重锚）时立刻回设备时钟。
        // 只在播放态启用：暂停时时钟本来就该冻结（进度条不能自己走）。
        return audioClockWithStallGuard(rel);
    }
    if (synchronizer_.isAudioStarted()) {
        return (synchronizer_.getAudioClock() +
                audio_delay_sec_.load(std::memory_order_relaxed)) *
               speed_ * display_tempo_.load();
    }
    return wallMediaClock() * speed_;
}

double AsyncPipeline::getAudioClock() const {
    return synchronizer_.getAudioClock();
}

double AsyncPipeline::getDuration() const {
    jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
    if (sess && sess->duration != AV_NOPTS_VALUE) {
        return sess->duration / (double)AV_TIME_BASE;
    }
    return 0.0;
}

void AsyncPipeline::showOsd(const std::string& text, int duration_ms, int position) {
    controller_->showOsd(text, duration_ms, position);
}

// ILoopObserver 实现：渲染线程回调，实参与改造前一致
//（两处 dispatchPluginEvent 由驱动经本接口发出）。
void AsyncPipeline::onSeekCompleted(double target_sec) {
    dispatchPluginEvent(MNP_EVENT_SEEK, target_sec, nullptr);
}

void AsyncPipeline::onHeadlessEofPaused(double duration_sec) {
    dispatchPluginEvent(MNP_EVENT_PAUSE, duration_sec, nullptr);
}

// IRenderLoopView：渲染主循环对渲染设备的观测，纯转发。
bool AsyncPipeline::takeRenderFault(std::string& why) {
    return renderer_.takeRenderFault(why);
}

bool AsyncPipeline::windowDeferred() const {
    return renderer_.windowDeferred();
}

void AsyncPipeline::revealWindow() {
    renderer_.revealWindow();
}

// ===================================================================
// 【复检·端点自愈】音频设备恢复调度已迁入 RenderLoopDriver
// （唯一调用方是渲染主循环，字段与函数整套随迁）
// ===================================================================

// ===================================================================
// 【媒体边界】传输级停止：宿主媒体层在 next/prev handler 里调用。
// 本函数只结束当前会话；列表/下一条 URL 由宿主决定（内核不持有）。
// ===================================================================
void AsyncPipeline::requestStopPlayback() {
    MNP_LOGD_OUT("Media", "playback.stop requested");
    pause_.paused_ = false;
    running_ = false;
    jishi::pipeline::diag::set_session_active(false);
    audio_output_.stop();
}

void AsyncPipeline::setRenderCallback(RenderCallback cb) {
    render_cb_ = cb;
}

void AsyncPipeline::requestRepaint() {
    needs_repaint_ = true;
    if (pause_.paused_) {
        handlePausedState();
    }
}

// ===================================================================
// 播放控制
// ===================================================================

void AsyncPipeline::setSpeed(double speed) {
    if (!std::isfinite(speed)) return;
    if (speed < 0.25) speed = 0.25;
    if (speed > 4.0) speed = 4.0;
    if (rejectLiveSpeedChange(speed)) {
        return;
    }
    if (std::fabs(speed - speed_) < 0.001) {
        return;
    }
    // 【修复】变速重锚保持绝对媒体位置连续（用旧速率捕获当前位置，
    // flush 重置时钟后加回）
    double abs_before = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
    speed_.store(speed, std::memory_order_relaxed);
    audio_output_.setSpeed((float)speed);
    // 用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setDouble("speed", speed_);

    reanchorAfterSpeedChange(abs_before);

    char buf[32];
    snprintf(buf, sizeof(buf), "速度: %.2fx", speed_.load(std::memory_order_relaxed));
    showOsd(buf, 1500, 1);
    MNP_LOGI_STREAM_OUT("Input", "speed -> " << speed_ << "x (re-anchored)");
}

void AsyncPipeline::toggleFullscreen() {
    // 【复检】按窗口**实际状态** toggle：Win32 异步投递/X11 EWMH 请求都可能
    // 失败（GetMonitorInfoW 失败 / WM 拒绝），若按管线期望值 toggle 会卡死
    // 在错误状态。以 isWindowFullscreen() 为准，重按 F 即重试。
    fullscreen_ = !renderer_.isWindowFullscreen();
    window_fullscreen_actual_ = false;
    window_fullscreen_poll_ms_ = 0;   // 请求生效后下一拍重新查询实际窗口态
    // 全屏切换走窗口系统（X11 EWMH / Win32 WS_POPUP / SDL 兜底）
    renderer_.setWindowFullscreen(fullscreen_);
    showOsd(fullscreen_ ? "全屏" : "窗口", 1000, 1);
}

// 【全屏光标自动隐藏】全屏下无键鼠操作 kCursorIdleHideMs（与控制栏 hold 同窗）
// 且控制栏不可见 ⇒ 隐藏光标；任意输入或控制栏可见（暂停/菜单/拖动/最近 seek）
// ⇒ 立即显示。每圈由 tickUiMain 调用：want_visible 与已应用值相同则零开销，
// 变化时才落到窗口层（后端再幂等一次）。headless 无窗口无光标，直接跳过。
void AsyncPipeline::updateCursorVisibility() {
    if (headless_) return;
    const long long now = mnpUiNowMs();
    bool actual_fullscreen = false;
    if (fullscreen_) {
        const bool need_poll =
            window_fullscreen_poll_ms_ == 0 || now < window_fullscreen_poll_ms_ ||
            (now - window_fullscreen_poll_ms_) >= kFullscreenProbeIntervalMs;
        if (need_poll) {
            window_fullscreen_actual_ = renderer_.isWindowFullscreen();
            window_fullscreen_poll_ms_ = now;
        }
        actual_fullscreen = window_fullscreen_actual_;
    } else {
        // 期望态为窗口化时直接短路，不额外查询窗口系统。
        window_fullscreen_actual_ = false;
        window_fullscreen_poll_ms_ = 0;
    }
    const bool want_visible =
        !actual_fullscreen || control_host_.visible() ||
        (now - ui_last_input_ms_) < kCursorIdleHideMs;
    if (want_visible == cursor_visible_applied_) return;
    cursor_visible_applied_ = want_visible;
    renderer_.setWindowCursorVisible(want_visible);
}

void AsyncPipeline::cycleViewMode() {
    int mode = (renderer_.getViewMode() + 1) % 3;
    renderer_.setViewMode(mode);
    // 用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setInt("view_mode", mode);
    static const char* names[] = {"适应", "填充", "拉伸"};
    showOsd(std::string("缩放: ") + names[mode], 1200, 1);
}

namespace {
int screenshotFormatCode(const std::string& raw) {
    const std::string ext = jishi::render::mnpScreenshotExt(raw);
    if (ext == "png") return 1;
    if (ext == "jpg") return 2;
    return 0;
}
}

void AsyncPipeline::requestScreenshot() {
    // 默认格式/叠加层策略：CLI/env 优先于配置；未设置时保持旧行为 PPM + 含 UI。
    jishi::config::ConfigManager& cfg = jishi::config::ConfigManager::getInstance();
    std::string fmt;
    const char* ev = std::getenv("MNP_SCREENSHOT_FORMAT");
    if (ev && *ev) fmt = ev;
    else fmt = cfg.getString("screenshot.format", "ppm");
    const char* ev_sub = std::getenv("MNP_SCREENSHOT_SUBTITLES");
    bool include_overlays = true;
    if (ev_sub && *ev_sub) include_overlays = (std::atoi(ev_sub) != 0);
    else include_overlays = cfg.getInt("screenshot.subtitles", 1) != 0;
    requestScreenshot(fmt, include_overlays);
}

void AsyncPipeline::requestScreenshot(const std::string& format, bool include_overlays) {
    // 在下一帧 swap 前落盘（后备缓冲内容有效）
    screenshot_fmt_.store(screenshotFormatCode(format), std::memory_order_relaxed);
    screenshot_no_overlay_.store(!include_overlays, std::memory_order_relaxed);
    screenshot_pending_ = true;
}

void AsyncPipeline::toggleAbLoop() {
    double t = getCurrentTime();
    if (!ab_active_) {
        ab_a_ = t;
        ab_b_ = 0.0;
        ab_has_b_ = false;
        ab_active_ = true;
        showOsd("A-B: A=" + formatTime(t), 1500, 1);
    } else if (!ab_has_b_) {
        if (t <= ab_a_ + 0.5) {
            showOsd("A-B: B 点必须晚于 A 点", 1500, 1);
            return;
        }
        ab_b_ = t;
        ab_has_b_ = true;
        showOsd("A-B: 循环 " + formatTime(ab_a_) + " ~ " + formatTime(ab_b_), 2000, 1);
    } else {
        ab_active_ = false;
        ab_has_b_ = false;
        showOsd("A-B: 已清除", 1500, 1);
    }
}

void AsyncPipeline::frameStep() {
    if (!pause_.paused_) {
        pausePlayback();  // 帧步进先确保暂停
    }
    frame_step_pending_ = true;
}

// 控制条音轨菜单：枚举 + 按索引切换（循环版本改为走同一实现）
int AsyncPipeline::getAudioTrackCount() const {
    return demuxer_.getAudioTrackCount();
}

int AsyncPipeline::getCurrentAudioTrack() const {
    const int count = demuxer_.getAudioTrackCount();
    const int cur_stream = audio_stream_index_.load();
    for (int i = 0; i < count; ++i) {
        if (demuxer_.getAudioTrackStreamIndex(i) == cur_stream) return i;
    }
    return -1;
}

std::string AsyncPipeline::getAudioTrackName(int index) const {
    return demuxer_.getAudioTrackInfo(index);
}

// ---------------- 位图字幕（PGS/VobSub 等内嵌图形字幕） ----------------
void AsyncPipeline::setupBitmapSubtitles() {
    teardownBitmapSubtitles();
    const char* env = mnp_env("MNP_BITMAP_SUB");
    bitmap_sub_enabled_ = !(env && env[0] == '0');
    if (!bitmap_sub_enabled_) return;
    // 内嵌位图字幕语言优先级：配置 subtitle.language（逗号/空格分隔，如
    // "zh,en"）；未配置时 demuxer 用系统语言；都不命中则 disposition.default
    // 优先，最后回落第一个位图字幕流。
    const std::vector<std::string> preferred = subtitleLanguagePrefs();
    const int idx = demuxer_.findPreferredBitmapSubtitleStream(preferred);
    if (idx < 0) return;
    jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
    if (!sess) return;
    auto dec = std::make_unique<jishi::subtitle::BitmapSubtitleDecoder>();
    if (!dec->open(sess.fmt, idx)) {
        MNP_LOGW_ERR("Subtitle", "bitmap_sub.open_failed stream=%d", idx);
        return;
    }
    bitmap_sub_decoder_ = std::move(dec);
    bitmap_sub_stream_ = idx;
    bitmap_sub_canvas_gen_ = 0;
    MNP_LOGI_OUT("Subtitle", "bitmap_sub.open stream=%d", idx);
}

// 内嵌文本字幕（容器内 SRT/ASS/WebVTT 等）：load() 时独立打开本地文件提取，
// 合成 ASS 后作为统一字幕轨表中的一条虚拟轨（默认在外挂字幕不存在时选中）。
void AsyncPipeline::setupEmbeddedTextSubtitles(const std::string& path) {
    if (path.empty()) return;
    // 仅本地文件：带 scheme 的 URL（udp://、http://、rtsp:// 等）不二次拉流
    if (path.find("://") != std::string::npos) return;
    jishi::subtitle::EmbeddedTextSubtitle ext;
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<std::string> prefs = subtitleLanguagePrefs();
    if (!jishi::subtitle::extractEmbeddedTextSubtitle(path, prefs, &ext)) return;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    embedded_text_loaded_ = true;
    embedded_text_selected_ = false;
    embedded_text_ass_ = std::move(ext.ass_text);
    embedded_text_name_ = std::move(ext.display_name);
    MNP_LOGI_OUT("Subtitle",
                 "embedded_text.loaded stream=%d lang=%s codec=%s events=%zu ms=%lld",
                 ext.stream_index, ext.language.c_str(), ext.codec.c_str(),
                 ext.event_count, static_cast<long long>(ms));
    // 默认选中内嵌文本轨：仅当当前没有任何外挂字幕（外挂优先，见 loadSubtitle）
    if (subtitle_renderer_.subtitleFileCount() == 0 && !external_bitmap_track_) {
        embedded_text_selected_ = true;
        subtitle_renderer_.setSubtitlesVisible(true);
        subtitle_renderer_.loadSubtitleMemory(embedded_text_ass_, embedded_text_name_);
    }
}

void AsyncPipeline::clearEmbeddedTextSubtitle() {
    embedded_text_loaded_ = false;
    embedded_text_selected_ = false;
    embedded_text_ass_.clear();
    embedded_text_name_.clear();
}

void AsyncPipeline::teardownBitmapSubtitles() {
    bitmap_sub_decoder_.reset();
    bitmap_sub_stream_ = -1;
    bitmap_sub_track_.clear();
    bitmap_sub_canvas_.clear();
    bitmap_sub_canvas_gen_ = 0;
    bitmap_sub_canvas_w_ = 0;
    bitmap_sub_canvas_h_ = 0;
    bitmap_sub_canvas_dirty_ = false;
}

void AsyncPipeline::resetBitmapSubtitleState() {
    // 换源/seek：丢弃已解码事件与解码器内部状态（PGS 是状态机，seek 后需重同步）
    if (bitmap_sub_decoder_) bitmap_sub_decoder_->flush();
    bitmap_sub_track_.clear();
    bitmap_sub_canvas_gen_ = 0;
    bitmap_sub_canvas_dirty_ = true;
}

void AsyncPipeline::handleBitmapSubtitlePacket(AVPacket* pkt) {
    if (!bitmap_sub_decoder_ || !pkt) return;
    std::vector<jishi::subtitle::BitmapSubEvent> evs;
    bool got = false;
    if (!bitmap_sub_decoder_->decode(pkt, &evs, &got)) return;
    for (auto& ev : evs) {
        bitmap_sub_track_.push(std::move(ev));
    }
}

void AsyncPipeline::composeBitmapSubtitleLayer() {
    // 外挂 VobSub 存在时按"被选中的字幕轨"决定是否绘制：选中它才画外挂位图，
    // 未选中（当前是文本轨或关闭）则不画位图；没有外挂 VobSub 时内嵌位图照旧。
    const bool has_ext = external_bitmap_track_ != nullptr && external_bitmap_selected_;
    // 内嵌位图：无外挂 VobSub 且当前未选中内嵌文本字幕时参与（文本优先）
    const bool has_int = external_bitmap_track_ == nullptr &&
                         !embedded_text_selected_ &&
                         bitmap_sub_stream_ >= 0 && bitmap_sub_enabled_;
    if (!has_ext && !has_int) return;
    if (!subtitlesVisible()) return;
    // 文本字幕优先：libass 当前帧有图元时不叠位图字幕（同层互斥，避免互相覆盖）
    if (subtitle_renderer_.getAssImageList() != nullptr) return;
    int dw = 0, dh = 0;
    renderer_.getDrawableSize(&dw, &dh);
    if (dw <= 0 || dh <= 0) return;
    // 位图字幕时间轴与文本字幕同轴：受字幕延迟（X/Z）影响
    const double t = getCurrentTime() - subtitle_renderer_.getSubtitleDelay();
    jishi::subtitle::BitmapSubEvent ev;
    bool use_ext = false;
    if (has_ext) {
        // 外挂 VobSub 选中时独占位图层：当前时刻无事件则不回落内嵌，避免叠加
        if (!external_bitmap_track_->activeAt(t, &ev)) return;
        use_ext = true;
    } else {
        if (!bitmap_sub_track_.activeAt(t, &ev)) return;
    }
    const int sw = sub_coded_w_ > 0 ? sub_coded_w_ : dw;
    const int sh = sub_coded_h_ > 0 ? sub_coded_h_ : dh;
    if (ev.generation != bitmap_sub_canvas_gen_ || use_ext != bitmap_sub_canvas_ext_ ||
        dw != bitmap_sub_canvas_w_ || dh != bitmap_sub_canvas_h_) {
        jishi::subtitle::composeBitmapSubtitle(ev, sw, sh, dw, dh,
                                               &bitmap_sub_canvas_);
        bitmap_sub_canvas_gen_ = ev.generation;
        bitmap_sub_canvas_ext_ = use_ext;
        bitmap_sub_canvas_w_ = dw;
        bitmap_sub_canvas_h_ = dh;
        bitmap_sub_canvas_dirty_ = true;
    }
    if (bitmap_sub_canvas_.empty()) return;
    if (renderer_.drawBitmapSubtitles(bitmap_sub_canvas_.data(), dw, dh,
                                      bitmap_sub_canvas_dirty_)) {
        bitmap_sub_canvas_dirty_ = false;
    }
}

std::string AsyncPipeline::trackListJson() {
    std::vector<std::string> audio_names;
    const int audio_count = getAudioTrackCount();
    for (int i = 0; i < audio_count; ++i) {
        audio_names.push_back(getAudioTrackName(i));
    }
    std::vector<std::string> sub_names;
    const size_t sub_count = getSubtitleTrackCount();
    for (size_t i = 0; i < sub_count; ++i) {
        sub_names.push_back(getSubtitleTrackName(static_cast<int>(i)));
    }
    return jishi::control::trackListJson(audio_names, getCurrentAudioTrack(),
                                         sub_names, getActiveSubtitleIndex());
}

// ---- 播放列表运行时管理：纯转发到宿主操作槽（media_list 归 main 所有） ----
bool AsyncPipeline::playlistAdd(const std::string& url, const std::string& title) {
    return playlist_ops_.add ? playlist_ops_.add(url, title) : false;
}
bool AsyncPipeline::playlistInsert(int index, const std::string& url,
                                   const std::string& title) {
    return playlist_ops_.insert ? playlist_ops_.insert(index, url, title) : false;
}
bool AsyncPipeline::playlistRemove(int index) {
    return playlist_ops_.remove ? playlist_ops_.remove(index) : false;
}
bool AsyncPipeline::playlistClear() {
    return playlist_ops_.clear ? playlist_ops_.clear() : false;
}
bool AsyncPipeline::playlistShuffle(unsigned seed) {
    return playlist_ops_.shuffle ? playlist_ops_.shuffle(seed) : false;
}
bool AsyncPipeline::playlistSort() {
    return playlist_ops_.sort ? playlist_ops_.sort() : false;
}
bool AsyncPipeline::playlistSetRepeat(int mode) {
    return playlist_ops_.set_repeat ? playlist_ops_.set_repeat(mode) : false;
}
bool AsyncPipeline::playlistSave(const std::string& path) {
    return playlist_ops_.save ? playlist_ops_.save(path) : false;
}
bool AsyncPipeline::playlistLoad(const std::string& path) {
    return playlist_ops_.load ? playlist_ops_.load(path) : false;
}
bool AsyncPipeline::playlistPlayIndex(int index) {
    return playlist_ops_.play_index ? playlist_ops_.play_index(index) : false;
}
std::string AsyncPipeline::playlistJson() {
    return playlist_ops_.json ? playlist_ops_.json()
                              : "{\"count\":0,\"current\":-1,\"repeat\":\"off\",\"items\":[]}";
}

// ---- 容器章节与元数据（demuxer 锁内快照 → JSON 组装） ----
int AsyncPipeline::chapterCount() const {
    return static_cast<int>(demuxer_.getChapters().size());
}

double AsyncPipeline::chapterStartTime(int index) const {
    if (index < 0) return -1.0;
    const auto chapters = demuxer_.getChapters();
    if (static_cast<size_t>(index) >= chapters.size()) return -1.0;
    return chapters[static_cast<size_t>(index)].start;
}

std::string AsyncPipeline::chaptersJson() {
    std::vector<jishi::control::MediaChapter> out;
    for (const auto& c : demuxer_.getChapters()) {
        jishi::control::MediaChapter m;
        m.start = c.start;
        m.end = c.end;
        m.title = c.title;
        out.push_back(std::move(m));
    }
    return jishi::control::chaptersJson(out);
}

std::string AsyncPipeline::mediaMetaJson() {
    std::vector<jishi::control::MediaMetaPair> out;
    for (auto& kv : demuxer_.getMetadata()) {
        out.push_back({std::move(kv.first), std::move(kv.second)});
    }
    return jishi::control::metadataJson(out);
}

std::string AsyncPipeline::streamsJson() {
    return jishi::control::streamsJson(demuxer_.getStreamInfos());
}

void AsyncPipeline::switchAudioTrack() {
    const int count = demuxer_.getAudioTrackCount();
    if (count < 2 || !audio_queue_) {
        showOsd("无其他音轨", 1500, 1);
        return;
    }
    int cur = getCurrentAudioTrack();
    if (cur < 0) cur = 0;
    switchAudioTrack((cur + 1) % count);
}

bool AsyncPipeline::switchAudioTrack(int index) {
    // 切轨序列：demux 分发切流 → 丢弃在途旧流包 → 重建解码器 →
    // 清 PCM 环 → 与 flush 同款重锚（视频基线 + 音频时钟一起重启，门控保证
    // 新轨首帧音频与下一视频帧同时起步，无启动偏斜）
    int new_stream = -1;
    if (!resolveAudioTrackSwitch(index, &new_stream)) {
        return false;
    }
    if (new_stream == audio_stream_index_.load()) return true;   // 已是该轨

    // 1) 分发切到新流（demux 线程随后送新流包）
    audio_stream_index_.store(new_stream);
    // 2) 丢弃在途音频包（可能含旧流残包）
    if (audio_packet_queue_) {
        audio_packet_queue_->clear();
    }
    // 3) 解码器重建交给音频解码线程（与 avcodec 收发在同一线程）。
    //    旧实现直接从渲染线程 audio_decoder_.init()：与音频线程的
    //    avcodec/ swr 收发并发，实测表现为切轨后沙沙噪声（swr 被释放）
    //    或直接卡死无声（use-after-free）。这里只投递请求。
    //    设备采样率固定（audio_out_rate_），新轨由 swr 重采样到它
    //    ——旧实现不重开设备，44.1k 轨在 48k 设备上会变调/异常。
    audio_decoder_.setOutputRate(audio_out_rate_);
    if (audio_queue_) {
        audio_queue_->clear();
    }
    audio_switch_req_.store(new_stream, std::memory_order_release);

    // 4) 重锚：必须把 demux **拉回当前播放位置**再重新取流。
    //    只清队列不 seek 时，demux 已预读到画面数秒之后（实测 16s），
    //    新音轨从预取点起播 → 门控一直等画面追上 → 表现为"切轨后停顿/
    //    长时间无声"。复用 seek 的完整重锚链（demux seek + 清队 + 刷解码器
    //    + 门控 + 时钟纪元），音频线程随后按新流重建解码器。
    reanchorAudioTrackSwitch();

    std::string info = demuxer_.getAudioTrackInfo(index);
    showOsd("音轨: " + info, 2000, 1);
    MNP_LOGI_STREAM_OUT("Audio", "audio track -> #" << index << " stream=" << new_stream
              << " (" << info << ")");
    return true;
}

void AsyncPipeline::setSubtitleDelay(double sec) {
    if (!std::isfinite(sec)) return;
    double d = sec;
    if (d < -10.0) d = -10.0;
    if (d > 10.0) d = 10.0;
    subtitle_renderer_.setSubtitleDelay(d);
    char buf[48];
    snprintf(buf, sizeof(buf), "字幕延迟: %+.2fs", d);
    showOsd(buf, 1500, 1);
}

double AsyncPipeline::getSubtitleDelay() const {
    return subtitle_renderer_.getSubtitleDelay();
}

void AsyncPipeline::adjustSubtitleDelay(double delta) {
    // 字幕延迟 ±：正=延后（x），负=提前（z），范围 [-10, 10]s
    double d = subtitle_renderer_.getSubtitleDelay() + delta;
    if (d < -10.0) d = -10.0;
    if (d > 10.0) d = 10.0;
    subtitle_renderer_.setSubtitleDelay(d);
    char buf[48];
    snprintf(buf, sizeof(buf), "字幕延迟: %+.1fs", d);
    showOsd(buf, 1500, 1);
}

bool AsyncPipeline::setSubtitleStyle(const std::string& key,
                                     const std::string& value) {
    return subtitle_renderer_.setRuntimeStyle(key, value);
}

void AsyncPipeline::setAudioDelay(double sec) {
    if (!std::isfinite(sec)) return;
    double d = sec;
    if (d < -10.0) d = -10.0;
    if (d > 10.0) d = 10.0;
    audio_delay_sec_.store(d, std::memory_order_relaxed);
    char buf[48];
    snprintf(buf, sizeof(buf), "音频延迟: %+.2fs", d);
    showOsd(buf, 1500, 1);
}

void AsyncPipeline::adjustAudioDelay(double delta) {
    if (!std::isfinite(delta)) return;
    setAudioDelay(audio_delay_sec_.load(std::memory_order_relaxed) + delta);
}

double AsyncPipeline::getAudioDelay() const {
    return audio_delay_sec_.load(std::memory_order_relaxed);
}

// ===================================================================
// SEEK
// ===================================================================

// 【缺陷修复】SEEK 请求化：渲染线程只投递请求（连击覆盖 target），真正的
// demuxer_.seek（av_seek_frame）+ flush 由 demuxLoop 在 read 循环顶部单线程
// 执行（executeSeek）。旧实现渲染线程直调 demuxer_/decoder_，与 demuxLoop
// 的 av_read_frame / audioDecodeLoop 的 avcodec 收发并发（is_seeking_ 只能
// 让循环下一轮停手，已进入的调用不中断）→ 连续快速敲击左右键崩溃。
void AsyncPipeline::seek(double target_pts) {
    if (!std::isfinite(target_pts)) return;
    double duration = getDuration();
    if (duration <= 0) {
        return;
    }
    // 落点模式随本拍请求一次性消费（seekBy/拖动预览在调用前写入）。
    const bool req_keyframes = seek_mode_keyframes_.exchange(false, std::memory_order_relaxed);
    constexpr double EPSILON = 0.1;
    // 旧写 clamp(target, 0.0, duration - EPSILON)——duration 在 (0,0.1)
    // 时上界为负，clamp 先下限后上界的结果是负数（负时间戳投给 demux）。
    // 改纯函数 mnpSeekClampTarget：上界不低于 0（极短片段唯一合法落点 0）。
    target_pts = mnpSeekClampTarget(target_pts, duration, EPSILON);

    // 【联合起播】本函数不碰任何 joint 状态：长按（X11 自动重复成对发
    // KeyRelease/KeyPress）时 KeyPress 会走到这里，若在此清 drop/布防，会把
    // "松手保持"打开一个漏帧窗口（旧落点帧抢在结算落点前上屏，实测 −969ms）。
    // 撤销统一由 jointPresentHoldTick 按"结算是否仍是最新事件"判定执行。

    beginScrubMuteForSeek();

    // 【暂停态 seek 显示】两个动作，缺一不可：
    // ① 唤醒：暂停时渲染线程不消费视频帧，队列一旦填满，demux 线程会阻塞在
    //    VideoFrameQueue::push 的 cv_not_full_ 上，read 循环顶部的 seek 消费点
    //    根本轮不到 ⇒ 用户按 seek 后进度条长时间停在旧位置（Linux 4K 实测
    //    1.3s 才生效；Windows 只是队列恰好没满，属于碰巧）。
    //    clear() 靠 epoch 变换叫醒阻塞的 push，旧坐标系帧按既有规则丢弃，
    //    与 executeSeek 里那次 clear 语义一致，重复清无害。
    // ② 显示意图先行：立刻把"当前时间"切到目标，不等 demux 真正换轨完成。
    //    executeSeek 成功后会再写一次同样的值；失败则回滚（见其失败分支）。
    // 状态记账（连击覆盖写 req_target、显示意图三连写、post_ms
    // 以最早请求计时、in_flight）收进 seek_coord_.postRequest；队列 clear 提前
    // 到它之前——demux 只在 pending 置位后才读 req_target，而 pending 仍是
    // 记账里最后置位，对外可见顺序与原实现等价。
    if (seek_prof_enabled_) {
        resetSeekProfile(target_pts);   // 分段计时原点=用户发出 seek 的那一刻
    }
    clearQueueUnlessLandingForSeek();
    seek_coord_.postRequest(target_pts, req_keyframes);
    if (seek_prof_enabled_) {
        // 【控制面取证】请求到达瞬间 demux 线程在做什么（归因用）
        seek_prof_.post_phase.store(demux_phase_.load(std::memory_order_relaxed));
    }

    notifySeekToControlBar(target_pts);
}

// 相对 seek：基准 = max(当前显示位置, 用户上次请求目标)。
// 为什么不能只用显示位置：关键帧模式的落点 K 可能比请求目标早一个 GOP（4K 实测
// 一个 GOP 可达数秒），从 K 再加 N 会反复落回同一个 K ⇒ 连按方向键原地踏步。
// 请求目标才是"用户以为自己在哪儿"，显示位置只用于"已经播过目标"之后。
// 【MNP_REL_SEEK / MNP_DRAG_PREVIEW】用户显式选择"关键帧落点"（默认 exact）。
// mpv 语义对照：--hr-seek=default（绝对 exact、相对关键帧）/ seekbarkeyframes。
static bool seekEnvEquals(const char* name, const char* value) {
    const char* v = mnp_env(name);
    return v && strcmp(v, value) == 0;
}
static bool relSeekKeyframes() { return seekEnvEquals("MNP_REL_SEEK", "keyframes"); }
static bool dragPreviewKeyframes() { return seekEnvEquals("MNP_DRAG_PREVIEW", "keyframes"); }

double AsyncPipeline::seekBy(double delta) {
    if (!std::isfinite(delta)) return getCurrentTime();
    const double duration = getDuration();
    if (duration <= 0.0) {
        return getCurrentTime();
    }
    double base = getCurrentTime();
    const double intent = seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    if (intent >= 0.0 && intent > base) {
        MNP_LOGD_STREAM_OUT("Seek", "seek_by base: display=" << base
                        << "s intent=" << intent << "s (keyframe landing behind target)");
        base = intent;
    }
    constexpr double EPSILON = 0.1;
    // 同 seek()，旧 `min(max(base+delta,0), duration-EPSILON)` 在
    // duration < 0.1s 时给出负目标（同源短片段缺陷），统一走纯函数夹取。
    const double t = mnpSeekClampTarget(base + delta, duration, EPSILON);
    // 相对 seek 的落点模式：默认 exact（步长 5s 与 GOP 接近，关键帧会"按了没动"）；
    // MNP_REL_SEEK=keyframes 时退化为 mpv 的 --hr-seek=default 相对语义。
    seek_mode_keyframes_.store(relSeekKeyframes(), std::memory_order_relaxed);
    seek(t);
    return t;   // 请求目标（供调用方显示 OSD；不随落点回写）
}

// demuxLoop 线程内执行（原 seek() 主体原样迁移）
void AsyncPipeline::executeSeek(double target_pts, bool settle) {
    // 所见即所得结算：目标与刚入队落点重合时直接收口。
    if (trySkipRedundantSettle(target_pts, settle)) {
        return;
    }
    // seek 代数递增：渲染线程的"视频超前等待循环"若恰逢本执行，
    // 其 video_time（旧坐标系）对新归零的音频时钟的等待会退化为
    // "等新时钟爬回旧播放位置"（卡顿时长=旧位置秒数，实测 4.1/8.3s），
    // 期间 demux 全速解码 + 队列满丢最旧 → seek 关键帧被挤掉（落点漂移
    // +4~16.5s）。代数变化让等待循环立即逃逸。
    seek_coord_.bumpGen();   // seek 代数递增（状态随迁，本行仍在 demux 线程 executeSeek 首位）

    // 布防/裁剪决策/暂停两段显示/取证（返回本拍是否暂停态）。
    const bool was_paused = prepareSeekExecution(target_pts, settle);
    const long long trace_seek_t0 = seektrace::nowMs();
    bool seek_success = demuxer_.seek(target_pts);
    {
        char extra[160];
        snprintf(extra, sizeof(extra), "ok=%d elapsed_ms=%lld",
                 seek_success ? 1 : 0, seektrace::nowMs() - trace_seek_t0);
        seektrace::log("demux.seek.end",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       extra);
    }
    if (seek_prof_enabled_ && seek_success) {
        seek_prof_.aseek_ms.store(seekProfNowUs());   // av_seek_frame 返回
    }
    if (!seek_success) {
        is_seeking_ = false;
        pause_.paused_ = was_paused;
        // 撤销 seek() 里预置的显示意图：落点没换成功，进度条必须回到真实位置
        // 原 2182-2187 六连 store 收进 rollbackOnSeekFailure（顺序不变）
        seek_coord_.rollbackOnSeekFailure();
        audio_decoder_.setTrimUntil(-1.0);
        seek_coord_.clearInFlightIfNoPending();
        return;
    }

    // 裁剪/决策布防已前移到 demuxer_.seek() 之前（见本函数前段）。

    // 设备/解码器清场、门控重新武装、时钟/EOF 记账。
    finishSeekExecution(target_pts, was_paused);
}

// ===================================================================
// reopen 链共用（断线重连 / ABR 切 variant 同款）：
// flush（清队列+刷解码器+时钟重锚）→ close → open(url) → 重建音视频解码器。
// 成功后统一复位首帧锚点/EOF/缓冲终点；clock_offset_ 归零（绝对位置由调用方
// 经 resume_position_（VOD 续播，首帧呈现后 seek）或直播回 live edge 恢复）。
// ===================================================================
bool AsyncPipeline::reopenAndRebuild(const std::string& url) {
    is_seeking_ = true;  // 短暂阻塞渲染消费（重建期间队列清空中途状态）
    flush();
    const bool worker_was_active = parkIoWorkerForReopen();
    demuxer_.close();

    const bool ok = reopenAndInitDecoders(url);

    if (ok) {
        resetAfterReopen(worker_was_active);
    } else {
        // 失败路径不得留下“已关闭/空”的会话被后续直接读或 UI 使用；
        // 同时请求 demux 主循环清掉旧档暂存的 v_pending 包。
        demuxer_.close();
        v_pending_clear_req_.store(true, std::memory_order_release);
    }
    is_seeking_ = false;
    return ok;
}

void AsyncPipeline::reconnectLiveStream() {
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    beginReconnectRound(now_ms);

    // 【架构债抽取】预算判定委托 net_（语义不变：真实 open 尝试才计数）
    if (abortReconnectIfExhausted(now_ms)) {
        return;
    }

    // 当前 HLS variant 一旦失败，下一轮改探测原始 master 并重新解析；
    // 不让已经失效的节点把后续重连永远挡在预探测阶段。DASH 仍探测原始 MPD。
    // 拒绝/超时只跳过本次真实 open，不消耗预算；同一原因只在首次、变化时
    // 以及每 30s 摘要时输出。
    const bool can_reparse_hls = hls_active_ && !hls_is_dash_;
    const bool reparse_hls = can_reparse_hls && reconnect_reparse_hls_;
    if (!reconnectProbeGate(can_reparse_hls, reparse_hls, now_ms)) {
        return;
    }

    logReconnectAttempt(reparse_hls);

    if (!reparseHlsBeforeReconnect(reparse_hls)) {
        return;
    }

    // 断线前位置（VOD 续播目标；直播流丢弃）
    double abs_before = reconnect_resume_pos_;

    // ABR 激活时重连当前 variant 的媒体清单（source_url_ 是 master，
    // 直连会让 lavf 自行选档脱离 ABR 控制）
    const std::string& url = !hls_open_url_.empty() ? hls_open_url_ : source_url_;
    if (reopenAndRebuild(url)) {
        onReconnectSucceeded(now_ms, abs_before);
    } else {
        if (can_reparse_hls) {
            reconnect_reparse_hls_ = !reparse_hls;
        }
        MNP_LOGW_STREAM_ERR("Net", "net.reconnect state=failed n=" << net_.attempts()
                  << " max=" << net_.config().max_attempts);
    }
}

// ===================================================================
// ABR 切档：借 reopen 链换 variant 媒体清单。
// VOD：先记当前位置，重开后首帧呈现自动 seek 续播（时间轴三档一致）。
// 直播：直接回 live edge（clock_offset_ 归零即重锚）。
// 切档失败保持当前档（abr_ 状态机的 dwell 保护防快速重试）。
// ===================================================================
void AsyncPipeline::switchHlsVariant(int target, bool up) {
    if (!hls_active_ || target < 0 || target >= (int)hls_variants_.size() ||
        target == hls_cur_) {
        return;
    }
    const jishi::pipeline::HlsVariant& v = hls_variants_[target];
    const char* abr_src = hls_is_dash_ ? "dash" : "hls";
    MNP_LOGI_STREAM_OUT("ABR", "abr.switch source=" << abr_src
              << " dir=" << (up ? "up" : "down")
              << " from=" << hls_cur_ << " to=" << target
              << " width=" << v.width << " height=" << v.height
              << " kbps=" << (long)(v.bandwidth / 1000));

    double abs_before = 0.0;
    if (!is_live_stream_) {
        abs_before = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
    }

    std::string open_target;
    if (!buildAbrOpenTarget(target, v, abr_src, &open_target)) {
        abr_.setIdx(hls_cur_);
        return;
    }

    if (reopenAndRebuild(open_target)) {
        onAbrSwitchSucceeded(target, open_target, up, abs_before, v);
    } else {
        MNP_LOGW_STREAM_ERR("ABR", "abr.switch_fail source=" << abr_src
                  << " reason=reopen from=" << hls_cur_);
        abr_.setIdx(hls_cur_);  // 决策已推进内部 idx_，执行失败须回滚
    }
}

// ABR 5s 窗口结算：lead（缓冲领先秒数）+ stall（慢读占比）→ 决策执行
void AsyncPipeline::abrTick(double stall_ratio) {
    // lead 无有效信息时传 NaN（decide() 内比较恒 false → 两分支都不触发）；
    // 有效 lead 可为负（视频落后音频时钟 = 饥饿，decide 视为降档条件）
    double lead = std::numeric_limits<double>::quiet_NaN();
    int64_t buffered = demux_buffered_pts_.load();
    if (buffered != AV_NOPTS_VALUE && first_video_pts_ != AV_NOPTS_VALUE &&
        time_base_.den > 0) {
        lead = (double)(buffered - first_video_pts_) * av_q2d(time_base_) -
               (clock_offset_.load(std::memory_order_relaxed) + mediaClock());
    }

    double now_s = std::chrono::duration<double>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    int d = abr_.decide(lead, stall_ratio, now_s);
    if (d < 0) {
        switchHlsVariant(hls_cur_ - 1, false);
    } else if (d > 0) {
        switchHlsVariant(hls_cur_ + 1, true);
    }
}

void AsyncPipeline::detectLiveStream(const std::string& path, AVFormatContext* fmt_ctx) {
    is_live_stream_ = false;

    if (path.find("rtsp://") != std::string::npos ||
        path.find("rtmp://") != std::string::npos ||
        path.find("rtmps://") != std::string::npos) {
        is_live_stream_ = true;
        MNP_LOGI_OUT("Pipeline",
                     "live.state live=1 boundary=rtsp_rtmp");
        return;
    }

    std::string lower_path = path;
    std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(), ::tolower);
    if (lower_path.find(".m3u8") != std::string::npos) {
        AVDictionaryEntry* entry = av_dict_get(fmt_ctx->metadata, "playlist_type", nullptr, 0);
        if (!entry || strcmp(entry->value, "VOD") != 0) {
            is_live_stream_ = true;
            MNP_LOGI_OUT("Pipeline",
                         "live.state live=1 boundary=hls_no_endlist");
        } else {
            MNP_LOGI_OUT("Pipeline",
                         "live.state live=0 boundary=hls_vod_endlist");
        }
        return;
    }

    // 旧写 `double duration = fmt_ctx->duration / AV_TIME_BASE;` 是
    // int64/int 整数除法（AV_TIME_BASE 为 int 宏 1000000），不足 1s 的片段被截成 0
    // ⇒ 命中 `duration <= 0` 误判直播流。改纯函数毫秒微秒精度（同文件 getDuration
    // 用的 `/ (double)AV_TIME_BASE` 口径），判据抽到 live_duration_policy.h 可单测。
    if (mnpDurationSuggestsLive(fmt_ctx->duration)) {
        is_live_stream_ = true;
        MNP_LOGI_OUT("Pipeline",
                     "live.state live=1 boundary=duration_unknown_or_over_24h");
    } else {
        is_live_stream_ = false;
        MNP_LOGI_OUT("Pipeline",
                     "live.state live=0 boundary=duration_known");
    }
}

// ===================================================================
// 线程方法
// ===================================================================

// ===================================================================
// 去隔行（blend 线性混合起步版）
// dst[y] = (src[y-1] + src[y+1] + 1) / 2（y±1 同场，输出行无对场污染 →
// 消除梳状伪影，垂直分辨率折半）。边界行保持原样。
// 高位深（10-bit）按 uint16 采样均值；NV12/P010 交错色度面按分量数处理。
// ===================================================================
void AsyncPipeline::deinterlaceBlendFrame(AVFrame* f) {
    if (deint_mode_ == 0) {
        return;
    }

    if (deintSkipUnsupportedFrame(f)) {
        return;
    }

    const AVPixFmtDescriptor* desc =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    if (!desc) {
        return;
    }
    const int step = desc->comp[0].step;  // 字节/采样（1=8bit, 2=10bit）

    blendDeinterlacePlanes(f, desc, step);
}

// =====================================================================
// 【解码路径可观测】首帧落地打一行结论：解码 / 帧落在哪儿 / 传输 / 渲染
// 四个量分开说，并带上实际干活那块卡的名字。
//
// 为什么必须有这一行（三条都是实测踩出来的误判）：
//   ① FFmpeg hevc 的三行 "Invalid setup for format dxva2_vld" / "Invalid pixfmt for
//      hwaccel!" / "Failed setup for format d3d11va_vld" 是**候选顺序噪声**——同一片源
//      在"零拷贝硬解完全正常"的那次运行里照样打了 3 次，所以它既不能证明也不能否证
//      硬解；外部仅凭这三行就判过一次"实际跑的是 CPU 软解"。
// ② load 阶段的 "D3D11 transfer mode: 0 (SYNC-CPU)" 是**占位值**：hw_frames_ctx 要
//      首帧才挂载、sw_format 当时读不到（实测 sf=-1），真正的升级发生在
//      postProcessHwFrame（同一份日志第 46 行报 0、第 52 行重判 mode 2）。
// ③ "解码在不在 GPU" 与 "帧最后落在哪儿" 是两件事：D3D11VA 硬解 + 同步 DtoH 之后，
//      渲染侧拿到的也是内存里的 p010le，日志与软解几乎同形，而代价差一个量级
//      （同一文件实测：零拷贝 6.7ms/帧、DtoH 43.2ms/帧、MNP_NO_HW=1 纯 CPU 解码 3.5~4.2ms）。
// 适配器名优先取**解码侧**（D3D11 → DXGI 适配器，含厂商 id），取不到再退回显示侧
// （GL_RENDERER），这样 "Intel/AMD/NVIDIA" 说的是真在干活的那块卡。
// =====================================================================
void AsyncPipeline::logDecodePathOnce(const AVFrame* f) {
    if (!f) return;

    const bool hwdec = video_decoder_.isHardwareDecoding();
    // "在不在硬解"由帧说话，不由"设备建成功了"说话：profile 硬件不支持时
    // （h264 High 4:4:4）FFmpeg 在首帧 get_format 之后自己退回软件格式并正常出帧，
    // 而 active_hw_backend_ 还停在 D3D11VA ⇒ 旧措辞"解码=硬件 D3D11VA · 传输=同步 DtoH"
    // 与同一行的"首帧在内存"、下一行的"[POOL] 无 hw_frames_ctx（软解）"自相矛盾。
    const bool hw_used = video_decoder_.hwPathEngaged();
    const bool frame_on_gpu = (f->format == AV_PIX_FMT_D3D11 ||
                               f->format == AV_PIX_FMT_CUDA ||
                               f->format == AV_PIX_FMT_VAAPI);
    const int tmode = video_decoder_.getTransferMode();
    const int sink_state = external_sink_state_.load(std::memory_order_relaxed);
    std::string host_name;
    const bool have_host = hostGlRendererName(host_name);

    // 路径签名：首帧之后 sink 挂接/传输模式变化都要重报一次。
    // 旧实现只打一行就再也不说话，嵌入式 Qt 的首行（挂接前）于是长期冒充终态——
    // 用户看到的"同步 DtoH / 软件SDL"其实是启动瞬间的快照，一帧后就升级了。
    const int sig = (hwdec ? 1 : 0) | (hw_used ? 2 : 0) | ((tmode & 3) << 2) |
                    (frame_on_gpu ? (1 << 4) : 0) | ((sink_state & 3) << 5) |
                    (have_host ? (1 << 7) : 0) | (headless_ ? (1 << 8) : 0) |
                    ((renderer_.gpuPathActive() ? 1 : 0) << 9) |
                    ((renderer_.usingD3D11() ? 1 : 0) << 10);
    if (sig == decode_path_sig_) return;
    const bool first = (decode_path_sig_ < 0);
    decode_path_sig_ = sig;
    decode_path_logged_ = true;

    const char* xfer = !hw_used     ? "无需传输(软解直出内存帧)"
                       : tmode == 3 ? "同 API 直采(解码纹理被渲染端直接采样，无跨 API 共享)"
                       : tmode == 2 ? "零拷贝 GL interop(帧留在显存)"
                       : tmode == 1 ? "pinned 异步 DtoH"
                                    : "同步 DtoH(每帧回拷内存)";

    const bool gpu_render = renderer_.gpuPathActive();
    const char* render = decodeRenderDesc(gpu_render, sink_state);

    bool adapter_from_gl = false;
    std::string adapter = resolveDecodeAdapter(gpu_render, have_host, host_name,
                                               hwdec, &adapter_from_gl);

    // 措辞前缀必须是"硬件"或"软件"：bench/hh_judge.py 用 `解码=(硬件|软件)` 抽这一格，
    // 造一个新前缀会让对打采样器静默读不到证据。
    const std::string hw_name = jishi::core::hwBackendName(video_decoder_.getActiveHwBackend());
    const std::string dec_desc = !hw_used
        ? (hwdec ? std::string("软件(CPU)·请求过 ") + hw_name + "（hwaccel 初始化失败，帧无 hw_frames_ctx）"
                 : std::string("软件(CPU)"))
        : std::string("硬件 ") + hw_name;

    logDecodePathConclusion(first, hw_used, frame_on_gpu, dec_desc, xfer, render,
                            adapter, adapter_from_gl);

    // 解码表面账：曾把"972MB 里有多少是帧表面"当成未解之谜，
    // 用换适配器证明大头确实是共享表面，但"到底几张、每张多大"仍没人报过。
    // 这里给的是 FFmpeg 自己认账的数字（initial_pool_size + sw_format），
    // 不是从 RSS 反推的估计。
    // 说明：不查 ID3D11Texture2D 的 ArraySize——那要把 d3d11.h 拉进这个 TU
    // （M_E/M_PI 宏冲突的老坑，见相关记录），而 initial_pool_size 就是池的表面张数。
    logHwSurfaceAccounting(f, hw_used);
}

// 【反证钩子 MNP_FF_DIAG_STARVED=1】造出"没有数据可画"的**真实形状**：解出来的帧
// 就地丢弃，于是 video_q 恒 0、包队列也永远堆不满 ⇒ [FIRSTFRAME] 若开口只可能是
// shape=starved，而看门狗**不得**声明停摆。
// 为什么需要它，而不是用限速 HTTP 当这一臂：实测（bench/http_range_server.py 全局限速
// 2000 B/s，curl 侧确证只有 ~5.4 KB/s）下，MPEG-TS/HLS 是**渐进解码**的，首帧照样在 3s 内
// 落地——那条路根本拖不到 8s，拿它当判据的对照等于什么都没对照（可达性教训
// 反过来用：先证明这个场景能被造出来，再让它去当判据）。
// 为什么必须"造条件"而不是"强制不打印"：强制压住那两行只会让绿灯变成另一种不可信。
// demuxLoop 的 seek/结算消费段（原样搬出）：请求消费 + 松手结算 + 暂停态/
// 正在 seek 的等待。返回 true 表示本拍已消费请求，调用方应 continue。
bool AsyncPipeline::handleSeekRequest(
    const std::function<void(double, bool)>& runSeekOnDemuxThread) {
    // 【缺陷修复】SEEK 请求消费：demuxer_.seek（av_seek_frame）只允许在
    // 本线程执行（与 av_read_frame 串行），渲染线程的 seek() 仅投递请求。
    // 连击合并：consume 后 continue 回顶部，可连续执行多次连击合并。
    // 消费节流：上次 executeSeek 的落点帧尚未入队时推迟消费
    //（pending 保持，target 由后续拍覆盖为最新意图；demux 继续解码当前
    // 落点），落点帧产出（或 500ms 兜底）后才执行下一跳——节拍=落点帧
    // 产出周期，保证 12s 真实节奏长按下每个执行节拍必有一帧上屏，不再
    // 出现"每拍 flush、K 帧永远解不完、队列恒空画面定格"。
    if (seek_coord_.seek_req_pending_.load()) {
        bool consume_now = seek_landing_out_;
        // 暂停态按"已上屏"计数节流（不是"已入队"）：暂停时没有
        // 渲染循环推动队列，handlePausedState 是唯一的弹出路径；若下一拍在
        // 弹出前执行，executeSeek 的 clear 会把落点帧丢掉（33ms 连发 vs
        // 100ms 暂停兜底节拍）⇒ 只有松手后才看得到一帧。播放态仍按入队节流
        //（397 语义不变）。
        if (consume_now && pause_.paused_.load()) {
            consume_now =
                paused_seek_shown_.load(std::memory_order_relaxed) >
                paused_shown_at_exec_;
        }
        if (!consume_now) {
            struct timespec ts_d_;
            clock_gettime(CLOCK_MONOTONIC, &ts_d_);
            const long long now_d = ts_d_.tv_sec * 1000 + ts_d_.tv_nsec / 1000000;
            if (now_d - seek_exec_ms_ >= 500) {
                consume_now = true;   // 兜底：落点帧迟迟不出（坏流/纯音频）防死锁
            }
        }
        if (consume_now) {
        if (consumePendingSeekRequest(runSeekOnDemuxThread)) {
            return true;
        }
        }   // consume_now
    }   // pending && 节流判定

    if (consumeSettleRequest(runSeekOnDemuxThread)) {
        return true;
    }

    // 例外：暂停态 seek 的落点帧还要解码入队（恰好一帧），
    // 供暂停路径显示；落点帧入队后标志清除、继续暂停等待。
    if (is_seeking_ || (pause_.paused_ && !pause_.paused_seek_decode_one_.load())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }
    return false;
}

// demuxLoop 的读包段（原样搬出）：IO worker 阻塞取包 / 直读 + 读失败分类
// （worker 队列空超时、真 EOF、瞬时错误只在此分类，处置见 handleEofOrFailure）。
AsyncPipeline::DemuxReadResult AsyncPipeline::pumpPacket(AVPacket* pkt) {
    // 读取包（所有类型）
    // IO worker：阻塞读在独立线程（可抛弃），本循环只取包。
    // 未启用（MNP_IOWORKER=0 / 无 worker）时回退直读，语义不变。
    // ABR 信号采集：read 耗时（阻塞 >100ms 记慢读 = 网络供血不足）
    auto read_start = std::chrono::steady_clock::now();
    bool read_ok;
    bool worker_timeout = false;   // worker 队列空 50ms ≠ 读失败
    demux_phase_.store(kDemuxPhasePop, std::memory_order_relaxed);
    int read_ret = 0;
    if (io_worker_active_) {
        int wret = 0;
        read_ok = io_worker_->pop(pkt, 50, &wret);
        if (!read_ok) {
            if (wret != 0) {
                read_ret = wret;   // 直接使用本次 worker 投递的错误码，不跨会话猜 input_->last_ret
            } else {
                worker_timeout = true;
            }
        }
    } else {
        read_ok = demuxer_.read(pkt, &read_ret);
    }
    double read_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - read_start).count();
    if (seek_prof_enabled_ && seek_prof_armed_) {
        seek_prof_.trim_read_us.fetch_add((long long)(read_ms * 1000.0),
                                          std::memory_order_relaxed);
        seek_prof_.trim_pkts.fetch_add(1, std::memory_order_relaxed);
    }
    DemuxReadResult result;
    result.ok = read_ok;
    result.worker_timeout = worker_timeout;
    result.last_ret = read_ret;
    result.read_ms = read_ms;
    return result;
}

// demuxLoop 的读失败段（原样搬出）：worker 超时重试、真 EOF 置位、网络源
// 断流重连。所有分支都只 sleep 后回到循环顶部（原 continue 改 return）。
void AsyncPipeline::handleEofOrFailure(bool worker_timeout, int read_ret) {
    // pop 超时不是读失败：worker 还在读，只是 50ms 内没交出包
    // （seek 停车清队后、drvfs 慢读时很常见）。旧代码这时仍去看
    // lastReadRet()——那是**上一次**的真实错误码，于是"真 EOF 之后 seek
    // 回中段 + 撞上一次 pop 超时"就会被再次判成 EOF：暂停态落点帧不再
    // 显示，一按播放立刻 "natural EOF" 且 pause_.paused_ 被置回 ⇒ 永久无声无画
    // （实测：seek 回 4383.6s，16s 后 play → 立即 EOF 冻结）。
    if (worker_timeout) {
        // 【控制面取证】trim 窗口内 worker 是否供不上（预读空转）
        if (seek_prof_enabled_ && seek_prof_armed_) {
            seek_prof_.trim_pop_timeouts.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return;
    }
    classifyEofOrNetworkFailure(read_ret);
    maybeReconnectAfterReadFailure();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

void AsyncPipeline::demuxLoop() {
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;

    // 帧率节制参数
    const double TARGET_FPS = 30.0;
    const double FRAME_INTERVAL_MS = 1000.0 / TARGET_FPS;
    // 【音频饥饿解耦】视频队列满时不再就地阻塞 demux（那会连音频包一起
    // 断供，见 4K 频道 5 包/s 现场）；把待解视频**包**按序暂存，demux 继续
    // 读包并优先喂音频。上限 64 包（~2.5s，4K 约 6MB），满后才回到阻塞背压。
    std::deque<AVPacket*> v_pending;

    // 解码吞吐窗口计量：帧线程解码的真实成本发生在线程池而非
    // decode() 调用（积压返回占 88% 会稀释按调用计量），窗口法测
    // "解码忙碌时间/产出帧数" = 饱和时每帧成本，对同步/异步解码均鲁棒
    double decode_busy_ms = 0.0;
    int decode_frames = 0;
    auto window_start = std::chrono::steady_clock::now();

    // demux 线程内执行 seek 的公共收尾（成员函数，原 lambda 原样迁出）。
    auto seek_runner = [this](double t, bool settle) {
        runSeekOnDemuxThread(t, settle);
    };

    // 速率节制：控制解码速度不超过实时帧率（节流点=上一次视频拍结束时刻）
    auto pace_mark = std::chrono::steady_clock::now();

    while (running_) {
        // 门控看门狗：播放态门控超过 1500ms 仍未释放时，
        // 按落点挑真实 PCM 强制起播。它只兜底"等首帧呈现"断链的情况，
        // 正常路径（首帧呈现即释放）不受影响。
        maybeForceAudioGateStart();
        if (handleSeekRequest(seek_runner)) {
            // 换位置：暂存的旧包属于旧坐标系，必须整批丢弃。
            for (AVPacket* p : v_pending) {
                if (p) av_packet_free(&p);
            }
            v_pending.clear();
            // seek 本身已 flush 解码器：DTS 基线作废，避免新起点与旧基线的
            // 巨大差值被误判成"时间轴断了"再触发一次重同步。
            demux_last_video_dts_ = AV_NOPTS_VALUE;
            continue;
        }
        if (v_pending_clear_req_.exchange(false, std::memory_order_acq_rel)) {
            // reopen 失败/会话关闭后，旧档暂存包属于已失效会话，必须整批丢弃。
            for (AVPacket* p : v_pending) {
                if (p) av_packet_free(&p);
            }
            v_pending.clear();
            demux_last_video_dts_ = AV_NOPTS_VALUE;
            continue;
        }

        bool have_pkt = false;
        if (!fetchDemuxPacket(pkt, v_pending, &have_pkt)) {
            continue;
        }

        // 检查损坏包
        if (pkt->flags & AV_PKT_FLAG_CORRUPT) {
            av_packet_unref(pkt);
            continue;
        }

        if (dispatchDemuxPacket(pkt, v_pending, have_pkt, decode_busy_ms,
                                decode_frames, pace_mark, FRAME_INTERVAL_MS)) {
            continue;
        }

        settleDecodeWindow(decode_busy_ms, decode_frames, window_start);

        av_packet_unref(pkt);
    }

    for (AVPacket* p : v_pending) {
        if (p) av_packet_free(&p);
    }
    v_pending.clear();
    av_packet_free(&pkt);
    MNP_LOGD_OUT("Pipeline", "Demux thread exited");
}

void AsyncPipeline::audioDecodeLoop() {
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;
    while (running_) {
        applyAudioFlushRequest();

        // 音轨切换请求（解码器重建必须在本线程）。
        applyAudioSwitchRequest();
        // reopen/ABR 后的解码器重建同样收敛到本线程，再由请求方握手取结果。
        applyAudioReinitRequest();

        if (audioLoopShouldWait()) {
            continue;
        }

        if (!popAudioPacketForDecode(pkt)) {
            continue;
        }

        // 包已取出但决策可能刚被置位（循环顶部检查与 pop 之间）：
        // 解码前再等一次，避免先解出的 <T 帧建立门控锚点。
        while (running_ && !awaitAudioSeekDecision()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!running_) {
            av_packet_unref(pkt);
            break;
        }

        // 检查损坏包
        if (pkt->flags & AV_PKT_FLAG_CORRUPT) {
            av_packet_unref(pkt);
            continue;
        }

        // ---- 音频解码 ----
        double audio_pts = (double)AV_NOPTS_VALUE;
        bool audio_pts_valid = false;
        if (audio_decoder_.decode(pkt, &audio_pts, &audio_pts_valid)) {
            if (audio_flush_req_.load(std::memory_order_relaxed)) {
                av_packet_unref(pkt);
                continue;
            }
            // 只有拿到有效媒体 PTS（原始或连续递推）才允许确认裁剪和锚定门控；
            // 完全无时间基准的 PCM 块照旧入队播放，但绝不用 0.0 冒充位置。
            if (audio_pts_valid) {
                noteAudioTrimAck(audio_pts);
                if (handleFirstAudioFrame(audio_pts)) {
                    av_packet_unref(pkt);
                    continue;
                }
            }
        }

        // 【音画同步】门控超时释放：视频首帧迟迟未到（解码异常/渲染超慢），
        // 兜底启动音频，避免无限期静音。兜底值 300ms：快渲染环境首帧呈现
        // 通常 <100ms，永远走不到这里；慢渲染环境（如软件 OpenGL）把音频迟到
        // 上界从 3s 收到 0.3s。锚点仍是门控首帧 PTS，不产生累积偏差。
        // 门控超时释放（视频首帧长期未到时的兜底）。
        if (handleAudioGateTimeout()) {
            av_packet_unref(pkt);
            continue;
        }

        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);
    MNP_LOGD_OUT("Pipeline", "Audio decode thread exited");
}

// ===================================================================
// / 调优决策整体迁至 RenderTuner（pipeline/render_tuner.cpp，
// 状态与注释随代码块整体迁移）。本段保留三样东西：
//   ① periodicHousekeeping 既有调用点的转发（每 120 帧，渲染线程）；
//   ② RenderTuner::Host 的纯转发实现——取值点与调用时序一字不变；
//   ③ queue_capacity_max_/target_ 留本类（demux 线程按 HW 池收紧、渲染线程
//      调优读取，均为 atomic，见字段声明）。
// ===================================================================
void AsyncPipeline::tuneDecodeScheduling() {
    render_tuner_.tuneDecode(*this);
}

// ---- RenderTuner::Host 纯转发 ----
bool AsyncPipeline::renderScaleSupported() {
    return renderer_.renderScaleSupported();
}
int AsyncPipeline::renderScale() {
    return renderer_.getRenderScale();
}
void AsyncPipeline::setRenderScale(int divisor) {
    renderer_.setRenderScale(divisor);
}
double AsyncPipeline::videoFpsIntervalMs() {
    // 原 tuneRenderScale 的帧率取值块逐字迁移（tune 时点、渲染线程调用）
    jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
    AVFormatContext* fmt = sess.fmt;
    int vs = demuxer_.getVideoStreamIndex();
    if (fmt && vs >= 0 && vs < (int)fmt->nb_streams && fmt->streams[vs]) {
        AVRational fr = fmt->streams[vs]->avg_frame_rate;
        if (fr.num > 0 && fr.den > 0) {
            double fps = av_q2d(fr);
            if (fps > 1.0 && fps < 200.0) {
                return 1000.0 / fps;
            }
        }
    }
    return 0.0;   // 取不到 ⇒ RenderTuner 按缺省 24fps 处理
}
double AsyncPipeline::avgRenderMs() {
    return decode_predictor_ ? decode_predictor_->getAvgRenderTime() : 0.0;
}
int AsyncPipeline::videoQueueDepth() const {
    return video_queue_ ? static_cast<int>(video_queue_->size()) : 0;
}
double AsyncPipeline::statsFps() const {
    return stats_fps_.load(std::memory_order_relaxed);
}
double AsyncPipeline::gpuVideoPassMs() const {
    return render_tuner_.gpuVideoPassMs();
}
std::string AsyncPipeline::decodeBackendName() const {
    return std::string(jishi::core::hwBackendName(video_decoder_.getActiveHwBackend()));
}
std::string AsyncPipeline::renderBackendName() const {
    return std::string(jishi::render::renderBackendCanonical(jishi::render::renderBackendEnv()));
}
std::string AsyncPipeline::stallCauseName() const {
    return std::string(stallCauseToken(
        static_cast<StallCause>(stall_cause_.load(std::memory_order_relaxed))));
}
double AsyncPipeline::avgDecodeMs() {
    return decode_predictor_ ? decode_predictor_->getAvgDecodeTime() : 0.0;
}
jishi::core::DecodePredictor::PerformanceLevel AsyncPipeline::performanceLevel() {
    return decode_predictor_->getPerformanceLevel();
}
bool AsyncPipeline::tuningAllowed() {
    // 原 tuneDecodeScheduling 的两处早退（lowlat_ / 无 predictor/队列/直播）合并，
    // 两条路径同样跳过全部决策 ⇒ 语义不变
    return !lowlat_ && decode_predictor_ && video_queue_ && !is_live_stream_;
}
size_t AsyncPipeline::queueCapacityMax() {
    return queue_capacity_max_.load(std::memory_order_relaxed);
}
void AsyncPipeline::applyQueueCapacity(size_t target) {
    if (target != queue_capacity_target_.load(std::memory_order_relaxed)) {
        queue_capacity_target_.store(target, std::memory_order_relaxed);
        video_queue_->setCapacity(target);
        MNP_LOGD_STREAM_OUT("Pipeline", "pipeline.queue_capacity target=" << target
                        << " speed_ratio=" << decode_predictor_->getSpeedRatio()
                        << " avg_decode_ms=" << decode_predictor_->getAvgDecodeTime()
                        << " avg_render_ms=" << decode_predictor_->getAvgRenderTime());
    }
}
bool AsyncPipeline::hwDecoding() {
    return video_decoder_.isHardwareDecoding();
}
void AsyncPipeline::setSkipLoopFilterNonRef(bool on) {
    video_decoder_.setSkipLoopFilterNonRef(on);
}

// ===================================================================
// 渲染循环子方法
// ===================================================================

bool AsyncPipeline::handleMouseGesture(const jishi::platform::MnpEvent& event) {
    if (event.type == jishi::platform::MnpEventType::MouseButtonDown &&
        event.mouse_button == 3) {
        gesture_active_ = true;
        gesture_x0_ = gesture_cur_x_ = event.mouse_x;
        gesture_y0_ = gesture_cur_y_ = event.mouse_y;
        return true;
    }
    if (!gesture_active_) return false;
    if (event.type == jishi::platform::MnpEventType::MouseMove) {
        gesture_cur_x_ = event.mouse_x;
        gesture_cur_y_ = event.mouse_y;
        return true;
    }
    if (event.type == jishi::platform::MnpEventType::MouseButtonUp &&
        event.mouse_button == 3) {
        gesture_active_ = false;
        const float dx = gesture_cur_x_ - gesture_x0_;
        const float dy = gesture_cur_y_ - gesture_y0_;
        const float ax = std::fabs(dx);
        const float ay = std::fabs(dy);
        constexpr float kThreshold = 24.0f;  // 小于阈值视为右键单击，不触发手势
        if (ax < kThreshold && ay < kThreshold) return true;
        const char* dir = (ax >= ay) ? (dx < 0 ? "LEFT" : "RIGHT")
                                     : (dy < 0 ? "UP" : "DOWN");
        if (controller_) controller_->executeGesture(dir);
        return true;
    }
    return false;
}

bool AsyncPipeline::handleEvents() {
    // 事件统一 MnpEvent 流：注入队列（seek 压测）+ 窗口系统
    // （原生/SDL 兜底/SW 直译）+ 插件命令队列 + C ABI 控制命令。
    // headless 模式：无窗口事件——只消费外部控制命令与插件命令。
    // 先把覆盖层坐标系同步到当前 drawable：窗口被拖动缩放/最大化后，
    // 控制栏与 OSD 必须按新尺寸重排，否则整层会被非等比拉伸（文字变形/发糊）。
    syncOverlayLayoutToDrawable();
    jishi::platform::MnpEvent event;
    while (drainInjectedEvent(event) || (!headless_ && renderer_.pollWindowEvent(event))) {
        // 记下窗口逻辑尺寸：SDL HiDPI 下鼠标事件是逻辑坐标，
        // 而覆盖层坐标系已改为物理 drawable，换算需要这两个数。
        if (event.type == jishi::platform::MnpEventType::Resize) {
            window_logical_w_ = event.window_w;
            window_logical_h_ = event.window_h;
        }
        // 【全屏光标自动隐藏】任意键鼠输入 = 用户活动：刷新空闲计时。
        // 触摸板移动走同一 MotionNotify 通道，无需单独处理。
        switch (event.type) {
            case jishi::platform::MnpEventType::KeyDown:
            case jishi::platform::MnpEventType::KeyUp:
            case jishi::platform::MnpEventType::MouseMove:
            case jishi::platform::MnpEventType::MouseButtonDown:
            case jishi::platform::MnpEventType::MouseButtonUp:
            case jishi::platform::MnpEventType::MouseWheel:
                ui_last_input_ms_ = mnpUiNowMs();
                break;
            default:
                break;
        }
        // 手势进行中：鼠标移动/松开先交给手势状态机（避免移入控制栏区域
        // 被控制栏 hover/拖动逻辑抢走）；未激活时在控制栏处理之后再启动，
        // 保证控制栏内的右键菜单优先。
        if (gesture_active_ && handleMouseGesture(event)) {
            continue;
        }
        bool bar_quit = false;
        if (handleControlBarEvent(event, &bar_quit)) {
            if (bar_quit) return true;
            continue;
        }
        if (handleMouseGesture(event)) {
            continue;
        }
        if (controller_) {
            controller_->handleInput(event);
            if (controller_->shouldQuit()) {
                return true;
            }
        }
    }

    if (drainExternalCommands()) {
        return true;
    }
    return false;
}

// 注入事件排空（seek 压测自注入；原 SDL_PushEvent 队列）
// 【门禁接缝】与 seek 压测同一条注入队列；消费端是 handleEvents（渲染线程），
// 因此这里只做入队，不碰任何渲染态。
void AsyncPipeline::injectUiEventForTest(const jishi::platform::MnpEvent& ev) {
    std::lock_guard<std::mutex> lk(injected_mu_);
    injected_events_.push_back(ev);
}

bool AsyncPipeline::drainInjectedEvent(jishi::platform::MnpEvent& out) {
    std::lock_guard<std::mutex> lk(injected_mu_);
    if (injected_events_.empty()) {
        return false;
    }
    out = injected_events_.front();
    injected_events_.pop_front();
    return true;
}

// ===================================================================
// 【渲染 API】显示帧快照（头less 模式）
// ===================================================================
void AsyncPipeline::storeDisplayFrame(AVFrame* f) {
    std::lock_guard<std::mutex> lk(display_mutex_);
    if (display_frame_) {
        av_frame_free(&display_frame_);
    }
    display_frame_ = av_frame_clone(f);  // 引用计数（NV12/CPU 帧零拷贝共享）
    // av_frame_clone/av_frame_ref **不复制 opaque**：pinned 帧的槽位指针
    // 一进显示邮箱就丢，宿主永远等不到 DtoH 完成（本机 WSLg 走同步回退没暴露，
    // 原生异步路径会读到在途内存）。槽位生命周期由 buf[0] 的引用计数保证，复制安全。
    if (display_frame_) {
        display_frame_->opaque = f->opaque;
    }
    display_seq_.fetch_add(1, std::memory_order_relaxed);
}

AVFrame* AsyncPipeline::lockDisplayFrame() {
    std::lock_guard<std::mutex> lk(display_mutex_);
    if (!display_frame_) {
        return nullptr;
    }
    AVFrame* out = av_frame_clone(display_frame_);  // 引用计数 +1 交调用方
    if (out) {
        out->opaque = display_frame_->opaque;  // clone 同样不复制 opaque
    }
    return out;
}

void AsyncPipeline::handleSeekingState() {
    if (is_seeking_) {
        // 控制栏 tick 已前移到主循环每圈（见 start() 主循环 3.5 段）：
        // 长按期间本分支不是 tick 的可靠落点——队列被连发 seek 反复 clear、
        // 音频门控又让落点帧停在 applySyncPolicy 的等待里，主循环可能整段
        // 卡在那儿到不了本分支。这里保持纯等待。
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ===================================================================
// 插件系统接线
// ===================================================================

void AsyncPipeline::setPluginManager(jishi::core::plugin::PluginManager* pm) {
    plugins_ = pm;
    if (plugins_) {
        plugins_->bindController(controller_.get());  // controller_ 构造即创建
    }
}

// 拖放/loadfile 的落地点交给 main（播放列表在那里）
void AsyncPipeline::setOnDroppedFile(std::function<bool(const std::string&)> sink) {
    controller_->setFileSink(std::move(sink));
}

// 宿主 GL 渲染 sink：只对头less + D3D11VA + 同厂商启用。
// 真正的零拷贝资源注册在宿主侧（mnp_render），这里只切解码输出的传输模式。
bool AsyncPipeline::enableExternalGlInterop(const char* gl_renderer) {
    if (!headless_) {
        MNP_LOGW_STREAM_ERR("Renderer",
                            "external GL sink refused: not a headless engine");
        return false;
    }
    if (!video_decoder_.isHardwareDecoding() ||
        video_decoder_.getActiveHwBackend() != jishi::core::HwBackend::D3D11VA) {
        MNP_LOGW_STREAM_ERR("Renderer", "external GL sink refused: decode backend is "
                  << (video_decoder_.isHardwareDecoding()
                          ? jishi::core::hwBackendName(
                                video_decoder_.getActiveHwBackend())
                          : "software")
                  << " (need D3D11VA)");
        return false;
    }
    const std::string dec = video_decoder_.hwAdapterName();
    const std::string dv = gpuVendorOf(dec);
    const std::string gv = gpuVendorOf(gl_renderer ? gl_renderer : "");
    if (!dv.empty() && !gv.empty() && dv != gv) {
        MNP_LOGW_STREAM_ERR("Renderer", "external GL sink refused: cross-adapter (decode="
                  << dv << " " << dec << " / gl=" << gv << " "
                  << (gl_renderer ? gl_renderer : "?") << ")");
        return false;
    }
    video_decoder_.enableInteropPassthrough(2);
    external_gl_interop_.store(true, std::memory_order_relaxed);
    MNP_LOGI_STREAM_OUT("Renderer", "external GL sink: D3D11VA zero-copy enabled (decode="
              << dec << " / gl=" << (gl_renderer ? gl_renderer : "?") << ")");
    return true;
}

bool AsyncPipeline::enableExternalCudaInterop(unsigned gl_probe_texture) {
    if (!headless_ || !video_decoder_.isHardwareDecoding() ||
        video_decoder_.getActiveHwBackend() != jishi::core::HwBackend::CUDA) {
        MNP_LOGW_STREAM_ERR("Renderer", "CUDA sink refused: decode backend is "
                  << (video_decoder_.isHardwareDecoding()
                          ? jishi::core::hwBackendName(
                                video_decoder_.getActiveHwBackend())
                          : "software"));
        return false;
    }
    if (gl_probe_texture == 0) {
        MNP_LOGW_STREAM_ERR("Renderer", "CUDA sink refused: no GL probe texture");
        return false;
    }
    jishi::gfx::cuda_gfx_set_context(video_decoder_.getHwDeviceCtx());
    if (!jishi::gfx::cuda_gfx_context_ready()) {
        // 不再静默：上下文没绑上时 probe 直接 false，旧实现连一行日志都没有，
        // 外部只能看到"没升级"，分不清"不支持"与"根本没探测"。
        MNP_LOGW_STREAM_ERR("Renderer",
                            "CUDA sink: CUDA context not ready -> CPU upload fallback");
        return false;
    }
    if (!jishi::gfx::cuda_gfx_probe_gl_interop(
            gl_probe_texture, 0x0DE1u /* GL_TEXTURE_2D */)) {
        return false;
    }
    video_decoder_.enableInteropPassthrough(2);
    external_gl_interop_.store(true, std::memory_order_relaxed);
    MNP_LOGI_STREAM_OUT("Renderer", "external GL sink: CUDA zero-copy enabled");
    return true;
}

void AsyncPipeline::disableExternalGlInterop() {
    external_sink_state_.store(2, std::memory_order_relaxed);   // 回退也是终态
    if (!external_gl_interop_.exchange(false)) {
        return;
    }
    video_decoder_.disableInteropPassthrough();
    MNP_LOGW_STREAM_ERR("Renderer", "external GL sink disabled -> CPU upload fallback");
}

void AsyncPipeline::noteExternalSinkDecision(bool attached, const char* host_renderer) {
    {
        std::lock_guard<std::mutex> lk(host_gl_name_mutex_);
        if (host_renderer && *host_renderer) host_gl_renderer_ = host_renderer;
    }
    external_sink_state_.store(attached ? 1 : 2, std::memory_order_relaxed);
}

bool AsyncPipeline::hostGlRendererName(std::string& out) const {
    std::lock_guard<std::mutex> lk(host_gl_name_mutex_);
    if (host_gl_renderer_.empty()) return false;
    out = host_gl_renderer_;
    return true;
}

// --hwdec 落地：必须在 load 前（解码器在 load 里按偏好挑后端）
void AsyncPipeline::setHwBackend(jishi::core::HwBackend backend) {
    video_decoder_.setPreferredHwBackend(backend);
    MNP_LOGD_STREAM_OUT("Config", "preferred hw backend = "
                    << jishi::core::hwBackendName(backend));
}

int AsyncPipeline::stateProviderThunk(void* user, const char* key,
                                      char* buf, size_t cap) {
    auto* self = static_cast<AsyncPipeline*>(user);
    if (!self || !key || !buf || cap == 0) {
        return 0;
    }
    const std::string v = self->controller_->queryState(key);
    if (v.empty()) {
        return 0;
    }
    // 超限时返回合法 JSON 错误对象而非半截内容：IPC `state` / `observe` 客户端
    // 直接 json.loads，静默截断会产出非法 JSON 并使两路结果不一致。
    if (v.size() >= cap) {
        const char* err = "{\"error\":\"state_too_large\"}";
        const size_t n = std::strlen(err);
        if (n >= cap) return 0;
        std::memcpy(buf, err, n);
        buf[n] = '\0';
        return static_cast<int>(n);
    }
    v.copy(buf, v.size());
    buf[v.size()] = '\0';
    return static_cast<int>(v.size());
}

void AsyncPipeline::dispatchPluginEvent(int ev, double arg, const char* str) {
    // 【内核→宿主事件】语言无关的前端经 mnp_ctl_poll 读取；与插件事件同源，
    // 不在前端再造一套 EOF/暂停状态机。队列有上限，订阅者缺席时丢最旧。
    mnp_ctl_emit(mnp_ctl_default(), ev, arg, str);
    if (plugins_) {
        plugins_->dispatchEvent(ev, arg, str);
    }
}

void AsyncPipeline::tickPlugins() {
    if (!plugins_) {
        return;
    }

    // 先泵出非渲染线程投递的插件事件并登记本线程为渲染线程：泵队列不受 1s
    // TICK 节流限制，保证 PLAY/PAUSE/LOAD/SEEK 在渲染线程及时、按序回调。
    plugins_->pumpEvents();

    // 1s 节流（首轮立即触发一次）
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (plugin_tick_ms_ != 0 && now - plugin_tick_ms_ < 1000) {
        return;
    }
    plugin_tick_ms_ = now;

    // 遥测导出（JSON 行，1s 一行）：ts 用墙钟秒
    if (telemetry_.enabled()) {
        auto wall = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
        telemetry_.write(jishi::core::Telemetry::formatLine(
            (double)wall, getCurrentTime(), getDuration(),
            volume_, speed_, pause_.paused_.load(), plugin_media_path_));
    }

    // TICK 心跳：arg = 当前播放位置秒
    plugins_->dispatchEvent(MNP_EVENT_TICK, getCurrentTime(), nullptr);
}

// ===================================================================
// 网络无进展看门狗（拒绝型长断连可感知化）
// demux 缓冲终点 pts 连续 10s 不推进（非暂停/seek/EOF）= 断供。此时
// lavf 可能正陷在"connect 拒绝内建重试循环"里（该路径中断回调不被查询、
// max_reload 不约束，我方无法安全强制解除——需可抛弃 IO worker 大手术），
// 但可让用户"看得见"状态而非无声卡死；服务器恢复后 lavf 自愈或错误上抛
// 进入我方重连。恢复（缓冲重新推进）→ OSD 告知。
// ===================================================================
void AsyncPipeline::networkWatchdogTick() {
    if (!is_network_source_ || pause_.paused_ || is_seeking_ || eof_reached_ || !running_) {
        net_.resetWatchdog();
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    // 【架构债抽取】判定委托 net_：本函数只负责取时间与执行 OSD
    int64_t buf = demux_buffered_pts_.load();
    const auto action = net_.watchdogTick(
        buf == AV_NOPTS_VALUE ? jishi::pipeline::NetworkResilience::kNoPts : buf, now);

    if (action == jishi::pipeline::NetworkResilience::Action::StallBegin) {
        MNP_LOGW_STREAM_ERR("Net", "net.stall state=begin no_progress_s="
                  << net_.config().stall_threshold_s
                  << " (lavf internal retry loop? waiting for recovery)");
        showOsd("网络中断，等待恢复…", 5000, 1);
    } else if (action == jishi::pipeline::NetworkResilience::Action::StallEnd) {
        showOsd("网络恢复", 2000, 1);
        MNP_LOGI_STREAM_OUT("Net", "net.stall state=end (demux progress resumed)");
    }
}

// 截图消费的唯一实现。此前只有"播放中逐帧呈现"这一条路径会消费
// screenshot_pending_ ⇒ 暂停时按 P 静默无反馈（画面明明就停在那儿，最该能截）。
// 暂停路径每次都会重画 last_video_frame_ 并 swap，所以在 swap 前调用同样有效。
void AsyncPipeline::consumePendingScreenshot() {
    if (!screenshot_pending_) return;
    screenshot_pending_ = false;
    const int fmt_code = screenshot_fmt_.exchange(0, std::memory_order_relaxed);
    screenshot_no_overlay_.store(false, std::memory_order_relaxed);
    const char* ext = (fmt_code == 1) ? "png" : (fmt_code == 2) ? "jpg" : "ppm";
    time_t tt = time(nullptr);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    char name[128];
    strftime(name, sizeof(name), "screenshot_%Y%m%d_%H%M%S", &tmv);
    const std::string ppm_name = std::string(name) + ".ppm";
    const std::string final_name = std::string(name) + "." + ext;
    const std::string render_path = (fmt_code == 0) ? final_name : ppm_name;
    if (renderer_.saveScreenshot(render_path)) {
        bool ok = true;
        if (fmt_code != 0) {
            ok = jishi::render::mnpEncodePpmToImage(render_path, final_name, ext);
            jishi::util::removeFileUtf8(render_path);
        }
        if (ok) {
            showOsd(std::string("已截图: ") + final_name, 2000, 1);
            MNP_LOGI_STREAM_OUT("Input", "screenshot saved: " << final_name);
        } else {
            showOsd("截图编码失败", 1500, 1);
            MNP_LOGE_STREAM_ERR("Input", "screenshot FAILED: " << final_name);
        }
    } else {
        showOsd("截图失败", 1500, 1);
        MNP_LOGE_STREAM_ERR("Input", "screenshot FAILED: " << render_path);
    }
}

// 控制条统一 tick：播放路径每帧、暂停路径每 100ms 调一次。
// 播放时 periodic=true（可见期间 10Hz 兜底重绘）；暂停时 false（只在 dirty 时重绘，
// 不破坏"暂停不空转渲染"的既有优化）。
// tick 主体已逐字迁至 jishi::ui::ControlBarHost::tick
//（ui/control_bar_host.cpp）；此处保留三个既有调用点（主循环每圈 /
// renderFrameFromQueue 尾部 / handlePausedState）的转发。
bool AsyncPipeline::tickControlBar(bool paused, double cur, double dur, bool periodic) {
    return control_host_.tick(*this, paused, cur, dur, periodic);
}

// ---- ControlBarHost::Host 纯转发（取值点与调用时序一字不变）----
void AsyncPipeline::getDrawableSize(int* w, int* h) {
    renderer_.getDrawableSize(w, h);
}
int AsyncPipeline::rendererWidth() {
    return renderer_.getWidth();
}
int AsyncPipeline::rendererHeight() {
    return renderer_.getHeight();
}
int AsyncPipeline::volume() {
    return controller_ ? controller_->getVolume() : 100;
}
size_t AsyncPipeline::subtitleTrackCount() {
    return getSubtitleTrackCount();
}
std::string AsyncPipeline::subtitleTrackName(size_t i) {
    return getSubtitleTrackName(static_cast<int>(i));
}
int AsyncPipeline::activeSubtitleIndex() {
    return getActiveSubtitleIndex();
}
int AsyncPipeline::audioTrackCount() {
    return demuxer_.getAudioTrackCount();
}
std::string AsyncPipeline::audioTrackName(int i) {
    return demuxer_.getAudioTrackInfo(i);
}
int AsyncPipeline::currentAudioTrack() {
    return getCurrentAudioTrack();
}
double AsyncPipeline::speed() {
    return speed_;
}
bool AsyncPipeline::hasPlaylistSource() {
    return playlist_source_ != nullptr;
}
bool AsyncPipeline::playlistSource(std::vector<std::string>* titles, int* cur) {
    return playlist_source_(titles, cur);
}
std::vector<std::string> AsyncPipeline::customMenuLabels() {
    return controller_ ? controller_->customMenuLabels()
                       : std::vector<std::string>();
}

// handlePausedState() 定义已迁至 pause_ui.cpp（行为不变）。


namespace {

// RenderDiag/renderDiag 迁至 pipeline/render_tuner.{h,cpp}
}  // namespace

// 每帧固定动作：调度调优 / 进度落盘 / 统计窗口 / A-B 循环
void AsyncPipeline::periodicHousekeeping() {
    // 周期性解码调度调优（每 120 帧 ≈ 4-5s）
    if (++perf_tune_counter_ % 120 == 0) {
        tuneDecodeScheduling();
    }

    // 性能统计已移到实际上屏路径（notePresentedFrame）：本函数在弹帧时就会
    // 执行，而事件打断/门控等待会把同一帧压回队首重弹——按弹帧计数会让 OSD
    // FPS 虚高并在鼠标移动时剧烈跳变。

    // A-B 循环：媒体时间到达 B 点回跳 A 点（绝对位置含 seek 偏移）
    if (ab_active_ && ab_has_b_ && !pause_.paused_ && !is_seeking_) {
        double media_time = getCurrentTime();
        if (media_time >= ab_b_) {
            MNP_LOGI_STREAM_OUT("Input", "A-B loop: " << ab_a_ << "s ~ " << ab_b_ << "s");
            seek(ab_a_);
        }
    }

}

// 实际上屏帧的 FPS 统计（500ms 窗口）：只在帧确定要送显时调用。
// 弹帧后因输入打断/门控等待被压回队首的帧不计数，否则同一帧会被重复记账，
// OSD FPS 在鼠标移动时会虚高到接近解码速率并剧烈跳变。
void AsyncPipeline::notePresentedFrame() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    // 即使统计隐藏也要记：tickUiMain 用它判断"刚上屏过"的帧间空窗。
    last_present_wall_ms_.store(now, std::memory_order_relaxed);
    double fps = 0.0;
    if (!stats_win_.onFrame(now, &fps)) return;
    // 发布给 demux 线程（DEMUX_LEAD 的帧时长回退）；只在窗口结算时更新。
    // 统计是否上屏不影响内部帧率采样，切回显示时也已有最新值可用。
    stats_fps_.store(fps, std::memory_order_relaxed);

    const double dec = decode_predictor_ ? decode_predictor_->getAvgDecodeTime() : 0.0;
    const double br = demuxer_.getBitRateMbps();
    // 「解码在 GPU」与「帧在内存」是两件事：HW·DtoH 表示硬解但每帧回拷，
    // 不是软解（真软解只有 MNP_NO_HW=1 才是 SW）。路径标签由帧自己说话，
    // 否则 h264 High 4:4:4 会一直显示 HW·… 而实际全程 CPU 在解。
    const char* path_tag = mnpPathTag(video_decoder_.isHardwareDecoding() &&
                                          video_decoder_.hwPathEngaged(),
                                      video_decoder_.getTransferMode());
    // 顶栏统计行（i 键）：除原有 FPS/DEC/码率/路径标签外，追加渲染后端、
    // 实例生命周期累计丢帧（仅 DropOne/BatchDrop）、同步调度余量（ms）、GPU 视频 pass 耗时（ms）。
    StatsLineInput sl;
    sl.fps = fps;
    sl.dec_ms = dec;
    sl.bitrate_mbps = br;
    sl.path_tag = path_tag;
    sl.render_backend = jishi::render::renderBackendCanonical(jishi::render::renderBackendEnv());
    sl.drops = dropped_frames_.load(std::memory_order_relaxed);
    sl.sync_diff_ms = last_sync_diff_.load(std::memory_order_relaxed) * 1000.0;
    sl.gpu_pass_ms = render_tuner_.gpuVideoPassMs();
    if (sl.drops != last_attributed_drops_) {
        last_attributed_drops_ = sl.drops;
        StallAttributionInput ai;
        ai.paused = pause_.paused_.load(std::memory_order_relaxed);
        ai.eof = eof_reached_.load(std::memory_order_relaxed);
        ai.drops = sl.drops;
        ai.frame_interval_ms = videoFpsIntervalMs();
        ai.decode_ms = dec;
        ai.render_ms = avgRenderMs();
        ai.gpu_pass_ms = sl.gpu_pass_ms;
        ai.queue = video_queue_ ? static_cast<int>(video_queue_->size()) : 0;
        ai.sync_diff_ms = sl.sync_diff_ms;
        stall_cause_.store(static_cast<int>(attributeStall(ai)),
                           std::memory_order_relaxed);
    }
    const std::string stall_cause = stallCauseName();
    sl.stall_cause = stall_cause.c_str();
    const std::string stats_line = formatStatsLine(sl);
    {
        std::lock_guard<std::mutex> lk(stats_text_mu_);
        last_stats_text_ = stats_line;
    }
    if (stats_enabled_.load(std::memory_order_relaxed)) {
        subtitle_renderer_.setStatsText(stats_line);
    }
    // 把 OSD 上的 FPS/DEC 同步进日志（debug 级）：一眼区分「跌到十几帧」
    // 是解码慢、还是队列空/同步等待吃掉了节拍。
    MNP_LOGD_STREAM_ERR("Renderer", "stats fps=" << fps
                        << " dec_ms=" << dec << " mbps=" << br
                        << " q=" << (video_queue_ ? video_queue_->size() : 0)
                        << " aq=" << (audio_queue_ ? audio_queue_->size() : 0));
}

// 保存最后一帧给暂停渲染用（外壳从池复用）
void AsyncPipeline::rememberFrameForPause(AVFrame* queued_frame) {
    std::lock_guard<std::mutex> lk(last_frame_mu_);
    if (last_video_frame_) {
        video_queue_->releaseFrame(last_video_frame_);
        last_video_frame_ = nullptr;
    }
    last_video_frame_ = video_queue_->acquireFrame();
    if (last_video_frame_) {
        av_frame_ref(last_video_frame_, queued_frame);
    }
}

// seek 后首帧：打印端到端延迟（seek 请求→画面呈现）
void AsyncPipeline::noteSeekFirstFrame() {
    if (seek_coord_.just_seeked_.exchange(false, std::memory_order_relaxed)) {
        if (seek_prof_enabled_ && seek_prof_.push_ms.load() != 0) {
            // 只有已入队的落点帧才记 pop；请求投递瞬间弹出的旧位帧不算样本
            seek_prof_.pop_ms.store(seekProfNowUs());
        }
        // seek 后首帧渲染延迟（端到端：seek 请求→画面呈现）
        if (seek_coord_.seek_request_ms_ > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long long now_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            MNP_LOGI_STREAM_OUT("Seek", "first frame after seek: e2e latency "
                      << (now_ms - seek_coord_.seek_request_ms_) << " ms");
            seek_coord_.seek_request_ms_ = 0;
        }
    }
    if (seek_coord_.just_seeked_to_eof_.load(std::memory_order_relaxed)) {
        seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);
    }
}

// 【seek 分段取证】时间点读写都不参与控制流，只被 MNP_SEEK_PROF 打开。
long long AsyncPipeline::seekProfNowUs() {
    // 不能用 clock_gettime：MSVC 下的兼容实现落到 GetTickCount64（15.6ms 粒度），
    // 分段会被量化成 0/16/31/47 —— 恰好会把"真 0.4ms"和"真 15ms"混为一谈。
    static const auto t0 = std::chrono::steady_clock::now();
    return (long long)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now() - t0).count();
}

void AsyncPipeline::resetSeekProfile(double target_pts) {
    // 新请求覆盖旧样本：连击时以最后一次请求为原点（每拍单独成行，不混算）
    seek_prof_.req_ms.store(seekProfNowUs());
    seek_prof_.consume_ms.store(0);
    seek_prof_.aseek_ms.store(0);
    seek_prof_.flush_ms.store(0);
    seek_prof_.firstdec_ms.store(0);
    seek_prof_.landing_ms.store(0);
    seek_prof_.push_ms.store(0);
    seek_prof_.pop_ms.store(0);
    seek_prof_.ready_ms.store(0);
    seek_prof_.preswap_ms.store(0);
    seek_prof_.render_us.store(0);
    seek_prof_.sub_us.store(0);
    seek_prof_.target.store(target_pts);
    seek_prof_.landing_pts.store(-1.0);
    seek_prof_.trim_read_us.store(0);
    seek_prof_.trim_decode_us.store(0);
    seek_prof_.trim_pkts.store(0);
    seek_prof_.trim_frames.store(0);
    seek_prof_.trim_dec_nf_us.store(0);
    seek_prof_.trim_nf_calls.store(0);
    seek_prof_.park0_us.store(0);
    seek_prof_.park1_us.store(0);
    seek_prof_.aseek0_us.store(0);
    seek_prof_.req_phase.store(-1);
    seek_prof_.post_phase.store(-1);
    seek_prof_.trim_pop_timeouts.store(0);
    seek_prof_.seq.fetch_add(1, std::memory_order_relaxed);
}

// 该帧上屏之后调用：一次 seek 只打一行（pop_ms 取走后不再重复）。
void AsyncPipeline::finishSeekProfile(const char* src) {
    if (!seek_prof_enabled_) {
        return;
    }
    const long long req = seek_prof_.req_ms.load();
    if (req <= 0) {
        return;
    }
    if (seek_prof_.push_ms.load() <= 0) {
        return;   // 落点帧还没入队（例如请求瞬间弹出的旧位帧）
    }
    const long long pop = seek_prof_.pop_ms.exchange(0);
    if (pop <= 0) {
        return;   // 不是 seek 落点帧的呈现
    }
    const long long cons = seek_prof_.consume_ms.load();
    const long long aseek = seek_prof_.aseek_ms.load();
    const long long fl = seek_prof_.flush_ms.load();
    const long long fd = seek_prof_.firstdec_ms.load();
    const long long land = seek_prof_.landing_ms.load();
    const long long push = seek_prof_.push_ms.load();
    const long long ready = seek_prof_.ready_ms.load();
    const long long pres = seek_prof_.preswap_ms.load();
    const long long present = seekProfNowUs();
    auto seg = [](long long a, long long b) -> double {
        return (a > 0 && b > 0 && b >= a) ? (double)(b - a) / 1000.0 : -1.0;
    };
    MNP_LOGD_ERR("Seek", "seek.timeline src=%s target=%.3f landing=%.3f "
           "req_consume=%.1f consume_aseek=%.1f aseek_flush=%.1f "
           "flush_firstdec=%.1f firstdec_landing=%.1f landing_push=%.1f "
           "push_pop=%.1f pop_present=%.1f pop_ready=%.1f ready_preswap=%.1f "
           "preswap_present=%.1f ready_render=%.1f render_sub=%.1f "
           "sub_preswap=%.1f trim_read=%.1f trim_dec=%.1f trim_dec_nf=%.1f "
           "nfcalls=%d pkts=%d frames=%d park=%.1f parkpre=%.1f "
           "aseekcall=%.1f phase=%d postphase=%d popto=%d total_ms=%.1f",
           src, seek_prof_.target.load(), seek_prof_.landing_pts.load(),
           seg(req, cons), seg(cons, aseek), seg(aseek, fl), seg(fl, fd),
           seg(fd, land), seg(land, push), seg(push, pop), seg(pop, present),
           seg(pop, ready), seg(ready, pres), seg(pres, present),
           seg(ready, seek_prof_.render_us.load()),
           seg(seek_prof_.render_us.load(), seek_prof_.sub_us.load()),
           seg(seek_prof_.sub_us.load(), pres),
           (double)seek_prof_.trim_read_us.load() / 1000.0,
           (double)seek_prof_.trim_decode_us.load() / 1000.0,
           (double)seek_prof_.trim_dec_nf_us.load() / 1000.0,
           seek_prof_.trim_nf_calls.load(),
           seek_prof_.trim_pkts.load(), seek_prof_.trim_frames.load(),
           seg(seek_prof_.park0_us.load(), seek_prof_.park1_us.load()),
           seg(seek_prof_.park1_us.load(), seek_prof_.aseek0_us.load()),
           seg(seek_prof_.aseek0_us.load(), aseek),
           seek_prof_.req_phase.load(), seek_prof_.post_phase.load(),
           seek_prof_.trim_pop_timeouts.load(),
           (double)(present - req) / 1000.0);
}

// 把绝对时间轴从"请求目标"校正到"实际落点帧"（每次 seek 一次）。
// 为什么：demux 只能落到目标前的关键帧（AVSEEK_FLAG_BACKWARD），而字幕/OSD/
// 进度都读 clock_offset_。旧实现把 clock_offset_ 固定成请求目标 ⇒ 声音/画面从
// 关键帧开始、标注从目标开始，字幕永久超前 (T-K)（实测最长一个 GOP）。
// 落点帧的绝对 PTS 与请求目标同处流时间轴，差值可信；纪元异常（直播/TS）
// 时 |delta| 会很大，直接放弃校正，保持旧行为。
// gen 是产出该落点的 seek 世代：只有与布防令牌同代才允许 CAS 消费并锚定。
// 一次性 bool 会被上一代帧在 demuxer_.seek() 窗口里抢走，本拍落点永远不锚定。
void AsyncPipeline::adoptSeekLandingClock(double landing_sec, uint64_t gen) {
    uint64_t expected = gen;
    if (gen == 0 || !seek_coord_.seek_anchor_gen_.compare_exchange_strong(
            expected, 0, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
        return;   // 陈旧世代落点 / 本世代锚定已消费
    }
    // 记录本次 seek 的落点帧时间（每次 seek 一次；门禁判落点误差）
    last_seek_landing_sec_.store(landing_sec, std::memory_order_relaxed);
    // 落点参考的代数标签：陈旧门控判定只信"与当前 seek 同拍"的
    // 落点（见 discardStaleAudioGate）。
    audio_gate_.landing_gen.store(gen, std::memory_order_relaxed);
    // 用"本次 executeSeek 的目标令牌"而不是活的 seek_target_time_：
    // 连击 seek 时 seek_target_time_ 已被下一拍改写，拿它对旧落点算 delta
    // 会把两个 seek 混在一起（诊断里 5~35s 的 delta 即由此而来）。
    // 令牌无效（非 executeSeek 路径）时退回 seek_target_time_ 的旧口径。
    double target = seek_landing_target_.load(std::memory_order_relaxed);
    if (target < 0.0) {
        target = seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    }
    const double delta = landing_sec - target;
    if (std::fabs(delta) > 60.0) {
        MNP_LOGW_STREAM_ERR("Seek", "landing PTS epoch mismatch (" << landing_sec
                  << "s vs target " << target << "s) -> keep target clock");
        return;
    }
    // 直接锚定落点，不做 "+= delta"：clock_offset_ 可能被并发 seek 改写/新旧叠加
    // （门禁在 Linux 抓到 offset=28.37 landing=33.37 的漂移）。落点帧的绝对 PTS
    // 就是内容时间，直接赋值与上一个 seek 无关。
    clock_offset_.store(landing_sec, std::memory_order_relaxed);
    // 不再把 landing 回写 seek_target_time_（旧行为）：
    // 请求目标与落点是两个不同概念——进度条/门禁读"请求目标"，
    // 回写后它会变成关键帧时刻，下一次 delta 校正的基准也被污染。
    seek_coord_.seek_landing_known_.store(true, std::memory_order_relaxed);
    MNP_LOGI_STREAM_OUT("Seek", "clock anchored to landing: target=" << target
              << "s landing=" << landing_sec << "s delta=" << delta
              << "s offset=" << clock_offset_.load(std::memory_order_relaxed)
              << "s");
    // 【常开自诊断】真实落点（与请求目标的差）——门控陈旧判定的参考基准
    jishi::pipeline::diag::record(jishi::pipeline::diag::kSeekLanding, 0, 0,
                                  target, landing_sec, delta);
}

// 兜底：本世代首个可上屏帧已经拿到，锚定令牌却仍未被消费，说明本拍落点
// 锚定被跳过（裁剪放弃/落点帧没产出/门控抢跑）。此时必须用这一帧的真实
// PTS 锚定，否则 clock_offset_ 停在请求目标而内容在别处，视频被判超前、
// 队列积压、音频饿死，且永不自愈。|delta|>60s 属纪元错位，保持旧锚不动。
void AsyncPipeline::forceSeekAnchorOnFirstPresented(int64_t frame_pts) {
    // 先判 PTS 有效性再消费令牌：无 PTS 帧（seek flush 后解码器首帧可能如此）
    // 不能把本世代一次性兜底令牌用掉，否则后续有效 PTS 帧再进入时已无令牌，
    // 本世代永不重锚，clock_offset_ 停在请求目标而非实际落点。
    if (frame_pts == AV_NOPTS_VALUE) return;
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (cur_gen == 0 ||
        seek_first_frame_gen_.exchange(0, std::memory_order_acq_rel) != cur_gen) {
        return;
    }
    const double sec = frame_pts * av_q2d(time_base_);
    const double target = seek_landing_target_.load(std::memory_order_relaxed);
    if (target >= 0.0 && std::fabs(sec - target) > 60.0) {
        return;
    }
    adoptSeekLandingClock(sec, cur_gen);
}

// 音频起播统一补偿：getCurrentTime() = clock_offset_ + 设备钟 elapsed，而
// anchorAudioClock() 每次都把设备钟 elapsed 归零。若 clock_offset_ 与本次
// 锚点 PTS 不一致，起播瞬间媒体钟会回退到 clock_offset_，并在此后每次
// 欠载重启时重复（真实鼠标后退拖动实测回退约 4.3s）。把绝对锚钉到锚点，
// 等价于给设备钟 elapsed 基补 anchor−clock_offset_；呈现/看门狗/超时/
// 非门控四条起播路径共用，绝不允许落成 0。只在 seek 纪元内、且锚点与
// 当前内容/绝对锚相差不超过一个 GOP 时生效，冷启动与直播纪元差不受影响。
void AsyncPipeline::compensateAudioStartClock(double anchor_pts) {
    if (anchor_pts == AV_NOPTS_VALUE || anchor_pts <= 0.0) {
        return;
    }
    if (seek_coord_.seek_gen_.load(std::memory_order_relaxed) == 0 ||
        is_seeking_.load(std::memory_order_relaxed)) {
        return;
    }
    const double offset = clock_offset_.load(std::memory_order_relaxed);
    const double delta = anchor_pts - offset;
    if (std::fabs(delta) <= 0.001 || std::fabs(delta) > 5.0) {
        return;
    }
    const double content = videoContentClock();
    if (content > 0.0 && std::fabs(anchor_pts - content) > 5.0) {
        return;   // 陈旧音频锚点：不能拿它改写绝对时间轴
    }
    clock_offset_.store(anchor_pts, std::memory_order_relaxed);
}

// 等"音视频统一裁剪决策"落地。返回 true=可以继续解码（决策已落地
// 或已按关键帧模式收口）。为什么必须在**解码任何 seek 后的音频包之前**等：
// 先解出的 <T 帧会建立 audio_gate_.first_pts/门控锚点（实测 seek 11.9 时
// 锚在 9.941，导致音频不裁剪而画面精确落 11.9，反向错开一个 GOP）。
// 超时（视频端迟迟不出帧）则按关键帧模式收口：取消视频裁剪 + 音频不裁剪。
bool AsyncPipeline::awaitAudioSeekDecision() {
    // 暂停态的判定与播放态不同：暂停时 audioDecodeLoop 本身就在
    // 顶部 sleep（不解码），等"音视频统一裁剪决策"没有任何收益。决策仍由
    // 视频解码线程一次性写入（keep 时裁到 T），恢复后按新纪元锚定；播放态
    // 的 700ms/60s 预算不套到暂停态，避免暂停中白等到超时。
    if (pause_.paused_.load(std::memory_order_relaxed)) {
        return true;
    }
    if (!seek_coord_.seek_audio_decide_pending_.load(std::memory_order_acquire)) {
        return true;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    const long long dl = seek_coord_.seek_audio_decide_deadline_ms_.load(std::memory_order_relaxed);
    if (dl > 0 && now > dl) {
        audio_decoder_.setTrimUntil(-1.0);
        seek_coord_.cancelTrimToKeyframe();   // 原 4257-4260 四连 store 收进（含 release 清 pending）
        MNP_LOGW_STREAM_ERR("Seek", "audio decide timeout -> keyframe mode");
        return true;
    }
    return false;
}

// 门控/锚点比较的参考落点：实际落点优先。
double AsyncPipeline::audioGateLandingRef() const {
    if (!gate_ref_fix_) {
        return seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    }
    if (seek_coord_.seek_landing_known_.load(std::memory_order_relaxed)) {
        const double l = last_seek_landing_sec_.load(std::memory_order_relaxed);
        if (l > 0.0) {
            return l;
        }
    }
    // 【切台】没有 seek 落点时，参考点就是本会话首帧视频基线。旧实现回落到
    // seek_target_time_（换台后是 0/上一片的值）：cold start 的陈旧门控判定
    // 永远拿不到有效参考 ⇒ 4K 频道"首个音频帧比画面早 1s"既不会被识别为
    // 陈旧，也不会被裁掉，音频内容就这样永久落后画面。只对直播源启用；
    // VOD/seek 路径仍走实际落点。
    if (is_live_stream_ && first_video_pts_ != AV_NOPTS_VALUE) {
        const double tb = av_q2d(time_base_);
        if (tb > 0.0) {
            const double baseline = (double)first_video_pts_ * tb;
            if (baseline > 0.0) return baseline;
        }
    }
    return seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
}

bool AsyncPipeline::audioGateHolding() const {
    return pause_.audio_start_gate_.load(std::memory_order_relaxed) ||
           audio_gate_.present_pending.load(std::memory_order_relaxed);
}

long long AsyncPipeline::audioGatePendingSinceMs() const {
    return audio_gate_.pending_since_ms.load(std::memory_order_relaxed);
}

double AsyncPipeline::videoContentClock() const {
    if (first_video_pts_ != AV_NOPTS_VALUE) {
        const double tb = av_q2d(time_base_);
        if (tb > 0.0) return (double)first_video_pts_ * tb;
    }
    return getCurrentTime();
}

// 门控放行时把视频相对基线对齐到音频锚点（仅渲染线程调用：
// first_video_pts_ 只在本线程写）。音频首帧比落点晚 δ 的形态（解码读前/门控
// 等待），若只等视频追上锚点就起播，video_time 仍从落点起算 ⇒ 相对钟恒偏 δ，
// 帧调度每帧都按"视频超前 δ"等待，最终画面追不上音频钟（实测 AVRES 2.14 不
// 收敛、renders 冻结）。把基线后移到锚点，等价于丢弃落点→锚点之间的视频帧
//（调度器按负 diff 批量丢），两侧相对钟同原点。只动相对基线；绝对口径
//（clock_offset_=落点，进度/字幕/OSD）保持不变。
void AsyncPipeline::alignVideoBaselineToAudioAnchor(double anchor_pts, const char* where) {
    if (!gate_ref_fix_) {
        return;   // 【G】MNP_G_FIX=0 回退旧口径
    }
    if (anchor_pts == AV_NOPTS_VALUE || first_video_pts_ == AV_NOPTS_VALUE) {
        return;
    }
    if (!seek_coord_.seek_landing_known_.load(std::memory_order_relaxed)) {
        return;   // 冷启动/无落点：由 冷启动钉帧路径负责，这里不碰
    }
    const double tb = av_q2d(time_base_);
    if (tb <= 0.0) {
        return;
    }
    const double baseline = (double)first_video_pts_ * tb;
    const double delta = anchor_pts - baseline;
    // 正向对齐阈值从 0.75 收紧到 0.15（与 checkAudioAnchor
    // 的失同步感知判据一致）。原因：音频锚点晚于视频基线 δ 时，两侧相对钟
    // 的原点差就是 δ——mediaClock() 从设备锚点起算、video_time 从基线起算，
    // δ 只要 >0 就会以"视频超前 δ"进入 diff，同步回路把画面压后 δ，
    // 内容上音频持续超前（实测暂停态 seek 后恢复 anchor−基线=0.67s，
    // 起播音频领先画面 0.67s 且不收敛）。旧 0.75 容差把 (0.15,0.75] 区间
    // 的偏差全部留在相对钟里。δ<0（音频内容早于基线）维持不动：
    // 那是读前正常产出，向回调基线等于让画面等旧内容。
    if (delta <= 0.15) {
        return;   // 音频不晚于基线（或已在对齐判据容差内）
    }
    if (delta > 3.0) {
        MNP_LOGD_STREAM_OUT("Sync", "skip gate baseline align: delta="
                            << delta << "s anchor=" << anchor_pts
                            << " baseline=" << baseline);
        return;   // 超界的纪元错位/连击残帧：不一次砍掉数秒
    }
    first_video_pts_ += (int64_t)std::llround(delta / tb);
    MNP_LOGI_OUT("Sync", "gate baseline align(%s): skip %.3fs video (anchor=%.3fs baseline=%.3fs)",
                 where, delta, anchor_pts, baseline);
}

// 陈旧音频门控：连击/暂停态 seek 时，门控里可能还挂着**上一位置**
// 的首个音频帧（解码线程在 flush 生效前解出的一帧），而视频已落到新落点。
// 直接放行会把旧位置的音频播出来（实测 anchor=8.256 vs landing=16.667，错 8.4s）。
// 处理：丢弃门控 + 只丢落点之前的 PCM（dropBefore 保留落点后已解出的音频）
// + 请求解码器 flush + 重新布防；有保留音频就以队首 PTS 为锚点起播，没有则等
// 下一个真正属于本落点的音频帧（重试上限 2）。
bool AsyncPipeline::discardStaleAudioGate(const char* where) {
    if (audio_gate_.first_pts == AV_NOPTS_VALUE) {
        return false;
    }
    // 参考落点用**实际落点**（关键帧模式/连击时可能比请求
    // 目标早一个 GOP），不再拿 seek_target_time_ 当参考。
    // landing 参考陈旧（属于更早的 seek 拍）时不做陈旧
    // 判定与降级：后退方向多拍连击里 last_seek_landing_sec_ 是几拍前的旧
    // 落点，在内容时间上反而**领先**当前拍的音频锚点，把"正处当前拍"的
    // 正确音频误判成陈旧并降级锚回旧落点（实测音频锚偏离视频钟 80~414s）。
    // 已保证锚点必然来自当前拍 flush 后的解码产出；落点同拍的陈旧判定
    // 在采纳发生（audio_gate_.landing_gen 追上当前代数）后照常执行。
    const uint64_t cur_gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (audio_gate_.landing_gen.load(std::memory_order_relaxed) != cur_gen) {
        return false;
    }
    const double landing = audioGateLandingRef();
    if (landing <= 0.0) {
        return false;
    }
    if (audioGateEarlyReleaseMatched(landing)) {
        return false;
    }
    const double delta = audio_gate_.first_pts - landing;
    // 只有"落后于参考落点"（上一位置残帧）或"离谱超前"（迟到的旧解码
    // 产出/纪元错位）才算陈旧。落在 [落点−0.75, 落点+3.0] 的是本次 seek 的
    // 正常产出（音频解码读前 0.2~1.5s 很常见）；旧判据用 |delta|≤0.75，
    // 会把正常读前判成陈旧→反复清队→重试上限→带陈旧锚点起播。
    constexpr double kAheadTolSec = 3.0;
    if (gate_ref_fix_ ? (delta >= -0.75 && delta <= kAheadTolSec)
                      : (std::fabs(delta) <= 0.75)) {
        return false;
    }
    if (degradeAudioGateOnRetryLimit(landing)) {
        return false;
    }
    // 先按 PTS 只丢**落点之前**的旧音频，落点之后已解出的 PCM 保留。
    // 旧写法整队 clear()：解码器不会因为清队而后退，重建后的"首个音频帧"其实
    // 已经跑到落点后 0.2~0.7s（实测 anchor=3042.04s 比落点晚 0.72s，起播
    // WARN delta=0.456s）——等于把好音频丢掉，再拿更晚的音频当锚点。
    double kept_pts = AV_NOPTS_VALUE;
    // "保留落点之后已解出音频"必须加窗口：压测实测连击里
    // 音频解码偶尔还停在**上一落点**（如 landing=2280，队首=2320，差 40s），
    // dropBefore(2280) 会把它当"落点后音频"留下，起播后音频内容直接领先画面
    // 40s。只有队首落在 [landing, landing+0.75] 才是本次 seek 的解码产出；
    // 窗口外一律按"没有落点音频"处理（清队重等），与 stale 判定同一容差。
    const bool kept = audio_queue_ && audio_queue_->dropBefore(landing, &kept_pts) &&
                      kept_pts >= landing && (kept_pts - landing) <= 0.75;
    if (abandonGateForPendingSeek()) {
        return true;   // 调用方等下一次呈现（新 seek 的落点帧）
    }
    ++seek_coord_.seek_audio_gate_retries_;
    applyStaleGateDiscard(landing, kept, kept_pts, where);
    return true;
}

// 音频锚点一致性自检：比较"音频首帧内容 PTS"与"起播那一刻的
// 视频时钟"，而不是死比视频落点。正常起播两者≈落点；stale-gate 恢复后音频帧
// 比落点晚（解码读过头），只要起播时视频时钟已经追到该帧，A/V 仍是对齐的。
// 只有真正脱节（早播旧位置音频、或视频时钟没追上就起播）才 WARN。
void AsyncPipeline::checkAudioAnchor(double anchor_pts, double video_pts, const char* where) {
    const double landing = audioGateLandingRef();
    if (landing <= 0.0 || anchor_pts == AV_NOPTS_VALUE) {
        return;
    }
    // 【定性】early 的比较对象从"请求目标"改成"真实落点"。
    // 压测实测：精确 seek 的请求目标常落在两个关键帧之间（如 target=3462.47，
    // 真实落点=3450），音频必然比请求目标早 2~12s；此时 anchor==真实落点，
    // A/V 实际对齐，旧判据却按请求目标报 WARN。锚点 vs 真实落点超过 0.15s
    // 才是真的"早播旧位置音频"（stale gate）。
    const double actual_landing =
        last_seek_landing_sec_.load(std::memory_order_relaxed);
    const double ref_landing =
        (actual_landing > 0.0 && std::fabs(actual_landing - landing) > 0.05)
            ? actual_landing : landing;
    // 早方向对比"真实落点"（音频帧通常早于落点 ≤1 个音频帧，属正常量化）；
    // 晚方向对比"起播时视频时钟"（迟到锚点应等视频追上，否则内容超前）。
    const double early = anchor_pts - ref_landing;
    const double late = anchor_pts - video_pts;
    const double d = (early < 0.0) ? early : late;
    const bool bad = early < -0.15 || late > 0.15;
    logAudioAnchorDiag(anchor_pts, video_pts, landing, ref_landing,
                      early, late, bad, where);
    logAudioAnchorResult(anchor_pts, video_pts, landing, d, bad);
}

// 直播起播对齐：首帧视频与首个音频帧的内容时间可能相差 δ
//（实测换台 143~395ms；δ<0 = 音频内容更早 ⇒ 声音落后画面）。相对对齐会把 δ
// 永久保留，所以这里做一次有界修正：
//   δ<0：裁掉视频基线之前的 PCM（顺带清掉上一频道残帧），锚点换成保留队首；
//   δ>0：视频基线后移 δ（接下来的 δ 秒视频帧由调度器丢弃），音频不动；
//   1s<|δ|<5s：超出有界修正范围，不动（避免一次砍掉数秒）；
//   |δ|≥5s：视为 A/V 纪元不同（IPTV 转封装流常见），保持原相对对齐。
bool AsyncPipeline::alignLiveAudioStart(double& anchor_pts, bool* no_kept_pcm) {
    if (no_kept_pcm) *no_kept_pcm = false;
    if (!is_live_stream_ || anchor_pts == AV_NOPTS_VALUE ||
        first_video_pts_ == AV_NOPTS_VALUE) {
        return false;
    }
    const double tb = av_q2d(time_base_);
    if (tb <= 0.0) return false;
    const double baseline = first_video_pts_.load() * tb;
    const auto decision = jishi::pipeline::decideLiveStartAlign(anchor_pts, baseline);
    const double delta = decision.delta;
    if (decision.action == jishi::pipeline::LiveStartAlignAction::None) {
        return false;   // 已经在容差内（含 NaN）
    }
    if (decision.action == jishi::pipeline::LiveStartAlignAction::EpochMismatch ||
        decision.action == jishi::pipeline::LiveStartAlignAction::OutOfRange) {
        MNP_LOGD_STREAM_OUT("Sync", "skip live align: delta=" << delta
                            << "s anchor=" << anchor_pts << " baseline=" << baseline);
        return false;
    }
    if (decision.action == jishi::pipeline::LiveStartAlignAction::TrimAudio) {
        double kept_pts = AV_NOPTS_VALUE;
        const bool kept = audio_queue_ && audio_queue_->dropBefore(baseline, &kept_pts);
        if (kept) {
            anchor_pts = kept_pts;
            MNP_LOGI_OUT("Sync",
                         "audio start aligned: trim %.3fs prefix (anchor=%.3fs "
                         "baseline=%.3fs)", -delta, anchor_pts, baseline);
            return true;
        }
        // 【切台 4K·恒定 A/V 偏移】队列里没有任何基线之后的 PCM：这不是
        // "读前 0.5s"（那种情况 dropBefore 会留下后缀），而是音频内容整体
        // 比视频晚 ~0.7~1.0s（TS 转封装/编码器延迟）。旧实现整队 clear()
        // 后仍拿旧锚点起播 ⇒ 时钟差≈0、内容差 1s；若把解码器裁到基线，
        // 音频会永远追不上（实测 0x2048 一直刷）。正确语义是把**视频基线
        // 后移到音频内容起点**：画面等音频 1s，之后两侧内容同点。
        // 不丢音频、不阻塞解码；delta<0，first_video_pts_ 往回调。
        first_video_pts_ += (int64_t)std::llround(delta / tb);
        if (no_kept_pcm) *no_kept_pcm = true;
        MNP_LOGI_OUT("Sync",
                     "audio start aligned: delay video %.3fs (anchor=%.3fs "
                     "baseline=%.3fs)", -delta, anchor_pts, baseline);
        return true;
    }
    // δ>0：音频内容更晚 ⇒ 视频基线后移 δ，丢弃这 δ 秒的视频帧追上内容时间。
    first_video_pts_ += (int64_t)std::llround(delta / tb);
    MNP_LOGI_OUT("Sync", "video start aligned: skip %.3fs (anchor=%.3fs baseline=%.3fs)",
                 delta, anchor_pts, baseline);
    return true;
}

// 基线建立时对齐：门控释放后音频从队首（门控期解出的旧内容）起播，
// 而视频基线锚在"此刻"。按基线裁掉更早的 PCM 并重锚音频时钟，消除固定落后。
void AsyncPipeline::alignLiveAudioToBaseline(double baseline_sec) {
    if (!is_live_stream_ || !audio_output_.audioClockValid()) {
        return;
    }
    const double anchor = audio_output_.anchorPts();
    const auto decision = jishi::pipeline::decideLiveStartAlign(anchor, baseline_sec);
    if (decision.action == jishi::pipeline::LiveStartAlignAction::None) {
        return;
    }
    if (decision.action == jishi::pipeline::LiveStartAlignAction::EpochMismatch ||
        decision.action == jishi::pipeline::LiveStartAlignAction::OutOfRange) {
        MNP_LOGD_STREAM_OUT("Sync", "skip baseline align: delta="
                            << decision.delta << "s anchor=" << anchor
                            << " baseline=" << baseline_sec);
        return;
    }
    if (decision.action == jishi::pipeline::LiveStartAlignAction::TrimAudio) {
        double kept_pts = AV_NOPTS_VALUE;
        const bool kept = audio_queue_ && audio_queue_->dropBefore(baseline_sec, &kept_pts);
        if (!kept && audio_queue_) {
            audio_queue_->clear();   // 队列里全是基线之前的旧内容：整队丢，等新帧
        }
        // 重锚：丢弃的音频不应再计入已播秒，视频基线就是新的 0 点。
        audio_output_.anchorAudioClock(kept ? kept_pts : baseline_sec);
        MNP_LOGI_OUT("Sync", "live baseline align: trim %.3fs audio (anchor=%.3fs baseline=%.3fs kept=%d)",
                     -decision.delta, anchor, baseline_sec, kept ? 1 : 0);
        return;
    }
    // δ>0：音频内容更晚 ⇒ 视频基线后移 δ，接下来的 δ 秒视频帧由调度器丢弃。
    // 时间基非法（tb<=0）时换算不出 PTS 偏移：跳过本次后移，不能除零得 inf/NaN。
    int64_t pts_offset = 0;
    if (!jishi::pipeline::videoAlignPtsOffset(decision.delta, av_q2d(time_base_),
                                              &pts_offset)) {
        MNP_LOGD_STREAM_OUT("Sync", "skip baseline align: invalid time_base "
                            << time_base_.num << "/" << time_base_.den);
        return;
    }
    first_video_pts_ += pts_offset;
    MNP_LOGI_OUT("Sync", "live baseline align: skip %.3fs video (anchor=%.3fs baseline=%.3fs)",
                 decision.delta, anchor, baseline_sec);
}

// 首帧建立 PTS ↔ 音频时钟映射；音频门控推迟到首帧真正呈现后再放
void AsyncPipeline::establishClockBaseline(int64_t frame_pts,
                                           uint64_t landing_gen) {
    // 【世代守卫】跨世代落点帧（新落点尚未解码出来时，队列里留着的上一拍
    // 画面）只用于让渲染端有帧可画、让音频门控照常放行（不放行会挂到
    // 1500ms 看门狗，音频队列被拖空实测 underrun 219 次），但**不得用它
    // 的 PTS 建时钟基线**：它是上一拍的位置，拿它建基线会让后续帧的
    // video_time 整体平移一个拖动步长，且音频按本拍落点起播时两侧相对钟
    // 原点差开（实测单发 seek 353→3384 音频锚点与基线差 3031s，stress
    // 判 av-desync）。此时基线直接取音频锚点——音频解码按本拍落点裁剪，
    // 锚点就是本拍内容的权威位置。
    const bool cross_gen = prepareBaselineGateRelease(landing_gen);

    establishFirstVideoBaseline(frame_pts);

    // 首个呈现帧就是本次 seek 的落点：把绝对时间轴校正到它。
    // 只有带本世代落点标记的帧能消费锚定令牌；普通帧（landing_gen=0）与
    // 上一代落点帧都不得改写本拍时钟，启动/普通播放无操作。
    if (first_video_pts_ != AV_NOPTS_VALUE && frame_pts != AV_NOPTS_VALUE) {
        adoptSeekLandingClock(frame_pts * av_q2d(time_base_), landing_gen);
    }
}

// 音画同步判定：等待 / 精确延迟 / 丢帧追赶 / 直播 PTS 重锚。
// 返回 false = 本帧不画（帧已在函数内释放、丢弃或压回队首），调用方直接结束这一圈。
// applySyncPolicy() 定义已迁至 sync_policy.cpp（行为不变）。


// interop 运行期失败：自动降级为同步 CPU 传输后渲染
bool AsyncPipeline::downgradeBrokenInterop(AVFrame*& queued_frame) {

    // ---- 【方案1】interop 运行期失败：自动降级为同步 CPU 传输后渲染 ----
    // D3D11VA 并入：interop 中断（register/lock/copy 失败）时
    // 同样走 setTransferMode(0) + transferHwToCpu（FFmpeg d3d11 hwframes
    // 通用回读路径），渲染线程继续出帧（验证三件套第 3 件的运行期回退）
    if ((queued_frame->format == AV_PIX_FMT_CUDA ||
         queued_frame->format == AV_PIX_FMT_D3D11 ||
         queued_frame->format == AV_PIX_FMT_VAAPI) &&
        renderer_.interopBrokenForFormat(queued_frame->format)) {
        if (!applyInteropDowngrade(queued_frame)) {
            return false;  // 传输失败，本帧不画
        }
    }
    return true;   // 帧可用（原样或已换成 CPU 帧）
}

// HDR10 容器/流级 MaxCLL → tone mapping 峰值自适应（sticky：元数据缺席沿用上次值）
void AsyncPipeline::applyToneMapMetadata(AVFrame* queued_frame) {
    if (AVFrameSideData* sd =
            av_frame_get_side_data(queued_frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        if (sd->size >= (int)sizeof(AVContentLightMetadata)) {
            auto* cll = (AVContentLightMetadata*)sd->data;
            if (cll->MaxCLL > 0) {
                renderer_.setTonemapPeak((float)cll->MaxCLL / 203.0f);
                // 【渲染 API HDR】headless 无 renderer_，峰值走原子给外部
                // GL 宿主消费（draw_yuv 每帧读，sticky 语义同左）
                display_tonemap_peak_.store((float)cll->MaxCLL / 203.0f,
                                            std::memory_order_relaxed);
            }
        }
    }
}

// 头less 模式：只更新显示帧快照（外部 GL 宿主经 mnp_render_gl_render_frame 消费），
// 时序决策照常。返回 true = 本帧已被消费，调用方直接结束这一圈。
bool AsyncPipeline::consumeHeadlessFrame(AVFrame* queued_frame) {
    if (!headless_) {
        return false;
    }
    storeDisplayFrame(queued_frame);
    // 门禁观测：最近真正上屏的视频帧时间（headless 宿主由外部消费）
    if (queued_frame->pts != AV_NOPTS_VALUE) {
        last_presented_sec_.store(queued_frame->pts * av_q2d(time_base_),
                                  std::memory_order_relaxed);
    }
    first_frame_rendered_ = true;   // 已有帧可画，#63 的"首帧未到"诊断不再适用
    // 【Qt 起播】有音频时媒体钟/窗口揭示推迟到宿主真正呈现首帧
    // （releaseAudioGateAfterFirstPresent）：否则 UI 构建 1~2s 期间视频按墙钟
    // 先跑到 2s，而音频等宿主首画才起步 ⇒ 画面从 2s 开始、声音从 0s 开始。
    // 无音频流没有门控可等，仍按老时序立刻起步（否则 pos 永远为 0）。
    if (audio_stream_index_ < 0 || !audio_queue_) {
        markStartupFrameReady();
    }
    if (resume_position_ > 0.0) {
        double pos = resume_position_;
        resume_position_ = 0.0;
        seek(pos);
        MNP_LOGI_STREAM_OUT("IPC", "resume playback at " << pos << "s");
    }
    video_queue_->releaseFrame(queued_frame);
    return true;
}

// 一帧的渲染主流程：原先 590 行的单函数，现在只剩驱动序列。
// 各段本体按**原顺序**保留在下面的成员函数里（逐段小改，便于比对与回滚），
// 计时分段的取值点一个都没挪：seg.pop→renderer_.render→seg.video→字幕→seg.sub
// →叠加层→seg.pre_swap→swapWindow→seg3→[REND-TIMING]。
// =====================================================================
// 【直播欠载协同暂停】播放中的直播流，视频帧队列被抽空时音频不能继续跑：
// 音频每多走一秒，画面就只能在恢复后靠丢帧快进追回来（实测 HD 频道一次
// 1.8s 欠载，diff 冲到 -1.4s，恢复期半帧速快进）。暂停设备的做法与
// AsyncPipeline::pause() 完全相同（stop + 冻结秒数续接），因此时钟语义一致。
// 只在"直播 + 有音频 + 视频空窗 >200ms"时介入：
//   - 200ms 低于人眼可感阈值，短抖动/分片边界不会被误判成欠载；
//   - 回填 6 帧或等满 3s 就放行（3s 上限防止源端长时间断流把播放卡死）。
// =====================================================================
namespace {
constexpr long long kRebufferEnterMs = 200;
constexpr long long kRebufferMaxHoldMs = 3000;
constexpr size_t kRebufferResumeFrames = 6;
}  // namespace

void AsyncPipeline::maybeHoldForRebuffer() {
    if (audio_stream_index_ < 0) {
        rebuffer_hold_ = false;
        return;
    }
    if (!is_live_stream_ || !running_.load()) return;
    // 暂停/seek/EOF 各自有音频启停路径：这里只清掉标记，不抢着 start()。
    if (pause_.paused_.load() || is_seeking_.load() || eof_reached_.load()) {
        rebuffer_hold_ = false;
        return;
    }
    if (!audio_queue_ || !video_queue_) return;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;

    if (!rebuffer_hold_) {
        if (rebuffer_last_frame_ms_ <= 0 ||
            now_ms - rebuffer_last_frame_ms_ < kRebufferEnterMs) {
            return;
        }
        // 设备时钟欠载时音频同样没有在前进，停设备不会改变语义；这里不再
        // 以 clockValid/underrun 为前提，否则"音频欠载 → 时钟冻结 → 画面空窗"
        // 这一段就漏掉了（实测 HD 频道每 ~6s 一次）。
        rebuffer_hold_ = true;
        rebuffer_hold_start_ms_ = now_ms;
        rebuffer_hold_clock_ = audio_output_.audioClockValid()
                                   ? audio_output_.audioClockSeconds()
                                   : last_sync_audio_clock_;   // 用上一帧读数兜底
        audio_output_.stop();          // 与暂停同一条路径：停设备，时钟冻结
        MNP_LOGW_STREAM_ERR("Sync", "buffer.hold state=begin empty_ms="
                            << (now_ms - rebuffer_last_frame_ms_)
                            << " audio=" << rebuffer_hold_clock_);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));   // 不忙等
        return;
    }

    const size_t queued = video_queue_->size();
    const long long held_ms = now_ms - rebuffer_hold_start_ms_;
    if (queued >= kRebufferResumeFrames || held_ms >= kRebufferMaxHoldMs) {
        leaveRebufferHold();
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void AsyncPipeline::leaveRebufferHold() {
    if (audio_stream_index_ < 0) {
        // 无音轨/音频重建失败后不得再调 audio_output_.start()，清标记直接收口。
        rebuffer_hold_ = false;
        return;
    }
    if (!rebuffer_hold_) return;
    rebuffer_hold_ = false;
    const size_t queued = video_queue_ ? video_queue_->size() : 0;
    audio_output_.start();
    audio_output_.resumeAudioClockAfterPause(rebuffer_hold_clock_);
    // 时钟停过一段：节拍器锚点与上一帧读数都不能沿用。
    pace_anchor_wall_ns_ = 0;
    pace_anchor_locked_ = false;
    last_sync_audio_clock_ = -1.0;
    rebuffer_last_frame_ms_ = 0;
    MNP_LOGW_STREAM_ERR("Sync", "buffer.hold state=recovered queued=" << queued);
}

bool AsyncPipeline::renderFrameFromQueue() {
    logRenderLoopGap();
    tickSeekInvariantCheck();
    // 【复检·输入延迟】pop 顺带取走 epoch：本帧若被 applySyncPolicy 的统一
    // 收口压回队首，pushFront 用它守卫"压回前发生过 seek/clear"（epoch
    // 不符 = 旧坐标系残帧，归还池而不是进新队列）。
    uint64_t pop_epoch = 0;
    uint64_t landing_gen = 0;
    AVFrame* queued_frame = video_queue_->pop(&pop_epoch, &landing_gen);
    if (!queued_frame) {
        logJointWaitFrame();
        // 队列空：直播下可能音频仍在跑，先把两边一起停住再等回填。
        maybeHoldForRebuffer();
        return false;
    }
    // 联合起播：等 settle 落点期间只保存落点帧，普通帧释放。
    if (holdJointFrameIfDropping(queued_frame, pop_epoch, landing_gen)) {
        return true;
    }
    // 拖动/门控期的帧准入（压回/丢弃/读头钳制）；已处置则由本函数返回。
    if (holdOrDropFrameBeforePresent(queued_frame, pop_epoch, landing_gen)) {
        return false;
    }
    // 呈现前的同步准入（同步策略/interop 失败时帧已处置）。
    if (prepareFrameForPresent(queued_frame, pop_epoch, landing_gen)) {
        return true;
    }

    // 【启动分段计时】prepareFrameForPresent 放行后、presentAndAccountFrame 之前；
    // 仅 MNP_STARTUP_PROFILE 开启时打印（mnpStartupProbeTick 内部已门控，未开零开销）。
    {
        static bool t_dispatch = false;
        if (!t_dispatch) { t_dispatch = true; mnpStartupProbeTick("present_dispatch_enter"); }
    }

    // 渲染/合成/送显/上屏记账（headless 帧在本函数内释放）。
    if (presentAndAccountFrame(queued_frame)) {
        return true;
    }
    video_queue_->releaseFrame(queued_frame);
    return true;
}

// 字幕层：libass 按**绝对媒体时间**栅格化（直通模式跳过）
void AsyncPipeline::composeSubtitleLayer(RenderSegments& seg) {
    // 渲染直通：低延迟模式跳过字幕合成（libass 栅格化 + 位图上传）
    double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
    if (!lowlat_passthrough_) {
        subtitle_renderer_.render(current_time);
        static bool t2 = false;
        if (!t2) { t2 = true; mnpStartupProbeTick("first_subtitle"); }
    }
    seg.sub = std::chrono::steady_clock::now();   // 原 seg2
}

// GL 路径的叠加层：字幕位图 GL 合成 → 顶栏 OSD（含时钟注入）→ 进度条 → 频谱
// → 帧转储/截图。低延迟直通整层跳过；段尾在 swap 之前打 pre_swap 分界点（同拆分前位置）。
void AsyncPipeline::composeGpuOverlayLayers(AVFrame* queued_frame, RenderSegments& seg) {
    // 每帧读一次"视频 pass 的 GPU 实际耗时"（查询结果滞后几帧才可用，
    // 这里读到的是最近若干个已完成查询的滑动均值）。三态口径：<0 = 这个后端
    // 不提供该能力，0 = 有但样本未回，>0 = 实测；tuneRenderScale() 对 <=0 一律退回
    // 整圈耗时口径，绝不因"测不到"而永不介入。改走接口，不再摸 GL 私件。
    render_tuner_.noteVideoPassMs(renderer_.gpuVideoPassMs());   // 快照迁 RenderTuner
    {
        // "仅视频"截图（screenshot ... video）：本帧跳过字幕/OSD/控制栏/频谱合成，
        // 使 swap 前读回的后备缓冲只有视频画面；标志由 consumePendingScreenshot 清除。
        const bool no_overlay = screenshot_no_overlay_.load(std::memory_order_relaxed);
        if (!lowlat_passthrough_ && !no_overlay &&
            renderer_.drawSubtitles(subtitle_renderer_.getAssImageList())) {
            {   static bool t = false;   // 【启动分段计时】字幕 GL 合成首帧
                if (!t) { t = true; mnpStartupProbeTick("first_sub_gl"); }
            }
        }
        // 位图字幕（PGS/VobSub）：文本字幕无图元时按当前时间叠全屏 RGBA 层
        if (!lowlat_passthrough_ && !no_overlay) {
            composeBitmapSubtitleLayer();
        }

        if (!no_overlay) {
            composeOsdLayer();

            const bool bar_showing = composeControlBarLayer();

            composeSpectrumLayer(bar_showing);
        }

        // 帧转储（MNP_DUMP_FRAME=N，比色验证用；未设置时零开销）
        // pts 一并落日志：门禁按"渲染圈数"取帧，两路圈数相同不代表媒体帧相同
        // 第二个实参=相对首个视频 PTS 的时间（字幕/OSD/进度条用的就是这条轴）。
        // TS 夹具的首个 PTS 天生偏 1.4547s，只给原始 PTS 会让"锚 2.6s"取到播放 1.17s 的
        // 帧（那时字幕还没上），把取帧锚点问题误读成渲染缺陷。
        {
            double dp_pts = -1.0, dp_rel = -1.0;
            if (queued_frame && queued_frame->pts != AV_NOPTS_VALUE) {
                dp_pts = queued_frame->pts * av_q2d(time_base_);
                dp_rel = first_video_pts_ != AV_NOPTS_VALUE
                             ? (queued_frame->pts - first_video_pts_) * av_q2d(time_base_)
                             : dp_pts;
            }
            renderer_.dumpFrameIfNeeded(dp_pts, dp_rel);
        }

        // 截图（swap 前落盘，内容有效）
        consumePendingScreenshot();

        {   // 【启动分段计时】swap 前后各一点：区分合成成本与 VSync/驱动阻塞
            static bool t4 = false;
            if (!t4) { t4 = true; mnpStartupProbeTick("first_pre_swap"); }
        }
        seg.pre_swap = std::chrono::steady_clock::now();   // 【W-⑫】合成层到此为止
    }
}

// GL 呈现：swapWindow（present/VSync）+ 分段耗时打印 + 冷启动门控释放 + 续播
// 把"这一帧睡到什么时候"交给 vsync 栅格而不是
// 音频时钟读数。#105 用显示器自己报的边界量到：呈现间隔是 32.19ms 这种**非整格**的数
// （1.932 格），相位每帧游走 ⇒ 4K 47~56%、30fps 对照 27~32% 的帧停在错误的 vsync 数上，
// 而交付速率一分不差（均值 2.0000/2.5025）。所以坏的不是快慢，是**顺序**。
// 这里的目标醒来时刻只由 PTS 相对锚点推出（`pace_anchor_*`），因此 10ms 量子的音频
// 时钟进不了排布。**粗校正仍归 FrameScheduler**（|diff|>100ms 走 Wait/Drop，那条是闭环），
// 节拍器只接管 ≤100ms 这一档：只决定"落在哪个 vsync"，不承担长期跟音频。
// 返回 false = 本帧不接管（开关关、后端不知道栅格、映射失准、或睡 >100ms 视为时钟跳变），
// 调用方必须退回原来的 `delayMsFor(diff)`——不能"睡 0"，那是把等待直接删掉。
// 一行把"接管了多少帧 / 因为什么退回 / 整格平移了几次"说清楚。
// 单独成一个函数而不是内联，是因为它要在两处打：播放中每 300 帧一次、以及 stop() 时
// 一次（最后一场没到 300 帧也必须能看到自己的账）。
void AsyncPipeline::paceStatLine() {
    // 重锚（pace_n_map_）不是"没接管"：重锚后当帧仍按新锚点走栅格，所以不进分母。
    const long long tried = pace_n_take_ + pace_n_grid_ + pace_n_jump_;
    if (tried <= 0) return;
    MNP_LOGD_ERR("Sync", "账：接管 %lld/%lld（%.1f%%）退回 栅格%d/跳变%d（期间重锚 %d 次）",
                 pace_n_take_, tried, 100.0 * pace_n_take_ / tried,
                 (int)pace_n_grid_, (int)pace_n_jump_, (int)pace_n_map_);
}

// 【复检·输入延迟】分片睡眠：total_ms 切成 ≤13ms 的片，片间查一次
// hasPendingWindowEvents。有事件 → 返回 false（调用方把帧压回队首、回
// 循环顶处理输入；下圈对同一绝对 due 睡剩余，节拍不变）。每片重新读钟：
// 末片睡的是精确剩余时长，精度与旧的单次整睡一致，分片不累积超睡。
// 13ms ≈ 60Hz vsync 的 3/4：事件响应上界 13ms，查询开销每片一次，可忽略。
bool AsyncPipeline::sleepMsSliced(double total_ms) {
    if (total_ms <= 0.0) return true;
    const long long trace_sleep_t0 = seektrace::nowMs();
    const bool trace_long = total_ms >= 5.0 && seektrace::enabled();
    if (trace_long) {
        char extra[128];
        snprintf(extra, sizeof(extra), "kind=sleep total_ms=%.1f", total_ms);
        seektrace::log("wait.begin",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       extra);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::duration<double, std::milli>(total_ms);
    for (;;) {
        if (renderer_.hasPendingWindowEvents()) {
            if (trace_long) {
                char extra[128];
                snprintf(extra, sizeof(extra), "kind=sleep interrupted=1 elapsed_ms=%lld",
                         seektrace::nowMs() - trace_sleep_t0);
                seektrace::log("wait.end",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               extra);
            }
            return false;
        }
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (trace_long) {
                char extra[128];
                snprintf(extra, sizeof(extra), "kind=sleep interrupted=0 elapsed_ms=%lld",
                         seektrace::nowMs() - trace_sleep_t0);
                seektrace::log("wait.end",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               extra);
            }
            return true;
        }
        const auto remain_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline - now);
        long long slice = remain_ns.count();
        if (slice > 13000000LL) slice = 13000000LL;   // 13ms 一片
        std::this_thread::sleep_for(std::chrono::nanoseconds(slice));
    }
}

bool AsyncPipeline::paceSleep(double video_time, double audio_time) {
    long long vs = 0;
    if (!paceVsyncGrid(&vs)) {
        return false;
    }
    long long now = 0;
    long long due = paceComputeDue(video_time, audio_time, vs, &now);
    auto p = jishi::pipeline::VsyncPacer::paceFor(due, now, pace_anchor_wall_ns_, vs);
    if (!p.valid) return false;
    // 睡得太久＝锚点与媒体位置不同步了（seek/暂停/变速都可能造成）。这不是节拍问题，
    // 别让它把画面钉死在未来：重新锚点并本帧退回原逻辑（原逻辑自带 100ms 上界）。
    if (p.sleep_ns > 100000000LL) {
        MNP_LOGD_ERR("Sync", "目标醒来在 %.0fms 之后 ⇒ 判为时钟跳变，锚点作废重来（本帧退回原逻辑）",
                p.sleep_ns / 1e6);
        pace_anchor_wall_ns_ = 0;
        pace_anchor_locked_ = false;
        ++pace_n_jump_;
        return false;
    }
    // 【复检·输入延迟】分片睡（≤13ms/片，片间查事件）：最长 100ms 不查事件
    // 是输入延迟主来源。被打断 ⇒ 置位 + 返回 false，调用方据此跳过 fallback
    // 补睡、走统一收口把帧压回——锚点/目标格不动，下圈睡同一 due 的剩余。
    if (p.sleep_ns > 0 && !sleepMsSliced((double)p.sleep_ns / 1e6)) {
        render_sleep_interrupted_ = true;
        return false;
    }
    ++pace_n_take_;
    // 【无条件、每 300 帧一行】归因 4K 那一场 30.9% 时需要的正是这一行的三个数：
    // 接管率（take / 总尝试）低 ⇒ 病在"没接管"；接管率高而 miss 大 ⇒ 病在"落地"。
    // 不开 SYNCDBG 也有，因为它不加逐帧开销（逐帧 fprintf 会改被测路径）。
    if (g_sync_log_count % 300 == 0) paceStatLine();
    paceRecordMiss(p.target_ns, vs);
    if (renderDiag().syncdbg && g_sync_log_count % 10 == 0) {
        MNP_LOGD_ERR("Sync", "n=%lld sleep=%.2fms resid=%+.2fms shift_total=%lld",
                p.n, p.sleep_ns / 1e6, p.resid_ms, (long long)pace_n_map_);
    }
    return true;
}

bool AsyncPipeline::presentGpu(const RenderSegments& seg) {
    if (!renderer_.swapWindow()) return false;  // swap 走窗口系统（GL 路径）
    // 提交 QPC ↔ 下一个 vblank：只在 MNP_AVDISP=1 时记录
    if (mnp_present_sync_enabled()) {
        mnp_present_sync_submit(present_vt_, mediaClock());
    }
    // 与上面那行 [AVRES] 同帧配对：swap 返回之后的残余。
    if (g_avres_pending) {
        g_avres_pending = false;
        MNP_LOGD_STREAM_OUT("Sync", "post_swap=" << (g_avres_vt - mediaClock()));
    }
    {   static bool t5 = false;
        if (!t5) { t5 = true; mnpStartupProbeTick("first_swapped"); }
    }
    logPresentDiag(seg);
    // 【冷启动对齐】首帧呈现完成后才释放音频门控（时钟此刻归零起跑）
    releaseAudioGateAfterFirstPresent();
    maybeResumeAtSavedPosition();
    return true;
}

// SDL 路径呈现：整层合成走 renderTo（直通跳过）+ SDL_RenderPresent
bool AsyncPipeline::presentSdl() {
    // 渲染直通：SDL 路径同样跳过字幕/OSD 合成（renderTo 内部合成层）
    if (!lowlat_passthrough_) {
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
    }
    SDL_RenderPresent(renderer_.getSdlRenderer());
    releaseAudioGateAfterFirstPresent();
    return true;
}

// 渲染耗时回灌：既是 predictor 的 render_fps 输入，也是降分辨率自证闭环的样本源。
// 与调优决策同在渲染线程 ⇒ 不需要锁。
void AsyncPipeline::recordRenderCost(
        const std::chrono::steady_clock::time_point& render_start) {
    if (!decode_predictor_) {
        return;
    }
    auto render_end = std::chrono::steady_clock::now();
    double render_ms =
        std::chrono::duration<double, std::milli>(render_end - render_start).count();
    decode_predictor_->recordRenderTime(render_ms);
    // 窗口喂样 + 自证推进迁至 RenderTuner（每帧同点同线程）
    render_tuner_.noteRenderSample(*this, render_ms);
}

bool AsyncPipeline::handleEof() {
    if (!eof_reached_) return false;

    if (eofBlockedByPendingSeek()) {
        return false;
    }

    // 队列中可能还有未渲染的帧
    if (video_queue_->size() > 0) {
        return false;
    }

    // 广播 EOF（自然播放到结尾）
    // 【内核事件口径】EOF 位置钳到 duration：内部时钟可能已越过片长；
    // 宿主看到的 EOF 位置应与状态快照的 pos 同口径。
    double eof_pos = getCurrentTime();
    {
        const double dur = getDuration();
        if (eof_pos < 0) eof_pos = 0;
        if (dur > 0 && eof_pos > dur) eof_pos = dur;
    }
    dispatchPluginEvent(MNP_EVENT_EOF, eof_pos, nullptr);

    // 自然 EOF 路径此前从未被 42 项门禁覆盖（全部用
    // timeout/kill 终止进程），native X11 teardown 的堆腐蚀缺陷因此逃逸。
    // 此处留一行确定性标记，供 verify_eof_teardown.sh 断言"确实播到了结尾"
    // 而非"因其它原因提前退出"。
    MNP_LOGI_OUT("Pipeline", "playback finished: natural EOF at %.2fs", eof_pos);

    reportZeroPresentationOnEof();

    return true;  // 自然播放结束
}

// ===================================================================
// 【冷启动对齐】首帧呈现后释放音频门控
// ===================================================================
void AsyncPipeline::maybeReleaseHeadlessAudioGate() {
    if (!headless_) {
        return;
    }
    // 必须等宿主真正画完一帧：presented_seq_ 由 mnp_render_gl_render_frame
    // 在 draw 成功后回报；gate_arm_seq_ 是本次门控激活时的显示帧基线
    //（seek/变速会重新激活，旧帧的呈现回报不能算数）。
    if (presented_seq_.load(std::memory_order_acquire) <=
        gate_arm_seq_.load(std::memory_order_relaxed)) {
        return;
    }
    // 同上：没有门控音频帧时保持门控，等音频先到再在下一帧释放。
    if (pause_.audio_start_gate_ && audio_gate_.first_pts != AV_NOPTS_VALUE) {
        pause_.audio_start_gate_ = false;
        audio_gate_.present_pending = true;
        audio_gate_.pending_since_ms.store(mnpUiNowMs(), std::memory_order_relaxed);
    }
    releaseAudioGateAfterFirstPresent();
}

// 【首帧就绪·非音频部分】揭示窗口 / 启动 OSD / 墙钟回退原点。
// 与"放行音频"拆开：headless 下仍要在 storeDisplayFrame 时刻建立媒体钟
//（wait_first_frame 以 pos>0 为判据，推迟会死锁），但音频要等宿主呈现。
void AsyncPipeline::markStartupFrameReady() {
    // 【消除首帧前空白窗】本函数是"首帧已呈现"的汇聚点，在此揭示窗口 →
    // 用户看到的第一个画面就是视频本身。revealWindow 幂等。
    renderer_.revealWindow();
    // 【修复】启动类 OSD 首帧呈现后再显示（一次性）。
    //  expire 从此刻起算：首帧出来 → OSD 显示 2s → 消失，播放开头可见。
    // （此前在 load/start 前调用，冷启动 ~3s > 时限 → 播放开头永远看不到。）
    if (!startup_osd_shown_) {
        startup_osd_shown_ = true;
        if (!startup_notice_.empty()) {
            showOsd(startup_notice_, 4000, 1);
            MNP_LOGI_STREAM_OUT("IPC", "startup notice: " << startup_notice_);
            startup_notice_.clear();
        } else if (!startup_time_osd_.empty()) {
            showOsd(startup_time_osd_, 2000, 1);
            startup_time_osd_.clear();
        } else {
            showOsd("播放器已启动", 2000, 0);
        }
    }
    // 【修复】墙钟回退原点 = 首帧呈现完成时刻。若在基线锚定时（渲染前）设置，
    // 首帧渲染初始化（interop/纹理/OSD ~1.4s）会固化为恒定时钟偏移
    if (demux_wall_origin_ms_.load(std::memory_order_relaxed) == 0) {   // 原子化
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        demux_wall_origin_ms_.store(ts.tv_sec * 1000 + ts.tv_nsec / 1000000,
                                    std::memory_order_relaxed);
    }
}

// 距最后一次 seek 请求的毫秒数；请求待消费/executeSeek 在途时返回 0（等价"刚刚"）。
long long AsyncPipeline::seekIdleMs() const {
    if (seek_coord_.seek_req_pending_.load() ||
        seek_coord_.seek_in_flight_.load()) {
        return 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    const long long last = seek_coord_.last_req_ms_.load(std::memory_order_relaxed);
    return now > last ? now - last : 0;
}

// 连击静默窗判定（音频线程超时兜底/ 看门狗共用）。
// 400ms：覆盖压测/真实长按的 60~90ms 连击节奏并留余量；单发点按的音频
// 起步至多延迟一个窗长，换取锚点/基线/参考严格同拍。
bool AsyncPipeline::seekQuietWindowActive() const {
    return seekIdleMs() < 400;
}

bool AsyncPipeline::seekBurstActive() const {
    // 连击 = "最近一次 seek 请求之后不足 250ms"；结算在途（已松手）
    // 不再算拖动。旧实现把 settle_req_pending_ 当连击，导致松手后最长 2s
    // 仍在"只丢不画"并把音频门控一起拖住（本轮实测播放短按冻屏 2.27s）。
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    return seek_coord_.burstActive(now, 250, 120);
}

void AsyncPipeline::checkSeekInvariants(const char* where) const {
    static const bool on = [] {
#ifdef NDEBUG
        const char* v = mnp_env("MNP_SEEK_ASSERT");
        return v && v[0] && v[0] != '0';
#else
        return true;
#endif
    }();
    if (!on) return;
    // 【直播守卫】周期采样：Render 每秒一次 + executeSeek/落点入队各一次。
    checkLiveSeekPollution(where);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    const uint64_t gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const double exact = seek_coord_.seek_exact_target_.load(std::memory_order_relaxed);
    const bool decide = seek_coord_.seek_audio_decide_pending_.load(std::memory_order_relaxed);
    const bool inflight = seek_coord_.seek_in_flight_.load(std::memory_order_relaxed);
    const bool settle = seek_coord_.settle_req_pending_.load(std::memory_order_relaxed);
    const long long settle_ms = seek_coord_.settle_post_ms_.load(std::memory_order_relaxed);
    const long long arm_ms = audio_gate_.armed_since_ms.load(std::memory_order_relaxed);
    auto emit = [&](const char* name) {
        // 不变量破坏=功能失败；name/where 单列不合并；取证环随后 dumpRecent
        MNP_LOGE_ERR("Seek", "seek.invariant_violated name=%s where=%s "
                     "decide_pending=%d exact=%.3f in_flight=%d settle=%d "
                     "gen=%llu req_seq=%llu trim_until=%.3f paused=%d",
                     name, where ? where : "-", decide ? 1 : 0, exact,
                     inflight ? 1 : 0, settle ? 1 : 0, (unsigned long long)gen,
                     (unsigned long long)seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                     seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed),
                     pause_.paused_.load() ? 1 : 0);
        seektrace::dumpRecent(name, 10);
    };
    // I1：双方到齐后 exact target 必须已清零（直接判据）
    if (exact >= 0.0 && seek_coord_.settleReadyForTest(gen)) {
        emit("I1_exact_after_ready");
    }
    // I2：结算在途超过宽限 + 1s 仍未收口（闩锁）
    if (settle && settle_ms > 0 && now - settle_ms > 7000) {
        emit("I2_settle_stuck");
    }
    // I3：门控武装超过 5s 且无 seek 在途（门控卡死）
    if (pause_.audio_start_gate_.load(std::memory_order_relaxed) &&
        !inflight && !pause_.paused_.load() &&
        arm_ms > 0 && now - arm_ms > 5000) {
        emit("I3_gate_stuck");
    }
    // I4：精确目标超过裁剪截止 3s 仍在（无人消费的泄漏）
    const long long deadline =
        seek_coord_.seek_trim_deadline_ms_.load(std::memory_order_relaxed);
    if (exact >= 0.0 && deadline > 0 && now - deadline > 3000) {
        emit("I4_exact_expired");
    }
}

// 【直播守卫】– 改动的结算标记（seek_exact_target_ / decide_pending）在
// 直播路径上不应被置位：直播 seek 语义与点播不同（向前被裁剪/忽略、向后仅
// DVR 窗口），若命中说明结算状态机被直播路径污染。MNP_LIVE_GUARD=1 时打印
// 现场 + 最近 10 条 SEEK-TRACE；首次/状态变化/30s 摘要（suppressed=N）去重。
// 只观测，不改变任何调度行为。
void AsyncPipeline::checkLiveSeekPollution(const char* where) const {
    static const bool on = [] {
        const char* v = mnp_env("MNP_LIVE_GUARD");
        return v && v[0] && v[0] != '0';
    }();
    if (!on) return;
    if (!is_live_stream_) return;
    const double exact = seek_coord_.seek_exact_target_.load(std::memory_order_relaxed);
    const bool audio_decide =
        seek_coord_.seek_audio_decide_pending_.load(std::memory_order_relaxed);
    if (exact < 0.0 && !audio_decide) return;
    const long long now = mnpUiNowMs();
    static long long last_log_ms = 0;
    static long long last_key = 0;
    static long long suppressed = 0;
    const uint64_t gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const long long key = (long long)llround(exact * 1000.0) ^
                          (long long)(gen * 131ULL);
    if (key == last_key && now - last_log_ms < 30000) {
        ++suppressed;
        return;
    }
    MNP_LOGW_ERR("Pipeline",
                 "live.pollution where=%s exact=%.3f decide_pending=1 "
                 "settle_pending=%d in_flight=%d gen=%llu burst=%d suppressed=%lld",
                 where ? where : "-", exact,
                 seek_coord_.settle_req_pending_.load(std::memory_order_relaxed) ? 1 : 0,
                 seek_coord_.seek_in_flight_.load(std::memory_order_relaxed) ? 1 : 0,
                 (unsigned long long)gen,
                 seek_coord_.burstActive(now, 250, 120) ? 1 : 0,
                 suppressed);
    seektrace::dumpRecent("live_pollution", 10);
    last_key = key;
    last_log_ms = now;
    suppressed = 0;
}

void AsyncPipeline::releaseAudioGateAfterFirstPresent() {
    // 门控释放前置条件（联合起播/自锁/重锚/连击/陈旧门控）。
    if (audioGateReleaseBlocked()) {
        return;
    }
    // 迟到锚点补偿：stale-gate 恢复后音频首帧可能比视频落点晚 δ
    //（音频解码已读过头，实测 186~250ms）。立即起播会让音频内容领先画面
    //（实测 diff=-0.4s 并触发丢帧）；这里等视频时钟走到锚点再起播，用 δ 的
    // 静音补齐被丢掉的那段。只在播放态等待（暂停时视频时钟不走），上限 1s。
    // 武装段（audio_start_gate_ 挂着）媒体钟冻结——"等视频
    // 追上锚"物理不可能，等满 1s 纯浪费（实测松手空洞的剩余段）。武装段
    // 跳过 等待；放行后钟起步，pending 段（gate 已清） 原逻辑照走。
    const double anchor = audio_gate_.first_pts;
    const double landing = seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    if (audioGateLeadWaitPending(anchor, landing)) {
        return;
    }
    if (joint_release_pending_.exchange(false, std::memory_order_relaxed)) {
        if (seektrace::enabled()) {
            char extra[160];
            snprintf(extra, sizeof(extra),
                     "landing_gen=%llu elapsed_ms=%lld",
                     (unsigned long long)seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                     joint_release_elapsed_ms_);
            seektrace::log("joint.release",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
    }
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    if (audio_gate_.first_pts != AV_NOPTS_VALUE) {
        double anchor_pts = audio_gate_.first_pts;
        // 音频锚点比落点基线晚（读前/等待）时把相对基线后移，
        // 否则 mediaClock 与 video_time 原点不同，AVRES 恒定偏移且画面追不上钟。
        alignVideoBaselineToAudioAnchor(anchor_pts, "present");
        pinBaselineToGateReleaseFrame(anchor_pts);
        const double start_video_rel = getCurrentTime();
        // 直播起播：音频前缀全早于视频基线时裁掉并重布防。
        if (deferLiveAudioToVideoBaseline()) {
            return;
        }
        startAudioAtAnchor(anchor_pts, start_video_rel, landing);
    } else {
        // 门控里没有首音频帧（已被超时/陈旧路径清掉）：本拍没有可放行内容，
        // pending 收口，避免每帧空转重试。
        audio_gate_.present_pending = false;
        audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    }
}

// 门控看门狗（demux 线程）。死亡链实测形态：音频解码线程
// 卡在 PCM 背压 ⇒ audio_gate_.first_pts 永不置位 ⇒ 呈现路径的门控释放
// 永远不成立 ⇒ 设备不启动、没人 pop ⇒ 背压永远解不开。 修掉了根因，
// 本看门狗保证即使再出现别的阻塞，设备也一定会在 1500ms 内起来当消费者。
void AsyncPipeline::maybeForceAudioGateStart() {
    if (!audio_queue_ || audio_stream_index_ < 0) {
        return;
    }
    if (!pause_.audio_start_gate_.load(std::memory_order_acquire)) {
        audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
        return;
    }
    // 暂停 / seek 中 / 退出：不抢跑，也不计时（暂停时长不该消耗门控预算）
    // 请求在途或连击静默窗内同样让位：连击里 landing
    // 参考滞后几拍，抢跑降级会把音频锚到旧落点（与音频线程超时路径同一缺陷）。
    if (pause_.paused_.load(std::memory_order_acquire) ||
        is_seeking_.load(std::memory_order_acquire) ||
        seekQuietWindowActive() ||
        !running_.load(std::memory_order_acquire)) {
        return;
    }
    const long long now = mnpUiNowMs();
    long long arm = audio_gate_.arm_ms.load(std::memory_order_relaxed);
    if (arm == 0) {
        audio_gate_.arm_ms.store(now, std::memory_order_relaxed);
        return;
    }
    if (now - arm < sync_window::kGateWatchdogForceMs) {
        return;   // 看门狗强制起播预算（与 exact 在途预算同值，独立常量，见 sync_windows.h）
    }
    // 抢占释放权：渲染线程同一时刻也可能在放行门控，CAS 保证只有一方动设备。
    bool expected = true;
    if (!pause_.audio_start_gate_.compare_exchange_strong(expected, false)) {
        return;
    }
    audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
    // 【连续性守卫】设备已经在播放（时钟有效）时，看门狗的职责是"别让音频
    // 永远起不来"，而不是"把正在播的设备按旧锚点重启"。陈旧判定重武装门控
    // 后音频供数被拖空，此时按 landing 重启会把媒体钟回退到旧落点：画面已
    // 按媒体钟推进到前方，回退后被判超前 → 每帧等待 → 视频断档（实测 6s
    // 长按后 avdiff 2.2s、[Diag] stalled(video_stall) video_no_data）。
    // 这里只收口门控状态；解码线程随即恢复供数，欠载自然补齐。
    if (audio_output_.isOpen() && audio_output_.audioClockValid()) {
        audio_gate_.present_pending = false;
        audio_gate_.first_pts = AV_NOPTS_VALUE;
        MNP_LOGD_STREAM_OUT("Audio",
                            "gate watchdog skipped: device already playing at "
                            << getCurrentTime() << "s (landing " << audioGateLandingRef()
                            << "s)");
        return;
    }
    const double landing = audioGateLandingRef();
    const double anchor = selectWatchdogAnchor(landing);
    if (anchor == AV_NOPTS_VALUE) {
        // 既无落点也无 PCM（纯视频/未知位置）：恢复门控，下一圈再判
        pause_.audio_start_gate_.store(true, std::memory_order_release);
        audio_gate_.arm_ms.store(now, std::memory_order_relaxed);
        return;
    }
    if (!startWatchdogAudio(anchor, landing, now, arm)) {
        return;
    }
}

// 【回归口径】测试用只读观测（不改变任何播放语义）
double AsyncPipeline::audioClockSecondsForTest() const {
    return audio_output_.audioClockSeconds();
}

bool AsyncPipeline::audioClockValidForTest() const {
    return audio_output_.audioClockValid();
}

bool AsyncPipeline::audioClockUnderrunForTest() const {
    return audio_output_.audioClockUnderrun();
}

uint64_t AsyncPipeline::audioOverflowDropsForTest() const {
    return audio_packet_queue_ ? audio_packet_queue_->overflowDrops() : 0;
}

// 【乱序长按验收】MNP_OBS=1：500ms 一行的只读验收快照。
// avdiff = 上屏帧 pts − 播放时钟（负值=画面落后音频钟）。默认关，零开销、
// 不参与任何决策；仅供压测脚本采集"卡死/音画不同步/overflow/上屏恢复"证据。
void AsyncPipeline::acceptanceTick() {
    // 【常开自诊断】500ms 同步真实暂停态：暂停中本来就不该有新上屏/新音频样本，
    // 否则看门狗会把"暂停"误报成 video_stall/audio_stall（实测连击脚本暂停
    // 段每 15s 一封假日志）。此处无条件同步，早于 MNP_OBS 的早退。
    diag::set_paused(isPaused());
    static const bool obs = [] {
        const char* v = mnp_env("MNP_OBS");
        return v && v[0] == '1';
    }();
    if (!obs) {
        return;
    }
    const double pos = getCurrentTime();
    const double avdiff = lastPresentedPts() - pos;
    MNP_LOGD_STREAM_OUT("Diag", "now=" << mnpUiNowMs()
              << " pos=" << std::fixed << std::setprecision(3) << pos
              << " paused=" << (isPaused() ? 1 : 0)
              << " aclk=" << (audio_output_.audioClockValid()
                                  ? audio_output_.audioClockSeconds() : -1.0)
              << " valid=" << (audio_output_.audioClockValid() ? 1 : 0)
              << " underrun=" << (audio_output_.audioClockUnderrun() ? 1 : 0)
              << " ovf=" << audioOverflowDropsForTest()
              << " renders=" << renderedFrames()
              << " lastpts=" << lastPresentedPts()
              << " avdiff=" << avdiff
              << " pshow=" << pausedSeekFramesShown()
              << " intent=" << seekIntentTime()
              << " landing=" << lastSeekLandingSec());
}

// 【音画同步独立指标】MNP_AVSYNC_TRACE=1：每 100ms 一行 av.drift 采样（默认关、
// 零行为变化、不参与决策）。av.drift = 上屏帧 PTS − 音频当前播放位置（媒体钟，
// = clock_offset_ + 设备已播秒）。正值=视频超前，负值=音频超前；valid=0 表示
// 音频钟无效（暂停/门控/设备未起），该样本不计入判据。t_ms 与 MNP_SEEK_TRACE
// 共用 seektrace::nowMs() 原点，可直接与 seek 事件对齐。
void AsyncPipeline::avSyncTick() {
    static const bool on = [] {
        const char* v = mnp_env("MNP_AVSYNC_TRACE");
        return v && v[0] && v[0] != '0';
    }();
    if (!on) {
        return;
    }
    const long long now = seektrace::nowMs();
    if (avsync_last_ms_ != 0 && now - avsync_last_ms_ < 100) {
        return;
    }
    avsync_last_ms_ = now;
    const double vpts = lastPresentedPts();
    if (vpts < 0.0) {
        return;   // 还没有任何上屏帧，drift 无定义
    }
    const bool valid = audio_output_.audioClockValid();
    const double apos = getCurrentTime();
    const double drift_ms = valid ? (vpts - apos) * 1000.0 : 0.0;
    MNP_LOGD_ERR("Sync", "av.drift t_ms=%lld gen=%llu paused=%d valid=%d "
                 "vpts_ms=%.1f apos_ms=%.1f drift_ms=%.1f aclk_ms=%.1f underrun=%d",
                 now,
                 (unsigned long long)seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                 isPaused() ? 1 : 0, valid ? 1 : 0, vpts * 1000.0, apos * 1000.0,
                 drift_ms, audio_output_.audioClockSeconds() * 1000.0,
                 audio_output_.audioClockUnderrun() ? 1 : 0);
}

// 【联合起播】松手：投递结算意图，并登记"这一拍松手"的联合窗。
// 只登记时刻与请求序号快照；是否真的保持画面由渲染循环按"结算仍是最新事件"
// 判定——X11 自动重复会成对发 KeyRelease/KeyPress，伪 KeyUp 之后紧跟的
// KeyDown 会前移 seek_req_seq_，本次布防随即作废（长按期间画面照常跟手）。
void AsyncPipeline::seekSettle() {
    seek_coord_.postSettleRequest();
    retargetSettleToShown();
    if (disarmJointPresentOnSettle()) {
        return;
    }
    armJointPresentForSettle();
}

// 【联合起播】渲染循环每圈问一次：true=本圈不取帧（保留当前画面等结算）。
// 撤防的三种出口：结算已完成（置 release_pending，立刻呈现落点并先放行音频）、
// 超预算（最多冻结 kJointPresentBudgetMs）、或又出现了新的 seek 请求（照常跟手）。
bool AsyncPipeline::jointPresentHoldTick() {
    const long long arm = joint_present_arm_ms_.load(std::memory_order_relaxed);
    if (arm == 0) {
        return false;
    }
    if (disarmJointPresentIfPaused()) {
        return false;
    }
    const long long now = mnpUiNowMs();
    if (cancelJointPresentIfNewRequest()) {
        return false;
    }
    const bool settle_pending =
        seek_coord_.settle_req_pending_.load(std::memory_order_relaxed);
    const bool settle_done =
        seek_coord_.settle_done_count_.load(std::memory_order_relaxed) >
        joint_arm_done_count_.load(std::memory_order_relaxed);
    // 结算被消费端丢弃（单发点按 last seek 已精确）：不再有补跳，直接放行本圈。
    const bool settle_dropped = !settle_pending && !settle_done;
    const bool seek_running =
        is_seeking_ ||
        seek_coord_.seek_req_pending_.load(std::memory_order_relaxed) ||
        seek_coord_.seek_in_flight_.load(std::memory_order_relaxed);
    const long long elapsed = now - arm;
    if (timeoutJointPresent(elapsed, settle_done, kJointPresentBudgetMs)) {
        return false;
    }
    // 结算"真正落地"的判据不能只是 settle_done：demux 消费结算与 executeSeek
    // 开跑之间有窗口，此时 is_seeking_/in_flight 可能短暂为假，提前撤防会让
    // 音频先起、落点后到（实测 +151/−368ms）。只认"本世代落点已产出"：
    // · settle_ready：精确目标的视频落点+音频裁剪双双确认（结算口径）；
    //   · 暂存帧已是本世代落点：关键帧落点（不做精确裁剪）也覆盖。
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const bool landing_ready = jointLandingReady(settle_done, cur_gen);
    // ready 额外要求连击静默窗收口：否则 pre-present 放行会被门控的 burst
    // 判定挡回（reason=burst），音频退回 swap 之后才起（实测恒定 −130ms）。
    if (releaseJointPresentIfReady(settle_dropped, landing_ready, seek_running,
                                   elapsed, cur_gen, settle_done)) {
        return false;
    }
    logJointHold(now, elapsed, settle_pending, settle_done, seek_running);
    // 保持：照常弹帧但丢弃（见 renderFrameFromQueue 的 joint_drop_frames_ 分支）。
    joint_drop_frames_.store(true, std::memory_order_relaxed);
    return false;
}

// 【拖动静音】结束拖动静音：连击窗还在（仍按住/连按）就保持静音，交给
// scrubAudioTick 在窗口结束后收口；恢复只改 PCM 增益目标，由回调 30ms 淡入。
void AsyncPipeline::endScrubMute(const char* why) {
    if (!scrub_mute_on_.load(std::memory_order_relaxed)) {
        return;
    }
    if (seekBurstActive()) {
        return;
    }
    scrub_mute_on_.store(false, std::memory_order_relaxed);
    audio_output_.setScrubMute(false);
    if (seektrace::enabled()) {
        seektrace::log("audio.scrub_end",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.seek_req_seq_.load(std::memory_order_relaxed), why);
    }
}

void AsyncPipeline::scrubAudioTick() {
    // seek 收口后补执行被推迟的恢复（请求不再被 is_seeking_ 丢弃）
    if (resume_pending_.load(std::memory_order_relaxed) && !is_seeking_) {
        resume_pending_.store(false, std::memory_order_relaxed);
        resumePlayback();   // 内部 guard：非暂停态直接返回
    }
    // 【联合起播】松手后等 settle 落点期间保持静音：此时 is_seeking_ 可能
    // 短暂为假（两拍之间），若按"连击窗结束"提前淡入，会先响一段旧位置 PCM，
    // 随后 settle 精确 seek 又把它掐掉。
    if (joint_present_arm_ms_.load(std::memory_order_relaxed) != 0 &&
        !joint_release_pending_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!scrub_mute_on_.load(std::memory_order_relaxed)) {
        return;
    }
    if (is_seeking_ || seekBurstActive()) {
        return;
    }
    endScrubMute("quiet");
}

void AsyncPipeline::renderOsdOnce() {    // 【渲染 API】头less 模式：无窗口 OSD 合成，no-op
    if (headless_) {
        return;
    }
    const bool video_redrawn = redrawLastFrameForOsd();

    double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
    subtitle_renderer_.render(current_time);

    // 整段改走 IRenderer（env 门控 + GL 目标判断都在实现里，语义不变）
    if (renderer_.gpuPathActive()) {
        renderOsdOnGpuPath(video_redrawn);
    } else {
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
        SDL_RenderPresent(renderer_.getSdlRenderer());
        if (video_redrawn) {
            releaseAudioGateAfterFirstPresent();
        }
    }
}

// ===================================================================
// 初始化
// ===================================================================

void AsyncPipeline::setWindowSize(int w, int h) {
    window_width_ = w;
    window_height_ = h;
}

bool AsyncPipeline::initRenderer(AVCodecParameters* codecpar) {
    // 窗口几何：--width/--height 或配置覆盖（0=跟随视频尺寸）
    int w = (window_width_ > 0) ? window_width_ : codecpar->width;
    int h = (window_height_ > 0) ? window_height_ : codecpar->height;
    if (!renderer_.init(w, h, "MyNextPlayer")) {
        return false;
    }
    return true;
}

// 覆盖层布局坐标系 = drawable：窗口被拖动缩放/最大化后，若仍用建窗时
// 的尺寸排版，控制栏/OSD/列表面板会被非等比拉伸到新窗口上（文字变形、发糊）。
// 每帧开头与 load 后各同步一次；尺寸没变时零成本。
void AsyncPipeline::syncOverlayLayoutToDrawable() {
    if (headless_ || !renderer_ready_) return;
    int dw = 0, dh = 0;
    renderer_.getDrawableSize(&dw, &dh);
    if (dw <= 0 || dh <= 0) return;   // 最小化等：保留上一套布局
    if (dw == renderer_.getWidth() && dh == renderer_.getHeight()) return;
    renderer_.setLayoutSize(dw, dh);
    // OSD 字号/位图宽度按窗口高宽走（osdFontSize=H*5%），必须一起更新并重合成
    subtitle_renderer_.setVideoSize(dw, dh);
    needs_repaint_.store(true);
    MNP_LOGD_OUT("Renderer", "overlay layout -> drawable %dx%d", dw, dh);
}

// 解码器本体已在 load() 里与 GL 初始化并行完成（video_decoder_.init +
// time_base_），这里只做"需要 renderer_/字幕/预测器"的剩余接线。
bool AsyncPipeline::initVideoDecoderRest(AVFormatContext* fmt_ctx) {
    AVCodecParameters* codecpar = fmt_ctx->streams[video_stream_index_]->codecpar;
    int width = codecpar->width;
    int height = codecpar->height;

    MNP_LOGD_STREAM_OUT("Pipeline", "Resolution: " << width << "x" << height);

    // 字幕坐标系必须在这里交给字幕层：渲染侧（GL 的 priv->width、D3D11 的
    // video_w）除的是**解码帧尺寸**，而 libass 一直是按窗口尺寸排版的，两者不同源
    // ⇒ 字幕画在上半屏且小 3 倍（默认 GL 路径的用户可见缺陷，实测 NDC y 为正）。
    subtitle_renderer_.setSubtitleFrameSize(width, height);

    // 目标帧率与解码预测器：所有分辨率接线（性能分级驱动队列预取/降级）
    double target_fps = 30.0;
    AVRational frame_rate = codecpar->framerate;
    if (frame_rate.num > 0 && frame_rate.den > 0) {
        target_fps = static_cast<double>(frame_rate.num) / frame_rate.den;
    }
    decode_predictor_->setTargetFps(target_fps);
    video_decoder_.setDecodePredictor(decode_predictor_.get());

    // 【嵌入式前端·窗口自适应】记下视频源尺寸（headless 引擎无渲染器，
    // 前端按它设定窗口宽高比以消除信箱黑边）
    video_src_w_ = width;
    video_src_h_ = height;

    // 4K/2K 高级优化与 4K HEVC 硬解队列收紧。
    applyResolutionOptimizations(codecpar, width, height);

    return true;
}

// display-tempo 决策（默认关，MNP_DISPLAY_TEMPO 显式开启）。
// 目标：把"刷新率不是内容帧率整数倍"的影院模式补偿成整数倍。
//   auto：目标帧率 = 刷新率 / 最近整数 k，仅当与内容帧率差 ≤0.25% 才动手。
//         48.000Hz / 23.976fps → k=2、目标 24.000、tempo=1.001（精确 1001/1000）；
//         60Hz / 23.976 → k=3、目标 20 → 差 17% ⇒ 不动（60Hz 的 2/3 交替是物理事实）。
//   数值：强制倍率（限 0.98~1.02，供门禁/实验）。
// 返回值只是"请求值"；实际值由 AudioDecoder 按采样率取整后回读（appliedTempo）。
static double resolveDisplayTempo(AVFormatContext* fmt, int video_stream,
                                  double vsync_ns, double* refresh_out,
                                  double* fps_out, int* k_out) {
    *refresh_out = 0.0;
    *fps_out = 0.0;
    *k_out = 0;
    const char* env = mnp_env("MNP_DISPLAY_TEMPO");
    if (!env || !env[0] || (env[0] == '0' && !env[1])) return 1.0;
    if (vsync_ns <= 0.0) return 1.0;
    double refresh = 1e9 / vsync_ns;
    // DWM 的 rateRefresh 是合成周期估计，实测 48Hz 会在 48.000/48.007/48.015 间
    // 抖动。±0.05Hz 内取整：48.015→48.000（0.03% 的偏差足以在 30s 内攒出 ~9ms
    // 相位漂移）。只对 >30Hz 的桌面模式做——23.976/24Hz 电影模式不能取整。
    if (refresh > 30.0) {
        const double nominal = std::nearbyint(refresh);
        if (std::fabs(refresh - nominal) <= 0.05) refresh = nominal;
    }
    double fps = 0.0;
    if (video_stream >= 0 && video_stream < (int)fmt->nb_streams) {
        AVRational fr = fmt->streams[video_stream]->avg_frame_rate;
        if (fr.num <= 0 || fr.den <= 0) fr = fmt->streams[video_stream]->r_frame_rate;
        if (fr.num > 0 && fr.den > 0) fps = av_q2d(fr);
    }
    *refresh_out = refresh;
    *fps_out = fps;
    if (fps < 1.0 || fps > 240.0) return 1.0;
    if (strcmp(env, "auto") == 0) {
        const int k = (int)std::llround(refresh / fps);
        if (k < 1) return 1.0;
        *k_out = k;
        const double ratio = (refresh / k) / fps;
        if (std::fabs(ratio - 1.0) > 0.0025 || ratio < 0.985 || ratio > 1.015) return 1.0;
        return ratio;
    }
    const double forced = atof(env);
    if (!(forced > 0.0)) return 1.0;
    return std::min(1.02, std::max(0.98, forced));
}

bool AsyncPipeline::initAudioDecoder(AVFormatContext* fmt_ctx) {
    selectAudioStreamIndexFrom(fmt_ctx);

    if (teardownAudioForMissingTrack()) {
        return true;
    }

    // 在解码器 init 前定 tempo：swr 的输入率必须在建上下文时虚标。
    // 头less/无渲染器时 vsync=-1 ⇒ auto 不启用（不改变默认行为）。
    double tempo_refresh = 0.0, tempo_fps = 0.0;
    int tempo_k = 0;
    const double tempo_req = resolveDisplayTempo(fmt_ctx, video_stream_index_,
                                                 renderer_.gpuVsyncNs(),
                                                 &tempo_refresh, &tempo_fps, &tempo_k);
    audio_decoder_.setTempo(tempo_req);

    // 换源时设备不重开：输出率固定为首个会话的采样率，新文件
    // 由 swr 重采样到它（否则 44.1k 频道在 48k 设备上会变调）
    const bool dev_open = audio_output_.isOpen();
    audio_decoder_.setOutputRate(
        dev_open && audio_out_rate_ > 0 ? audio_out_rate_ : 0);

    if (!audio_decoder_.init(audio_stream_index_, fmt_ctx)) {
        // 首帧音频初始化失败：降级为无音轨并收掉索引，避免 startSessionThreads
        // 只按 audio_stream_index_>=0 创建无意义的音频线程；静音保视频继续。
        audio_stream_index_.store(-1, std::memory_order_release);
        teardownAudioDecoderForNoTrack();
        return true;
    }
    display_tempo_ = audio_decoder_.appliedTempo();
    if (mnp_env("MNP_DISPLAY_TEMPO")) {
        MNP_LOGD_ERR("Pipeline", "tempo.resolved refresh=%.3f fps=%.3f k=%d "
                     "req=%.6f applied=%.6f",
                     tempo_refresh, tempo_fps, tempo_k, tempo_req,
                     display_tempo_.load());
    }

    initAudioQueueAndOutput();
    // 记录设备输出率：换轨时 swr 统一重采样到它（设备不重开，
    // 否则 44.1k 轨在 48k 设备上会变调/出噪声）
    if (!dev_open) {
        audio_out_rate_ = audio_decoder_.getSampleRate();
    }

    return true;
}

bool AsyncPipeline::initSubtitleRenderer() {
    // init/尺寸/异步派发已提前到 renderer_init 之后（见 load）。
    // 这里只补一次 SDL 绑定（GPU 路径为 nullptr；幂等）。
    subtitle_renderer_.setSdlRenderer(renderer_.getSdlRenderer());
    return true;
}

// ===================================================================
// 工具
// ===================================================================

double AsyncPipeline::clamp(double value, double min_val, double max_val) {
    if (value < min_val) return min_val;
    if (value > max_val) return max_val;
    return value;
}

void AsyncPipeline::flush(bool keep_last_frame) {
    // 【seek 时序台账】flush 是本 bug 的"双 flush 交错"嫌疑点：入口/出口都要
    // 能判定它耗时多久、在哪一代发生。
    const long long trace_flush_t0 = seektrace::nowMs();
    seektrace::log("flush.begin", seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                   keep_last_frame ? "keep_last=1" : "keep_last=0");
    clearQueuesForFlush(keep_last_frame);
    video_decoder_.flush();
    // 【缺陷修复】audio_decoder_.flush（avcodec_flush_buffers）禁止跨线程调用
    // （audioDecodeLoop 正在 avcodec 收发）→ 请求化，音频解码线程循环顶部消费。
    // 极小概率 flush 请求前已 decode 出 1 帧旧数据：首帧重锚逻辑容忍（旧行为
    // 的并发 flush 才是崩溃源）。
    audio_flush_req_.store(true);
    resetFlushClockState();
    {
        char extra[96];
        snprintf(extra, sizeof(extra), "elapsed_ms=%lld",
                 seektrace::nowMs() - trace_flush_t0);
        seektrace::log("flush.end",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       extra);
    }
}

}} // namespace jishi::pipeline
