#include "async_pipeline.h"
#include "core/config/mnp_env.h"
#include "pipeline/live_start_align.h"
#include "util/log.h"
#include "pipeline/startup_probe.h"
#include "subtitle/osd_manager.h"

// 【启动分段计时】C 编译单元（gl_renderer.c）的打点入口，与 C++ 侧共享原点
//（须 extern "C"：gl_renderer.c 按 C 符号引用，缺了会 undefined reference）
extern "C" void mnp_startup_c_tick(const char* phase) { mnpStartupProbeTick(phase); }
extern "C" int mnp_startup_c_enabled(void) { return mnpStartupProbeEnabled() ? 1 : 0; }
#include "control/player_controller.h"
#include "control/mnp_control.h"   // 【任务C】C ABI 控制接口（宿主侧）
#include "core/plugin/plugin_manager.h"
#include "core/config/config.h"

// 控制命令文本上限（mnp_ctl_pump 缓冲区大小）
#define MNP_CTL_CMD_MAX 256
#include <iostream>
#include <iomanip>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <algorithm>
#include <limits>

// OpenGL 字幕支持
extern "C" {
    #include "../video/out/gpu_renderer.h"
    #include <ass/ass.h>
    #include <libavutil/mastering_display_metadata.h>
    #include <libavutil/hwcontext.h>     // 【#41】AVHWFramesContext：解码表面池自报
    #include <libavutil/imgutils.h>     // 【#41】av_image_get_buffer_size：表面字节数必须
                                        // 按色度子采样算，不能把分量位深直接相加
    #include <libavutil/pixdesc.h>      // av_get_pix_fmt_name：降级日志写格式名
}
// 【第9章 R 项 / P1】GL 覆盖层/探测函数的 extern 声明原来就写在这个文件里（上面那段），
// 管线因此能直接拿 GL 私件当 ctx 调用。声明已收进 include/render/gl_overlay.h，
// 而**调用**改走 IRenderer（见 gpuPathActive/drawOsd 等），本文件不再需要那些原型。
#include "render/gl_overlay.h"
#include "render/render_backend.h"   // 【R-P3】"哪个后端在合成"的唯一判
#include "video/out/present_sync.h"  // 【第10章 A/修改239】提交↔vblank 显示时刻误差
#include "pipeline/firstframe_shape.h"  // 【#83】首帧停摆的形状判据（抽成纯函数，可单元测试）据
#include "pipeline/present_count.h"     // 【H1】呈现记账的唯一口径（失败帧不许计数）
#include "pipeline/path_tag.h"          // 【#91】顶栏解码路径标签的映射（纯函数，可单元测试）
#include "pipeline/vsync_pacer.h"       // 【#104 第二步】确定性 vsync 节拍的整数式（纯函数）
#include "pipeline/render_loop_driver.h" // 【修改401·§18.13 阶段 3a】渲染主循环驱动
#include "pipeline/diag_ring.h"          // 【常开自诊断】环形链路记录/停摆落盘

#include "../core/decoder/cuda_gfx.h"

#ifndef _WIN32
#include <unistd.h>   // 【MEM 取证】sysconf(_SC_PAGESIZE)：/proc/self/statm 页数换算
#endif


#ifdef _WIN32
#include <mmsystem.h>   // 【#104 归因】timeBeginPeriod/timeEndPeriod（winmm 由 SDL 的接口库带进来）
#include <dbghelp.h>    // 【修改264】停摆看门狗写 minidump（线程栈）
                        // 必须放在平台守卫里：上一版把它塞进上面那个 `extern "C" {}` 块，
                        // Windows 侧编得过、Linux 直接 fatal error: No such file（同一文件
                        // 两侧都要编这条规矩，本仓库已经栽过第三次了）
// 【#104 归因实验】本会话是否真的请求过高精度定时器：只有请求过才许 timeEndPeriod，
// 否则会把别的进程设的粒度也一起撤掉——那才是真·影响系统。
static bool g_timer_res_armed = false;
#endif

// 【#143】厂商判据：解码卡与 GL 卡不同厂商时，WGL_NV_DX_interop2 可能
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

// 【修改338】单调毫秒（控制条超时/节流用）
static long long mnpUiNowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

// 【seek 追赶】距精确目标多近时恢复全解码（秒）。落点帧的 PTS 必 >= 目标，
// 本余量只需吸收时间戳取整/重排误差；0.25s 在 24~30fps 下约 6~8 帧。
static constexpr double kTrimSkipMarginSec = 0.25;

// 【S1 联合起播】松手后等待最终 settle 落点帧的上限（毫秒）。到点即恢复呈现，
// 绝不把"等音频"变成无限冻屏；实测 Linux 4K K→T 落点 P95≈0.68s，取 700ms
// 覆盖绝大多数样本，超出的走"先呈现、音频随后"的旧路径。
static constexpr int kJointPresentBudgetMs = 700;

// 【全屏光标自动隐藏】全屏下无键鼠操作多久后隐藏光标。取 3000ms 与控制栏
// hold（ControlBar::show 默认续 3s）同窗：光标与控制栏一起淡出，不会出现
// "控制栏还在、光标已消失"的割裂感。非全屏恒显示。
static constexpr long long kCursorIdleHideMs = 3000;


// ===================================================================
// 构造 / 析构
// ===================================================================

AsyncPipeline::AsyncPipeline(jishi::subtitle::OsdManager* osd_manager,
                             bool headless)
    : video_decoder_(),
      headless_(headless),
      controller_(std::make_unique<jishi::control::PlayerController>(this, osd_manager)) {

    video_queue_ = std::make_unique<VideoFrameQueue>(30);  // 最大 30 帧缓冲
    // 【#109/修改228 测量旋钮，默认不改行为】`MNP_VQ_CAP=N`：只改视频队列深度。
    // 用它否证了"多留几张解码表面"的 RSS 假设：4K 硬解下默认臂实际 6 张 vs cap3 臂 3 张，
    // 两臂 [POOL] 都是 pool_size=24（显存），RSS 差在 ±2MB 内，丢帧同为 0~1。
    // 保留给后续内存实验；不设时容量仍走原本的动态策略（30 → P2.3）。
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

    // 【修改401·§18.13 阶段 3a】渲染主循环驱动只存本对象引用，此处即建
    // （start() 前必须可用；handlePausedState 的按需 tick 也经它转发）。
    // 【修改412/413】六个接口引用：o / observer / view / services / bar / overlay
    loop_driver_ = std::make_unique<RenderLoopDriver>(*this, *this, *this, *this,
                                                      *this, *this);

    // 【修改340】控制条文字：用 OSD 同源字体（libass）渲染，和顶栏观感一致；
    // headless（Qt render API 宿主）不初始化字幕/字体栈，回退点阵字体。
    control_host_.bar().setTextRenderer(
        [this](const std::string& text, int px, std::vector<unsigned char>* rgba,
               int* w, int* h) {
            if (headless_) return false;
            return subtitle_renderer_.renderTextImage(text, px, rgba, w, h);
        });

    // 【P2.5b】MNP_DEINT=0 关闭去隔行（默认 blend：interlaced_frame 自动启用）
    {
        const char* de = mnp_env("MNP_DEINT");
        if (de && strcmp(de, "0") == 0) {
            deint_mode_ = 0;
        }
    }

    // 【M2】TCP 预探测最小间隔只在启动期读一次：断流期间 reconnectLiveStream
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

    // 【A2·2026-11-06】门控放行时按"音频锚点−当前视频钟"做超前补偿；默认开，
    // MNP_A2_LEAD_FIX=0 回退旧判据（anchor−请求目标，0.5s 窗口）
    {
        const char* a2 = mnp_env("MNP_A2_LEAD_FIX");
        a2_lead_fix_ = !(a2 && strcmp(a2, "0") == 0);
    }

    // 【S1 联合起播·测试开关】MNP_JOINT_PRESENT=0 关闭松手联合保持（A/B 对照用）
    {
        const char* jp = mnp_env("MNP_JOINT_PRESENT");
        joint_present_enabled_ = !(jp && strcmp(jp, "0") == 0);
    }

    // 【G·2026-11-07】门控参考落点/基线对齐修复：默认开，MNP_G_FIX=0 回退旧口径
    {
        const char* g = mnp_env("MNP_G_FIX");
        gate_ref_fix_ = !(g && strcmp(g, "0") == 0);
        if (!gate_ref_fix_) {
            std::cout << "[Pipeline] gate landing-ref/baseline fix DISABLED (MNP_G_FIX=0)"
                      << "\n";
        }
    }

    // 【F6·2026-11-06】冷启动基线钉帧开关：默认开，MNP_F6_PIN_RELEASE=0 回退
    {
        const char* f6 = mnp_env("MNP_F6_PIN_RELEASE");
        f6_pin_release_ = !(f6 && strcmp(f6, "0") == 0);
        if (!f6_pin_release_) {
            std::cout << "[Pipeline] pin release baseline DISABLED (MNP_F6_PIN_RELEASE=0)"
                      << "\n";
        }
    }

    // 【2026-11-05 seek 取证】MNP_SEEK_PROF=1 打开分段计时（默认关，零行为变化）
    {
        const char* sp = mnp_env("MNP_SEEK_PROF");
        seek_prof_enabled_ = (sp && strcmp(sp, "1") == 0);
        if (seek_prof_enabled_) {
            std::cout << "[Seek] enabled (MNP_SEEK_PROF=1)" << "\n";
        }
        // 【2026-11-06 控制面】A/B 取证旋钮：MNP_SEEK_WAITABLE=0 回到 sleep_for(10ms)
        const char* sw = mnp_env("MNP_SEEK_WAITABLE");
        seek_waitable_ = !(sw && strcmp(sw, "0") == 0);
    }

    // 【MEM 取证·MNP_MEM_DIAG=1】周期打印 RSS 与三块组成（默认关，只读）
    {
        const char* md = mnp_env("MNP_MEM_DIAG");
        mem_diag_ = (md && md[0] && md[0] != '0');
        if (mem_diag_) {
            std::cout << "[MEM] diag enabled (MNP_MEM_DIAG=1)" << "\n";
        }
    }

    // 【P4】MNP_LOWLAT=1 低延迟模式：3 帧小队列 + 禁自动扩容 + 短预取 lead
    {
        const char* ll = mnp_env("MNP_LOWLAT");
        if (ll && strcmp(ll, "1") == 0) {
            lowlat_ = true;
            video_queue_->setCapacity(3);
            // 【P4.1】渲染直通默认随低延迟模式开启；MNP_LOWLAT_OSD=1 保留合成层
            const char* lo = mnp_env("MNP_LOWLAT_OSD");
            lowlat_passthrough_ = !(lo && strcmp(lo, "1") == 0);
            printf("[Pipeline] LOWLAT mode: queue=3, demux lead=0.3s, skip_loop_filter=NONREF%s\n",
                   lowlat_passthrough_ ? ", render passthrough" : ", OSD kept");
        }
    }

    // 【P4.4】遥测（MNP_TELEMETRY=1 启用；MNP_TELEMETRY_PATH 覆盖路径）
    {
        const char* tm = mnp_env("MNP_TELEMETRY");
        if (tm && strcmp(tm, "1") == 0) {
            const char* p = mnp_env("MNP_TELEMETRY_PATH");
            std::string path;
            if (p && *p) {
                path = p;
            } else {
                const char* home = getenv("HOME");
                if (home) {
                    path = std::string(home) + "/.jishi_player_telemetry.jsonl";
                }
            }
            if (telemetry_.enable(path)) {
                std::cout << "[IPC] telemetry -> " << path << "\n";
            }
        }
    }

    decode_predictor_ = std::make_unique<jishi::core::DecodePredictor>();
    // 【P1.6】FrameDropManager/ThreadScheduler 切除：FrameDropManager 决策函数
    // 全仓零调用（丢帧实际走渲染循环的 PTS 对齐逻辑），ThreadScheduler 仅构造
    // 从未使用——均为死重，连同 platform/shader 等孤岛一并移除。

    // 【修改321】OSD 渲染器必须在管线构造时就接到 controller，不能依赖
    // loadSubtitle("/dev/null")：没有字幕的 MKV 以前靠这个占位调用顺手接线，
    // 删掉占位后 OSD 整层静默消失（两个平台），而 libass 级 test_osd_font
    // 仍然全绿——这是 OSD 门禁没有覆盖到的断链。
    controller_->setOsdRenderer(&subtitle_renderer_);
    MNP_LOGD_OUT("Config", "OSD renderer wired to controller (no subtitle required)");

    MNP_LOGD_OUT("Pipeline", "Initialized with demux thread + render loop separation");
}

AsyncPipeline::~AsyncPipeline() {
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
    // 【S1 联合起播】会话结束仍暂存着落点帧（异常收尾）：归还池/释放。
    if (joint_held_frame_) {
        if (video_queue_) {
            video_queue_->releaseFrame(joint_held_frame_);
        } else {
            av_frame_free(&joint_held_frame_);
        }
        joint_held_frame_ = nullptr;
    }
}

// ===================================================================
// 加载
// ===================================================================

bool AsyncPipeline::load(const std::string& path) {
    // 【复审修复】新会话清除停止闩（上一次 stop 的意图不该带进新片）
    {
        std::lock_guard<std::mutex> lk(stop_mutex_);
        stop_requested_ = false;
    }
    // 【P4.2】ABR 状态复位（load 可重入：P3.5 播放列表切曲）
    hls_variants_.clear();
    hls_open_url_.clear();
    hls_cur_ = -1;
    hls_active_ = false;
    abr_enabled_ = true;
    // 【架构债抽取①】ABR 窗口与看门狗状态复位委托 net_（load 可重入）
    net_.resetAbrWindow();
    net_.resetWatchdog();
    // 【修改45】DASH 状态复位
    hls_is_dash_ = false;
    dash_reps_.clear();
    dash_mpd_body_.clear();
    dash_mpd_path_.clear();
    // 【缺陷修复】seek/flush 请求与完成标志复位（防止上次播放遗留请求
    // 影响本次播放；demuxLoop 未运行时遗留的 pending 无害但应干净）
    seek_coord_.resetForLoad();   // 【修改394a】原 246-248 三行状态复位收进 SeekCoordinator
    // 【修改399】暂停态 seek 的"已上屏"计数与新片的 demux 基准一并复位
    paused_seek_shown_.store(0, std::memory_order_relaxed);
    paused_shown_at_exec_ = 0;
    // 【D5】暂停态两段显示状态不带进新片
    pause_k_deliver_.store(false, std::memory_order_relaxed);
    pause_k_stage_.store(false, std::memory_order_relaxed);
    pause_k_shown_.store(false, std::memory_order_relaxed);
    pause_k_gen_.store(0, std::memory_order_relaxed);
    pause_k_pts_.store(-1.0, std::memory_order_relaxed);
    pause_k_req_ms_.store(0, std::memory_order_relaxed);
    control_host_.resetSeekNotify();   // 【修改389/393c】上一片的控制栏通知不带进新片
    decode_path_logged_ = false;   // 【解码路径可观测】换片子要重新给一行结论
    hw_pool_cap_applied_ = -1;     // 【修改350】新片重新按池容量约束队列
    decode_path_sig_ = -1;         // 【修改324】路径签名一并复位（否则新片子不重报）
    // 【T6-③】上一片的 interop 失败不该锁住本片（只置位、无复位 = 进程余生走 CPU 回读）。
    // 打在复位之前：门禁要证的是"复位发生在 load 时序里、且知道上一片的状态"。
    MNP_LOGD_STREAM_OUT("Config", "interop health reset (was_broken=" <<
                    (renderer_.cudaInteropBroken() ? "1" : "0") << ")");
    renderer_.resetInteropHealth();
    interop_downgrade_logged_ = false;      // 每个源允许报一次真实降级原因
    seek_coord_.seek_done_flag_.store(0);   // 【修改394a】随迁
    audio_flush_req_.store(false);

    // 【修改343】同一管线换源：窗口/渲染器/控制条保留，只重置会话级状态。
    // 换台不应重建窗口（用户看到的是"画面消失又重启"），列表也不应关闭。
    if (renderer_ready_) {
        if (video_queue_) video_queue_->reopen();
        if (audio_packet_queue_) audio_packet_queue_->reopen();
        // 【切台·会话级调优复位】4K 收紧过的队列容量/高级优化标志不能带进
        // 新频道：从 4K HEVC(8 帧/5 帧) 切到 1080p 后仍按 4K 的上限调优，
        // 队列偏浅会让 demux 预取不足（音频包同样被节流）；反向从 1080p
        // 切到 4K 则要重新由 initVideoDecoderRest 按新分辨率收紧。
        // 这里回到会话默认值，随后的 init 会按新片重新决定。
        advanced_optimization_enabled_ = false;
        is_4k_resolution_ = false;
        sw_prefill_cap_ = 0;
        queue_capacity_max_ = lowlat_ ? 3 : 30;
        queue_capacity_target_ = 0;
        if (video_queue_) video_queue_->setCapacity(lowlat_ ? 3 : 30);
        stop_done_ = false;
        user_quit_.store(false, std::memory_order_relaxed);
        ffwd_stalled_.store(false, std::memory_order_relaxed);
        zero_presentation_.store(false, std::memory_order_relaxed);
        start_alloc_failed_ = false;
        render_fault_reason_.clear();
        screenshot_pending_.store(false);
        eof_reached_.store(false);
        subtitle_renderer_.clearSubtitles();
        subtitle_renderer_.clearOsdEvents();
        subtitle_manager_.clear();
        control_host_.bar().clearPreview();
        MNP_LOGD_STREAM_OUT("Config", "reload in same window (source switch)");
    }

    // 【P4.2】HLS master playlist 预解析：lavf 对多码率 master 的档位选择不可控
    // （内部固定策略且无带宽上报），故先自行抓取清单、解析 variant、按初始带宽
    // 选档，仅把选中档的媒体清单交给 demuxer；运行期 ABR 借重连 reopen 链切档。
    // 单 variant m3u8 / 非 .m3u8 的 http 源直通 lavf（行为不变）
    std::string open_url = path;
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
        std::string lower = path;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (lower.find(".m3u8") != std::string::npos) {
            std::string body;
            if (fetchHlsUrl(path, body, 5000)) {
                std::vector<jishi::pipeline::HlsVariant> vs;
                if (jishi::pipeline::HlsAbr::parseMaster(body, path, vs) &&
                    vs.size() > 1) {
                    hls_variants_ = std::move(vs);
                    hls_cur_ = jishi::pipeline::HlsAbr::selectInitial(hls_variants_);
                    open_url = hls_variants_[hls_cur_].uri;
                    hls_active_ = true;
                    hls_open_url_ = open_url;
                    abr_.reset((int)hls_variants_.size(), hls_cur_);
                    {
                        const char* ab = mnp_env("MNP_ABR");
                        if (ab && strcmp(ab, "0") == 0) {
                            abr_enabled_ = false;
                        }
                    }
                    std::cout << "[ABR] abr.master source=hls variants="
                              << hls_variants_.size() << " selected=" << hls_cur_
                              << " width=" << hls_variants_[hls_cur_].width
                              << " height=" << hls_variants_[hls_cur_].height
                              << " kbps="
                              << (long)(hls_variants_[hls_cur_].bandwidth / 1000)
                              << " abr_enabled=" << (abr_enabled_ ? 1 : 0)
                              << " env=MNP_ABR\n";
                    for (size_t i = 0; i < hls_variants_.size(); i++) {
                        std::cout << "[ABR] abr.variant source=hls index=" << i
                                  << " width=" << hls_variants_[i].width
                                  << " height=" << hls_variants_[i].height
                                  << " kbps="
                                  << (long)(hls_variants_[i].bandwidth / 1000)
                                  << " uri=" << hls_variants_[i].uri << "\n";
                    }
                }
            } else {
                std::cout << "[ABR] abr.master_fail source=hls reason=fetch"
                             " -> lavf direct\n";
            }
        }
        // 【修改45】DASH manifest：解析视频 Representation → 改写为仅含目标档的
        // 临时 mpd 交 dashdec（分段展开/时间轴/直播 reload 全交 lavf，我方只管
        // 选档）；切档 = 缓存 body 改写 + 借 reopen 链重开临时文件。
        // 单 Representation / 解析失败 / 抓取失败 → 直通 lavf（行为退化安全）
        else if (lower.find(".mpd") != std::string::npos) {
            std::string body;
            if (fetchHlsUrl(path, body, 5000)) {
                int n = jishi::pipeline::DashAbr::parseMpd(body, path, dash_reps_);
                if (n > 1) {
                    std::vector<jishi::pipeline::HlsVariant> vs;
                    for (const auto& r : dash_reps_) {
                        vs.push_back(r.v);
                    }
                    hls_variants_ = std::move(vs);
                    hls_cur_ = jishi::pipeline::HlsAbr::selectInitial(hls_variants_);
                    std::string rewritten;
                    if (jishi::pipeline::DashAbr::rewriteMpd(
                            body, dash_reps_, hls_cur_, path, rewritten)) {
                        // 临时 mpd 落盘（home 持久盘；切档时同路径重写）
                        const char* home = getenv("HOME");
#ifdef _WIN32
                        if (!home) home = getenv("USERPROFILE");
#endif
                        if (home) {
                            dash_mpd_path_ =
                                std::string(home) + "/.jishi_player_dash.mpd";
                            FILE* f = fopen(dash_mpd_path_.c_str(), "wb");
                            if (f) {
                                fwrite(rewritten.data(), 1, rewritten.size(), f);
                                fclose(f);
                            }
                        }
                    }
                    if (!dash_mpd_path_.empty()) {
                        dash_mpd_body_ = std::move(body);
                        open_url = dash_mpd_path_;
                        hls_active_ = true;
                        hls_is_dash_ = true;
                        hls_open_url_ = open_url;
                        abr_.reset(n, hls_cur_);
                        {
                            const char* ab = mnp_env("MNP_ABR");
                            if (ab && strcmp(ab, "0") == 0) {
                                abr_enabled_ = false;
                            }
                        }
                        std::cout << "[ABR] abr.master source=dash reps=" << n
                                  << " selected=" << hls_cur_
                                  << " width=" << hls_variants_[hls_cur_].width
                                  << " height=" << hls_variants_[hls_cur_].height
                                  << " kbps="
                                  << (long)(hls_variants_[hls_cur_].bandwidth / 1000)
                                  << " abr_enabled=" << (abr_enabled_ ? 1 : 0)
                                  << " env=MNP_ABR\n";
                        for (size_t i = 0; i < hls_variants_.size(); i++) {
                            std::cout << "[ABR] abr.rep source=dash index=" << i
                                      << " width=" << hls_variants_[i].width
                                      << " height=" << hls_variants_[i].height
                                      << " kbps="
                                      << (long)(hls_variants_[i].bandwidth / 1000)
                                      << " uri=" << hls_variants_[i].uri << "\n";
                        }
                    } else {
                        dash_reps_.clear();
                        std::cout << "[ABR] abr.master_fail source=dash reason=mpd_write"
                                     " -> lavf direct\n";
                    }
                } else {
                    dash_reps_.clear();
                    std::cout << "[ABR] abr.fallback source=dash reps=" << n
                              << " -> lavf direct\n";
                }
            } else {
                std::cout << "[ABR] abr.master_fail source=dash reason=fetch"
                             " -> lavf direct\n";
            }
        }
    }

    if (!demuxer_.open(open_url)) {
        return false;
    }
    mnpStartupProbeTick("demux_open");

    video_stream_index_ = demuxer_.getVideoStreamIndex();
    // 【复审重构】整个 load 期间持有会话快照（句柄续命），同步 init 都用它
    jishi::core::Demuxer::SessionView demux_sess = demuxer_.lockSession();
    AVFormatContext* fmt_ctx = demux_sess.fmt;

    if (video_stream_index_ < 0) {
        return false;
    }

    AVCodecParameters* codecpar = fmt_ctx->streams[video_stream_index_]->codecpar;

    // 【#48-A】解码器初始化与 GL/着色器初始化**互不依赖**（前者只碰 video_decoder_ 与
    // 只读的 fmt_ctx，后者只碰窗口与 GL 上下文），但历史上是串行的。本机原生 Windows
    // 实测（修改138/141）：GL 段 ~437ms（含 187ms 冷编译，且该驱动没有
    // GL_KHR_parallel_shader_compile，并行编译帮不上），解码+字幕段 ~79ms。
    // 把"视频解码器 init + time_base_"挪到 worker 线程上与 GL 重叠 ⇒ 这 ~79ms 变成免费。
    // 边界（刻意不越）：initVideoDecoder 的尾段要用 renderer_ 的尺寸初始化字幕渲染器，
    // 所以只提前这两件事；GL 上下文的属主线程模型完全不动
    //（上下文不能被抢是本项目踩过的静默黑屏坑）。
    bool dec_init_ok = false;
    // 【R-P2b】渲染 API 决定解码纹理的绑定标志：D3D11 后端直接采样解码器自己的
    // 纹理（同 API 零拷贝），纹理必须能做 SRV；GL 后端不需要（跨 API 走共享纹理）。
    // 【R-P3】判据走 render_backend.h 的唯一那份表；**不能**用 renderer_.usingD3D11()
    // ——解码 init 与 renderer init 并发（#48-A），那个状态此刻还没定。
    video_decoder_.setHwTexSrvBind(jishi::render::renderBackendIsD3D11());
    std::thread dec_thr([this, fmt_ctx, &dec_init_ok]() {
        dec_init_ok = video_decoder_.init(video_stream_index_, fmt_ctx);
    });

    // 【渲染 API】头less 模式：无窗口/GL 上下文——跳过 renderer 初始化
    //（视频帧走 HW SYNC-CPU 或 SW 路径到 CPU，显示帧快照交外部上下文）
    const bool had_renderer = renderer_ready_;
    if (!headless_) {
        if (!renderer_ready_) {
            if (!initRenderer(codecpar)) {
                dec_thr.join();
                return false;
            }
            renderer_ready_ = true;
        }
        // 【修改345】换源**不再改渲染坐标系**：窗口没有随新片重开，覆盖层
        // （控制栏/OSD/列表面板）仍是按旧窗口尺寸栅格化的，再把坐标系换成
        // 新视频尺寸会被非等比拉伸到窗口上——分辨率/宽高比一变，所有文字
        // 都变形（720×576 频道最明显）。视频尺寸由每帧的 frame 宽高决定，
        // 与渲染坐标系无关；窗口真被用户拉伸时由 Resize 事件更新。
        // 【修改346】建窗后（含换源前用户已拉伸过）把坐标系对齐到 drawable，
        // 保证首帧排版就是 1:1。
        syncOverlayLayoutToDrawable();
    }
    mnpStartupProbeTick("renderer_init");

    // 【修改263】当前后端没有 render_scale（D3D11/Vulkan 空槽）：说清楚
    // 自适应降分辨率关闭；若用户显式设了 MNP_DOWNSCALE，也一并说明被忽略。
    if (!renderer_.renderScaleSupported()) {
        MNP_LOGD_STREAM_OUT("Renderer", "render.scale_unsupported"
                        " action=adaptive_downscale_off"
                        << (mnp_env("MNP_DOWNSCALE") ? " note=MNP_DOWNSCALE_ignored" : ""));
    }

    // 【G⑧】字幕/OSD 预初始化提前：renderer 已就绪、decoder 还在收尾。
    // GPU 路径没有 SDL_Renderer（libass 首渲染 + OSD 静态层预渲染只用 CPU），
    // 放到 worker 上与 decoder_init/首帧准备重叠；实测这段串行 32~47ms。
    // SDL 软件路径的 SDL_Renderer 非线程安全 ⇒ 保持原来的懒加载串行。
    // 字幕坐标系在此先按 codecpar 尺寸设好（initVideoDecoderRest 随后再设同值）。
    if (!headless_) {
        // 【修改345】二次 load 不再 init：渲染坐标系没变，init() 会把
        // initialized_ 置回 false 而 libass 实例还在（pre_init_future_ 已就绪，
        // ensureInitialized() 直接返回旧值），状态自相矛盾；只更新字幕帧尺寸。
        if (!had_renderer) {
            subtitle_renderer_.init(renderer_.getWidth(), renderer_.getHeight());
        }
        subtitle_renderer_.setSdlRenderer(renderer_.getSdlRenderer());
        subtitle_renderer_.setSubtitleFrameSize(codecpar->width, codecpar->height);
        if (renderer_.getSdlRenderer() == nullptr) {
            subtitle_renderer_.preInitAsync();
            MNP_LOGD_OUT("Subtitle", "pre-init dispatched async (gpu path)");
        }
    }

    dec_thr.join();
    if (!dec_init_ok) {
        // 原 initVideoDecoder 内部就有这句清理；挪到线程后失败路径必须由调用方收尾。
        // 【修改343】二次 load 时窗口必须保留（重建管线由 main 走回退路径）
        if (!had_renderer) {
            renderer_.cleanup();
            renderer_ready_ = false;
        }
        return false;
    }
    time_base_ = video_decoder_.get_time_base();

    // 【同适配器零拷贝】Linux 自动硬解优先级是 CUDA→VAAPI；混合显卡机器
    // 默认 GL 落在 Intel（Mesa），CUDA 却在 NVIDIA ⇒ cross_adapter，interop
    // probe 直接失败（实测 ret=219），传输降为 pinned/CPU。渲染器此时已就绪，
    // 按 GL 厂商复核一次：GL 在 Intel/AMD 就把 AUTO 硬解切到 VAAPI（同卡，
    // VAAPI/EGLImage 仍走 mode 2 零拷贝）；GL 在 NVIDIA 才保留 CUDA。
    // 显式 --hwdec 不改，尊重用户选择（只由上面的 cross_adapter 告警说明代价）。
#ifndef _WIN32
    if (!headless_ && renderer_ready_ &&
        video_decoder_.getPreferredHwBackend() == jishi::core::HwBackend::AUTO &&
        video_decoder_.isHardwareDecoding()) {
        const std::string glv = gpuVendorOf(renderer_.gpuRendererName());
        std::string hwv = gpuVendorOf(video_decoder_.hwAdapterName());
        // CUDA 上下文的首帧前 hwAdapterName 可能尚未就绪：后端本身就是
        // NVIDIA 的稳定判据，别因空串跳过同适配器修正。
        if (hwv.empty() &&
            video_decoder_.getActiveHwBackend() == jishi::core::HwBackend::CUDA) {
            hwv = "nvidia";
        }
        if (!glv.empty() && !hwv.empty() && glv != hwv) {
            const auto orig = video_decoder_.getActiveHwBackend();
            const auto want = (glv == "nvidia")
                                  ? jishi::core::HwBackend::CUDA
                                  : jishi::core::HwBackend::VAAPI;
            if (want != orig) {
                MNP_LOGI_STREAM_OUT("Decoder",
                    "hwdec.same_adapter from=" << jishi::core::hwBackendName(orig)
                    << " to=" << jishi::core::hwBackendName(want)
                    << " gl_vendor=" << glv);
                video_decoder_.setPreferredHwBackend(want);
                bool ok = video_decoder_.init(video_stream_index_, fmt_ctx);
                if (!ok || !video_decoder_.isHardwareDecoding()) {
                    video_decoder_.setPreferredHwBackend(orig);
                    ok = video_decoder_.init(video_stream_index_, fmt_ctx);
                    MNP_LOGW_STREAM_ERR("Decoder",
                        "hwdec.same_adapter state=failed backend="
                        << jishi::core::hwBackendName(want)
                        << " -> restore=" << jishi::core::hwBackendName(orig));
                }
                video_decoder_.setPreferredHwBackend(jishi::core::HwBackend::AUTO);
                time_base_ = video_decoder_.get_time_base();
            }
        }
    }
#endif

    if (!initVideoDecoderRest(fmt_ctx)) {
        return false;
    }
    mnpStartupProbeTick("decoder_init");

    // ── 【MEM-5档】软解 4K 10bit 队列收紧 ──────────────────────────────────
    // 实测（HD 630 / 3840×1632 HEVC Main10 软解 30s，MNP_MEM_DIAG 分解）：
    //   RSS 810MB ≈ 队列峰值 20 帧(≈280MB，稳态只 4~5) + FFmpeg 帧线程
    //   AVBufferPool 常驻(≈350MB) + 当前帧/其它(≈180MB)。
    //   关键机制：AVBufferPool **只涨不缩**，队列入队过的峰值帧数会永久驻留；
    //   所以"减队列容量"= 降低池高水位，不是只省掉这几帧的瞬时内存。
    // 因此对**软解 + 高度≥1440 + 10bit** 把容量钉在 MNP_SW_PREFILL（默认 5 帧，
    // 30fps ≈167ms）。代价实测：1s 卡顿后丢帧 **8**（30 帧容量反而丢 21——深队列
    // 里全是过期帧），即收紧不会让抗抖动变差。MNP_SW_PREFILL=0 关闭本策略。
    // 硬解路径、非 4K10 分辨率、LOWLAT(容量更小) 一律不动：只在"比现值更小"时收紧。
    {
        const AVCodecParameters* cp = codecpar;
        const AVPixFmtDescriptor* fd =
            (cp->format > 0) ? av_pix_fmt_desc_get((AVPixelFormat)cp->format) : nullptr;
        const bool ten_bit = fd && fd->nb_components > 0 && fd->comp[0].depth >= 10;
        if (!video_decoder_.isHardwareDecoding() && cp->height >= 1440 && ten_bit && video_queue_) {
            int cap = 5;
            const char* pv = mnp_env("MNP_SW_PREFILL");
            if (pv && pv[0]) cap = atoi(pv);   // 0 = 关闭本策略
            const size_t cur_cap = video_queue_->capacity();
            if (cap > 0 && (size_t)cap < cur_cap) {
                sw_prefill_cap_ = cap;
                queue_capacity_target_ = (size_t)cap;
                queue_capacity_max_ = (size_t)cap;   // P2.3 调优不得再放大（同 4K 硬解口径）
                video_queue_->setCapacity((size_t)cap);
                std::cout << "[MEM] 软解 4K10 队列收紧: " << cur_cap << " → " << cap
                          << " 帧（MNP_SW_PREFILL，0=关闭）" << "\n";
            }
        }
    }

    // ── 【方案1】HW 帧传输模式协商：收口到 HwDecoderFactory（解码侧唯一归属）──
    // CUDA interop → pinned 异步 → 同步 CPU；D3D11VA interop/直采；VAAPI EGLImage。
    // 协商体（含三分支诊断日志与 MNP_FORCE_INTEROP/MNP_NO_INTEROP 处理）在
    // src/core/decoder/hw_decoder_factory.cpp，逐字搬移、只改位置不改逻辑。
    // 探测入口以惰性回调传入：probeCudaInterop 必须在工厂内 cuda_gfx_set_context
    // 之后调用，且各探测有成本（CUDA 会话不得跑 VAAPI 探测等）——与原顺序一致。
    {
        const jishi::core::RenderInteropCaps caps = [&] {
            jishi::core::RenderInteropCaps c;
            c.gpu_path = !headless_ && renderer_.gpuPathActive();
            c.using_d3d11 = renderer_.usingD3D11();
            c.renderer_name = renderer_.gpuRendererName();
            c.probe_cuda = [this] { return renderer_.probeCudaInterop(); };
#ifdef _WIN32
            c.d3d11_interop = [this] { return renderer_.d3d11InteropAvailable(); };
#else
            // d3d11InteropAvailable() 仅 Windows 编译（renderer.h 平台守卫）；
            // Linux 的 D3D11VA 协商分支原本也不进（tmode 恒 0），语义一致。
            c.d3d11_interop = nullptr;
#endif
#ifdef _WIN32
            // probeVaapiEglInterop() 仅 Linux 编译（renderer.h 平台守卫）：
            // Windows 的 VAAPI 协商分支本就不进（无 VAAPI 后端），语义一致。
            c.vaapi_egl = nullptr;
#else
            c.vaapi_egl = [this] { return renderer_.probeVaapiEglInterop(); };
#endif
            return c;
        }();
        const jishi::core::HwTransferDecision d =
            jishi::core::HwDecoderFactory::negotiateTransferMode(
                video_decoder_.getActiveHwBackend(), video_decoder_.isHardwareDecoding(),
                video_decoder_.hwAdapterName(), video_decoder_.getHwSwFormat(),
                video_decoder_.getHwDeviceCtx(), caps, headless_);
        if (d.interop_available) {
            video_decoder_.setInteropAvailable(true);
        }
        if (d.passthrough_target > 0) {
            video_decoder_.setPassthroughTarget(d.passthrough_target);
        }
        video_decoder_.setTransferMode(d.mode);
        const char* mode_names[] = {"SYNC-CPU", "PINNED-ASYNC", "GL-INTEROP(zero-copy)",
                                    "HW-DIRECT(same-API)"};
        const int tmode = d.mode;
        if (d.is_d3d11_backend) {
            // 【解码路径可观测】D3D11 的 mode 0 有两种完全不同的含义，措辞必须分开：
            //   ① 真回退（interop 不可用 / MNP_NO_INTEROP=1 关掉）⇒ 定档 SYNC-CPU；
            //   ② 只是 load 阶段读不到 sw_format（hw_frames_ctx 首帧才挂载），
            //      postProcessHwFrame 还会把它升到 2 ⇒ 这里报 pending，不再冒充终态。
            // 之前 ② 也打 "(SYNC-CPU)"，于是同一份日志里第 46 行说 SYNC-CPU、第 52 行
            // 说 zero-copy，读哪一行都像矛盾——外部 AI 正是据此把硬解判成了软解。
            const char* dname = (tmode == 2) ? "D3D11-GL-INTEROP(zero-copy)"
                                : (tmode == 3) ? "D3D11-HW-DIRECT(same-API)"
                                               : mode_names[tmode];
            if (tmode == 0 && d.pending) dname = "待首帧协商(pending)";
            MNP_LOGD_STREAM_OUT("Pipeline", "D3D11 transfer mode: " << tmode
                            << " (" << dname << ")");
        } else if (d.is_vaapi_backend) {
            // VAAPI 的 mode 0 同样可能是"待首帧定档"，别写成 SYNC-CPU 冒充终态
            const char* vname = (tmode == 2) ? "VAAPI-GL-INTEROP(zero-copy)"
                                             : mode_names[tmode];
            if (tmode == 0 && d.pending) vname = "待首帧协商(pending)";
            MNP_LOGD_STREAM_OUT("Pipeline", "VAAPI transfer mode: " << tmode
                            << " (" << vname << ")");
        } else if (video_decoder_.isHardwareDecoding()) {
            // 【解码路径可观测】软解不再打这一行：没有 HW 帧就没有"传输模式"，
            // 而无条件打 "CUDA transfer mode: 0" 会让一次纯 CPU 解码的会话
            // 看起来像在用什么 CUDA——正是这类误导让人把日志读反。
            // CUDA 的 mode 0 也可能是"同卡已登记 interop、待首帧确认"，别冒充 SYNC-CPU。
            const char* cname = (tmode == 2) ? "GL-INTEROP(zero-copy)" : mode_names[tmode];
            if (tmode == 0 && d.pending) cname = "待首帧协商(pending)";
            MNP_LOGD_STREAM_OUT("Pipeline", "CUDA transfer mode: " << tmode
                            << " (" << cname << ")");
        }
    }

    initAudioDecoder(fmt_ctx);
    if (!headless_) {
        initSubtitleRenderer();
    }
    detectLiveStream(path, fmt_ctx);
    // 【直播边界】从 2x VOD 切到直播时，上一场的 speed_ 不能带进来：
    // 直接复位有效速度（不写配置，保留用户对 VOD 的倍速偏好）。
    if (is_live_stream_) {
        const double cur = speed_.load(std::memory_order_relaxed);
        if (std::fabs(cur - 1.0) > 0.001) {
            speed_.store(1.0, std::memory_order_relaxed);
            audio_output_.setSpeed(1.0f);
            MNP_LOGI_OUT("Pipeline",
                         "speed.forced value=1.00 reason=live_stream from=%.2f",
                         cur);
        }
    }

    // 【P4】网络韧性：记录源 URL + 网络源判定（重连条件）
    source_url_ = path;
    is_network_source_ =
        path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0 ||
        path.rfind("rtsp://", 0) == 0 || path.rfind("rtmp://", 0) == 0 ||
        path.rfind("rtp://", 0) == 0 || path.rfind("udp://", 0) == 0 ||
        path.rfind("mms://", 0) == 0;

    // 【修改339】拖动预览：换片源即换预览解码源；旧图/旧请求作废
    control_host_.preview().setSource(path);
    control_host_.sessionReset();   // 【修改393c】清预览 + 节流窗口重开

    // 【P4.4】记录媒体路径（遥测导出）+ 广播 LOAD 事件
    plugin_media_path_ = path;
    if (plugins_) {
        plugins_->notifyMediaLoaded(path);
    }

    return true;
}

// ===================================================================
// 播放控制
// ===================================================================

void AsyncPipeline::start() {
    mnpStartupProbeTick("start_enter");
    // 【内核 API v1】宿主经 mnp_ctl_get_state/mnp_player_get_state 读状态时
    // 直读本管线（新鲜值），而不是等 500ms 状态快照。stop() 清除。
    mnp_ctl_set_state_provider(mnp_ctl_default(),
                               &AsyncPipeline::stateProviderThunk, this);
#ifdef _WIN32
    // 【#104 归因实验，现默认开】节拍器算出的目标格是准的（resid≈0），但实际醒来晚了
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
#endif
    // 【冷启动优化】首帧锚点"等音频"的时间预算（ms），0=不等（立即 video-led）
    {
        const char* aw = mnp_env("MNP_ANCHOR_WAIT_MS");
        if (aw && aw[0]) {
            int v = atoi(aw);
            if (v >= 0 && v <= 5000) anchor_wait_budget_ms_ = v;
        }
    }
    // 【修改343】同一管线二次 start：清上一会话的结局标志与已关闭队列
    // （stop_done_ 的清零与 running_ 的置位挪到下面与 stop() 同一把锁里）
    user_quit_.store(false, std::memory_order_relaxed);
    ffwd_stalled_.store(false, std::memory_order_relaxed);
    zero_presentation_.store(false, std::memory_order_relaxed);
    start_alloc_failed_ = false;
    render_fault_reason_.clear();
    screenshot_pending_.store(false);
    // 【修改343】墙钟回退原点随新会话重锚：无音频片源走 wallMediaClock()，
    // 沿用上一场的原点会把 diff 直接拉成"负十几秒"⇒ 连续丢帧、几秒钟播完整部片子。
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 【修改389d】原子化
    // 【切台与 seek 语义对齐】新会话是一个新的媒体原点：上一片的 seek 落点偏移、
    // 落点帧标记、缓冲终点都不能继承。旧实现只清 first_audio/first_video PTS，
    // clock_offset_ 仍是上一片的 seek 目标（进度/节流/门控比较全用绝对量），
    // 而 seek_landing_known_/seek_landing_pts_ 残留会让新片首帧走"落点直显"、
    // 首个音频帧被当成陈旧门控——这正是"切到 4K 频道后音画不同步，暂停几分钟
    // 再恢复（live smart-seek 会做同一组复位）反而正常"的来源。
    clock_offset_.store(0.0, std::memory_order_relaxed);
    clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // 暂停冻结秒/旧锚点作废
    demux_buffered_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
    seek_landing_pts_.store(-1.0, std::memory_order_relaxed);
    last_seek_landing_sec_.store(-1.0, std::memory_order_relaxed);
    seek_landing_pending_frame_ = false;
    seek_landing_out_ = true;
    // 世代化状态随新会话复位：旧落点代次/兜底首帧标记不能带进新片。
    seek_landing_gen_ = 0;
    seek_first_frame_gen_.store(0, std::memory_order_relaxed);
    landing_gen_.store(0, std::memory_order_relaxed);
    audio_decoder_.setTrimUntil(-1.0);
    // 【直播软解降载】软解帧线程不允许运行期切 skip_frame，因此在会话线程启动前
    // 按会话决定：直播 + 软解 → AVDISCARD_NONREF（跳过非参考帧解码，参考链完整、
    // 只少显示非参考帧，降低 4K10/50 软解负载）；直播+硬解与所有点播保持全解码。
    // 每片/每次换台按新会话重判；MNP_LIVE_SKIPNONREF=0 关闭。
    {
        static const bool skip_nonref_on = [] {
            const char* v = mnp_env("MNP_LIVE_SKIPNONREF");
            return !(v && v[0] == '0');
        }();
        const bool want = skip_nonref_on && is_live_stream_ &&
                          !video_decoder_.isHardwareDecoding();
        video_decoder_.setSkipNonRef(want);
        if (want) {
            MNP_LOGI_OUT("Pipeline", "live.skip_nonref state=on reason=sw_live");
        }
    }
    // 【修改345】换台也是一次"新会话"：允许首帧再次弹启动 OSD。
    // 旧标志只在进程内第一次置真，换台前 load() 刚清掉 OSD 事件，于是
    // 顶部播放图标/时间要等用户按空格才回来（用户实测"切频道后 OSD 丢失"）。
    startup_osd_shown_ = false;
    if (video_queue_) video_queue_->reopen();
    if (audio_packet_queue_) audio_packet_queue_->reopen();
    // 【修改353】换台/重载也要清已解码 PCM：只 reopen 压缩包队列时，上一频道
    // 残留的 0.5~1s 音频会先播出来，并把起播锚点带偏（实测 δ 143~395ms）。
    if (audio_queue_) audio_queue_->clear();
    // 【切台 vs 暂停语义】pause 只 cork、保留设备内未播样本（恢复要连续）；
    // 换台是新内容，设备里上一频道的 ~40ms PCM 必须在起播前丢弃，否则新
    // 频道的音频时钟从 0 起算、耳朵先听到旧频道的尾巴 ⇒ 恒定音画偏差。
    // 这里无条件 flush（设备未开时是 no-op；只影响新会话起播，不动暂停路径）。
    audio_output_.flushDevice();
    {
        // 【复审修复】与 stop() 同锁：若宿主已在 start 之前请求停止，
        // 这里不能把 running_ 再翻回 true（否则 stop 的 join 永不返回）。
        // try_lock：stop 正在收尾时直接放弃启动，避免等它整段 join。
        std::unique_lock<std::mutex> lk(stop_mutex_, std::try_to_lock);
        if (!lk.owns_lock() || stop_requested_) {
            running_ = false;
            return;
        }
        stop_done_ = false;
        running_ = true;
    }
    pause_.paused_ = false;
    // 【诊断会话边界】从这里到 stop() 才是"有播放会话"；load 间隙的
    // 2~5s 网络打开不计停摆（否则每次慢切台都误落一张 video_stall）。
    jishi::pipeline::diag::set_session_active(true);
    first_audio_pts_ = AV_NOPTS_VALUE;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 【A14】新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 【A16】配对偏移随会话失效
    sync_pair_ms_.store(0, std::memory_order_relaxed);
    video_baseline_has_audio_ = false;
    video_wait_audio_frames_ = 0;
    audio_output_.invalidateAudioClock();  // 【音频时钟】新会话计数从零起算
    last_sync_audio_clock_ = -1.0;         // 【解冻结·时钟停滞】上一片读数不跨会话
    anchor_wait_started_ = false;   // 【冷启动优化】重置等音频预算计时（load 可重入）

    // 【音画同步】音频随首帧启动门控：初始启动时音频时钟与输出统一推迟到
    // 第一个视频帧渲染时启动，消除"音频先跑 ~2s"的启动期音画偏斜
    // （曾表现为 diff 峰值 -0.5~-7.7s，auto_verify 门禁误判）。
    pause_.audio_start_gate_ = (audio_stream_index_ >= 0 && audio_queue_ != nullptr);
    gated_first_audio_pts_ = AV_NOPTS_VALUE;
    gate_first_audio_ms_ = 0;
    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    audio_gate_arm_ms_.store(0, std::memory_order_relaxed);   // 【F2】重新武装计时
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    headless_gate_timeout_.store(false, std::memory_order_relaxed);
    // 【切台关键帧门】新会话首个视频包可能落在半 GOP：先等关键帧再喂解码器。
    video_wait_key_ = video_stream_index_ >= 0;
    video_skip_pkts_ = 0;
    video_wait_key_start_ms_ = 0;

    // 【P4】低延迟模式：跳非参考帧环路滤波（解码提速，画质略降）
    if (lowlat_) {
        video_decoder_.setSkipLoopFilterNonRef(true);
    }

    controller_->setState(jishi::control::PlaybackState::PLAYING);
    synchronizer_.resetAudioClock();

    // 【P3.4】MNP_STATS=0 关闭顶栏性能统计
    {
        const char* st = mnp_env("MNP_STATS");
        stats_enabled_ = !(st && strcmp(st, "0") == 0);
        if (!stats_enabled_) {
            subtitle_renderer_.setStatsText("");
        }
    }

    // 【P3.3 频谱 OSD】MNP_SPECTRUM=1 或 config spectrum=1 开启（回调旁路 + 渲染循环绘制）
    {
        const char* sp = mnp_env("MNP_SPECTRUM");
        auto& cfgsp = jishi::config::ConfigManager::getInstance();
        spectrum_enabled_ = (sp && strcmp(sp, "1") == 0) ||
                            (cfgsp.isLoaded() && cfgsp.getInt("spectrum", 0) != 0);
        if (spectrum_enabled_) {
            audio_output_.attachSpectrum(&spectrum_);
            std::cout << "[Audio] spectrum OSD enabled" << "\n";
        }
    }

    // 【P3.6】恢复上次会话的用户设置（音量/视图模式/倍速）
    {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded()) {
            int vol = cfg.getInt("volume", -1);
            if (vol >= 0 && vol <= 100) {
                setVolume(vol);
            }
            // 【P4 门禁用】MNP_VIEW_MODE 覆盖配置文件那一份：像素门禁必须能钉住某一档画面
            // 模式，而 view_mode 原本只有"按键 + 持久化配置"两个来源——门禁不该去写用户的
            // 配置文件（那是共享状态）。与 MNP_DUMP_PTS / MNP_D3D11_DIAG_CLEAR 同一类：
            // 为验收而存在的诊断开关，不是特性位。
            const char* vm_env = mnp_env("MNP_VIEW_MODE");
            int vm = vm_env ? atoi(vm_env) : cfg.getInt("view_mode", 0);
            if (vm >= 0 && vm <= 2) {
                renderer_.setViewMode(vm);
            }
            double sp = cfg.getDouble("speed", 1.0);
            if (sp > 0.05 && sp < 4.05 && std::fabs(sp - 1.0) > 0.01) {
                // 【直播边界】直播没有"未来数据"可追赶：2x 只会把已解码
                // 音频/视频耗尽后失步。配置里的倍速是给 VOD 的偏好，不能
                // 套到直播上；本会话强制 1x，配置值保留，下一条 VOD 再恢复。
                if (is_live_stream_) {
                    MNP_LOGD_STREAM_OUT("Pipeline",
                        "speed.restore skipped reason=live_stream saved=" << sp);
                } else {
                    setSpeed(sp);
                }
            }
            // 字幕字号缩放统一在 SubtitleRenderer::applyStyleOverrides 处理
            // （subtitle.font_scale 为规范键，subtitle_scale 仅作兼容别名），
            // 管线不再调用渲染器级 setFontScale，避免两套键相乘。
        }
    }

    // 门控激活时音频输出不启动（等首帧视频）；无音频流或门控已释放才立即启动
    if (audio_queue_ && !pause_.audio_start_gate_) {
        audio_output_.start();
    }

    double duration = getDuration();
    // 【修复 2026-10-17】启动 OSD 延迟到首帧呈现后显示（见
    // releaseAudioGateAfterFirstPresent）：expire 从 showOsd 调用时刻起算，
    // 而冷启动到首帧 ~3s > OSD 时限 → 在这里调用等于永远看不到。
    startup_time_osd_ = "\u25b6 " + formatTime(0) + " | " + formatTime(duration);

    // 【P4.4】启动提示（上次异常退出恢复等）——内容保留，延后显示
    if (!startup_notice_.empty()) {
        std::cout << "[IPC] startup notice: " << startup_notice_ << "\n";
        startup_notice_.clear();   // 【修改343】换台不再重复提示上一场的通知
    }

    // ---- 【任务C 续】跨进程控制通道（默认关闭；MNP_IPC_PORT=端口 或
    // MNP_IPC_SOCK=路径 启用）。TCP 仅绑定 127.0.0.1。
    {
        const char* p = mnp_env("MNP_IPC_PORT");
        const char* s = mnp_env("MNP_IPC_SOCK");
        if ((p || s) && !ipc_started_) {
            uint16_t port = p ? (uint16_t)atoi(p) : 0;
            if (ipc_.start(port, s ? std::string(s) : std::string())) {
                ipc_started_ = true;   // 【修改343】二次 start 不重复绑定端口
            } else {
                std::cout << "[IPC] start failed (port=" << port
                          << " sock=" << (s ? s : "-") << ")" << "\n";
            }
        }
    }

    // ---- 【任务D】启动可抛弃 IO worker（阻塞读独立线程；MNP_IOWORKER=0 回退直读）----
    {
        const char* iw = mnp_env("MNP_IOWORKER");
        io_worker_wanted_ = !(iw && strcmp(iw, "0") == 0);
        io_worker_active_ = io_worker_wanted_;
        if (io_worker_active_) {
            io_worker_->start(&demuxer_);
            MNP_LOGD_OUT("IoWorker", "started (disposable read thread)");
        }
    }

    // ---- 启动 demux 线程（读取所有包，分发到视频解码和音频包队列） ----
    demux_thread_ = std::thread(&AsyncPipeline::demuxLoop, this);
    
    // 启动音频解码线程（从 audio_packet_queue_ 取包解码）
    if (audio_stream_index_ >= 0 && audio_packet_queue_) {
        audio_decode_thread_ = std::thread(&AsyncPipeline::audioDecodeLoop, this);
    }

    // 【修改264】停摆看门狗：与渲染主循环并行，只在心跳停住时记录现场。
    stall_watchdog_stop_ = true;
    if (stall_watchdog_thread_.joinable()) stall_watchdog_thread_.join();
    stall_watchdog_stop_ = false;
    stall_watchdog_thread_ = std::thread(&AsyncPipeline::stallWatchdogLoop, this);

    // ---- 主线程渲染循环 ----
    AVPacket* pkt = av_packet_alloc();
    // 【修改271】测试钩子：模拟 AVPacket 分配失败（OOM 路径），验证不会 terminate/挂死。
    static const bool fake_alloc_fail = [] {
        const char* s = mnp_env("MNP_FAKE_PKT_ALLOC_FAIL");
        return s && s[0] && s[0] != '0';
    }();
    if (fake_alloc_fail && pkt) {
        av_packet_free(&pkt);
        pkt = nullptr;
    }
    if (!pkt) {
        // 此前只置 running_=false 就 return：demux/audio 线程没 join、队列没 close，
        // 析构时 std::thread 仍 joinable ⇒ std::terminate；或生产者阻塞在 push 上。
        // 现在按正常收尾顺序关闭队列、唤醒并回收线程，再由 main 以非零码退出。
        start_alloc_failed_ = true;
        MNP_LOGE_ERR("ERROR", "AVPacket 分配失败（内存不足）⇒ 关闭队列/回收线程后退出");
        fflush(stderr);
        running_ = false;
        if (video_queue_) {
            video_queue_->close();
            video_queue_->clear();
        }
        if (audio_packet_queue_) {
            audio_packet_queue_->close();
        }
        if (demux_thread_.joinable()) {
            demux_thread_.join();
        }
        if (audio_decode_thread_.joinable()) {
            audio_decode_thread_.join();
        }
        stop();
        controller_->stop();
        return;
    }

    eof_reached_ = false;
    user_quit_.store(false, std::memory_order_relaxed);
    signal_quit_.store(false);   // 【信号收尾】本次会话的退出原因复位
    // 【#63】首帧停滞自证：每次会话重新开始计时与计数（播放列表切换不能继承上一场的话）
    first_frame_rendered_ = false;
    ffwd_stalled_.store(false, std::memory_order_relaxed);   // 【#64】每次会话重新判：上一次停摆不替这一次作决定
    zero_presentation_.store(false, std::memory_order_relaxed);  // 【#84】上一场"0 帧播完"不污染这一场的判定
    render_fault_reason_.clear();   // 【修改269】上一场的设备故障不继承到这一场
    // 【修改402·3b-B'】音频端点丢失/恢复调度按会话复位已随字段迁入
    // RenderLoopDriver::run() 头部。
    start_alloc_failed_ = false;    // 【修改271】OOM 退出标志按会话复位
    // 【S2 兜底】延迟显示窗口的时限基准 / 【#63】首帧停滞自证的两个采样点计数 /
    // 【#83】"就绪未消费"两次采样判据 / 【反证钩子 MNP_FF_DIAG_HANG】：
    // 【修改401·§18.13 阶段 3a】以上局部量已随迁移入 RenderLoopDriver 的成员
    // （每次 run() 重置，与原初始化点等价），此处不再声明。

    // 【F2】渲染线程接管 GL 上下文：宿主把 start() 放到新线程时，main 已在
    // spawn 之前 releaseCurrent()；这里在进入渲染循环前 makeCurrent 一次。
    // 单线程旧路径（X11/SDL/no-split 宿主）上下文本来就在本线程，等价 no-op。
    renderer_.takeGlCurrent();

    // 【seek 时序台账】登记渲染线程 ID：release（KeyUp）是否跑在本线程、
    // 是否被本线程的同步等待拖延，直接由 same_render 判定。
    seektrace::setRenderTid(seektrace::threadId());
    seektrace::log("loop.start", seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   0, "");

    // 【修改401·§18.13 阶段 3a】渲染主循环（A01–A17 十七支 + 圈尾 1ms）已整体
    // 搬至 RenderLoopDriver::run()：本函数只保留循环前后的会话准备与收尾，
    // 不再持有任何循环分支（“两个循环主人”消失）。语义冻结（逐支原顺序/原条件），
    // 三处硬约束（A01 fault 先于 GPU、A08 早于 A09/A10、A11/A12 seq 门控）随搬。
    // 【修改405·3c-3】退出原因收敛为返回值：循环只报告"为什么结束"，
    // 既有公开标志在这里按值落地（getter 语义与读取时机一字不变）。
    const LoopOutcome outcome = loop_driver_->run();
    seektrace::log("loop.exit", seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   0, "");
    switch (outcome) {
        case LoopOutcome::UserQuit:
            user_quit_.store(true, std::memory_order_relaxed);   // 【P3.5】ESC/关窗 ⇒ 不推进下一曲
            break;
        case LoopOutcome::FirstFrameStalled:
            ffwd_stalled_.store(true, std::memory_order_relaxed);   // 【#64】首帧看门狗判停摆
            break;
        case LoopOutcome::RenderFault:      // 原因字符串已在 A01 处写入
        case LoopOutcome::NaturalEof:       // eof_reached_ 已在 A14 处写入
        case LoopOutcome::ExternalStop:     // stop/stopPlayback/信号路径，无需额外标志
            break;
    }

    // 【T4-②③/#41】自报两行：驻留延迟与 AVFrame 外壳池。
    // 存在的理由：蓝图里"端到端 <50ms"与"消除每帧 alloc"这两句话从来没有可测口径，
    // 门禁只能断言配置（队列容量 3 之类）。这里给出的数**就是判据读的东西**，
    // 所以口径写死在字符串里，改口径必须同时改 bench/verify_t4_metrics.sh。
    if (video_queue_) {
        auto ag = video_queue_->ageStats();
        if (ag.n > 0) {
            MNP_LOGD_OUT("Diag", "mode=%s 驻留(解码交帧→渲染取走) n=%zu p50=%.2f avg=%.2f max=%.2f ms",
                        lowlat_ ? "LOWLAT" : "NORMAL", ag.n, ag.p50_ms, ag.avg_ms, ag.max_ms);
        } else {
            MNP_LOGD_OUT("Diag", "mode=%s 驻留样本 n=0（没有帧被 pop，延迟口径不存在）",
                        lowlat_ ? "LOWLAT" : "NORMAL");
        }
        const size_t pops = ag.n;
        const double alloc_per_pop = pops
            ? static_cast<double>(video_queue_->poolAllocCalls()) / static_cast<double>(pops)
            : -1.0;
        MNP_LOGD_OUT("MEM", "AVFrame 外壳 alloc=%zu reuse=%zu 池=%zu/%zu pop=%zu alloc/pop=%.4f",
                    video_queue_->poolAllocCalls(), video_queue_->poolReuseHits(),
                    video_queue_->poolSize(), video_queue_->capacity(), pops, alloc_per_pop);
    }

    // 【信号收尾】渲染循环已经回到主线程：把"信号触发的停止"翻译成用户主动退出，
    // 否则播放列表会把它当成自然播完而推进下一曲（Ctrl+C 之后又开一部片子）。
    // 放在这里而不是信号处理器里：user_quit_ 只允许本线程写（原子化后仍只有本线程写）。
    if (signal_quit_.exchange(false)) {
        user_quit_.store(true, std::memory_order_relaxed);
        std::cout << "[Pipeline] 收到终止信号，走正常收尾（插件逆序卸载 / 遥测 flush / 线程 join）"
                  << "\n";
    }

    // 【P4.4】广播 QUIT（本次播放会话结束：退出/切曲/自然播完均触发）
    dispatchPluginEvent(MNP_EVENT_QUIT, getCurrentTime(), nullptr);

    av_packet_free(&pkt);
    // 停止解码线程
    running_ = false;
    // close 先于 clear：push 现在是背压式阻塞，必须先置关闭位唤醒可能
    // 阻塞在 push 的 demux 线程，否则下面的 join 会挂死
    video_queue_->close();
    video_queue_->clear();
    if (audio_packet_queue_) {
        audio_packet_queue_->close();
    }
    if (demux_thread_.joinable()) {
        demux_thread_.join();
    }
    if (audio_decode_thread_.joinable()) {
        audio_decode_thread_.join();
    }

    stop();
    controller_->stop();
}

// 【修改264】停摆看门狗：主循环心跳 stall_sec 秒不动（且非暂停/seek/EOF）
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
    if (const char* s = mnp_env("MNP_STALL_SEC")) {
        const int v = atoi(s);
        if (v == 0) return;          // 显式关闭（默认 15s）
        if (v >= 3) stall_sec = v;
    }
    // 【修改273】停摆到点二次处置：默认 60s（0=只记录不终止）。此前永久挂起只能由
    // 用户手动杀；现在写到点后安全终止（不用 exit()，避免与卡死的渲染线程抢析构）。
    int exit_sec = 60;
    if (const char* s = mnp_env("MNP_STALL_EXIT_SEC")) {
        const int v = atoi(s);
        if (v == 0) exit_sec = 0;
        else if (v > 0) exit_sec = (v < stall_sec + 5) ? stall_sec + 5 : v;
    }
    auto last_change = std::chrono::steady_clock::now();
    unsigned long long last_hb = loop_driver_->heartbeat();   // 【修改407·④-1】随字段迁驱动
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
                fprintf(stderr, "[Pipeline] recovered after %.1fs (hb=%llu)\n",
                        idle, (unsigned long long)hb);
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
            const char* tmp = getenv("TEMP");
            if (!tmp || !*tmp) tmp = ".";
            char path[512];
            snprintf(path, sizeof(path), "%s/mnp_stall_%lu.dmp", tmp,
                     (unsigned long)GetCurrentProcessId());
            const bool ok = mnp_write_stall_dump(path);
            fprintf(stderr, "[Pipeline] minidump %s: %s\n", ok ? "written" : "FAILED", path);
#endif
        }
        // 【修改273】停摆持续超过退出阈值：现场已（尝试）写入，安全终止进程。
        // 用 _Exit 而不是 exit：渲染线程可能正卡在锁/驱动里，析构会在错误线程上抢锁。
        if (reported && exit_sec > 0 && idle >= (double)exit_sec) {
            fprintf(stderr, "[Pipeline] 停摆持续 %.1fs ≥ 退出阈值 %ds ⇒ 已写 dump，"
                            "终止进程（rc=2，避免永久冻结）\n", idle, exit_sec);
            fflush(stderr);
            std::_Exit(2);
        }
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
    // 停止后不再让宿主读本管线；回退到状态 map（仍可读最后快照）。
    mnp_ctl_set_state_provider(mnp_ctl_default(), nullptr, nullptr);
    running_ = false;
    pause_.paused_ = false;
    stall_watchdog_stop_ = true;
    paceStatLine();   // 【#107】最后一场不到 300 帧也要留下自己的账
#ifdef _WIN32
    // 请求过才还，且只在**第一次** stop 时还（stop 可能被回退路径调多次，
    // timeEndPeriod 配平即可，多调会把粒度打回默认——那是行为变化不是清理）
    if (g_timer_res_armed) {
        g_timer_res_armed = false;
        timeEndPeriod(1);
    }
#endif

    // 【任务D】停止可抛弃 IO worker（join：退出路径需回收资源）
    if (io_worker_active_) {
        io_worker_->stop();
        io_worker_active_ = false;
    }

    // 【P3.6】退出时持久化用户设置（音量/视图模式/倍速）
    // 测试/门禁进程禁止写用户配置：e2e 会切 2x/0.5x 验证功能，若落盘会把
    // 下一条真实播放带进 2x（MNP_NO_CONFIG_SAVE=1 由 ctest/回归脚本设置）。
    if (!mnp_env("MNP_NO_CONFIG_SAVE")) {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        cfg.setInt("volume", volume_);
        cfg.setInt("view_mode", renderer_.getViewMode());
        // 直播会话的有效速度被强制 1x；不能把它写回配置，否则用户给 VOD
        // 设的 2x 偏好会被一次直播退出抹掉。
        if (!is_live_stream_) {
            cfg.setDouble("speed", speed_);
        }
        if (cfg.save()) {
            MNP_LOGD_STREAM_OUT("Config", "config.saved path=" << cfg.getConfigPath());
        }
    }

    audio_output_.stop();
    if (audio_queue_) {
        audio_queue_->clear();
    }
    video_decoder_.flush();
    if (stall_watchdog_thread_.joinable()) stall_watchdog_thread_.join();
}

void AsyncPipeline::pausePlayback() {
    if (is_seeking_) return;

    // 冻结位置必须在置 paused_ 之前取：getCurrentTime() 在暂停态读的是上一次
    // 冻结下来的值，先置位会读到旧位置。
    const double pause_pos = getCurrentTime();
    pause_.paused_ = true;
    pause_.paused_rendered_once_ = false;   // 【#47】进入暂停：第一帧必须真画一次

    pause_.pause_wall_start_ = std::chrono::steady_clock::now();
    // 【修改313 + P4.4】暂停位置必须是**绝对媒体秒**：旧代码取 synchronizer_
    // 墙钟（自锚点起算的相对秒），与 EOF 分支的 getDuration()、PLAY 分支的
    // getCurrentTime() 三种口径混用 ⇒ 宿主/OSD 收到 PAUSE 时位置从 1975.9s
    // 跳回 17.0s（用户现场日志可证），且暂停态 seek 后位置错得更多。
    pause_.paused_media_time_ = pause_pos;
    // 【修改313】暂停态冻住设备时钟是正确行为，停走守卫必须让位，否则外推会
    // 让进度条在暂停中自己往前走。
    aclk_guard_off_.store(true, std::memory_order_relaxed);

    // 【R-P2b】判据交 gpuPathActive()：D3D11 后端同样要收到暂停标志（GL 的暂停
    // 语义是"清屏行为"，D3D11 后端目前是空实现，但**不能**因为后端名是 d3d11
    // 就连调用都不发——那是第三条"哪些后端算 GPU"的私表）。
    if (renderer_.gpuPathActive()) {
        // 【R-P1】走接口；方法内部仍是"env 门控 + GPU 渲染器存在"两层判断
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

    // 【P4.4】广播 PAUSE
    dispatchPluginEvent(MNP_EVENT_PAUSE, pause_.paused_media_time_, nullptr);
}

void AsyncPipeline::resumePlayback() {
    // 【ISSUE-002】恢复语义必须幂等：播放态重复调用不得重锚音频钟。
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
        // 【S4】seek 未收口：不丢弃恢复请求，记下来等本圈收口后补执行
        resume_pending_.store(true, std::memory_order_relaxed);
        return;
    }

    auto now = std::chrono::steady_clock::now();
    auto pause_duration_chrono = std::chrono::duration_cast<std::chrono::seconds>(now - pause_.pause_wall_start_);
    double pause_duration = pause_duration_chrono.count();

    if (is_live_stream_ && pause_duration > SEEK_THRESHOLD) {
        std::cout << "[Seek] === SMART SEEK TRIGGERED ===" << "\n";
        if (video_queue_) {
            video_queue_->clear();
        }
        video_decoder_.flush();
        first_video_pts_ = AV_NOPTS_VALUE;
        first_audio_pts_ = AV_NOPTS_VALUE;
        audio_output_.invalidateAudioClock();
        // 【音频时钟】新锚点从零起算：设备已播计数随音频锚点一并重置
        last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】换纪元不沿用旧读数
        // 【音画同步修复】直播流快进后 PTS 已跳变，重置音频锚点，
        // 让下一段音频帧重新建立锚点，视频按媒体时间重新对齐
        synchronizer_.resetAudioStartPts();
    }

    first_pause_rendered_ = false;

    if (renderer_.gpuPathActive()) {
        renderer_.setOverlayPausedFlag(false);   // 【R-P1】接口下沉
    }

    synchronizer_.resume();

    if (pause_.eof_during_pause_) {
        pause_.eof_during_pause_ = false;
        eof_reached_ = false;
    }

    // 【修改317】暂停态 seek 后恢复：音频门控还挂着（首个视频帧尚未呈现），
    // 不能提前开设备——否则落点前的音频先播一段，门控释放时锚点/丢弃语义
    // 全部错位（实测连击 seek 后音频会跳到几十秒外）。
    if (audio_queue_ && !pause_.audio_start_gate_) {
        audio_output_.start();
        // 【暂停/恢复统一语义】只在本纪元未变时恢复冻结秒：seek/变速/换轨/
        // 重开都会递增 clock_epoch_ 并重锚时钟，旧冻结值不再有效（307 的
        // "暂停中 seek" 就靠这条守卫避免被拽回 seek 前位置）。
        // 【变速重锚 2026-10-27】本纪元已变时也要在 start() 之后按 0 重锚：
        // setSpeed 是在"设备已停"的状态下取的锚点，而 IAudioClient::Start 后
        // 设备位置会先跳一段（实测 1.mkv 暂停+变速恢复首帧 +0.92s），停着取锚
        // 会把这段跳变算进"已播秒"⇒位置前跳、视频判落后再丢帧。start 后再锚，
        // 位置从 clock_offset_ 平滑起算。
        if (audio_output_.audioClockValid()) {
            const bool same_epoch = pause_.paused_audio_elapsed_valid_ &&
                                    clock_epoch_.load(std::memory_order_acquire) ==
                                        pause_.paused_clock_epoch_;
            // 【起播补偿】纪元已变（暂停中 seek/变速）时不能把设备钟 elapsed
            // 落成 0：媒体钟读 clock_offset_+elapsed，而 clock_offset_ 已锚到
            // 落点，锚点与落点之差必须补进 elapsed 基，否则 pos 回退一个 GOP。
            // 差值超出一个 GOP 视为旧纪元残留锚点，保持 0 由门控重新起播。
            double frozen = same_epoch ? pause_.paused_audio_elapsed_ : 0.0;
            if (!same_epoch && audio_output_.audioClockValid()) {
                const double elapsed = audio_output_.anchorPts() -
                    clock_offset_.load(std::memory_order_relaxed);
                if (elapsed > 0.0 && elapsed <= 5.0) frozen = elapsed;
            }
            audio_output_.resumeAudioClockAfterPause(frozen);
        }
    }
    // 【F4·2026-11-06】音频钟无效（门控挂起/设备未起）时，视频同步回退墙钟。
    // 若继续沿用暂停期间的墙钟原点，整段暂停时长会被算成"播放已经过"，
    // 恢复首帧就判 video behind audio（现场 1.844s → 连丢 11 帧）。
    // 归零后由恢复后的第一次呈现重新锚定，暂停时间不再计入媒体钟。
    // 注意：这不是放宽门控——设备/门控时序完全不变，只是把"暂停这段墙钟"
    // 从视频同步的参考时间里剔除；音频钟有效时行为与原来一致。
    if (!audio_output_.audioClockValid()) {
        demux_wall_origin_ms_.store(0, std::memory_order_relaxed);
    }
    // 【S1 拖动静音】继续播放：恢复 PCM 增益（若连击窗仍在，交给 scrubAudioTick）
    endScrubMute("resume");
    pause_.paused_audio_elapsed_valid_ = false;
    // 【修改313】恢复瞬间重新开始采样：暂停期间设备位置是冻的，若不在这里
    // 重置，`now - last_ms` 会含整段暂停时长 ⇒ 抢跑外推、画面/进度条前跳。
    aclk_guard_off_.store(false, std::memory_order_relaxed);
    aclk_last_rel_.store(-1.0, std::memory_order_relaxed);
    aclk_last_ms_.store(0, std::memory_order_relaxed);
    aclk_stalled_.store(false, std::memory_order_relaxed);
    // 音频锚点恢复之后再放开渲染线程，避免恢复瞬间用跳变后的时钟取帧。
    pause_.paused_ = false;
    // 【F2】门控武装计时从"恢复播放"这一拍重新起算：暂停期间不消费音频，
    // 若沿用暂停前的时间戳，恢复后看门狗会立刻抢跑、绕过等首帧呈现的语义。
    audio_gate_arm_ms_.store(0, std::memory_order_relaxed);

    // 【P4.4】广播 PLAY（恢复播放）——插件事件带绝对媒体位置
    dispatchPluginEvent(MNP_EVENT_PLAY, getCurrentTime(), nullptr);
}

void AsyncPipeline::stopPlayback() {
    running_ = false;
    pause_.paused_ = false;
    jishi::pipeline::diag::set_session_active(false);
    audio_output_.stop();
}

void AsyncPipeline::setVolume(int volume) {
    volume_ = volume;
    audio_output_.setVolume(volume_);
    // 【P3.6】用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setInt("volume", volume_);
}

// ──────────────────────────────────────────────────────────
// 【P3.3】音频输出设备
// ──────────────────────────────────────────────────────────

std::vector<std::string> AsyncPipeline::listAudioDevices() {
    return AudioOutput::listDevices();
}

bool AsyncPipeline::setAudioDevice(const std::string& name) {
    const bool ok = audio_output_.setDevice(name);
    if (ok) {
        // 【P3.6】用户设置入内存配置（stop() 时统一落盘）
        jishi::config::ConfigManager::getInstance().setString("audio-device", name);
    }
    return ok;
}

std::string AsyncPipeline::currentAudioDevice() const {
    return audio_output_.deviceName();
}

void AsyncPipeline::requestImmediateRender() {
    // 【修改402·3b-C1】字段已迁入 RenderLoopDriver（atomic）；入口保持公开、语义不变。
    loop_driver_->requestImmediateRender();
}

void AsyncPipeline::setSeekStress(int n) {
    // 【修改402·3b-C2】字段已迁入 RenderLoopDriver（count 原子化）；入口只转发。
    loop_driver_->setSeekStress(n);
}

void AsyncPipeline::wait() {
    // start() 在主线程阻塞，wait() 无需操作
}

// ===================================================================
// 字幕
// ===================================================================

bool AsyncPipeline::loadSubtitle(const std::string& filepath) {
    // OSD 渲染器已在构造函数里接线；这里只管字幕文件本身。
    return subtitle_renderer_.loadSubtitleFile(filepath);
}

// 【P3.2】注册外挂字幕（不激活；供多字幕场景先收集后加载）
bool AsyncPipeline::addSubtitle(const std::string& filepath) {
    return subtitle_renderer_.addSubtitleFile(filepath);
}

// 【P3.2】循环切换外挂字幕（T 键；OSD 显示文件名）
void AsyncPipeline::nextSubtitleTrack() {
    subtitle_renderer_.nextSubtitleTrack();
    showOsd("字幕: " + subtitle_renderer_.currentSubtitleName(), 1500, 1);
}

void AsyncPipeline::switchSubtitle(int track_index) {
    subtitle_manager_.switchTrack(track_index);
}

void AsyncPipeline::toggleSubtitle(bool show) {
    subtitle_manager_.setShow(show);
    // 【修改339】字幕开关落到真正渲染外挂字幕的那一层（此前只改了没接渲染的
    // Legacy manager，等于空操作）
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
    // 【P3.1】媒体时间 = 参考时钟 × 倍速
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
    const long long origin = demux_wall_origin_ms_.load(std::memory_order_relaxed);   // 【修改389d】原子化
    if (origin <= 0) {
        return 0.0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return (double)(now - origin) / 1000.0;
}

// 【修改313】音频设备时钟"停走"判定窗口：正常播放时设备已交付位置每 10~30ms
// 前进一次（Pulse 写回调）或每帧一次（WASAPI 位置查询），200ms 不动就已经
// 不可能是正常抖动，而视频调度等到它回来的代价是每帧 0.8s stall 逃逸。
static constexpr long long kAudioClockStallMs = 200;

double AsyncPipeline::mediaClock() const {
    // 【修改270】音频端点失效：设备时钟已不可用，回退墙钟让视频继续（无声），
    // 而不是拿一个冻住的设备位置把画面也卡住。
    if (audio_output_.deviceLost()) {
        return wallMediaClock() * speed_;
    }
    // 【真机修复 2026-10-18】设备已播样本驱动优先：
    // 旧实现（Synchronizer 墙钟流逝 / wallMediaClock）隐含"音频设备从锚定
    // 时刻即时标称起播"。Windows SDL WASAPI 的设备初始化与内部缓冲使实际
    // 起播滞后于锚定 → audio_time 与视频 PTS 恒定偏移（1.mkv 4K 实测
    // +0.46s 不收敛；Linux ALSA/Pulse 后端偏差小故从未暴露）。
    // 设备已消费样本数 = 真实播出进度，天然免疫起播延迟与缓冲差异；
    // 倍速下与旧公式语义一致（墙钟×speed ≈ 样本秒×speed）。
    // 无音频流或设备未启动时回退原路径（行为不变：无音频文件同步本走墙钟）。
    // 【W-⑦ 纪元修复】本函数是**相对锚点口径**（自 clock_offset_ 起算的已播秒），
    // 绝对媒体位置由 getCurrentTime() = clock_offset_ + mediaClock() 提供——这既是
    // 同步 diff 与 demux 节流的基准（两者都拿"相对 first_video_pts_ 的帧时间"来比），
    // 也是 flush()/seek 后 `first_video_pts_` 重锚到"落点后第一帧"所依赖的口径。
    // 2026-10-18 引入设备时钟分支时把**绝对** anchorPts() 加了进来，于是每次 seek 后
    // diff ≡ −落点（实测 -61s）、BatchDrop 风暴、renders=0，且 demux 节流同时失效；
    // 启动时 anchorPts≈0 所以从未暴露。anchorPts() 只用于诊断打印，不再进时钟。
    // 【#120】display-tempo：音频按 tempo 倍消费（swr 重采样），所以设备输出
    // 1 秒对应的**媒体**秒数也是 tempo。只有音频在播的两条分支乘它；无音频时
    // 墙钟回退分支不乘（没有重采样，媒体仍按 1× 走）。
    if (audio_output_.audioClockValid()) {
        const double rel = audio_output_.audioClockSeconds() * speed_ * display_tempo_.load();
        // 【修改313】停走守卫：设备位置 200ms 不推进 ⇒ 当欠载/起播滞后处理，
        // 以上次推进时刻为原点按墙钟外推，直到设备真的再交付样本（rel 前进）
        // 或纪元重置（rel 后退 = seek/换轨/变速重锚）时立刻回设备时钟。
        // 只在播放态启用：暂停时时钟本来就该冻结（进度条不能自己走）。
        if (aclk_guard_off_.load(std::memory_order_relaxed)) {
            return rel;
        }
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
        // 【F2-C】真欠载：设备这一轮拿到的是补零静音。此时音频时钟只随真实
        // PCM 前进（AudioOutput 不再把静音计入已播），画面必须等在同一位置，
        // 绝不能走下面的"停走外推"——那会让视频单独跑出去，正好复现用户
        // 现场看到的音画不同步。数据恢复后 rel 从冻结处继续，双方仍对齐。
        // 例外：demux 已到文件尾（eof_reached_）时不再冻结——音频流可能比视频短，
        // 尾巴必须能按墙钟走完；此时也没有"音画相对偏移"可保（声音已经结束）。
        if (audio_output_.audioClockUnderrun() && !eof_reached_.load(std::memory_order_relaxed)) {
            aclk_last_rel_.store(rel, std::memory_order_relaxed);
            aclk_last_ms_.store(now_ms, std::memory_order_relaxed);
            aclk_stalled_.store(false, std::memory_order_relaxed);
            return rel;
        }
        const double prev = aclk_last_rel_.load(std::memory_order_relaxed);
        // 【起播瞬态≠中途停走】设备刚 start、还没稳定交付样本时位置停在 ~0
        // 或小值。若走下面的外推，音频钟会凭空前移设备启动耗时（实测
        // 266ms ⇒ avdiff 恒 -0.2s ⇒ 渲染端为追钟每帧丢一帧，画面 15fps
        // 且永不收敛）。两种判据都拦：值域（尚未出声）+ 时间域（起播 1.2s 内）。
        const long long since_start = audio_output_.msSinceStart();
        if (since_start >= 0 && since_start < 1200) {
            aclk_last_rel_.store(rel, std::memory_order_relaxed);
            aclk_last_ms_.store(now_ms, std::memory_order_relaxed);
            aclk_stalled_.store(false, std::memory_order_relaxed);
            return rel;
        }
        if (prev < 0.05 && rel < 0.05) {
            aclk_last_rel_.store(rel, std::memory_order_relaxed);
            aclk_last_ms_.store(now_ms, std::memory_order_relaxed);
            aclk_stalled_.store(false, std::memory_order_relaxed);
            return rel;
        }
        if (prev < 0.0 || rel > prev + 1e-6 || rel < prev - 0.05) {
            aclk_last_rel_.store(rel, std::memory_order_relaxed);
            aclk_last_ms_.store(now_ms, std::memory_order_relaxed);
            aclk_stalled_.store(false, std::memory_order_relaxed);
            return rel;
        }
        const long long frozen_ms = aclk_last_ms_.load(std::memory_order_relaxed);
        if (!aclk_stalled_.load(std::memory_order_relaxed) &&
            now_ms - frozen_ms > kAudioClockStallMs) {
            aclk_stalled_.store(true, std::memory_order_relaxed);
            fprintf(stderr, "[AudioClock] device position stalled at %.3fs for %lldms "
                            "-> wall-clock extrapolation\n",
                    prev, now_ms - frozen_ms);
        }
        if (aclk_stalled_.load(std::memory_order_relaxed)) {
            return prev + (double)(now_ms - frozen_ms) / 1000.0 * speed_;
        }
        return rel;
    }
    if (synchronizer_.isAudioStarted()) {
        return synchronizer_.getAudioClock() * speed_ * display_tempo_.load();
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

// 【修改403·3c-1】ILoopObserver 实现：渲染线程回调，实参与改造前一致
//（两处 dispatchPluginEvent 由驱动经本接口发出）。
void AsyncPipeline::onSeekCompleted(double target_sec) {
    dispatchPluginEvent(MNP_EVENT_SEEK, target_sec, nullptr);
}

void AsyncPipeline::onHeadlessEofPaused(double duration_sec) {
    dispatchPluginEvent(MNP_EVENT_PAUSE, duration_sec, nullptr);
}

// 【修改404·3c-2】IRenderLoopView：渲染主循环对渲染设备的观测，纯转发。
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
// （修改402·3b-B'：唯一调用方是渲染主循环，字段与函数整套随迁）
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
// 【P3.1】播放控制
// ===================================================================

void AsyncPipeline::setSpeed(double speed) {
    if (speed < 0.25) speed = 0.25;
    if (speed > 4.0) speed = 4.0;
    // 【直播边界】直播流的时间轴只到 live edge，没有可 2x 消耗的余量：
    // 强行变速会让音频先耗尽 PCM、时钟冻结，画面随后失步。速度命令在直播
    // 一律忽略（只允许 1x）；配置里的倍速保留给下一条 VOD。
    if (is_live_stream_ && std::fabs(speed - 1.0) > 1e-6) {
        static long long last_log_ms = 0;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now_ms =
            (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now_ms - last_log_ms >= 30000) {
            MNP_LOGI_OUT("Pipeline",
                         "speed.ignored reason=live_stream requested=%.2f",
                         speed);
            last_log_ms = now_ms;
        }
        showOsd("直播流不支持倍速", 1500, 1);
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
    // 【P3.6】用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setDouble("speed", speed_);

    // 重锚：变速后"媒体时间 = 墙钟 × speed"的关系改变，必须重置时钟与
    // 基线（不清空解码器，只丢未来帧，避免旧速率内容错位）
    if (video_queue_) {
        video_queue_->clear();
    }
    // 【断环 2026-11】这里**不再清 PCM 队列**：清空 + 立即重锚 ⇒ 回调线程下一拍
    // 必然拿不满 len（2x 还要 2× 源样本）⇒ underrun 位一置，音频钟就冻结在
    // 重锚点，画面按冻结钟走、PCM 永远补不上（自锁；实测 2x clock 恒 0.5s）。
    // 保留队列里的 PCM 让 WSOLA 从 1.0x 直接过渡到新速率：内容本来就是"当前
    // 媒体位置之后"的连续音频，没有旧位置残留问题（seek 的旧 PCM 由 seek
    // 路径的 clear/dropBefore 负责，不在这里）。视频队列仍需清（速率变了，
    // 未来帧的显示节奏由新的音频钟决定）。
    // if (audio_queue_) { audio_queue_->clear(); }
    // 【缺陷修复·跨线程 flush】avcodec_flush_buffers（Decoder::flush 内部还要
    // 动 pending_pkts_/codec_mutex_）只许在 audioDecodeLoop 里与 send/receive
    // 串行执行；本函数由 UI/控制线程调用，直接调就是数据竞争。请求化后由
    // 音频解码线程循环顶部消费（与 flush() 同一消费点）。
    // 备注：这里的 setSpeed 改动只换执行线程，不清 decoder 语义不变。
    audio_flush_req_.store(true, std::memory_order_relaxed);
    // 变速时把 first_audio_pts_ 钉在 abs_before，而不是置 NOPTS：时钟已在上面
    // 显式重锚；若置空，音频解码循环的"首个音频帧"分支会把解码器已读到的
    // 下一帧（2x 下领先可听位置约 2.8s 的内容）当成新锚点重新 start，导致
    // aclock 秒数归零、进度条回退约 1s（门禁 clock_back 实测）。
    first_audio_pts_ = abs_before;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 【A14】新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 【A16】配对偏移随会话失效
    sync_pair_ms_.store(0, std::memory_order_relaxed);
    video_baseline_has_audio_ = false;
    video_wait_audio_frames_ = 0;
    {
        std::lock_guard<std::mutex> lk(last_frame_mu_);
        // 【修改409·④ 暂停中切档黑屏】last_video_frame_ 是 handlePausedState
        // 重绘用的"定格底图"（与修改395 的暂停呈现一致）。原实现在这里无条件
        // 释放它：暂停中变速后没有任何底图，D3D11 FLIP_DISCARD 下后备缓冲内容
        // 未定义 ⇒ 黑屏。暂停态保留这一帧；播放态照旧释放（下一帧立即接管，
        // 不白背一张 4K 表面）。
        if (last_video_frame_ && !pause_.paused_.load(std::memory_order_relaxed)) {
            video_queue_->releaseFrame(last_video_frame_);
            last_video_frame_ = nullptr;
        }
    }
    // 【音频时钟 · 变速连续 2026-10-27】此处**不能**用 invalidateAudioClock()：
    // 作废时钟会让 mediaClock() 回退到"墙钟 × speed"，而墙钟原点 demux_wall_origin_ms_
    // 是首帧/上次 seek 建立的，不是改速这一刻 ⇒ 位置被瞬间抬高（1.mkv 实测
    // 暂停中变速 4.63→17.13s，+8.8s），视频被判"落后音频十几秒"连丢帧，
    // 音频门控又因拿不到新的"已呈现帧"迟迟不放行，恢复后画面推进明显偏慢。
    // 变速点设备仍在、当前位置已知，直接按当前位置重锚即可：已播秒归零、
    // 锚点记为绝对媒体位置 ⇒ getCurrentTime() 仍等于 clock_offset_（= abs_before）。
    // 先 invalidate 再 anchor：设备没开（anchor 内部会直接返回）时保持"无时钟"
    // 语义，回到墙钟回退；否则会拿着旧锚点把已播秒算进来，反而跳得更远。
    audio_output_.invalidateAudioClock();
    audio_output_.anchorAudioClock(abs_before);
    synchronizer_.resetAudioClock();
    last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】重锚后上一拍读数作废
    // 变速不重开音频启动门控：变速不是起播，PCM 队列与设备时钟都连续。
    // 重开门控会等"变速后第一帧视频"，而该帧的呈现又要等音频钟；门控挡住
    // PCM ⇒ 设备欠载 ⇒ 时钟冻结 ⇒ 自锁（实测 0.5x 切档后 src_starved 持续、
    // 再无 anchor ok、clock 回退约 1s）。只清门控锚点，保持音频在跑。
    gated_first_audio_pts_ = AV_NOPTS_VALUE;
    gate_first_audio_ms_ = 0;
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    headless_gate_timeout_.store(false, std::memory_order_relaxed);
    // 【修复】绝对媒体位置连续（时钟已重锚，加回变速前位置）
    clock_offset_.store(abs_before, std::memory_order_relaxed);
    clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // 暂停期间变速 ⇒ 旧冻结秒作废

    char buf[32];
    snprintf(buf, sizeof(buf), "速度: %.2fx", speed_.load(std::memory_order_relaxed));
    showOsd(buf, 1500, 1);
    std::cout << "[Input] speed -> " << speed_ << "x (re-anchored)" << "\n";
}

void AsyncPipeline::toggleFullscreen() {
    // 【复检】按窗口**实际状态** toggle：Win32 异步投递/X11 EWMH 请求都可能
    // 失败（GetMonitorInfoW 失败 / WM 拒绝），若按管线期望值 toggle 会卡死
    // 在错误状态。以 isWindowFullscreen() 为准，重按 F 即重试。
    fullscreen_ = !renderer_.isWindowFullscreen();
    // 【蓝图 K 项】全屏切换走窗口系统（X11 EWMH / Win32 WS_POPUP / SDL 兜底）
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
    const bool want_visible =
        !fullscreen_ || control_host_.visible() ||
        (now - ui_last_input_ms_) < kCursorIdleHideMs;
    if (want_visible == cursor_visible_applied_) return;
    cursor_visible_applied_ = want_visible;
    renderer_.setWindowCursorVisible(want_visible);
}

void AsyncPipeline::cycleViewMode() {
    int mode = (renderer_.getViewMode() + 1) % 3;
    renderer_.setViewMode(mode);
    // 【P3.6】用户设置入内存配置（stop() 时统一落盘）
    jishi::config::ConfigManager::getInstance().setInt("view_mode", mode);
    static const char* names[] = {"适应", "填充", "拉伸"};
    showOsd(std::string("缩放: ") + names[mode], 1200, 1);
}

void AsyncPipeline::requestScreenshot() {
    // 在下一帧 swap 前落盘（后备缓冲内容有效）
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

// 【修改339】控制条音轨菜单：枚举 + 按索引切换（循环版本改为走同一实现）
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
    // 【P3.2】切轨序列：demux 分发切流 → 丢弃在途旧流包 → 重建解码器 →
    // 清 PCM 环 → 与 flush 同款重锚（视频基线 + 音频时钟一起重启，门控保证
    // 新轨首帧音频与下一视频帧同时起步，无启动偏斜）
    const int count = demuxer_.getAudioTrackCount();
    if (count < 2 || !audio_queue_) {
        showOsd("无其他音轨", 1500, 1);
        return false;
    }
    if (index < 0 || index >= count) return false;
    const int new_stream = demuxer_.getAudioTrackStreamIndex(index);
    if (new_stream < 0) {
        showOsd("切换失败", 1500, 1);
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
    const double pos = getCurrentTime();
    const double dur = getDuration();
    if (dur > 0.5) {
        seek(std::min(pos, dur - 0.1));
    } else {
        // 直播/无可 seek 的源：退回 flush 重锚（旧行为），至少保证门控重新布防
        flush();
        clock_offset_.store(0.0, std::memory_order_relaxed);
        clock_epoch_.fetch_add(1, std::memory_order_acq_rel);
        pause_.audio_start_gate_ = true;
        gated_first_audio_pts_ = AV_NOPTS_VALUE;
        gate_first_audio_ms_ = 0;
        gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        headless_gate_timeout_.store(false, std::memory_order_relaxed);
    }

    std::string info = demuxer_.getAudioTrackInfo(index);
    showOsd("音轨: " + info, 2000, 1);
    std::cout << "[Audio] audio track -> #" << index << " stream=" << new_stream
              << " (" << info << ")" << "\n";
    return true;
}

void AsyncPipeline::adjustSubtitleDelay(double delta) {
    // 【P3.2】字幕延迟 ±：正=延后（x），负=提前（z），范围 [-10, 10]s
    double d = subtitle_renderer_.getSubtitleDelay() + delta;
    if (d < -10.0) d = -10.0;
    if (d > 10.0) d = 10.0;
    subtitle_renderer_.setSubtitleDelay(d);
    char buf[48];
    snprintf(buf, sizeof(buf), "字幕延迟: %+.1fs", d);
    showOsd(buf, 1500, 1);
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
    double duration = getDuration();
    if (duration <= 0) {
        return;
    }
    // 落点模式随本拍请求一次性消费（seekBy/拖动预览在调用前写入）。
    const bool req_keyframes = seek_mode_keyframes_.exchange(false, std::memory_order_relaxed);
    constexpr double EPSILON = 0.1;
    target_pts = clamp(target_pts, 0.0, duration - EPSILON);

    // 【S1 联合起播】本函数不碰任何 joint 状态：长按（X11 自动重复成对发
    // KeyRelease/KeyPress）时 KeyPress 会走到这里，若在此清 drop/布防，会把
    // "松手保持"打开一个漏帧窗口（旧落点帧抢在结算落点前上屏，实测 −969ms）。
    // 撤销统一由 jointPresentHoldTick 按"结算是否仍是最新事件"判定执行。

    // 【S1 拖动静音】拖动/seek 请求一发出就把 PCM 交付增益淡出（30ms 斜坡），
    // 松手连击窗结束或音频门控起播时由 endScrubMute 恢复；只改增益，不动音量。
    audio_output_.setScrubMute(true);
    if (!scrub_mute_on_.exchange(true, std::memory_order_relaxed) &&
        seektrace::enabled()) {
        seektrace::log("audio.scrub_begin",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.seek_req_seq_.load(std::memory_order_relaxed), "");
    }

    // 【暂停态 seek 显示 2026-10-27】两个动作，缺一不可：
    // ① 唤醒：暂停时渲染线程不消费视频帧，队列一旦填满，demux 线程会阻塞在
    //    VideoFrameQueue::push 的 cv_not_full_ 上，read 循环顶部的 seek 消费点
    //    根本轮不到 ⇒ 用户按 seek 后进度条长时间停在旧位置（Linux 4K 实测
    //    1.3s 才生效；Windows 只是队列恰好没满，属于碰巧）。
    //    clear() 靠 epoch 变换叫醒阻塞的 push，旧坐标系帧按既有规则丢弃，
    //    与 executeSeek 里那次 clear 语义一致，重复清无害。
    // ② 显示意图先行：立刻把"当前时间"切到目标，不等 demux 真正换轨完成。
    //    executeSeek 成功后会再写一次同样的值；失败则回滚（见其失败分支）。
    // 【修改394a】状态记账（连击覆盖写 req_target、显示意图三连写、post_ms
    // 以最早请求计时、in_flight）收进 seek_coord_.postRequest；队列 clear 提前
    // 到它之前——demux 只在 pending 置位后才读 req_target，而 pending 仍是
    // 记账里最后置位，对外可见顺序与原实现等价。
    if (seek_prof_enabled_) {
        resetSeekProfile(target_pts);   // 分段计时原点=用户发出 seek 的那一刻
    }
    // 【暂停拖动跟手】暂停态已有一帧落点帧入队、尚未被暂停路径弹出时，**不能**
    // clear：连发拖动时上一拍的落点帧往往正好卡在"入队 → 下一圈 handlePausedState
    // 弹出"之间，这里的 clear 会把它丢掉 ⇒ paused_seek_shown_ 不前进 ⇒ demux 的
    // 消费节流（修改399）等满 500ms 兜底才执行下一拍，实测画面只有 ~2 帧/秒且
    // 落点落后进度条数秒。此时 demux 刚 push 完落点帧就停在门控睡眠里，不存在
    // "阻塞在 push 需要 clear 唤醒"的情形，跳过 clear 安全；真正属于旧坐标系的
    // 帧仍由 executeSeek 的 clear 负责丢弃。
    const bool landing_awaiting_show =
        pause_.paused_.load(std::memory_order_relaxed) &&
        pause_.paused_seek_frame_pending_.load(std::memory_order_relaxed);
    // 【播放态连击】刚落点入队、渲染线程还没弹走的帧不能在这里清掉：鼠标/按键
    // 连发时每拍都会走到本函数，清掉它等于整段拖动没有落点上屏（只剩旧帧）。
    // 判定与清空必须在队列内部同一把锁里做：两段式 hasLanding()+clear() 会被
    // "判定后、清空前"入队的落点帧撞上（实测播放态长按整段 vq/vland 恒 0）。
    // 真正属于旧坐标系的帧仍由 executeSeek 的 clear 负责丢弃。
    if (video_queue_ && !landing_awaiting_show) {
        video_queue_->clearUnlessLanding();
    }
    seek_coord_.postRequest(target_pts, req_keyframes);
    if (seek_prof_enabled_) {
        // 【2026-11-06 控制面取证】请求到达瞬间 demux 线程在做什么（归因用）
        seek_prof_.post_phase.store(demux_phase_.load(std::memory_order_relaxed));
    }

    // 【修改389·用户实测缺陷】控制栏通知（请求化）：键盘/IPC 的 seek 原先只投
    // demux 请求，ControlBar 的 show()/noteSeekTarget() 只有鼠标路径会调
    //（MouseMove 续期、拖动写 pending 目标）⇒ 方向键 seek 时控制栏 hold 到期
    // 淡出、缩略条/时间停在旧值，而控制栏隐藏后底部 P3.4 进度条（互斥绘制、
    // 每帧走）接管——"控制栏消失、按钮不跟手、只剩进度条在动"三现象同根于此。
    // seek() 可能来自非渲染线程（测试主线程等），ControlBar 非线程安全 ⇒
    // 这里只置原子标记，渲染线程 tickControlBar 消费。鼠标拖动路径此前已在
    // handleEvent 里调过 noteSeekTarget，这里再投递一次同值，消费端幂等无害。
    control_host_.noteSeekRequested(target_pts);   // 【修改389/393c】请求化通道迁 ControlBarHost（任意线程置标记）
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
    const double t = std::min(std::max(base + delta, 0.0), duration - EPSILON);
    // 相对 seek 的落点模式：默认 exact（步长 5s 与 GOP 接近，关键帧会"按了没动"）；
    // MNP_REL_SEEK=keyframes 时退化为 mpv 的 --hr-seek=default 相对语义。
    seek_mode_keyframes_.store(relSeekKeyframes(), std::memory_order_relaxed);
    seek(t);
    return t;   // 【修改389c】请求目标（供调用方显示 OSD；不随落点回写）
}

// demuxLoop 线程内执行（原 seek() 主体原样迁移）
void AsyncPipeline::executeSeek(double target_pts, bool settle) {
    // 【供数修复·冗余跳消除】所见即所得结算（settle.retarget_shown）把结算目标
    // 改写为当前上屏位置后，settle 消费要等"改写后的裁剪段解到该目标"（decide_
    // pending 宽限）——SW 4K 裁剪段 29 帧解码 631ms。裁剪完成、落点入队的同一
    // 拍 settle 被消费，若仍走完整 executeSeek，flush 会把刚解完的落点扔掉、
    // 从关键帧把同一段再裁一遍（demux7 实测 keyup 后 settle.wait 775ms + 二次
    // 裁剪整段白跑）。目标与刚入队的落点重合（<0.25s）时直接收口：不换坐标系、
    // 不 bumpGen，in_flight 照尾部语义复位。暂停态豁免（D5 的 K→T 替换依赖
    // 精确裁剪）。
    if (settle && !pause_.paused_.load()) {
        const double landing =
            last_seek_landing_sec_.load(std::memory_order_relaxed);
        if (landing > 0.0 && std::fabs(target_pts - landing) < 0.25) {
            if (!seek_coord_.seek_req_pending_.load()) {
                seek_coord_.seek_in_flight_.store(false);
            }
            seek_coord_.noteSeekDone(target_pts);
            return;
        }
    }
    // 【修改52】seek 代数递增：渲染线程的"视频超前等待循环"若恰逢本执行，
    // 其 video_time（旧坐标系）对新归零的音频时钟的等待会退化为
    // "等新时钟爬回旧播放位置"（卡顿时长=旧位置秒数，实测 4.1/8.3s），
    // 期间 demux 全速解码 + 队列满丢最旧 → seek 关键帧被挤掉（落点漂移
    // +4~16.5s）。代数变化让等待循环立即逃逸。
    seek_coord_.bumpGen();   // 【修改394a·修改52】seek 代数递增（状态随迁，本行仍在 demux 线程 executeSeek 首位）

    bool was_paused = pause_.paused_.load();
    pause_.paused_ = true;
    pause_.paused_rendered_once_ = false;   // 【#47】seek 期间的暂停同样要重画一帧
    // 布防前快照"上一拍落点是否已交付"：下面 can_trim 的 landing_unsettled 必须
    // 用快照。若读本拍刚置位的值，暂停态每次 seek 都会自判"未收口"⇒ can_trim
    // 恒为 0，D5 的 K/T 两段显示永远不触发（ISSUE-007 实测 24/24 例 can_trim=0）。
    const bool prev_landing_pending =
        pause_.paused_seek_frame_pending_.load(std::memory_order_relaxed);
    // 【修改307】暂停态 seek：落点帧待解码入队（demux 门控放行一轮）
    if (was_paused) {
        pause_.paused_seek_frame_pending_.store(true);
        pause_.paused_seek_decode_one_.store(true);
        // 【修改399】记下"本拍落点帧尚未被暂停路径弹出"的基准：暂停态没有
        // 渲染循环推进，demux 的消费节流要等这个计数前进（或 500ms 兜底）。
        paused_shown_at_exec_ = paused_seek_shown_.load(std::memory_order_relaxed);
    }

    is_seeking_ = true;

    // 清空视频队列（只保留未上屏的最新落点：连击时给渲染端留一帧可画，
    // 否则"落点入队→下一拍 executeSeek"短于一次渲染轮询就会被整段清掉）。
    // 保留的落点可能属于上一拍：显示它无害（就是上一拍的位置），它的时钟
    // 影响由渲染侧世代守卫拦掉——不消费锚定令牌、不建基线、不改绝对锚。
    video_queue_->clearKeepingLatestLanding();
    // 【P3.4】缓冲终点失效（旧位置数据对 seek 后无意义，等待新帧重新填充）
    demux_buffered_pts_.store(AV_NOPTS_VALUE);

    // 【A11·2026-11-12】音视频统一裁剪决策必须在 demuxer_.seek() **之前**布防：
    // seek 返回 demuxer 已在新位置，IO worker 随即推送新位置音频包；若决策
    // 还没布防（上一拍已消费，pending=false），音频线程会先于决策解出新位置
    // 的帧并记录门控锚点（关键帧 K′），而视频端按决策裁剪到 T ⇒ 锚点与落点
    // 差出 K′→T 的整段（实测 0.7~4.7s 音画错位）。先布防，音频线程在
    // awaitAudioSeekDecision 等到决策落地才解任何包，窗口彻底关闭。
    // 布防失败回滚由 rollbackOnSeekFailure（cancelTrimToKeyframe + 清
    // audio_decide_pending）覆盖；executeSeek 占住 demux 线程，布防与 seek
    // 之间不会有视频解码路径消费 trim pending。
    double frame_dur = 1.0 / 30.0;
    {
        jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
        AVFormatContext* fc = sess.fmt;
        // 边界用会话内 vi 而非管线成员 video_stream_index_：重连换轨瞬间
        // 两者可能不同源（成员更新在 demux 线程，快照是本线程刚锁的）。
        int vi = sess.video_index;
        if (fc && vi >= 0 && vi < (int)fc->nb_streams) {
            AVRational fr = fc->streams[vi]->avg_frame_rate;
            if (fr.num > 0 && fr.den > 0) {
                frame_dur = av_q2d(av_inv_q(fr));
            }
        }
    }
    double budget_ms = 700.0;
    if (const char* e = mnp_env("MNP_SEEK_EXACT_BUDGET_MS")) {
        const double v = atof(e);
        if (v >= 0.0) budget_ms = v;
    }
    // 【修改396→397】连击判定改攒拍计数：单发=1 → exact 精确落点；连击 >=2 →
    // keyframe 快速跟手。松手结算强制精确（预算 60s）。
    if (settle) {
        budget_ms = 60.0 * 1000.0;
    }
    const bool in_burst = !settle && (seek_coord_.last_consume_arrivals_ >= 2);
    // 【ISSUE-006】暂停态上一拍落点尚未交付（K 已显示、T 还在解码）时，本拍
    // 不再追精确 T，直接按关键帧落点走：K 会作为正常落点帧入队并立即
    // adoptSeekLandingClock，媒体钟/音频门控参考都锚在屏幕上真实显示的 K；
    // 否则会出现"画面 K、音频按请求目标起播"的整 GOP 错位（实测 1.5s+ 偏移）。
    // 连击/快速连按本来就用关键帧模式（can_trim=false），这里把"上一拍未收口"
    // 也并入同一判据，语义与既有 burst 一致。
    const bool landing_unsettled =
        was_paused && (prev_landing_pending ||
                       seek_coord_.seek_exact_target_.load(std::memory_order_relaxed) >= 0.0);
    // 【MNP_REL_SEEK / MNP_DRAG_PREVIEW】本拍用户显式选择关键帧落点：不裁到 T，
    // 也不补跳（need_settle_ 在 armTrimRegion 里同步抑制）。
    const bool req_keyframes =
        seek_coord_.seek_req_keyframes_.load(std::memory_order_relaxed);
    const bool can_trim = (video_stream_index_ >= 0) && !in_burst && !landing_unsettled &&
                          !req_keyframes;
    // 布防之前先发布本拍令牌：demuxer_.seek() 要跑几十毫秒，期间若有上一代
    // 落点帧到达，它必须拿到"本拍目标 + 本拍世代"才能参与判定。旧实现把
    // seek_landing_target_ 的写入放在 seek 之后、布防放在 seek 之前，上一代帧
    // 就在这段窗口里用旧目标消费掉本拍的一次性锚点（实测同毫秒出现两条
    // target=上一拍 的 seek_landing，最后一拍再无落点锚定）。
    seek_landing_target_.store(target_pts, std::memory_order_relaxed);
    seek_landing_pts_.store(-1.0, std::memory_order_relaxed);   // 上一拍 PTS 不得再直显
    seek_landing_gen_ = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    seek_coord_.armTrimRegion(target_pts, can_trim, budget_ms, frame_dur, req_keyframes);
    audio_decoder_.setTrimUntil(-1.0);
    seek_coord_.armAudioDecideAndDeadline(
        can_trim, budget_ms, seek_coord_.seek_gen_.load(std::memory_order_relaxed));
    // 【D5】暂停态精确 seek：允许把首个解码帧 K 先送显（不等 K→T 解码），
    // T 到达后再替换。只在"暂停 + 精确裁剪"下启用；播放态/关键帧模式保持原路径。
    {
        const bool k_two_stage = was_paused && can_trim;
        pause_k_deliver_.store(k_two_stage, std::memory_order_relaxed);
        pause_k_stage_.store(false, std::memory_order_relaxed);
        pause_k_shown_.store(false, std::memory_order_relaxed);
        pause_k_gen_.store(seek_landing_gen_, std::memory_order_relaxed);
        pause_k_pts_.store(-1.0, std::memory_order_relaxed);
        pause_k_req_ms_.store(seek_coord_.last_req_ms_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
        // 两段显示下上一拍的 K/T 已无意义（新 K 约 30ms 产出）：整队清掉，
        // 避免上一拍的落点帧排在队头、被上屏路径当"旧世代 T"丢弃后白等一拍。
        if (k_two_stage && video_queue_) {
            video_queue_->clear();
        }
    }
    // 【直播守卫】D1/D4/D6 的标记在直播路径布防即检查（只观测）。
    checkLiveSeekPollution("executeSeek.arm");

    if (seek_prof_enabled_) {
        seek_prof_.aseek0_us.store(seekProfNowUs());   // av_seek_frame 进入
    }
    // 【seek 时序台账】demux 线程真正落到容器层的 seek（含 settle 标志）
    {
        char extra[192];
        snprintf(extra, sizeof(extra), "kind=%s target=%.3f can_trim=%d budget_ms=%.0f mode=%s",
                 settle ? "release" : "throttle", target_pts, can_trim ? 1 : 0, budget_ms,
                 req_keyframes ? "keyframes" : "exact");
        seektrace::log("demux.seek.begin",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       extra);
    }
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
        // 【修改394a】原 2182-2187 六连 store 收进 rollbackOnSeekFailure（顺序不变）
        seek_coord_.rollbackOnSeekFailure();
        audio_decoder_.setTrimUntil(-1.0);
        if (!seek_coord_.seek_req_pending_.load()) {
            seek_coord_.seek_in_flight_.store(false);
        }
        return;
    }

    // 【A11】裁剪/决策布防已前移到 demuxer_.seek() 之前（见本函数前段）。

    // 【seek 音频断裂 2026-10-26】停掉输出并丢弃设备侧未播样本：片尾暂停后
    // seek，设备/队列里的结尾音频此前会先播出来（用户实测）。之后由下方
    // pause_.audio_start_gate_ 在 seek 后首个视频帧呈现时重新启动。
    audio_output_.flushDevice();
    audio_output_.invalidateAudioClock();
    last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】seek 新纪元起点

    // 刷新解码器（audio_decoder_.flush 请求化，audioDecodeLoop 消费执行）
    // 【修改395】keep_last_frame=true：保留 last_video_frame_——389b 的
    // renderOsdOnce 以它为"重画上一帧+控制栏"的底图，seek 连发时若随 flush
    // 清空，osd_once 只能合成"OSD+黑/残影"上屏，与新落点帧交替 ⇒ 画面一晃
    // 一晃（用户实测长按方向键复现，插桩证实：base=-1 圈穿插在每次 exec_done
    // 之后）。seek 不换内容，上一帧仍是有效底图；新落点帧 pop 时
    // rememberFrameForPause 自动替换。换轨/reopen/load 仍走默认清空。
    flush(true);
    if (seek_prof_enabled_) {
        seek_prof_.flush_ms.store(seekProfNowUs());   // 解码器已刷、时钟已重锚
    }

    // 【音画同步】seek 与起播/切轨同门控：新位置的音频等首个视频帧呈现后
    // 再起步，避免音频先跑（seek 首帧长尾时最明显）。纯音频文件无视频可等，
    // 不做门控（由下一音频帧直接启动）。
    pause_.audio_start_gate_ = (video_stream_index_ >= 0 && audio_stream_index_ >= 0 &&
                         audio_queue_ != nullptr);
    // 【D4】记录门控武装时刻：钉帧上限/诊断用它判断"门控已持续多久"。
    gate_armed_since_ms_.store(pause_.audio_start_gate_ ? mnpUiNowMs() : 0,
                               std::memory_order_relaxed);
    gated_first_audio_pts_ = AV_NOPTS_VALUE;
    gate_first_audio_ms_ = 0;
    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    audio_gate_arm_ms_.store(0, std::memory_order_relaxed);   // 【F2】重新武装计时
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    headless_gate_timeout_.store(false, std::memory_order_relaxed);
    // 【常开自诊断】记录本次 seek 请求：目标/上一落点/世代，门控改为布防
    diag::set_gate_armed(pause_.audio_start_gate_);
    diag::record(diag::kSeekReq, 0, 0,
                 seek_coord_.seek_target_time_.load(std::memory_order_relaxed),
                 last_seek_landing_sec_.load(std::memory_order_relaxed),
                 (double)seek_coord_.seek_gen_.load(std::memory_order_relaxed));
    if (pause_.audio_start_gate_) {
        diag::record(diag::kGateArm, 0, 0,
                     seek_coord_.seek_target_time_.load(std::memory_order_relaxed),
                     last_seek_landing_sec_.load(std::memory_order_relaxed),
                     getCurrentTime());
    }

    // 清除 EOF 标志
    eof_reached_ = false;
    pause_.eof_during_pause_ = false;
    seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);   // 【修改402·3b-C3】随迁
    seek_coord_.just_seeked_to_eof_.store(true, std::memory_order_relaxed);

    double duration = getDuration();
    constexpr double EOF_THRESHOLD = 1.0;
    if (target_pts >= duration - EOF_THRESHOLD) {
        seek_coord_.reached_eof_by_seek_.store(true, std::memory_order_relaxed);
    } else {
        seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);
    }

    seek_coord_.noteExecuteTarget(target_pts);   // 【修改394a】原 2288-2300（意图三连写 + 请求时刻）收进
    // 【修复】绝对媒体位置锚 = seek 目标（时钟从落点重新计时）；真正的落点
    // 由本世代落点帧经 adoptSeekLandingClock 校正，或由首个上屏帧兜底校正。
    clock_offset_.store(target_pts, std::memory_order_relaxed);
    clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // seek ⇒ 旧冻结秒作废（暂停中 seek 后恢复不得回拽）

    synchronizer_.resetAudioClock();

    // 【#236】把墙钟原点重锚到"seek 后第一帧"：
    // flush() 在 seek 前已清过原点，但 seek 要等 IO worker 停车/reopen 才执行，
    // 这段窗口里若有帧 present，渲染线程会把原点设成 seek 前的帧。原点只会在
    // 为 0 时被设置，不在这里再清一次，seek 后的相对时钟就会带着 seek 前的
    // 秒数。有音频流时 mediaClock 走设备/同步器，不读这个原点，清零无副作用。
    // 注：强制 abandon 用例的 5s 级 `video behind audio` 已判定为**旧会话脏包
    // 投递**（代次守卫 + 每连接 Input 已挡），不是本行修复的；反证撤掉本行
    // 时该用例仍同纪元。这里保留是因为它闭合的是上面这个真实的 present 窗口。
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 【修改389d】原子化

    is_seeking_ = false;
    checkSeekInvariants("executeSeek_end");
    seek_landing_pending_frame_ = true;   // 下一个入队的帧就是本拍落点
    // 兜底：本拍若一个落点帧都没产出（超时/裁剪放弃），首个可上屏帧也要
    // 把 clock_offset_ 锚到真实内容 PTS，不能让它停在请求目标。
    seek_first_frame_gen_.store(
        seek_coord_.seek_gen_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    if (seek_prof_enabled_) {
        seek_prof_armed_ = true;   // 自此之后的解码帧都属于本拍 seek
        // trim 内部拆分从这一刻起累计（读包/解码），landing 入队时停
        seek_prof_.trim_read_us.store(0);
        seek_prof_.trim_decode_us.store(0);
        seek_prof_.trim_pkts.store(0);
        seek_prof_.trim_frames.store(0);
        seek_prof_.trim_dec_nf_us.store(0);
        seek_prof_.trim_nf_calls.store(0);
    }
    pause_.paused_ = was_paused;
    // 【修改397】节流状态：本次执行等待落点帧产出（500ms 兜底由消费点强制）
    seek_landing_out_ = false;
    {
        struct timespec ts_e;
        clock_gettime(CLOCK_MONOTONIC, &ts_e);
        seek_exec_ms_ = ts_e.tv_sec * 1000 + ts_e.tv_nsec / 1000000;
    }
    // 连击时可能又有新请求在等：只在队列清空后才结束"seek 在途"状态
    if (!seek_coord_.seek_req_pending_.load()) {
        seek_coord_.seek_in_flight_.store(false);
    }

    // 【P4.4】SEEK 插件事件延后到渲染线程广播（on_event 契约=渲染线程回调）
    seek_coord_.noteSeekDone(target_pts);   // 【修改394a】done_target/flag 记账收进
}

// ===================================================================
// 【P4.2】reopen 链共用（断线重连 / ABR 切 variant 同款）：
// flush（清队列+刷解码器+时钟重锚）→ close → open(url) → 重建音视频解码器。
// 成功后统一复位首帧锚点/EOF/缓冲终点；clock_offset_ 归零（绝对位置由调用方
// 经 resume_position_（VOD 续播，首帧呈现后 seek）或直播回 live edge 恢复）。
// ===================================================================
bool AsyncPipeline::reopenAndRebuild(const std::string& url) {
    is_seeking_ = true;  // 短暂阻塞渲染消费（重建期间队列清空中途状态）
    flush();
    // 【任务D×P4.2 修复】worker 持有同一 AVFormatContext 做读——close 前
    // 必须停车（seek 路径 1510 行早有握手；ABR 切档/重连经本函数 reopen
    // 却漏了：worker 的 av_read_frame 读已释放上下文 = UAF/挂死。实测
    // verify_p4.2 ③降档后日志戛然而止、④重连失败——坏 ABR 信号曾掩盖
    // 此路径，信号修复后切换路径首次真实执行即暴露）。停车超时 → 抛弃
    // （abort 打断在途读，旧线程读返回后自行退出，不触达旧上下文）。
    bool worker_was_active = io_worker_active_;
    if (worker_was_active) {
        if (io_worker_->pauseForSeek(2000)) {
            // park 成功 → 必须 stop 旧线程：停泊的线程 running_ 仍为 true，
            // 直接 start() 会早退（不建新线程，"restarted" 是假象）→ 无人
            // 读包 → pop 超时落入错误分支 → 陈旧 EOF 触发虚假重连链直至
            // 播放结束（verify_p4.2 ③切换后仅 3 个同步样本即此）
            io_worker_->stop();
            std::cout << "[IoWorker] stopped for reopen (park ok)" << "\n";
        } else {
            io_worker_->abandon();
            io_worker_ = std::make_shared<jishi::pipeline::IoWorker>();
            std::cout << "[IoWorker] park timeout in reopen -> abandon worker"
                      << "\n";
            // 旧读线程仍持有本会话的连接（Demuxer::Input 共享所有权），
            // 随后的 close()+open() 只换掉 Demuxer 上的引用（#236 复核）。
        }
        io_worker_active_ = false;
    }
    demuxer_.close();

    bool ok = false;
    if (demuxer_.open(url)) {
        jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
        AVFormatContext* fmt = sess.fmt;
        if (fmt && video_decoder_.init(video_stream_index_, fmt)) {
            if (audio_stream_index_ < 0 || audio_decoder_.init(audio_stream_index_, fmt)) {
                ok = true;
            }
        }
    }

    if (ok) {
        eof_reached_ = false;
        clock_offset_.store(0.0, std::memory_order_relaxed);
        clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // 重开/重连 ⇒ 旧冻结秒作废
        // 【#120】重连重建了音频解码器：实际 tempo 随之重取整
        display_tempo_ = audio_decoder_.appliedTempo();
        first_video_pts_ = AV_NOPTS_VALUE;
        first_audio_pts_ = AV_NOPTS_VALUE;
        video_baseline_has_audio_ = false;
        video_wait_audio_frames_ = 0;
        audio_output_.invalidateAudioClock();  // 【音频时钟】新流/重连后计数从零起算
        demux_buffered_pts_.store(AV_NOPTS_VALUE);
        // 【任务D】新上下文配新 worker（被抛弃的旧线程自行退出；停车握手
        // 已清空缓冲队列——seek 52 修复语义在此复用）
        if (io_worker_wanted_ && worker_was_active) {
            io_worker_->start(&demuxer_);
            io_worker_active_ = true;
            std::cout << "[IoWorker] restarted after reopen" << "\n";
        }
    }
    is_seeking_ = false;
    return ok;
}

void AsyncPipeline::reconnectLiveStream() {
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!rlog_.active) {           // 新一轮断流：复位聚合状态
        rlog_ = ReconnectLog{};
        rlog_.active = true;
        // 断流起点取"本轮第一次真实读失败"，而非本次重连触发时刻：
        // 失败累积到阈值要 2s+，从触发算会把总时长少报一截。
        rlog_.start_ms = first_read_fail_ms_ > 0 ? first_read_fail_ms_ : now_ms;
        rlog_.last_summary_ms = now_ms;
    }

    // 【架构债抽取①】预算判定委托 net_（语义不变：真实 open 尝试才计数）
    if (net_.budgetExhausted()) {
        if (!rlog_.gave_up) {
            rlog_.gave_up = true;
            std::cout << "[Net] net.reconnect state=giveup attempts="
                      << net_.attempts() << " probe_fail=" << rlog_.probe_fail
                      << " outage_ms=" << (now_ms - rlog_.start_ms)
                      << " -> end playback" << "\n";
        }
        rlog_.active = false;
        showOsd("重连失败，播放结束", 3000, 1);
        eof_reached_ = true;
        return;
    }

    // 【修改45】TCP 预探测门禁（拒绝型长断连根治·重连路径）：探测目标 =
    // 原始 manifest/清单 URL（DASH 的 hls_open_url_ 是本地改写 mpd，探测其
    // 无意义；lavf 内部拉的段与 manifest 同 host:port）。拒绝/超时 → 跳过
    // 本次重连且不消耗预算（预算语义 = 真实 open 尝试），demuxLoop 2s 节流
    // 后再次触发 → 服务器恢复前无限等待，恢复后正常重连。
    // 日志：同目标同原因只打首条，之后每 30s 一条摘要（suppressed=N）；
    // 原因变化（拒绝/超时/不可达）立即打——不许再合并成 "refused/timeout"。
    {
        const std::string& probe_url =
            hls_is_dash_ ? source_url_
                         : (!hls_open_url_.empty() ? hls_open_url_ : source_url_);
        std::string host;
        int port = 0;
        if (jishi::core::Demuxer::parseHttpHost(probe_url, &host, &port)) {
            // 探测最小间隔：读失败分支每 5ms 触发一次重连，若每次都做 TCP
            // 探测，拒绝型故障（ECONNREFUSED 立即返回）会空转成 ~90 次/秒。
            // 默认 500ms 才真正探测一次；0 = 关闭（回退旧行为）。开关只改
            // 探测频率，不改重试次数、节流间隔与预算语义。
            // 【M2】参数在构造期读一次（probe_min_interval_ms_），热路径不再 getenv。
            const int probe_interval_ms = probe_min_interval_ms_;
            if (probe_interval_ms > 0 && rlog_.last_probe_ms > 0 &&
                now_ms - rlog_.last_probe_ms < probe_interval_ms) {
                return;   // 间隔未到：本轮不探测、也不做真实 open（不耗预算）
            }
            rlog_.last_probe_ms = now_ms;
            const jishi::core::Demuxer::TcpProbe pr =
                jishi::core::Demuxer::probeTcp(host, port, 1000);
            if (!pr.ok) {
                ++rlog_.probe_fail;
                const bool changed = (rlog_.last_reason != pr.reason);
                if (changed || now_ms - rlog_.last_summary_ms >= 30000) {
                    const int suppressed = rlog_.suppressed;
                    rlog_.last_reason = pr.reason;
                    rlog_.last_summary_ms = now_ms;
                    rlog_.suppressed = 0;
                    std::cout << "[Net] net.reconnect state=waiting host=" << host
                              << " port=" << port << " reason=" << pr.reason
                              << " elapsed_ms=" << pr.elapsed_ms
                              << " probe_fail=" << rlog_.probe_fail
                              << " suppressed=" << suppressed
                              << " next_retry_ms=2000" << "\n";
                } else {
                    ++rlog_.suppressed;
                }
                return;
            }
        }
    }

    net_.noteAttemptStarted();   // 真实 open 尝试才计数（TCP 预探测失败路径已提前 return）
    // 日志里不带完整地址：IPTV 常把账号/令牌放在查询串里，info 级不该原样落盘。
    std::string log_url = source_url_;
    const size_t url_cut = log_url.find_first_of("?#");
    if (url_cut != std::string::npos) log_url = log_url.substr(0, url_cut) + "?<redacted>";
    std::cout << "[Net] net.reconnect state=attempt n=" << net_.attempts()
              << " max=" << net_.config().max_attempts
              << " url=" << log_url << "\n";
    showOsd("网络中断，重连中...", 2000, 1);

    // 【P4.2】断线前位置（VOD 续播目标；直播流丢弃）
    double abs_before = reconnect_resume_pos_;

    // 【P4.2】ABR 激活时重连当前 variant 的媒体清单（source_url_ 是 master，
    // 直连会让 lavf 自行选档脱离 ABR 控制）
    const std::string& url = !hls_open_url_.empty() ? hls_open_url_ : source_url_;
    if (reopenAndRebuild(url)) {
        const int attempts = net_.attempts();
        net_.noteAttemptSucceeded();   // 【架构债抽取①】预算归零
        reconnect_resume_pos_ = 0.0;  // 一轮断线结束，清除续播目标
        // 【P4.2】VOD 续播：非直播 → 首帧后 seek 回断线位置。
        // 不强制关键帧索引前置：HTTP 源可能无索引，seek 自身失败会记日志，
        // 播放器继续从头播（不中断）
        std::string resume_note = "live";
        if (!is_live_stream_ &&
            abs_before > 1.0 && getDuration() > abs_before + 1.0) {
            resume_position_ = abs_before;
            resume_note = std::to_string(abs_before);
        }
        showOsd("重连成功", 1500, 1);
        // 恢复收尾行：尝试次数 + 断流总时长（本轮首次读失败起算）+ 恢复目标。
        // 用户此前只能靠"日志不刷了"推断恢复成功，本行是唯一可判据的闭环证据。
        std::cout << "[Net] net.reconnect state=ok attempts=" << attempts
                  << " probe_fail=" << rlog_.probe_fail
                  << " outage_ms=" << (now_ms - rlog_.start_ms)
                  << " resume=" << resume_note << "\n";
        // 【任务D】重连出的是新 AVFormatContext → 重启 IO worker
        // （旧 worker 若已被抛弃，此处重新上岗；否则会永久回退直读）
        if (io_worker_wanted_ && !io_worker_active_) {
            io_worker_->start(&demuxer_);
            io_worker_active_ = true;
            std::cout << "[IoWorker] restarted after reconnect" << "\n";
        }
        rlog_ = ReconnectLog{};   // 本轮闭环：聚合状态归零
    } else {
        std::cout << "[Net] net.reconnect state=failed n=" << net_.attempts()
                  << " max=" << net_.config().max_attempts << "\n";
    }
}

// ===================================================================
// 【P4.2】ABR 切档：借 reopen 链换 variant 媒体清单。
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
    std::cout << "[ABR] abr.switch source=" << abr_src
              << " dir=" << (up ? "up" : "down")
              << " from=" << hls_cur_ << " to=" << target
              << " width=" << v.width << " height=" << v.height
              << " kbps=" << (long)(v.bandwidth / 1000) << "\n";

    double abs_before = 0.0;
    if (!is_live_stream_) {
        abs_before = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
    }

    // 【修改45】DASH：缓存 body 改写为仅含目标 Representation 的临时 mpd 重开；
    // HLS：直接 open 目标 variant 媒体清单
    std::string open_target;
    if (hls_is_dash_) {
        std::string rewritten;
        if (!jishi::pipeline::DashAbr::rewriteMpd(dash_mpd_body_, dash_reps_, target,
                                                  source_url_, rewritten) ||
            dash_mpd_path_.empty()) {
            std::cout << "[ABR] abr.switch_fail source=" << abr_src
                      << " reason=mpd_rewrite from=" << hls_cur_ << "\n";
            abr_.setIdx(hls_cur_);
            return;
        }
        FILE* f = fopen(dash_mpd_path_.c_str(), "wb");
        if (!f) {
            std::cout << "[ABR] abr.switch_fail source=" << abr_src
                      << " reason=mpd_write from=" << hls_cur_ << "\n";
            abr_.setIdx(hls_cur_);
            return;
        }
        fwrite(rewritten.data(), 1, rewritten.size(), f);
        fclose(f);
        open_target = dash_mpd_path_;
    } else {
        open_target = v.uri;
    }

    if (reopenAndRebuild(open_target)) {
        hls_cur_ = target;
        hls_open_url_ = open_target;
        abr_.setIdx(target);
        if (!is_live_stream_ && abs_before > 1.0 &&
            getDuration() > abs_before + 1.0) {
            resume_position_ = abs_before;
        }
        char osd[128];
        if (up) {
            snprintf(osd, sizeof(osd), "网络良好，已切换至 %dp", v.height);
        } else {
            snprintf(osd, sizeof(osd), "网络较慢，已切换至 %dp", v.height);
        }
        showOsd(osd, 2000, 1);
    } else {
        std::cout << "[ABR] abr.switch_fail source=" << abr_src
                  << " reason=reopen from=" << hls_cur_ << "\n";
        abr_.setIdx(hls_cur_);  // 决策已推进内部 idx_，执行失败须回滚
    }
}

// 【P4.2】ABR 5s 窗口结算：lead（缓冲领先秒数）+ stall（慢读占比）→ 决策执行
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

    double duration = fmt_ctx->duration / AV_TIME_BASE;
    if (duration <= 0 || duration > 3600 * 24) {
        is_live_stream_ = true;
        MNP_LOGI_OUT("Pipeline",
                     "live.state live=1 boundary=duration_unknown_or_over_24h");
    } else {
        MNP_LOGI_OUT("Pipeline",
                     "live.state live=0 boundary=duration_known");
    }
}

// ===================================================================
// 线程方法
// ===================================================================

// ===================================================================
// 【P2.5b】去隔行（blend 线性混合起步版）
// dst[y] = (src[y-1] + src[y+1] + 1) / 2（y±1 同场，输出行无对场污染 →
// 消除梳状伪影，垂直分辨率折半）。边界行保持原样。
// 高位深（10-bit）按 uint16 采样均值；NV12/P010 交错色度面按分量数处理。
// ===================================================================
void AsyncPipeline::deinterlaceBlendFrame(AVFrame* f) {
    if (deint_mode_ == 0) {
        return;
    }

    // HW 帧（CUDA/D3D11 interop 直通）不支持 CPU 域混合，跳过
    //（【蓝图 P 项】补 D3D11：data[0] 是 D3D11 纹理指针，CPU 域混合会写坏）
    if (f->format == AV_PIX_FMT_CUDA || f->format == AV_PIX_FMT_D3D11 ||
        f->format == AV_PIX_FMT_D3D11VA_VLD) {
        if (!deint_logged_) {
            deint_logged_ = true;
            printf("[Pipeline] interlaced source detected but HW frame path -> deint skipped\n");
        }
        return;
    }

    if (!deint_logged_) {
        deint_logged_ = true;
        printf("[Pipeline] interlaced source detected (tff=%d) -> blend deinterlace\n",
               (int)((f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0));
    }

    const AVPixFmtDescriptor* desc =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    if (!desc) {
        return;
    }
    const int step = desc->comp[0].step;  // 字节/采样（1=8bit, 2=10bit）

    for (int p = 0; p < 4 && f->data[p]; p++) {
        int comps = 0;
        for (int c = 0; c < desc->nb_components; c++) {
            if (desc->comp[c].plane == p) comps++;
        }
        if (comps == 0) {
            continue;
        }
        const int cw = (p == 0) ? f->width : (f->width + 1) >> desc->log2_chroma_w;
        const int ch = (p == 0) ? f->height : (f->height + 1) >> desc->log2_chroma_h;
        const size_t row_bytes = (size_t)cw * step * comps;
        if (ch < 3 || f->linesize[p] <= 0) {
            continue;
        }

        std::vector<uint8_t> prev(row_bytes);
        std::vector<uint8_t> cur(row_bytes);
        std::memcpy(prev.data(), f->data[p], row_bytes);  // orig row 0
        for (int y = 1; y < ch - 1; y++) {
            uint8_t* dst = f->data[p] + (size_t)y * f->linesize[p];
            const uint8_t* nxt = f->data[p] + (size_t)(y + 1) * f->linesize[p];
            std::memcpy(cur.data(), dst, row_bytes);  // 保存 orig row y
            if (step == 1) {
                for (int x = 0; x < (int)row_bytes; x++) {
                    dst[x] = (uint8_t)((prev[x] + nxt[x] + 1) >> 1);
                }
            } else {
                const uint16_t* a = (const uint16_t*)prev.data();
                const uint16_t* c2 = (const uint16_t*)nxt;
                uint16_t* o = (uint16_t*)dst;
                for (int x = 0; x < (int)(row_bytes / 2); x++) {
                    o[x] = (uint16_t)((a[x] + c2[x] + 1) >> 1);
                }
            }
            std::memcpy(prev.data(), cur.data(), row_bytes);
        }
    }
}

// =====================================================================
// 【解码路径可观测 2026-10-21】首帧落地打一行结论：解码 / 帧落在哪儿 / 传输 / 渲染
// 四个量分开说，并带上实际干活那块卡的名字。
//
// 为什么必须有这一行（三条都是实测踩出来的误判）：
//   ① FFmpeg hevc 的三行 "Invalid setup for format dxva2_vld" / "Invalid pixfmt for
//      hwaccel!" / "Failed setup for format d3d11va_vld" 是**候选顺序噪声**——同一片源
//      在"零拷贝硬解完全正常"的那次运行里照样打了 3 次，所以它既不能证明也不能否证
//      硬解；外部仅凭这三行就判过一次"实际跑的是 CPU 软解"。
//   ② load 阶段的 "D3D11 transfer mode: 0 (SYNC-CPU)" 是**占位值**：hw_frames_ctx 要
//      首帧才挂载、sw_format 当时读不到（实测 sf=-1），真正的升级发生在
//      postProcessHwFrame（同一份日志第 46 行报 0、第 52 行重判 mode 2）。
//   ③ "解码在不在 GPU" 与 "帧最后落在哪儿" 是两件事：D3D11VA 硬解 + 同步 DtoH 之后，
//      渲染侧拿到的也是内存里的 p010le，日志与软解几乎同形，而代价差一个量级
//      （同一文件实测：零拷贝 6.7ms/帧、DtoH 43.2ms/帧、MNP_NO_HW=1 纯 CPU 解码 3.5~4.2ms）。
// 适配器名优先取**解码侧**（D3D11 → DXGI 适配器，含厂商 id），取不到再退回显示侧
// （GL_RENDERER），这样 "Intel/AMD/NVIDIA" 说的是真在干活的那块卡。
// =====================================================================
void AsyncPipeline::logDecodePathOnce(const AVFrame* f) {
    if (!f) return;

    const bool hwdec = video_decoder_.isHardwareDecoding();
    // 【#90 修改208】"在不在硬解"由帧说话，不由"设备建成功了"说话：profile 硬件不支持时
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

    // 【修改324】路径签名：首帧之后 sink 挂接/传输模式变化都要重报一次。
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

    // 【R-P1】渲染侧描述与适配器名都改走接口（原来直取 GL 私件）
    const bool gpu_render = renderer_.gpuPathActive();
    // 【R-P2b】渲染侧措辞必须区分两个 GPU 后端，否则"GL 硬件合成"这句在
    // D3D11 路径上是假的（而这条日志正是外部判断"到底谁在画"的依据）
    // headless（嵌入式）引擎自己**不画**：帧由宿主的 GL 上下文绘制。旧措辞
    // 把"引擎没有渲染器"写成"软件SDL"，与宿主实际走的硬件合成相反。
    const char* render = headless_
                             ? (sink_state == 1 ? "宿主GL(零拷贝共享纹理)"
                                : sink_state == 2 ? "宿主GL(CPU 上传合成)"
                                                  : "宿主GL(待挂接)")
                         : renderer_.usingD3D11() ? "D3D11(硬件合成，与解码同 API)"
                         : gpu_render ? "GL(硬件合成)"
                                      : "软件SDL(CPU 缩放+位图合成)";

    std::string adapter = video_decoder_.hwAdapterName();
    bool adapter_from_gl = false;
    if (adapter.empty() && gpu_render) {
        const std::string glname = renderer_.gpuRendererName();
        if (!glname.empty()) { adapter = glname; adapter_from_gl = true; }
    }
    if (adapter.empty() && headless_ && have_host) {
        adapter = host_name;
        adapter_from_gl = true;
    }
    if (adapter.empty()) adapter = hwdec ? "(未取到)" : "CPU";

    // 措辞前缀必须是"硬件"或"软件"：bench/hh_judge.py 用 `解码=(硬件|软件)` 抽这一格，
    // 造一个新前缀会让对打采样器静默读不到证据。
    const std::string hw_name = jishi::core::hwBackendName(video_decoder_.getActiveHwBackend());
    const std::string dec_desc = !hw_used
        ? (hwdec ? std::string("软件(CPU)·请求过 ") + hw_name + "（hwaccel 初始化失败，帧无 hw_frames_ctx）"
                 : std::string("软件(CPU)"))
        : std::string("硬件 ") + hw_name;

    std::cout << (first ? "[Decoder] 结论 · " : "[Decoder] 路径更新 · ")
              << "解码=" << dec_desc
              << " · " << (first ? "首帧在" : "帧在") << (frame_on_gpu ? "显存" : "内存")
              << " · 传输=" << xfer
              << " · 渲染=" << render
              << " · 适配器=" << adapter
              << (adapter_from_gl ? "(取自显示侧 GL)" : "") << "\n";

    // 只在"硬解但帧被搬回 CPU"时补一句——这句话的价值就是拦住
    // "看到内存帧就说是软解"这个误读；措辞不再顺带断言渲染方式（那是另一个轴）。
    // 【#90】条件从 hwdec 换成 hw_used：软件出帧的会话根本没有"回拷"这回事，
    // 原来那句"这**不是软解**"在 h264 High 4:4:4 上恰好把结论说反了。
    if (hw_used && !frame_on_gpu) {
        MNP_LOGD_STREAM_OUT("Decoder", "提示：解码在 GPU，帧已回拷到 CPU（传输=" << xfer
                        << "）——这**不是软解**；要看真软解用 MNP_NO_HW=1");
    }

    // 【#41 T2】解码表面账：修改120 曾把"972MB 里有多少是帧表面"当成未解之谜，
    // 修改122 用换适配器证明大头确实是共享表面，但"到底几张、每张多大"仍没人报过。
    // 这里给的是 FFmpeg 自己认账的数字（initial_pool_size + sw_format），
    // 不是从 RSS 反推的估计。
    // 说明：不查 ID3D11Texture2D 的 ArraySize——那要把 d3d11.h 拉进这个 TU
    // （M_E/M_PI 宏冲突的老坑，见修改119），而 initial_pool_size 就是池的表面张数。
    if (f->hw_frames_ctx) {
        const AVHWFramesContext* ft =
            reinterpret_cast<const AVHWFramesContext*>(f->hw_frames_ctx->data);
        // 【修改350】D3D11VA 静态表面池是有限的（实测 720×576 H.264：24 张）。
        // 消费端被模态拖动卡住时，输出队列会一路灌到默认 30 张，把池占满 ⇒
        // avcodec_receive/send 报 "Static surface pool size exceeded"，连错 5 次
        // 被当成硬解坏档永久降软解。队列上限按池容量收紧（pool/3，3~20），
        // 给 DPB 与渲染端在途帧留出余额。
        if (hw_used && ft->initial_pool_size > 0 &&
            hw_pool_cap_applied_ != ft->initial_pool_size) {
            const size_t cap = (size_t)std::max(3, std::min(20, ft->initial_pool_size / 3));
            if (video_queue_ && (video_queue_->capacity() > cap ||
                                 queue_capacity_max_ > (int)cap)) {
                video_queue_->setCapacity(cap);
                queue_capacity_max_ = (int)cap;
                queue_capacity_target_ = (int)cap;
                MNP_LOGD_STREAM_OUT("MEM", "静态表面池 " << ft->initial_pool_size
                                << " 张 ⇒ 视频队列上限 " << cap
                                << "（防消费端卡顿时池耗尽被判软解）");
            }
            hw_pool_cap_applied_ = ft->initial_pool_size;
        }
        // 一张表面的真实字节数必须走 av_image_get_buffer_size（按色度子采样与对齐算）。
        // 第一版在这里把 comp[p].depth 直接相加，P010 算出 3.75 B/px（真值 3 B/px）
        // ⇒ 4K 池被高估 25% ——正是会被写进结论的那种数字。
        const int bytes = av_image_get_buffer_size(ft->sw_format, ft->width, ft->height, 1);
        const int pool = ft->initial_pool_size > 0 ? ft->initial_pool_size : 0;
        const double bpp = (bytes > 0 && ft->width > 0 && ft->height > 0)
            ? static_cast<double>(bytes) / (ft->width * (double)ft->height) : 0.0;
        MNP_LOGD_OUT("MEM", "解码表面 pool_size=%d %dx%d fmt=%s sw=%s bpp=%.2f"
                    " ⇒ 单张=%.1fMB 合计=%.1fMB\n",
                    pool, ft->width, ft->height,
                    av_get_pix_fmt_name(ft->format) ? av_get_pix_fmt_name(ft->format) : "?",
                    av_get_pix_fmt_name(ft->sw_format) ? av_get_pix_fmt_name(ft->sw_format) : "?",
                    bpp, (bytes > 0 ? bytes : 0) / 1048576.0,
                    (bytes > 0 ? bytes : 0) * (double)pool / 1048576.0);
    } else {
        MNP_LOGD_OUT("MEM", "解码表面：无 hw_frames_ctx（软解，帧在普通内存）");
    }
}

// 【反证钩子 MNP_FF_DIAG_STARVED=1】造出"没有数据可画"的**真实形状**：解出来的帧
// 就地丢弃，于是 video_q 恒 0、包队列也永远堆不满 ⇒ [FIRSTFRAME] 若开口只可能是
// shape=starved，而看门狗**不得**声明停摆。
// 为什么需要它，而不是用限速 HTTP 当这一臂：实测（bench/http_range_server.py 全局限速
// 2000 B/s，curl 侧确证只有 ~5.4 KB/s）下，MPEG-TS/HLS 是**渐进解码**的，首帧照样在 3s 内
// 落地——那条路根本拖不到 8s，拿它当判据的对照等于什么都没对照（修改160 的可达性教训
// 反过来用：先证明这个场景能被造出来，再让它去当判据）。
// 为什么必须"造条件"而不是"强制不打印"：强制压住那两行只会让绿灯变成另一种不可信。
bool ffDiagStarved() {
    static int cached = -1;
    if (cached < 0) cached = mnp_env("MNP_FF_DIAG_STARVED") ? 1 : 0;
    return cached == 1;
}

// demuxLoop 的 seek/结算消费段（原样搬出）：请求消费 + 松手结算 + 暂停态/
// 正在 seek 的等待。返回 true 表示本拍已消费请求，调用方应 continue。
bool AsyncPipeline::handleSeekRequest(
    const std::function<void(double, bool)>& runSeekOnDemuxThread) {
    // 【缺陷修复】SEEK 请求消费：demuxer_.seek（av_seek_frame）只允许在
    // 本线程执行（与 av_read_frame 串行），渲染线程的 seek() 仅投递请求。
    // 连击合并：consume 后 continue 回顶部，可连续执行多次连击合并。
    // 【修改397】消费节流：上次 executeSeek 的落点帧尚未入队时推迟消费
    //（pending 保持，target 由后续拍覆盖为最新意图；demux 继续解码当前
    // 落点），落点帧产出（或 500ms 兜底）后才执行下一跳——节拍=落点帧
    // 产出周期，保证 12s 真实节奏长按下每个执行节拍必有一帧上屏，不再
    // 出现"每拍 flush、K 帧永远解不完、队列恒空画面定格"。
    if (seek_coord_.seek_req_pending_.load()) {
        bool consume_now = seek_landing_out_;
        // 【修改399】暂停态按"已上屏"计数节流（不是"已入队"）：暂停时没有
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
    // 【修改394a】pending 判定/取目标/清 pending 收进 takePendingRequest
    //（读序不变：load 判定 → 读目标 → 清 pending）
    double t = 0.0;
    if (seek_coord_.takePendingRequest(&t)) {
        if (seek_prof_enabled_) {
            // 【2026-11-06 控制面取证】归因：请求被看见前，本线程停在哪个阻塞点
            seek_prof_.req_phase.store(demux_phase_.load(std::memory_order_relaxed));
            seek_prof_.consume_ms.store(seekProfNowUs());   // demux 线程收到请求
        }
        // 【R4 取证】请求投递 → demux 循环真正能执行 av_seek_frame 的**排队时长**。
        // 这一个数就是 IO worker 的全部意义：直读路径必须等在途 av_read_frame 返回
        // （网络源可达 rw_timeout 量级），worker 路径先与读线程做停车握手。
        // 不含解码与重新取流——那些混在"[Seek] first frame"里，分不出是谁的成本。
        const long long post_ms = seek_coord_.takeQueuedPostMs();   // 【修改394a】随迁
        if (post_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const long long waited = (ts.tv_sec * 1000 + ts.tv_nsec / 1000000) - post_ms;
            std::cout << "[Demuxer] demux.seek_queued wait_ms=" << waited
                      << " io_worker=" << (io_worker_active_ ? "on" : "off")
                      << "\n";
        }
        runSeekOnDemuxThread(t, /*settle=*/false);
        return true;
    }   // takePendingRequest
        }   // 【修改397】consume_now
    }   // 【修改397】pending && 节流判定

    // 【修改398】松手结算消费：keyup 之后补一次精确 seek 到累积目标。
    // 前提（全部满足才执行）：
    //   · 没有更新的 seek 请求在等 —— 否则先执行那一拍（连击还在继续）；
    //   · 不处于 executeSeek 中；
    //   · 上一拍落点帧已入队（沿用 397 的节流口径）或 500ms 兜底；
    //   · takeSettleRequest 的静默窗/seq 快照判定通过（滤掉 X11 伪 keyup）。
    if (seek_coord_.settle_req_pending_.load()) {
        struct timespec ts_settle;
        clock_gettime(CLOCK_MONOTONIC, &ts_settle);
        const long long now_settle =
            ts_settle.tv_sec * 1000LL + ts_settle.tv_nsec / 1000000LL;
        bool ready =
            !seek_coord_.seek_req_pending_.load() && !is_seeking_ &&
            (seek_landing_out_ || (now_settle - seek_exec_ms_ >= 500));
        // 【修改399】暂停态结算同样等上一拍落点帧被弹出，避免结算的 clear
        // 把用户还没看到的最后一拍丢掉（500ms 兜底照旧）。
        if (ready && pause_.paused_.load() &&
            now_settle - seek_exec_ms_ < 500) {
            ready = paused_seek_shown_.load(std::memory_order_relaxed) >
                    paused_shown_at_exec_;
            // 【D5】暂停态两段显示：K 已上屏不等于落点已到位。结算会再执行一次
            // executeSeek（清队列重解），若在 T 到达前发生，用户会看到 K 之后
            // 又重新走一遍 K→T。等 T 替换完成（pause_k_stage_ 清零）或精确目标
            // 已被取消/清零（裁剪放弃）后，才允许结算。
            if (ready && pause_k_stage_.load(std::memory_order_relaxed) &&
                seek_coord_.seek_exact_target_.load(std::memory_order_relaxed) >= 0.0) {
                ready = false;
            }
        }
        if (ready) {
            double t_settle = 0.0;
            if (seek_coord_.takeSettleRequest(&t_settle, now_settle)) {
                std::cout << "[Seek] settle -> " << std::fixed
                          << std::setprecision(3) << t_settle << "\n";
                // 【直播守卫】D2 的结算消费点（只观测）。
                checkLiveSeekPollution("settle.consume");
                runSeekOnDemuxThread(t_settle, /*settle=*/true);
                return true;
            }
        }
    }

    // 【修改307】例外：暂停态 seek 的落点帧还要解码入队（恰好一帧），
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
    // 【任务D】IO worker：阻塞读在独立线程（可抛弃），本循环只取包。
    // 未启用（MNP_IOWORKER=0 / 无 worker）时回退直读，语义不变。
    // 【P4.2】ABR 信号采集：read 耗时（阻塞 >100ms 记慢读 = 网络供血不足）
    auto read_start = std::chrono::steady_clock::now();
    bool read_ok;
    bool worker_timeout = false;   // 【修改313】worker 队列空 50ms ≠ 读失败
    demux_phase_.store(kDemuxPhasePop, std::memory_order_relaxed);
    if (io_worker_active_) {
        int wret = 0;
        read_ok = io_worker_->pop(pkt, 50, &wret);
        if (!read_ok) {
            if (wret != 0) {
                // 错误/EOF 记录：同步到 Demuxer 的错误码语义（供下方判定）
                demuxer_.setLastReadRet(wret);
            } else {
                worker_timeout = true;
            }
        }
    } else {
        read_ok = demuxer_.read(pkt);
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
    result.read_ms = read_ms;
    return result;
}

// demuxLoop 的读失败段（原样搬出）：worker 超时重试、真 EOF 置位、网络源
// 断流重连。所有分支都只 sleep 后回到循环顶部（原 continue 改 return）。
void AsyncPipeline::handleEofOrFailure(bool worker_timeout) {
    // 【修改313】pop 超时不是读失败：worker 还在读，只是 50ms 内没交出包
    // （seek 停车清队后、drvfs 慢读时很常见）。旧代码这时仍去看
    // lastReadRet()——那是**上一次**的真实错误码，于是"真 EOF 之后 seek
    // 回中段 + 撞上一次 pop 超时"就会被再次判成 EOF：暂停态落点帧不再
    // 显示，一按播放立刻 "natural EOF" 且 pause_.paused_ 被置回 ⇒ 永久无声无画
    // （实测：seek 回 4383.6s，16s 后 play → 立即 EOF 冻结）。
    if (worker_timeout) {
        // 【2026-11-06 控制面取证】trim 窗口内 worker 是否供不上（预读空转）
        if (seek_prof_enabled_ && seek_prof_armed_) {
            seek_prof_.trim_pop_timeouts.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return;
    }
    // 记录本轮连续读失败起点（断流总时长从这一拍算起）
    if (first_read_fail_ms_ == 0) {
        first_read_fail_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // 【修复】只有真正的 EOF 才置位 eof_reached_；瞬时 IO 错误（drvfs 抖动等）
    // 仅记录重试，否则 eof_reached_ 被永久置位 → 队列耗尽后误判播放结束
    // 【P4.2】网络源假 EOF 防护：lavf hls 在内建重试耗尽后把 IO 失败
    // （断连/拒绝，日志 "Failed to open segment"）转成 AVERROR_EOF 上抛，
    // 并非真播放结束。直播源无真 EOF 一律按断连处理；VOD 以播放位置
    // 达时长-1.5s 佐证真结束，未达即按断连立即重连（续播回断点）。
    // 仅对已打开的上下文判定：重连失败后 ctx 为空且 last_read_ret_
    // 残留 EOF，若走捷径会让 5 次重连预算秒级耗尽 → 落回 2s 节流计数
    if (demuxer_.hasInput() &&
        demuxer_.lastReadRet() == AVERROR_EOF) {
        bool fake_eof = is_network_source_;
        if (fake_eof && !is_live_stream_) {
            double pos = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
            double dur = getDuration();
            fake_eof = !(dur > 0 && pos >= dur - 1.5);
        }
        if (fake_eof) {
            // 【架构债抽取①】直达重连阈值（判定迁入 net_）
            net_.forceFailureThreshold();
        } else {
            eof_reached_ = true;
            // 【修改307】落点在 EOF 附近：一次放行收口，避免暂停态
            // 下 demux 对 EOF 空转
            pause_.paused_seek_frame_pending_.store(false);
            pause_.paused_seek_decode_one_.store(false);
        }
    }
    // 【P4】网络韧性：网络源连续读失败达阈值（2s）→ 重连
    // 【架构债抽取①】节流判定委托 net_.onReadFailure()
    if (net_.onReadFailure(is_network_source_) ==
        jishi::pipeline::NetworkResilience::Action::Reconnect) {
        // 【P4.2】每轮断线只捕获一次断线位置（后续尝试的 flush 会
        // 清零墙钟原点，重复捕获会读到 0）
        if (net_.isFirstAttempt()) {
            reconnect_resume_pos_ = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
        }
        reconnectLiveStream();
    }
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
    constexpr size_t kVPendingCap = 64;

    // 【P2.3】解码吞吐窗口计量：帧线程解码的真实成本发生在线程池而非
    // decode() 调用（积压返回占 88% 会稀释按调用计量），窗口法测
    // "解码忙碌时间/产出帧数" = 饱和时每帧成本，对同步/异步解码均鲁棒
    double decode_busy_ms = 0.0;
    int decode_frames = 0;
    auto window_start = std::chrono::steady_clock::now();

    // 【修改398】demux 线程内执行一次 seek 的公共收尾（原 pending 分支原样抽出）：
    // 五个 EOF/暂停标志复位 + IO worker 停车握手 + executeSeek + 恢复 worker。
    // 只在本线程调用；settle=true 只影响 executeSeek 的精确预算与连击判定。
    auto runSeekOnDemuxThread = [this](double t, bool settle) {
        // 【片尾重播竞态 2026-10-26】seek 一旦被受理，旧 EOF 状态立即失效。
        // 从消费请求到 executeSeek 真正清 EOF 之间还有 IO worker 停车
        //（实测 11~16ms）窗口；渲染循环若在此刻看到 eof+空队列，会先走
        // 自然 EOF 把管线收掉，重播落在 0 却保持暂停。
        eof_reached_ = false;
        pause_.eof_during_pause_ = false;
        seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);   // 【修改402·3b-C3】随迁
        seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);
        // 【任务D】seek 前与 IO worker 停车握手（中断并丢弃在途读）：
        // 握手成功 → worker 挂起，本线程安全执行 av_seek_frame。
        // 握手超时（lavf 内建重试路径不查 interrupt）→ 抛弃 worker，
        // 交给 P4.2 重连链 reopen（新上下文 + 新 worker）。
        // 【#236 测试钩子】MNP_IO_PARK_MS 只给门禁复现 abandon 分支用（默认 2000，
        // 产品行为不变）：慢读时 park 常落在 1.96s 附近，用 30ms 可确定性地超时（见门禁注释）。
        int park_ms = 2000;
        if (const char* pm = mnp_env("MNP_IO_PARK_MS")) {
            const int v = atoi(pm);
            if (v > 0) park_ms = v;
        }
        // 【2026-11-06 控制面取证】consume->aseek 内部分项：停车握手 vs 其余
        if (seek_prof_enabled_) {
            demux_phase_.store(kDemuxPhaseSeekExec, std::memory_order_relaxed);
            seek_prof_.park0_us.store(seekProfNowUs());
        }
        if (io_worker_active_ && !io_worker_->pauseForSeek(park_ms)) {
            std::cout << "[IoWorker] park timeout -> abandon worker, reopen"
                      << "\n";
            io_worker_->abandon();
            io_worker_active_ = false;
            io_worker_ = std::make_shared<jishi::pipeline::IoWorker>();
            // 旧读线程自持旧连接；reopen 换新 Demuxer 会话（#236 复核）。
            reconnectLiveStream();
        }
        if (seek_prof_enabled_) {
            seek_prof_.park1_us.store(seekProfNowUs());
        }
        executeSeek(t, settle);
        if (io_worker_active_) {
            io_worker_->resumeAfterSeek();
        }
    };

    // 速率节制：控制解码速度不超过实时帧率（节流点=上一次视频拍结束时刻）
    auto pace_mark = std::chrono::steady_clock::now();

    while (running_) {
        // 【F2·2026-11-06】门控看门狗：播放态门控超过 1500ms 仍未释放时，
        // 按落点挑真实 PCM 强制起播。它只兜底"等首帧呈现"断链的情况，
        // 正常路径（首帧呈现即释放）不受影响。
        maybeForceAudioGateStart();
        if (handleSeekRequest(runSeekOnDemuxThread)) {
            // 换位置：暂存的旧包属于旧坐标系，必须整批丢弃。
            for (AVPacket* p : v_pending) {
                if (p) av_packet_free(&p);
            }
            v_pending.clear();
            continue;
        }

        // 视频队列有空位时优先消费暂存包（严格按码流顺序），否则继续读包。
        bool have_pkt = false;
        if (!v_pending.empty() && video_queue_ &&
            video_queue_->size() < video_queue_->capacity()) {
            AVPacket* front = v_pending.front();
            v_pending.pop_front();
            av_packet_move_ref(pkt, front);
            av_packet_free(&front);
            have_pkt = true;
        }
        DemuxReadResult rd{};
        rd.ok = true;
        if (!have_pkt) {
            rd = pumpPacket(pkt);
        }
        if (!rd.ok) {
            handleEofOrFailure(rd.worker_timeout);
            continue;
        }
        net_.onReadSuccess();
        first_read_fail_ms_ = 0;   // 连续失败链结束

        // 【P4.2】ABR：慢读累计（超 100ms 部分记入阻塞）+ 5s 窗口结算切档
        // 【P4.2 修复】IoWorker 启用时慢读计量在 worker 线程侧（pop 等待
        // ≤50ms 反映不了真实网络阻塞，任务D 曾使信号断裂）；直读路径沿用
        // 本线程 read_ms 计量。无条件抽取防非 HLS 场景累积。
        double worker_slow_ms =
            io_worker_active_ ? io_worker_->drainStallMs() : 0.0;
        if (hls_active_ && abr_enabled_) {
            // 【架构债抽取①】窗口累计/结算委托 net_（时间用单调时钟毫秒）
            if (io_worker_active_) {
                net_.abrAddSlowMs(worker_slow_ms);
            }
            const long long now_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            const double feed_ms = io_worker_active_ ? 0.0 : rd.read_ms;
            double stall_ratio = 0.0;
            if (net_.abrAccumulate(feed_ms, now_ms, &stall_ratio)) {
                abrTick(stall_ratio);
            }
        }

        // 检查损坏包
        if (pkt->flags & AV_PKT_FLAG_CORRUPT) {
            av_packet_unref(pkt);
            continue;
        }

        // 分发到对应的解码器
        if (pkt->stream_index == video_stream_index_) {
            // 【切台关键帧门】见 start()：新会话先等第一个关键帧。HLS 直播
            // 沿可能落在半 GOP，带着缺失的参考帧起解只会刷 RPS 错误且首帧
            // 本来也解不出来；跳过这些包不损失可见画面。
            if (video_wait_key_) {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (video_wait_key_start_ms_ == 0) video_wait_key_start_ms_ = now_ms;
                const bool is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                if (!is_key && video_skip_pkts_ < 600 &&
                    now_ms - video_wait_key_start_ms_ < 10000) {
                    ++video_skip_pkts_;
                    av_packet_unref(pkt);
                    continue;
                }
                video_wait_key_ = false;
                if (is_key) {
                    if (video_skip_pkts_ > 0) {
                        MNP_LOGI_OUT("Demuxer", "video.keyframe wait=done skipped=%d "
                                     "elapsed_ms=%lld", video_skip_pkts_,
                                     (long long)(now_ms - video_wait_key_start_ms_));
                    }
                } else {
                    MNP_LOGW_ERR("Demuxer", "video.keyframe wait=timeout skipped=%d "
                                 "elapsed_ms=%lld -> decode from mid-GOP",
                                 video_skip_pkts_,
                                 (long long)(now_ms - video_wait_key_start_ms_));
                }
                video_skip_pkts_ = 0;
            }
            // 【音频饥饿解耦】视频队列已满：不要把 demux 卡在解码/入队上，
            // 先把该包按序暂存，继续读下一个包（音频包因此不会被视频背压
            // 掐断）。队列腾出空位后由循环顶按顺序补解码。
            // 暂存也满（>64 包 ≈2.5s）时**宁可丢该视频包也不阻塞读包**：
            // 音频是主钟，断音比丢几帧视频严重得多。暂停/无音频时不走这条，
            // 保持旧的阻塞背压（暂停期间不能把直播流读空）。
            const bool audio_active =
                audio_stream_index_ >= 0 && audio_output_.isOpen() &&
                !pause_.paused_.load(std::memory_order_relaxed);
            if (video_queue_ && video_queue_->size() >= video_queue_->capacity() &&
                audio_active) {
                if (v_pending.size() < kVPendingCap) {
                    AVPacket* cloned = av_packet_clone(pkt);
                    if (cloned) {
                        v_pending.push_back(cloned);
                        av_packet_unref(pkt);
                        continue;
                    }
                } else {
                    // 暂存满：**先等，不丢**。丢视频包会在解码侧制造 GOP 洞，
                    // 表现为帧 PTS 断层 → 音频被"跳到新内容"（实测 32s 丢 936 包，
                    // 紧接着出现 4.4s/5.2s 断层与 ~1s 画面停摆）。
                    // 等渲染端腾出队列位置后把本包并入暂存，下一轮按序消费。
                    int waited_ms = 0;
                    while (running_.load(std::memory_order_relaxed) &&
                           !is_seeking_.load(std::memory_order_relaxed) &&
                           !eof_reached_.load(std::memory_order_relaxed) &&
                           !(video_queue_ && video_queue_->size() < video_queue_->capacity()) &&
                           waited_ms < 1000) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        waited_ms += 5;
                    }
                    if (video_queue_ && video_queue_->size() < video_queue_->capacity()) {
                        AVPacket* cloned = av_packet_clone(pkt);
                        if (cloned) v_pending.push_back(cloned);
                        av_packet_unref(pkt);
                        continue;
                    }
                    // 极端兜底：1s 内渲染端一帧都没取走才丢，且必须记账。
                    ++video_drop_pkts_;
                    const long long drop_now_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
                    if (video_drop_last_ms_ == 0 ||
                        drop_now_ms - video_drop_last_ms_ >= 30000) {
                        MNP_LOGW_ERR("Demuxer",
                                     "video.packet_drop reason=consumer_stalled dropped=%lld suppressed=%lld",
                                     video_drop_pkts_,
                                     video_drop_pkts_ - video_drop_logged_);
                        video_drop_logged_ = video_drop_pkts_;
                        video_drop_last_ms_ = drop_now_ms;
                    }
                    av_packet_unref(pkt);
                    continue;
                }
            }
            // ---- 视频解码 ----
            // 【seek 追赶跳过非参考帧】K→T 之间解码出的帧本来就不上屏，非参考帧
            // 也不会被后续帧引用 ⇒ 跳过不改变落点帧。mpv 在 hr-seek 期间正是用
            // AVDISCARD_NONREF（video/decode/vd_lavc.c prepare_decoding）。
            // 距目标不足 kTrimSkipMarginSec 时恢复全解码：落点帧必须真实解出。
            // 只在硬解路径启用（软解帧线程下运行期改该字段不安全）。
            {
                const double trim_v0 =
                    seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed);
                bool skip_far = false;
                if (trim_v0 >= 0.0 && video_decoder_.isHardwareDecoding() &&
                    pkt->pts != AV_NOPTS_VALUE) {
                    const double psec = pkt->pts * av_q2d(time_base_);
                    skip_far = psec < trim_v0 - kTrimSkipMarginSec;
                }
                video_decoder_.setSkipNonRef(skip_far);
            }

            demux_phase_.store(kDemuxPhaseDecode, std::memory_order_relaxed);
            auto decode_start = std::chrono::steady_clock::now();

            AVFrame* frame = video_decoder_.decode(pkt);
            const double dec_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - decode_start).count();
            decode_busy_ms += dec_ms;
            if (seek_prof_enabled_ && seek_prof_armed_) {
                // 【修改423·seek 归因】把"解出帧"与"被 skip_frame 丢弃的包"分开计时
                const long long dus = (long long)(dec_ms * 1000.0);
                if (frame) {
                    seek_prof_.trim_decode_us.fetch_add(dus, std::memory_order_relaxed);
                } else {
                    seek_prof_.trim_dec_nf_us.fetch_add(dus, std::memory_order_relaxed);
                    seek_prof_.trim_nf_calls.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // 追赶段被 skip_frame 跳过的包不产出帧：此时既不能落点，也不该走
            // 下方的实时节流睡眠（丢弃帧本来就在 continue 前跳过节流），
            // 直接消费包继续追。
            if (!frame &&
                seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
                av_packet_unref(pkt);
                continue;
            }
            if (frame) {
                if (seektrace::enabled()) {
                    const uint64_t tg = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                    if (tg != trace_decode_gen_) {
                        trace_decode_gen_ = tg;
                        char extra[192];
                        snprintf(extra, sizeof(extra),
                                 "pts=%.3f dec_ms=%.2f trim=%.3f",
                                 frame->pts == AV_NOPTS_VALUE ? -1.0
                                                              : frame->pts * av_q2d(time_base_),
                                 dec_ms,
                                 seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed));
                        seektrace::log("decode.first_frame", tg,
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                }
                decode_frames++;
                if (seek_prof_enabled_ && seek_prof_armed_) {
                    seek_prof_.trim_frames.fetch_add(1, std::memory_order_relaxed);
                }
                if (seek_prof_enabled_ && seek_prof_armed_ &&
                    seek_prof_.firstdec_ms.load() == 0) {
                    seek_prof_.firstdec_ms.store(seekProfNowUs());   // seek 后首个解码帧（K）
                }
                // 【修改316】精确 seek：解码但丢弃目标前的帧（不出画、不占队列）。
                // `continue` 前必须 unref 包；丢弃不清 pause_.paused_seek_decode_one_，
                // 暂停态 seek 会一直读到落点帧为止（门控在 push 才收口）。
                // 【D5】暂停态首个解码帧 K 例外：不丢弃，落到下面正常入队先上屏，
                // 后续帧继续按 trim 丢弃直到 T。
                bool pause_k_frame = false;
                double pause_k_sec = -1.0;
                {
                    const double trim_v =
                        seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed);
                    if (trim_v >= 0.0 && frame->pts != AV_NOPTS_VALUE) {
                        const double fsec = frame->pts * av_q2d(time_base_);
                        // 首个解码帧 = 关键帧落点 K：现场估算追赶成本再决定
                        // 【修改394a】决策核心（fd/gap/cost/keep 公式 + trim decide
                        // 日志 + !keep 取消裁剪）收进 seek_coord_.decideTrimBudget；
                        // 15ms 保守值、公式与日志逐字迁移。
                        if (seek_coord_.takeTrimDecidePending()) {
                            const double avg = decode_predictor_
                                                   ? decode_predictor_->getAvgDecodeTime()
                                                   : 0.0;
                            const bool keep =
                                seek_coord_.decideTrimBudget(fsec, trim_v, avg,
                                        pause_.paused_.load(std::memory_order_relaxed));
                            // 音视频同一次决策：只有精确模式才裁音频到 T。
                            // 顺序：先写裁剪阈值/精确标记，再 release 清 pending，
                            // 音频线程 acquire 看到 false 时这些写已可见。
                            if (seek_coord_.seek_audio_decide_pending_.load(
                                    std::memory_order_relaxed)) {
                                audio_decoder_.setTrimUntil(keep ? trim_v : -1.0);
                                seek_coord_.settleAudioDecide(keep ? trim_v : -1.0);
                            }
                        }
                        if (seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
                            if (fsec < trim_v - 1e-3) {
                                const long long deadline =
                                    seek_coord_.seek_trim_deadline_ms_.load(std::memory_order_relaxed);
                                struct timespec ts;
                                clock_gettime(CLOCK_MONOTONIC, &ts);
                                const long long now =
                                    ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
                                // 【F1 测试钩子】MNP_TEST_TRIM_DELAY_MS：每个被丢弃的追赶帧
                                // 注入睡眠，确定性制造慢追赶（复现音频门控抢跑失步）。默认 0。
                                {
                                    static const long long trim_delay_ms = [] {
                                        const char* v = mnp_env("MNP_TEST_TRIM_DELAY_MS");
                                        return v ? atoll(v) : 0LL;
                                    }();
                                    if (trim_delay_ms > 0) {
                                        std::this_thread::sleep_for(
                                            std::chrono::milliseconds(trim_delay_ms));
                                    }
                                }
                                if (deadline > 0 && now > deadline) {
                                    // 【F1】到点放弃追赶，当前帧当落点。旧实现只告警不放弃：
                                    // 慢解码/长 GOP 时视频追赶 K→T 可达数秒，音频门控精确 seek
                                    // 超时兜底（1500ms）会先放行音频从 T 起播 ⇒ 画面冻、音频走
                                    // （用户症状；慢追赶钩子下压测播放态 FAIL）。这里把视频落点
                                    // 钉在当前帧 fsec，清音频队 + flush + 置重锚请求，音频从 fsec
                                    // 重解；落点帧呈现时 present 路径按真实落点 fsec 重锚，音画
                                    // 同落点。落点精度换延迟：fsec 落后 T 超 1.2 帧置 need_settle_
                                    // 松手补跳。
                                    seek_coord_.seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
                                    seek_coord_.seek_exact_target_.store(-1.0, std::memory_order_relaxed);
                                    audio_decoder_.setTrimUntil(-1.0);
                                    if (audio_queue_) {
                                        audio_queue_->clear();
                                    }
                                    audio_gate_reanchor_req_.store(true, std::memory_order_relaxed);
                                    audio_flush_req_.store(true, std::memory_order_relaxed);
                                    const double fd = seek_coord_.seek_trim_frame_dur_.load(std::memory_order_relaxed);
                                    if (fd > 0.0 && trim_v - fsec > fd * 1.2) {
                                        seek_coord_.markNeedSettle();
                                    }
                                    std::cout << "[Seek] exact trim deadline reached, land at "
                                              << fsec << "s (target " << trim_v
                                              << "s), audio re-align from landing" << "\n";
                                    // 不 continue：当前帧作为落点帧继续入队/呈现。
                                } else if (pause_.paused_.load(std::memory_order_relaxed) &&
                                           pause_k_deliver_.exchange(false, std::memory_order_relaxed)) {
                                    // 【D5】暂停态首帧 K：先送显（不等 K→T 解码）。
                                    // 不消费落点记账（seek_landing_pending_frame_ 留给 T），
                                    // 也不清 paused_seek_decode_one_（下面 push 分支会判）。
                                    pause_k_frame = true;
                                    pause_k_sec = fsec;
                                } else {
                                    // 【供数取证】裁剪段进度采样：每 250ms 一条，
                                    // 直接量化 K→T 追赶速率（behind 收敛速度），
                                    // 定位裁剪段解码是否达到预期（skip/硬解）。
                                    if (seektrace::enabled()) {
                                        static long long trim_prog_last_ms = 0;
                                        const long long np = seektrace::nowMs();
                                        if (np - trim_prog_last_ms > 250) {
                                            trim_prog_last_ms = np;
                                            char tp_extra[160];
                                            snprintf(tp_extra, sizeof(tp_extra),
                                                     "pts=%.3f target=%.3f behind=%.3f",
                                                     fsec, trim_v, trim_v - fsec);
                                            seektrace::log("trim.progress",
                                                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                                           tp_extra);
                                        }
                                    }
                                    av_frame_free(&frame);
                                    av_packet_unref(pkt);
                                    continue;
                                }
                            } else {
                                seek_coord_.seek_trim_video_until_.store(
                                    -1.0, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                // 【解码路径可观测】首帧一落地就把结论打成一行（每部片子一次）
                logDecodePathOnce(frame);
                // 【P2.5b】隔行源自动检测 + blend 去隔行（MNP_DEINT=0 关闭）
                // （FFmpeg 7.x：interlaced_frame → AV_FRAME_FLAG_INTERLACED）
                if (frame->flags & AV_FRAME_FLAG_INTERLACED) {
                    deinterlaceBlendFrame(frame);
                }
                // 【发散修复：本地文件 demux 节制】本地文件 demux 全速解码（4K 10-bit SW
                // ~1.7 倍实时），未来帧填满队列后 push 满丢最旧会丢掉"即将到期"的帧。
                // 按音频时钟节流：帧媒体时间超前 >DEMUX_LEAD 时分段等待，让 demux 稳定在
                // 实时速率附近。（直播流 demux 速率天然=实时，无需节流）
                int64_t pushed_pts = frame->pts;
                // 【修复】节流基准时钟：音频已启动→音频时钟；未启动（无音频流/
                // 冷启动门控期）→墙钟回退（原点=首帧基线锚定）。旧行为下无音频流
                // demux 全速解码，队列满 push 丢最旧会丢未渲染帧
                bool audio_ref = synchronizer_.isAudioStarted();
                auto throttleClock = [this]() -> double {
                    return mediaClock();
                };
                // 【供数修复】武装段节流基准：executeSeek 复位音频钟后
                // isAudioStarted()=false，而墙钟原点在基线重建前保持 0——旧
                // 判据两条件皆假 ⇒ 武装段整段跳过节流，demux 全速供帧超前门控
                // 锚点数秒（demux4 实测 gap0=1.708）；300ms 超时放行后渲染端
                // 对超前帧逐帧 Wait 到期（武装段放行前后零 present），空洞拖到
                // 下一拍按键（keyup→present 1054ms）。门控锚就绪时它就是参考
                // 位置（下方 refContentClock 已覆盖），节流条件随之放行。
                const bool gate_anchor_ready =
                    audioGateHolding() && gated_first_audio_pts_ != AV_NOPTS_VALUE;
                if (!is_live_stream_ && pushed_pts != AV_NOPTS_VALUE &&
                    first_video_pts_ != AV_NOPTS_VALUE &&
                    (audio_ref || demux_wall_origin_ms_.load(std::memory_order_relaxed) != 0 ||
                     gate_anchor_ready) &&
                    // 【供数修复】落点帧豁免节流：节流判据两端参照系
                    //（first_video_pts_ 基线 vs 音频钟锚点）在门控重武装/
                    // 重锚期间会错开 δ（demux1 实测 ahead−clock 恒差 2.0s），
                    // 落点帧被压进等待 ⇒ 队列排空 ⇒ 渲染端无帧可判、
                    // evalJump 自愈没有输入 ⇒ 死等（p50 356ms，靠渲染线程
                    // 补发请求打断逃生）。落点帧是用户请求的目标帧，立即
                    // 入队；渲染端拿到帧后由 evalJump 重锚基线，全链自愈。
                    !seek_landing_pending_frame_) {
                    // 【P4】低延迟模式预取 lead 收窄到 0.3s（默认 0.8s）
                    double DEMUX_LEAD = lowlat_ ? 0.3 : 0.8;

                    // 【修改80】DEMUX_LEAD 与队列容量对齐（根治 P 项遗留④）
                    // 许可领先量 0.8s 在 4K(24fps) 下 = 19.2 帧，而
                    // VideoFrameQueue 容量仅 8 帧（0.33s）——允许领先的量是
                    // 队列能装下的 2.4 倍，队列长期满态，此前只能靠修改76 的
                    // 背压兜住（本质是被迫阻塞，与本节流语义重复且更粗暴）。
                    // 这里让 demux **主动按队列容量节流**：
                    //   lead = min(DEMUX_LEAD, capacity × 帧时长 × 0.9)
                    // 队列不再反复满溢，demux 稳定在容量允许的范围内。
                    // 低延迟模式保留其独立语义（其容量小、语义是最小预取）。
                    if (!lowlat_) {
                        double frame_dur = 0.0;
                        jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
                        AVFormatContext* fc = sess.fmt;
                        int vi = sess.video_index;
                        if (fc && vi >= 0 && vi < (int)fc->nb_streams) {
                            AVRational fr =
                                fc->streams[vi]->avg_frame_rate;
                            if (fr.num > 0 && fr.den > 0) {
                                frame_dur = av_q2d(av_inv_q(fr));
                            }
                        }
                        if (frame_dur <= 0.0 && stats_fps_ > 1.0) {
                            frame_dur = 1.0 / stats_fps_;   // 回退：实测渲染帧率
                        }
                        if (video_queue_ && frame_dur > 0.0) {
                            const double cap_lead =
                                (double)video_queue_->capacity() * frame_dur * 0.9;
                            // 下限 50ms：容量极小时不要把 demux 饿死
                            if (cap_lead > 0.05 && cap_lead < DEMUX_LEAD) {
                                DEMUX_LEAD = cap_lead;
                            }
                        }
                    }

                    const double tb = av_q2d(time_base_);
                    // 【解冻结-2】欠载/失效时音频时钟停在最后一段真实 PCM（AudioOutput
                    // 刻意冻结，禁止回退墙钟——2026-10-27 的"暂停变速跳 +8.8s"就是墙钟
                    // 外推）。此时**不能**拿冻结时钟当前导判据：pushed_pts 相对首帧仍在
                    // 增长，必然越过 lead，于是下面按"时钟 0.5s 无推进"兜底的结果是
                    // **每帧固定罚 50×10ms**。实测 4K HEVC 2x：demux 退化为 2 包/s，
                    // 音频包同样被卡住 ⇒ PCM 永远补不上 ⇒ 欠载不解除 ⇒ 自锁成 2fps
                    // 冻结（画面几乎不动、无声）。欠载态直接放行：先让供数接上，放行量
                    // 仍由 video_queue 容量与 push 背压约束。
                    // 【供数修复】clock_frozen 的"直接放行"只适用于正常播分支
                    //（欠载时冻结钟当前导会让节流自锁）。武装段参考位置是固定
                    // 门控锚（不依赖设备钟），invalidate/underrun 期间判据照样
                    // 有效——否则首拍即放行，武装段供帧约束形同虚设。
                    const bool gate_holding_pre = audioGateHolding();
                    const bool clock_frozen =
                        !gate_holding_pre && audio_stream_index_ >= 0 && audio_queue_ &&
                        (audio_output_.audioClockUnderrun() || !audio_output_.audioClockValid());
                    double last_audio = throttleClock();
                    int stall_ticks = 0;
                    // 【供数修复·统一参考位置】节流判据换绝对内容秒。旧判据
                    // (pts−first_video_pts_)*tb − mediaClock() 隐含"视频基线
                    // ==时钟锚点"，两者在任何重锚/重武装不同步的瞬间错开 δ；
                    // 且时钟 invalid 回退期间 rel 与内容脱钩（demux2 实测
                    // armed 段 ahead−clock 恒 2.0s 不收敛，等待 p50=356ms，
                    // 只能靠渲染线程补发请求打断逃生）。参考位置改为：
                    //   武装段 → 门控锚（画面钉在此处、超前帧全被渲染端丢弃，
                    //     供到锚+lead 即停，v_pending 不再向队列灌超前内容）；
                    //   正常播 → clock_offset_+mediaClock()（绝对媒体钟，与
                    //     渲染端 diff 的正确口径同源，基线漂移不再影响判据）。
                    auto refContentClock = [this]() -> double {
                        if (audioGateHolding() &&
                            gated_first_audio_pts_ != AV_NOPTS_VALUE) {
                            return gated_first_audio_pts_;
                        }
                        return clock_offset_.load(std::memory_order_relaxed) +
                               mediaClock();
                    };
                    // 【供数取证】节流长等待单点落账：进入基准 + 退出原因在退出后
                    // 记一条（>50ms 才记，稳态零输出；demux 线程单写无锁）。
                    const long long thr_t0 = seektrace::nowMs();
                    const double thr_ref0 = refContentClock();
                    const double thr_gap0 = pushed_pts * tb - thr_ref0;
                    const char* thr_reason = "cond";
                    double thr_ref1 = thr_ref0;
                    bool thr_gate = false;
                    while (running_ && !pause_.paused_ && !is_seeking_) {
                        if (clock_frozen) { thr_reason = "frozen0"; break; }
                        // 【2026-11-06 seek 时延】可立即消费的请求投递后放手：本循环
                        // 按音频时钟把 demux 压回实时（每 tick 10ms），请求若落在这段
                        // 等待里，要等音频时钟推进到 lead 以内才被看见——4K 随机拖动
                        // 实测 req->consume p50 25ms、分档 0/16/31/47ms。
                        // 限定 seek_landing_out_（与循环顶的消费节流同判据）：落点帧
                        // 尚未产出时 demux 要继续解当前落点，不能提前跑出节流范围。
                        // 此刻手上的帧本就会被 executeSeek 的 clear 丢弃，提前 break
                        // 不改变供数语义（放行量仍由队列容量与 push 背压约束）。
                        if (seek_landing_out_ &&
                            (seek_coord_.seek_req_pending_.load(std::memory_order_relaxed) ||
                             seek_coord_.settle_req_pending_.load(std::memory_order_relaxed))) {
                            thr_reason = "req";
                            break;
                        }
                        double audio_clock = throttleClock();
                        const double ref_clock = refContentClock();
                        thr_ref1 = ref_clock;
                        thr_gate = audioGateHolding();
                        if (pushed_pts * tb - ref_clock <= DEMUX_LEAD) {
                            thr_reason = "lead";
                            break;
                        }
                        // stall 逃逸只适用于"钟本应推进"的正常播分支：武装段
                        // 参考位置是固定锚，不动是常态，交给下面的硬上限放行。
                        if (!thr_gate && audio_clock == last_audio) {
                            // 音频时钟 ~0.5s 无推进（underrun/EOF）：放弃节流，交给渲染端处理
                            if (++stall_ticks > 50) { thr_reason = "stall"; break; }
                        } else if (!thr_gate) {
                            stall_ticks = 0;
                            last_audio = audio_clock;
                        }
                        // 【供数修复·水位豁免】队列快空时压回让位于供数：等待的
                        // 目的是把供帧提前量压回 lead，但渲染端靠队列里的帧播出；
                        // 队列只剩 ≤2 帧（~80ms）时继续等只会把画面拖成 5fps。
                        // 立即放行手上帧补库存，下一帧重新判（gap 大时再次进入
                        // 等待），供帧速率自动跟随渲染端播速。
                        if (video_queue_ && video_queue_->size() <= 2) {
                            thr_reason = "hungry";
                            break;
                        }
                        // 【供数修复·兜底】等待墙钟硬上限：参考位置不推进的时段
                        //（武装段钉锚 / 时钟外推缓慢）也不能无限等，200ms 上限
                        // 保证单帧供数延迟有界（稳态压回等待几十 ms 不受影响；
                        // 超限放行一帧后下一帧重新判，供帧链不断）。
                        if (seektrace::nowMs() - thr_t0 > 200) {
                            thr_reason = "cap";
                            break;
                        }
                        // 【2026-11-06 控制面】等拍睡眠可被请求投递打断：稳态
                        // 仍是 10ms 一拍（耗时不变），但请求不再等半拍（实测
                        // 19/20 次请求落在这一睡眠里，p50 白付 5.9ms）。
                        if (seek_waitable_) {
                            seek_coord_.sleepUnlessPending(10);
                        } else {
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    }
                    if (seektrace::enabled()) {
                        const long long thr_waited = seektrace::nowMs() - thr_t0;
                        if (thr_waited > 50) {
                            char thr_extra[256];
                            const double thr_gap1 = pushed_pts * tb - thr_ref1;
                            snprintf(thr_extra, sizeof(thr_extra),
                                     "waited_ms=%lld why=%s gap0=%.3f gap1=%.3f "
                                     "ref0=%.3f ref1=%.3f gate=%d lead=%.3f "
                                     "frozen=%d ticks=%d aq=%d underrun=%d valid=%d",
                                     thr_waited, thr_reason, thr_gap0, thr_gap1,
                                     thr_ref0, thr_ref1, thr_gate ? 1 : 0,
                                     DEMUX_LEAD, clock_frozen ? 1 : 0, stall_ticks,
                                     audio_packet_queue_ ? (int)audio_packet_queue_->size() : -1,
                                     audio_output_.audioClockUnderrun() ? 1 : 0,
                                     audio_output_.audioClockValid() ? 1 : 0);
                            seektrace::log("demux.throttle",
                                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           thr_extra);
                        }
                    }
                }
                // 【P3.4】缓冲终点跟踪（进度条缓冲段）
                demux_buffered_pts_.store(frame->pts);
                if (ffDiagStarved()) {
                    av_frame_free(&frame);   // 所有权在这里断掉：不推队列 ⇒ 消费侧永远没东西可画
                } else {
                    // 【#86②】真正的"首帧解码完成"在这里（不在 establishClockBaseline，那里
                    // 已经排到呈现之后了）。没有这个点，`subtitle_ready→first_video_rendered`
                    // 那 203ms 就只能看见首尾、分不清"解码慢"还是"等着被画"。
                    static bool t_first_push = false;
                    if (!t_first_push) { t_first_push = true; mnpStartupProbeTick("first_frame_queued"); }
                    // push 会 av_frame_move_ref 后释放原壳：push 之后读 frame->pts
                    // 是 use-after-free（实测拿到 NOPTS，落点标记恒不生效）。
                    // pushed_pts 是 push 前取的副本，落点/计时一律用它。
                    demux_phase_.store(kDemuxPhaseVideoPush, std::memory_order_relaxed);
                    // 落点标记随帧入队：渲染线程据此直通上屏（全局"最新落点
                    // PTS"单槽在连击时会被下一拍覆盖，手里那帧就认不出来）。
                    const bool landing_now = seek_landing_pending_frame_ && !pause_k_frame;
                    const bool pushed =
                        video_queue_->push(frame, landing_now ? seek_landing_gen_ : 0);
                    // 【D5】暂停态 K 先上屏：本帧是普通帧（不占落点世代），
                    // 记下世代/PTS 并通知暂停路径立刻弹出；T 到达时再入队一次。
                    if (pause_k_frame && pushed) {
                        const double k_sec =
                            pause_k_sec >= 0.0 ? pause_k_sec
                                               : (pushed_pts == AV_NOPTS_VALUE
                                                      ? -1.0 : pushed_pts * av_q2d(time_base_));
                        pause_k_gen_.store(seek_landing_gen_, std::memory_order_relaxed);
                        pause_k_pts_.store(k_sec, std::memory_order_relaxed);
                        pause_k_shown_.store(false, std::memory_order_relaxed);
                        pause_k_stage_.store(true, std::memory_order_relaxed);
                        pause_.paused_seek_frame_pending_.store(true, std::memory_order_relaxed);
                        if (seektrace::enabled()) {
                            char extra[160];
                            snprintf(extra, sizeof(extra),
                                     "kind=pause_k pts=%.3f gen=%llu target=%.3f",
                                     k_sec, (unsigned long long)seek_landing_gen_,
                                     seek_landing_target_.load(std::memory_order_relaxed));
                            seektrace::log("pause.k_enqueue", seek_landing_gen_,
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           extra);
                        }
                    }
                    // 只有真正入队的帧才能消费"落点待入队"标记：push 被 clear/
                    // 池耗尽丢弃时标记必须留着，否则这一拍永远没有落点帧上屏
                    //（实测连击 2s 无画，日志里只有 anchor 不见 present）。
                    if (landing_now && pushed) {
                        seek_landing_pending_frame_ = false;
                        if (pushed_pts != AV_NOPTS_VALUE) {
                            const double landing_sec = pushed_pts * av_q2d(time_base_);
                            if (seektrace::enabled()) {
                                char extra[192];
                                snprintf(extra, sizeof(extra),
                                         "landing=1 pts=%.3f decode_gen=%llu",
                                         landing_sec,
                                         (unsigned long long)seek_landing_gen_);
                                seektrace::log("frame.enqueue",
                                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                               extra);
                            }
                            // 渲染线程按 PTS 识别"落点帧"：跳过音频时钟等待
                            seek_landing_pts_.store(landing_sec,
                                                    std::memory_order_relaxed);
                            // 落点帧入队即锚定时钟：播放态若等"首个呈现帧"再锚，
                            // 音频起播稍晚就会把落点前后若干帧判迟到丢掉，落点被
                            // 记录成 target+0.3s（门禁实测 60.333 vs 60.000）。
                            // 入队时锚定的是 trim 真正产出的那一帧，与暂停态口径
                            // 一致；后续 establishClockBaseline 因锚点已消费而空转。
                            // 传产出本帧的世代：上一代帧推上来时令牌不匹配，
                            // 不会抢走本拍锚定。
                            adoptSeekLandingClock(landing_sec, seek_landing_gen_);
                            // 【D1】视频落点已交付；与音频裁剪确认一起决定清零
                            // exact target（两者到齐后不再有任何一方需要它）。
                            if (seek_coord_.seek_exact_target_.load(
                                    std::memory_order_relaxed) >= 0.0) {
                                seek_coord_.noteVideoLandingDelivered(seek_landing_gen_);
                            }
                            checkSeekInvariants("landing_enqueue");
                            // 【D5】T 已入队：若暂停路径上已经显示了同世代的 K，
                            // 再通知弹一次，让 T 替换 K（世代不符时不替换，见上屏路径）。
                            if (pause_.paused_.load(std::memory_order_relaxed) &&
                                pause_k_stage_.load(std::memory_order_relaxed) &&
                                pause_k_gen_.load(std::memory_order_relaxed) == seek_landing_gen_) {
                                pause_.paused_seek_frame_pending_.store(true, std::memory_order_relaxed);
                            }
                        }
                    }
                    if (seek_prof_enabled_ && seek_prof_armed_ &&
                        seek_prof_.landing_ms.load() == 0) {
                        // 落点帧（通过 trim 的第一帧）入队；与 push 同一时刻
                        seek_prof_.landing_ms.store(seekProfNowUs());
                        seek_prof_.push_ms.store(seekProfNowUs());
                        seek_prof_armed_ = false;
                        if (pushed_pts != AV_NOPTS_VALUE) {
                            seek_prof_.landing_pts.store(pushed_pts * av_q2d(time_base_));
                        }
                    }
                    // 【D5】K 不是落点帧：不能解除落点节流、也不能收口暂停解码门控
                    //（否则 demux 停在 K，永远解不到 T）。
                    if (!pause_k_frame) {
                        seek_landing_out_ = true;   // 【修改397】落点帧已产出：放行下一拍消费（节流解除）
                        // 【修改307】暂停态 seek 的落点帧已入队：收口本轮放行，
                        // 恢复暂停等待（此后由暂停路径弹帧显示）
                        if (pause_.paused_.load() && pause_.paused_seek_decode_one_.load()) {
                            pause_.paused_seek_decode_one_.store(false);
                        }
                    }
                }
            }

            // 速率节制：控制解码速度不超过实时帧率
            auto decode_end = std::chrono::steady_clock::now();
            // 【解冻结-3】步进节流必须按播放倍速缩放。固定 33.3ms(=30fps) 在 1x 下
            // 只是"别抢跑渲染端"，但 2x 需要 48fps 供帧；固定值把供数钉在 30fps，
            // 音频包同样被限流 ⇒ WSOLA 每回调都 starved ⇒ 欠载不解除 ⇒ 音频时钟冻结
            // （实测 4K 2x：demux 1.33x 上限、pcm 恒 0、rel 恒 0.06）。倍速由 setSpeed
            // 的原子值直接读（修改419 起 speed_ 本身即 atomic，镜像已删）。
            // 【解冻结-4】节流按"距上次节流点的墙钟"算，而不是只减本拍解码耗时：
            // demux 一拍只读一个包（视频或音频），音频拍的耗时落在两个视频拍之间，
            // 只减 decode_ms 会漏掉它 ⇒ 0.5x 下 15×66.6ms 就吃满 1s，音频包预算为负，
            // 实测 PCM 每回调都欠载（GL 路径 1x 窗口只剩 15 帧/3s）。
            const double loop_ms =
                std::chrono::duration<double, std::milli>(decode_end - pace_mark).count();
            pace_mark = decode_end;
            const double pace_speed = std::max(0.25, std::min(4.0,
                speed_.load(std::memory_order_relaxed)));
            double sleep_ms = FRAME_INTERVAL_MS / pace_speed - loop_ms;
            if (sleep_ms > 0) {
                int pace_ms = 0;
                if (video_queue_->size() > 15) {
                    pace_ms = (int)(sleep_ms * 2);
                } else if (video_queue_->size() > 5) {
                    pace_ms = (int)sleep_ms;
                }
                // 【音频预取优先】demux 一拍只读一个包，视频包按实时节拍睡
                // 33ms；音频包夹在视频包之间被同样节流，生产速率只能贴着
                // 消费走（实测 PCM 队列在 0~45KB 间反复清零 ⇒ 每 2~4s 一次
                // 0/2048 欠载，音频钟反复冻结）。这里在"PCM 领先不足 350ms"
                // 时把视频节拍让给读包：demux 先跑快几十毫秒把音频补到安全
                // 水位，再恢复原节拍。有界：音频队列 1MiB 封顶，视频队列
                // 背压照常，不会无限制抢跑。
                if (audio_stream_index_ >= 0 && audio_queue_ && !pause_.paused_ &&
                    !is_seeking_) {
                    const int ar = audio_decoder_.getSampleRate();
                    const double bps = (double)(ar > 0 ? ar : 48000) * 2.0 * 2.0;
                    const double pcm_lead_s =
                        bps > 0.0 ? (double)audio_queue_->logicalSize() / bps : 0.0;
                    const bool pkt_room =
                        !audio_packet_queue_ || audio_packet_queue_->size() < 45;
                    if (pcm_lead_s < 0.45 && pkt_room) {
                        if (pace_ms > 2) pace_ms = 2;
                    }
                }
                // 【2026-11-05 seek 取证】整块睡（最长 66ms）会把 seek 请求的
                // 消费拖到睡醒之后——实测 req->consume p50 23ms / p95 42ms，
                // 几乎全是这段睡眠。切成 ≤5ms 片并在请求出现时立即跳出，
                // 节拍总量不变（仍是同一段墙钟预算），只是让请求能被及时看见。
                for (int slept = 0; slept < pace_ms && running_; slept += 5) {
                    if (seek_coord_.seek_req_pending_.load(std::memory_order_relaxed) ||
                        seek_coord_.settle_req_pending_.load(std::memory_order_relaxed)) {
                        break;
                    }
                    demux_phase_.store(kDemuxPhasePaceSleep, std::memory_order_relaxed);
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(std::min(5, pace_ms - slept)));
                }
            }
        } else if (pkt->stream_index == audio_stream_index_) {
            // ---- 音频包放入队列 ----
            if (audio_packet_queue_) {
                // 【门控挂起期音频包让位】门控未放行期间设备不消费，PCM 环
                // （~5s）被解码线程填满后 pushBlocking 背压（pushWaiting）→
                // 音频解码线程停摆 → 音频包队列（50 深）填满 → demux 每包阻塞
                // 2s（安全阀丢最旧），夹在音频包之间的视频包被拖着走 ⇒
                // video_no_data ~2s、起播后画面等音频钟数秒。
                // 让位覆盖两段：武装段（audio_start_gate_）与"已放行、设备尚未
                // start"的 pending 段（audio_gate_present_pending_，被 burst
                // 250ms/A2 1s 推迟）。pending 段以前不在让位窗口内，正是这条
                // 互锁残留的入口。
                // 此时 PCM 环里是"落点之后连续 ~5s"的内容，丢的是其后的音频包：
                // 放行后音频从锚点连续起播，缺口落在 settle 重定位之后（键盘
                // keyup / 鼠标抬起 / 压测收尾都补一次精确 seek），不可闻。
                // 渲染侧配套见 applySyncPolicy 的"门控期画面钉锚点"：只让位而
                // 不钉画面，会让"时钟停走→立即上屏"把画面抢跑到锚点前方数十秒。
                // 用 pushWaiting() 而不是水位判断：块大小不定，水位未到阈值
                // 也可能因下一块放不下而背压。单击 seek 的短暂门控（~100ms）
                // 里环刚被 flush 清空、解码线程未进入背压，仍走正常入队。
                // 包队列接近满（45/50）同样让位：PCM 背压信号与解码线程实际
                // 停摆之间有几毫秒空档，水位兜底避免又踩进 2s 背压。
                if (audioGateHolding() && audio_queue_ &&
                    (audio_queue_->pushWaiting() ||
                     audio_packet_queue_->size() >= 45)) {
                    demux_phase_.store(kDemuxPhaseAudioPush, std::memory_order_relaxed);
                    av_packet_unref(pkt);   // 与本循环损坏包分支同一模式
                    continue;
                }
                // 【复审修复】满时背压等待，不再静默丢最旧包；停止/seek/flush 立即放弃
                // 【修改399】等统一裁剪决策期间同样立即放弃：播放态 settle 的
                // 60s 预算下，音频线程在 awaitAudioSeekDecision 里等视频首帧
                // 决策，而 demux 这边正把 K→T 的音频包按 50 深队列背压（每包
                // 等 2s）⇒ 修剪解码被拖成 60s（实测 e2e 60172ms）。这些包在
                // 决策后本来就要按 trimUntil 丢弃，直接放弃不影响恢复起播。
                demux_phase_.store(kDemuxPhaseAudioPush, std::memory_order_relaxed);
                // 【供数取证】包队列背压等待时长（>100ms 才记）：demux 卡在这里
                // 时视频帧夹在音频包之间被拖着走，是供数停滞候选层之一。
                const long long ap_t0 = seektrace::nowMs();
                audio_packet_queue_->pushBlocking(pkt, [this] {
                    return !running_.load() || is_seeking_.load() ||
                           // 【2026-11-05 seek 取证】请求已投递但尚未被本线程消费时，
                           // 背压也必须立刻放手：否则 demux 卡在 50 深的音频包队列里
                           // 等消费（音频线程 2s 超时轮询），seek 请求要多等一拍才被看见
                           // （实测 req->consume p50 14~23ms、p95 37~47ms）。
                           seek_coord_.seek_req_pending_.load(std::memory_order_relaxed) ||
                           audio_flush_req_.load(std::memory_order_relaxed) ||
                           seek_coord_.seek_audio_decide_pending_.load(
                               std::memory_order_relaxed) ||
                           // 暂停态（含暂停 seek 的修剪解码）：音频解码线程
                           // 在顶部 sleep，没人消费队列；K→T 的包本就会被
                           // trimUntil 丢弃，背压等待（每包 2s）只会把落点帧
                           // 拖后（实测 4K 60s 级）。
                           pause_.paused_.load(std::memory_order_relaxed);
                });
                if (seektrace::enabled()) {
                    const long long ap_waited = seektrace::nowMs() - ap_t0;
                    if (ap_waited > 100) {
                        char ap_extra[192];
                        const int ar_ap = audio_decoder_.getSampleRate();
                        const double bps_ap =
                            (double)(ar_ap > 0 ? ar_ap : 48000) * 2.0 * 2.0;
                        snprintf(ap_extra, sizeof(ap_extra),
                                 "waited_ms=%lld q=%d pcm_ms=%d underrun=%d valid=%d",
                                 ap_waited,
                                 audio_packet_queue_ ? (int)audio_packet_queue_->size() : -1,
                                 (bps_ap > 0.0 && audio_queue_)
                                     ? (int)(audio_queue_->logicalSize() / bps_ap * 1000.0)
                                     : -1,
                                 audio_output_.audioClockUnderrun() ? 1 : 0,
                                 audio_output_.audioClockValid() ? 1 : 0);
                        seektrace::log("demux.apkt",
                                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       ap_extra);
                    }
                }
            }
        }

        // 【P2.3】窗口结算（每 2s）：把窗口内解码忙碌时间/产出帧数喂给预测器
        {
            auto now = std::chrono::steady_clock::now();
            double window_ms = std::chrono::duration<double, std::milli>(now - window_start).count();
            if (window_ms >= 2000.0) {
                if (decode_predictor_ && decode_frames > 0 && decode_busy_ms > 0) {
                    decode_predictor_->recordDecodeWindow(decode_busy_ms, decode_frames);
                }
                decode_busy_ms = 0.0;
                decode_frames = 0;
                window_start = now;
            }
        }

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
        // 【缺陷修复】audio_decoder_.flush 请求消费：avcodec_flush_buffers 必须
        // 在本线程执行（与 send/receive 串行），flush() 只置请求标志。
        if (audio_flush_req_.exchange(false)) {
            audio_decoder_.flush();
            // 【F1】精确追赶放弃后的重锚：清掉旧目标 T 的门控锚点，让音频从新落点
            // 重解时重新记录 gated 锚点（与落点帧呈现的 present 重锚同拍），并重新
            // 武装门控等落点帧呈现，绝不拿旧目标 T 的残留 PCM 起播。
            if (audio_gate_reanchor_req_.exchange(false)) {
                gated_first_audio_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
                first_audio_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
                gate_first_audio_ms_.store(0, std::memory_order_relaxed);
                pause_.audio_start_gate_ = true;
            }
        }

        // 【修改340】音轨切换请求：解码器重建也必须在本线程执行（同上原因）
        {
            const int sw = audio_switch_req_.exchange(-1, std::memory_order_acquire);
            if (sw >= 0 && running_) {
                jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
                AVFormatContext* fmt = sess.fmt;
                if (fmt && audio_decoder_.init(sw, fmt)) {
                    display_tempo_.store(audio_decoder_.appliedTempo());
                    if (audio_queue_) {
                        audio_queue_->clear();
                    }
                    MNP_LOGD_STREAM_OUT("Audio", "switch applied stream=" << sw
                                 << " out_rate=" << audio_out_rate_);
                } else {
                    std::cout << "[Audio] audio switch decoder init failed: stream="
                              << sw << "\n";
                }
            }
        }

        // 【修改317】等视频端给出"是否精确裁剪"的统一决策（约一帧解码时间）
        if (!awaitAudioSeekDecision()) {
            // 【2026-11-05 seek 取证】原 5ms 轮询在 seek 里就是一段白等
            // （实测 aseek->flush / flush->firstdec 各出现 5~7ms 台阶）。
            // 决策落定由视频端置位，这里 1ms 粒度足够，且只在 seek 期间生效。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        // 如果在 seek 或 pause 中，等待
        if (is_seeking_ || pause_.paused_) {
            // seek 期间音频线程要尽快看到门控解除（原 10ms 台阶）；暂停态
            // 没有时限要求，保持 10ms 以免空转耗 CPU。
            const int gate_ms = is_seeking_.load() ? 2 : 10;
            std::this_thread::sleep_for(std::chrono::milliseconds(gate_ms));
            continue;
        }

        // 从音频包队列读取
        if (!audio_packet_queue_ || !audio_packet_queue_->pop(pkt, 100)) {
            continue;
        }
        // 【修改340】切换瞬间的在途旧流包：不可交给新解码器（会解出垃圾）
        if (pkt->stream_index != audio_stream_index_.load()) {
            av_packet_unref(pkt);
            continue;
        }

        // 【修改317】包已取出但决策可能刚被置位（循环顶部检查与 pop 之间）：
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
        double audio_pts = 0.0;
        if (audio_decoder_.decode(pkt, &audio_pts)) {
            // 【A5·2026-11-11】解码期间 flush 请求被置位（executeSeek 的 flush
            // 在 demux 线程并发执行）：本帧由 flush 前出队的包解出，PTS 属于
            // 旧位置——音频线程自由读前可达数秒（PCM 队列按字节背压，实测连击
            // seek 下旧锚点比新落点超前 3.5~5.7s），把它当"首帧锚点"会让起播
            // 音频内容超前画面（用户报告的 seek 后音画不同步）。丢帧不记录，
            // 下一拍循环顶消费 flush_req 后从当前位置重解。flush_req 只有本
            // 线程消费，本帧解码期间它不会消失，判据无漏窗；本帧若已在
            // decode 内部推送 PCM，push 被 setQueueAbortCheck 的 flush_req
            // 判定拦下，不会进入 PCM 队列。
            if (audio_flush_req_.load(std::memory_order_relaxed)) {
                av_packet_unref(pkt);
                continue;
            }
            // 【D1】音频裁剪确认：精确模式下第一块 >= 目标的 PCM 已产出。
            // 这是"音频不再需要 exact target"的证据：解码器自身的丢帧判据用的是
            // trim_until_pts_ 副本，与 seek_exact_target_ 无关；到点后仅剩
            // "通知状态机可以清零"的语义。
            {
                const double exact =
                    seek_coord_.seek_exact_target_.load(std::memory_order_relaxed);
                const uint64_t ag = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                if (exact >= 0.0 && audio_pts >= exact - 1e-3 && audio_ack_gen_ != ag) {
                    audio_ack_gen_ = ag;
                    seek_coord_.noteAudioTrimAcked(ag);
                    MNP_LOGD_OUT("Audio", "trim.acked gen=%llu pts=%.3f target=%.3f",
                                 (unsigned long long)ag, audio_pts, exact);
                }
            }
            if (first_audio_pts_ == AV_NOPTS_VALUE) {
                first_audio_pts_ = audio_pts;
                if (pause_.audio_start_gate_) {
                    // 【音画同步】门控期间：只记录首个音频 PTS，等首帧视频
                    // （或 3s 超时）再统一启动时钟与输出，保证内容同时起步
                    gated_first_audio_pts_ = audio_pts;
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    gate_first_audio_ms_ = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                } else {
                    // 落点已锚定时：只有**落后于落点**（上一位置残帧）或**离谱
                    // 超前**（纪元错位）才算陈旧；落点后 0.75~3s 的读前属正常
                    // 产出（【G1】同 discardStaleAudioGate 的口径）。
                    if (seek_coord_.seek_landing_known_.load(std::memory_order_relaxed)) {
                        const double ref = audioGateLandingRef();
                        const double d = audio_pts - ref;
                        const bool stale = gate_ref_fix_ ? (d < -0.75 || d > 3.0)
                                                         : (std::fabs(d) > 0.75);
                        if (stale) {
                            std::cout << "[Audio] stale first audio (pts=" << audio_pts
                                      << "s landing=" << ref
                                      << "s) -> dropped" << "\n";
                            if (audio_queue_) {
                                audio_queue_->clear();
                            }
                            audio_flush_req_.store(true, std::memory_order_relaxed);
                            first_audio_pts_ = AV_NOPTS_VALUE;
                            pause_.audio_start_gate_ = true;
                            gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                                                std::memory_order_relaxed);
                            av_packet_unref(pkt);
                            continue;
                        }
                    }
                    double anchor_pts = audio_pts;
                    alignLiveAudioStart(anchor_pts);   // 【修改353】无门控路径同样对齐
                    synchronizer_.setAudioStartPts(anchor_pts);
                    // 【修改327】先锚定时钟再启动设备：旧顺序下 start 后到 anchor
                    // 之间设备已消费数据，回调读到上一位置的旧锚点（实测 -0.8s 抖动）。
                    audio_output_.anchorAudioClock(anchor_pts);
                    if (audio_queue_) {
                        audio_output_.start();
                    }
                    compensateAudioStartClock(anchor_pts);
                    checkAudioAnchor(anchor_pts, videoContentClock(), "audio-nongate");
                    // 【修改316】纯音频文件没有视频落点：首个音频帧就是本拍落点，
                    // 单独放行（传本世代，令牌仍由 executeSeek 布防）。
                    if (video_stream_index_ < 0) {
                        adoptSeekLandingClock(
                            audio_pts,
                            seek_coord_.seek_gen_.load(std::memory_order_relaxed));
                    }
                    // 【音画同步修复】若视频时间轴在音频锚点建立前已锚定（视频先行），
                    // 音频锚点建立后需重新对齐到媒体时间，否则引入固定音画偏移
                    if (first_video_pts_ != AV_NOPTS_VALUE && !video_baseline_has_audio_) {
                        first_video_pts_ = AV_NOPTS_VALUE;
                    }
                }
            }
        }

        // 【音画同步】门控超时释放：视频首帧迟迟未到（解码异常/渲染超慢），
        // 兜底启动音频，避免无限期静音。兜底值 300ms：快渲染环境首帧呈现
        // 通常 <100ms，永远走不到这里；慢渲染环境（如软件 OpenGL）把音频迟到
        // 上界从 3s 收到 0.3s。锚点仍是门控首帧 PTS，不产生累积偏差。
        if (pause_.audio_start_gate_ && gated_first_audio_pts_ != AV_NOPTS_VALUE) {
            // 【A9/A12·2026-11-12】seek 在途/待消费或连击静默窗内，超时兜底
            // 让位：连击期间 last_seek_landing_sec_ 停在几拍之前的旧落点
            // （A8 让位后落点帧尚未呈现/采纳），此时超时路径拿它做 stale
            // 判定与 retry-limit 降级，会把音频锚到旧落点（实测音频落后
            // 视频钟 80s）。让位后由新 seek 的落点帧呈现（present 路径，
            // 参考同拍）放行。
            if (seekQuietWindowActive()) {
                audio_gate_arm_ms_.store(0, std::memory_order_relaxed);
                av_packet_unref(pkt);
                continue;
            }
            // 【F1】精确追赶仍在途（视频还在解码丢弃 K→T）时超时兜底不放行：
            // 音频抢跑冻结画面正是用户失步症状。让位等落点帧呈现（present 路径）
            // 或追赶到点放弃后的重锚。F1 已把追赶钉在预算内，此处兜底防长尾。
            if (seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
                audio_gate_arm_ms_.store(0, std::memory_order_relaxed);
                av_packet_unref(pkt);
                continue;
            }
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long long now_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            // 精确 seek 的首帧包含"关键帧→目标"的追赶解码（实测 150~280ms，
            // 预算上限 700ms），300ms 兜底会把音频提前放出来（实测 -0.30s 偏差、
            // 视频随后丢帧追）。凡精确 seek 在途，原生也等到 1.5s。
            const bool exact_pending =
                seek_coord_.seek_exact_target_.load(std::memory_order_relaxed) >= 0.0;
            const long long gate_timeout_ms =
                headless_ ? 10000 : (exact_pending ? 1500 : 300);
            if (now_ms - gate_first_audio_ms_ > gate_timeout_ms) {
                if (discardStaleAudioGate("timeout")) {
                    av_packet_unref(pkt);
                    continue;
                }
                pause_.audio_start_gate_ = false;
                // headless：兜底触发时同时放行视频推进（宿主一直不呈现，退回旧行为）
                headless_gate_timeout_.store(true, std::memory_order_relaxed);
                double anchor_pts = gated_first_audio_pts_;
                alignLiveAudioStart(anchor_pts);   // 【修改353】同门控释放路径
                synchronizer_.setAudioStartPts(anchor_pts);
                gated_first_audio_pts_ = AV_NOPTS_VALUE;
                // 【修改327】先锚定时钟再启动设备（同上）。
                audio_output_.anchorAudioClock(anchor_pts);
                if (audio_queue_) {
                    audio_output_.start();
                }
                compensateAudioStartClock(anchor_pts);
                checkAudioAnchor(anchor_pts, videoContentClock(), "audio-timeout");
                std::cout << "[Audio] Audio start gate timed out ("
                          << gate_timeout_ms << "ms), audio started" << "\n";
                jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 2, 0,
                                              anchor_pts, audioGateLandingRef(),
                                              getCurrentTime());
                jishi::pipeline::diag::set_gate_armed(false);
            }
        }

        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);
    MNP_LOGD_OUT("Pipeline", "Audio decode thread exited");
}

// ===================================================================
// 【修改393a】P4.1/P2.3 调优决策整体迁至 RenderTuner（pipeline/render_tuner.cpp，
// 状态与注释随代码块整体迁移）。本段保留三样东西：
//   ① periodicHousekeeping 既有调用点的转发（每 120 帧，渲染线程）；
//   ② RenderTuner::Host 的纯转发实现——取值点与调用时序一字不变；
//   ③ queue_capacity_max_/target_ 留本类（max 被 demuxLoop 跨线程写，见 2785）。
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
    return queue_capacity_max_;
}
void AsyncPipeline::applyQueueCapacity(size_t target) {
    if (target != queue_capacity_target_) {
        queue_capacity_target_ = target;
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

bool AsyncPipeline::handleEvents() {
    // 【蓝图 K 项】事件统一 MnpEvent 流：注入队列（seek 压测）+ 窗口系统
    // （原生/SDL 兜底/SW 直译）+ 插件命令队列 + C ABI 控制命令。
    // headless 模式：无窗口事件——只消费外部控制命令与插件命令。
    // 【修改346】先把覆盖层坐标系同步到当前 drawable：窗口被拖动缩放/最大化后，
    // 控制栏与 OSD 必须按新尺寸重排，否则整层会被非等比拉伸（文字变形/发糊）。
    syncOverlayLayoutToDrawable();
    jishi::platform::MnpEvent event;
    while (drainInjectedEvent(event) || (!headless_ && renderer_.pollWindowEvent(event))) {
        // 【修改346】记下窗口逻辑尺寸：SDL HiDPI 下鼠标事件是逻辑坐标，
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
        // 【修改338】控制条先做命中测试：点在条上就消费，避免同时触发底层行为
        {
            jishi::ui::ControlBarAction act;
            // 【修改338】鼠标坐标换算：事件坐标是窗口逻辑像素，控制条按渲染
            // （=drawable 物理像素）布局；Win32/X11 两者相同，SDL HiDPI 不同。
            jishi::platform::MnpEvent ui_ev = event;
            int dw = 0, dh = 0;
            renderer_.getDrawableSize(&dw, &dh);
            control_host_.bar().setPixelViewport(dw, dh);   // 【修改339】UI 按物理像素定尺
            const int lw = window_logical_w_ > 0 ? window_logical_w_ : dw;
            const int lh = window_logical_h_ > 0 ? window_logical_h_ : dh;
            if (lw > 0 && lh > 0 &&
                (lw != renderer_.getWidth() || lh != renderer_.getHeight())) {
                ui_ev.mouse_x = event.mouse_x * (float)renderer_.getWidth() / (float)lw;
                ui_ev.mouse_y = event.mouse_y * (float)renderer_.getHeight() / (float)lh;
            }
            if (control_host_.bar().handleEvent(
                    ui_ev, renderer_.getWidth(), renderer_.getHeight(),
                    pause_.paused_.load(std::memory_order_relaxed), getCurrentTime(),
                    getDuration(),
                    controller_ ? controller_->getVolume() : 100,
                    mnpUiNowMs(), &act)) {
                switch (act.type) {
                    case jishi::ui::ControlBarAction::TogglePlay:
                        if (pause_.paused_.load(std::memory_order_relaxed)) {
                            controller_->play();
                        } else {
                            controller_->pause();
                        }
                        break;
                    case jishi::ui::ControlBarAction::Seek:
                        // 【MNP_DRAG_PREVIEW=keyframes】拖动中只给关键帧预览（mpv 的
                        // --seekbarkeyframes）；松手/点击仍 exact（默认行为不变）。
                        seek_mode_keyframes_.store(
                            control_host_.bar().dragging() && dragPreviewKeyframes(),
                            std::memory_order_relaxed);
                        controller_->seek(act.value);
                        if (control_host_.bar().dragging()) {
                            control_host_.preview().request(act.value);   // 目标变 ⇒ 预览跟上
                        }
                        break;
                    case jishi::ui::ControlBarAction::SetVolume:
                        controller_->setVolume((int)(act.value + 0.5));
                        break;
                    case jishi::ui::ControlBarAction::ToggleFullscreen:
                        toggleFullscreen();
                        break;
                    // 【修改339】二期按钮：截图/倍速/音轨/字幕
                    case jishi::ui::ControlBarAction::Screenshot:
                        requestScreenshot();
                        break;
                    case jishi::ui::ControlBarAction::SetSpeed:
                        setSpeed(act.value);
                        break;
                    case jishi::ui::ControlBarAction::SetAudioTrack:
                        switchAudioTrack(act.index);
                        break;
                    case jishi::ui::ControlBarAction::SetSubtitleTrack:
                        if (act.index < 0) {
                            subtitle_renderer_.disableSubtitle();
                            showOsd("字幕: 关闭", 1200, 1);
                        } else if (subtitle_renderer_.activateSubtitleFile(
                                       (size_t)act.index)) {
                            showOsd("字幕: " + subtitle_renderer_.currentSubtitleName(),
                                    1500, 1);
                        }
                        break;
                    // 【修改341】上一/下一频道（媒体边界：交给宿主/媒体层）
                    case jishi::ui::ControlBarAction::PrevMedia:
                        controller_->mediaNav(-1);
                        break;
                    case jishi::ui::ControlBarAction::NextMedia:
                        controller_->mediaNav(1);
                        break;
                    case jishi::ui::ControlBarAction::SelectPlaylist:
                        if (playlist_select_) playlist_select_(act.index);
                        break;
                    default:
                        break;
                }
                if (controller_->shouldQuit()) {
                    return true;
                }
                continue;
            }
        }
        controller_->handleInput(event);
        if (controller_->shouldQuit()) {
            return true;
        }
    }

    // 【P4.4】插件命令（【蓝图 K 项】原 SDL 自定义事件 → 内部队列；
    // 仍在渲染线程执行 controller 命令，时序契约不变）
    if (plugins_) {
        while (char* cmd = plugins_->popCommand()) {
            controller_->executeCommandText(cmd);
            free(cmd);
            if (controller_->shouldQuit()) {
                return true;
            }
        }
    }

    // 【任务C】外部控制接口：取出 C ABI 命令队列中的命令并执行
    // （Python/Qt/IPC 通过 mnp_ctl_command 投递；此处在主循环消费，线程安全）
    {
        char cmd[MNP_CTL_CMD_MAX];
        while (mnp_ctl_pump(mnp_ctl_default(), cmd, sizeof(cmd)) > 0) {
            controller_->executeCommandText(cmd);
            if (controller_->shouldQuit()) {
                return true;
            }
        }
    }
    return false;
}

// 【蓝图 K 项】注入事件排空（seek 压测自注入；原 SDL_PushEvent 队列）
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
    // 【修改324】av_frame_clone/av_frame_ref **不复制 opaque**：pinned 帧的槽位指针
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
        // 【修改389b】控制栏 tick 已前移到主循环每圈（见 start() 主循环 3.5 段）：
        // 长按期间本分支不是 tick 的可靠落点——队列被连发 seek 反复 clear、
        // 音频门控又让落点帧停在 applySyncPolicy 的等待里，主循环可能整段
        // 卡在那儿到不了本分支。这里保持纯等待。
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ===================================================================
// 【P4.4】插件系统接线
// ===================================================================

void AsyncPipeline::setPluginManager(jishi::core::plugin::PluginManager* pm) {
    plugins_ = pm;
    if (plugins_) {
        plugins_->bindController(controller_.get());  // controller_ 构造即创建
    }
}

// 【T6-①】拖放/loadfile 的落地点交给 main（播放列表在那里）
void AsyncPipeline::setOnDroppedFile(std::function<bool(const std::string&)> sink) {
    controller_->setFileSink(std::move(sink));
}

// 【#143】宿主 GL 渲染 sink：只对头less + D3D11VA + 同厂商启用。
// 真正的零拷贝资源注册在宿主侧（mnp_render），这里只切解码输出的传输模式。
bool AsyncPipeline::enableExternalGlInterop(const char* gl_renderer) {
    if (!headless_) {
        std::cout << "[Renderer] external GL sink refused: not a headless engine"
                  << "\n";
        return false;
    }
    if (!video_decoder_.isHardwareDecoding() ||
        video_decoder_.getActiveHwBackend() != jishi::core::HwBackend::D3D11VA) {
        std::cout << "[Renderer] external GL sink refused: decode backend is "
                  << (video_decoder_.isHardwareDecoding()
                          ? jishi::core::hwBackendName(
                                video_decoder_.getActiveHwBackend())
                          : "software")
                  << " (need D3D11VA)" << "\n";
        return false;
    }
    const std::string dec = video_decoder_.hwAdapterName();
    const std::string dv = gpuVendorOf(dec);
    const std::string gv = gpuVendorOf(gl_renderer ? gl_renderer : "");
    if (!dv.empty() && !gv.empty() && dv != gv) {
        std::cout << "[Renderer] external GL sink refused: cross-adapter (decode="
                  << dv << " " << dec << " / gl=" << gv << " "
                  << (gl_renderer ? gl_renderer : "?") << ")" << "\n";
        return false;
    }
    video_decoder_.enableInteropPassthrough(2);
    external_gl_interop_.store(true, std::memory_order_relaxed);
    std::cout << "[Renderer] external GL sink: D3D11VA zero-copy enabled (decode="
              << dec << " / gl=" << (gl_renderer ? gl_renderer : "?") << ")"
              << "\n";
    return true;
}

bool AsyncPipeline::enableExternalCudaInterop(unsigned gl_probe_texture) {
    if (!headless_ || !video_decoder_.isHardwareDecoding() ||
        video_decoder_.getActiveHwBackend() != jishi::core::HwBackend::CUDA) {
        std::cout << "[Renderer] CUDA sink refused: decode backend is "
                  << (video_decoder_.isHardwareDecoding()
                          ? jishi::core::hwBackendName(
                                video_decoder_.getActiveHwBackend())
                          : "software")
                  << "\n";
        return false;
    }
    if (gl_probe_texture == 0) {
        std::cout << "[Renderer] CUDA sink refused: no GL probe texture"
                  << "\n";
        return false;
    }
    jishi::gfx::cuda_gfx_set_context(video_decoder_.getHwDeviceCtx());
    if (!jishi::gfx::cuda_gfx_context_ready()) {
        // 【修改324】不再静默：上下文没绑上时 probe 直接 false，旧实现连一行日志都没有，
        // 外部只能看到"没升级"，分不清"不支持"与"根本没探测"。
        std::cout << "[Renderer] CUDA sink: CUDA context not ready -> CPU upload fallback"
                  << "\n";
        return false;
    }
    if (!jishi::gfx::cuda_gfx_probe_gl_interop(
            gl_probe_texture, 0x0DE1u /* GL_TEXTURE_2D */)) {
        return false;
    }
    video_decoder_.enableInteropPassthrough(2);
    external_gl_interop_.store(true, std::memory_order_relaxed);
    std::cout << "[Renderer] external GL sink: CUDA zero-copy enabled"
              << "\n";
    return true;
}

void AsyncPipeline::disableExternalGlInterop() {
    external_sink_state_.store(2, std::memory_order_relaxed);   // 【修改324】回退也是终态
    if (!external_gl_interop_.exchange(false)) {
        return;
    }
    video_decoder_.disableInteropPassthrough();
    std::cout << "[Renderer] external GL sink disabled -> CPU upload fallback"
              << "\n";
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

// 【T6-④】--hwdec 落地：必须在 load 前（解码器在 load 里按偏好挑后端）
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
    const size_t n = v.size() < cap - 1 ? v.size() : cap - 1;
    v.copy(buf, n);
    buf[n] = '\0';
    return static_cast<int>(n);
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
// 【修改45】网络无进展看门狗（拒绝型长断连可感知化）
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

    // 【架构债抽取①】判定委托 net_：本函数只负责取时间与执行 OSD
    int64_t buf = demux_buffered_pts_.load();
    const auto action = net_.watchdogTick(
        buf == AV_NOPTS_VALUE ? jishi::pipeline::NetworkResilience::kNoPts : buf, now);

    if (action == jishi::pipeline::NetworkResilience::Action::StallBegin) {
        std::cout << "[Net] net.stall state=begin no_progress_s="
                  << net_.config().stall_threshold_s
                  << " (lavf internal retry loop? waiting for recovery)" << "\n";
        showOsd("网络中断，等待恢复…", 5000, 1);
    } else if (action == jishi::pipeline::NetworkResilience::Action::StallEnd) {
        showOsd("网络恢复", 2000, 1);
        std::cout << "[Net] net.stall state=end (demux progress resumed)" << "\n";
    }
}

// 【T6-②】截图消费的唯一实现。此前只有"播放中逐帧呈现"这一条路径会消费
// screenshot_pending_ ⇒ 暂停时按 P 静默无反馈（画面明明就停在那儿，最该能截）。
// 暂停路径每次都会重画 last_video_frame_ 并 swap，所以在 swap 前调用同样有效。
void AsyncPipeline::consumePendingScreenshot() {
    if (!screenshot_pending_) return;
    screenshot_pending_ = false;
    time_t tt = time(nullptr);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    char name[128];
    strftime(name, sizeof(name), "screenshot_%Y%m%d_%H%M%S.ppm", &tmv);
    if (renderer_.saveScreenshot(name)) {
        showOsd(std::string("已截图: ") + name, 2000, 1);
        std::cout << "[Input] screenshot saved: " << name << "\n";
    } else {
        showOsd("截图失败", 1500, 1);
        std::cout << "[Input] screenshot FAILED: " << name << "\n";
    }
}

// 【修改339】控制条统一 tick：播放路径每帧、暂停路径每 100ms 调一次。
// 播放时 periodic=true（可见期间 10Hz 兜底重绘）；暂停时 false（只在 dirty 时重绘，
// 不破坏"暂停不空转渲染"的既有优化）。
// 【修改393c】tick 主体已逐字迁至 jishi::ui::ControlBarHost::tick
//（ui/control_bar_host.cpp）；此处保留三个既有调用点（主循环每圈 /
// renderFrameFromQueue 尾部 / handlePausedState）的转发。
bool AsyncPipeline::tickControlBar(bool paused, double cur, double dur, bool periodic) {
    return control_host_.tick(*this, paused, cur, dur, periodic);
}

// ---- 【修改393c】ControlBarHost::Host 纯转发（取值点与调用时序一字不变）----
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
    return subtitle_renderer_.subtitleFileCount();
}
std::string AsyncPipeline::subtitleTrackName(size_t i) {
    return subtitle_renderer_.subtitleFileName(i);
}
int AsyncPipeline::activeSubtitleIndex() {
    return subtitle_renderer_.activeSubtitleIndex();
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

void AsyncPipeline::handlePausedState() {
    // 【S4】暂停态收到过恢复请求（seek 在途时被推迟）：在暂停分支入口补执行，
    // 不能只依赖循环顶部 tick——暂停态渲染循环可能长时间停在本分支。
    if (resume_pending_.load(std::memory_order_relaxed) && !is_seeking_) {
        resume_pending_.store(false, std::memory_order_relaxed);
        resumePlayback();
        return;
    }
    // 【修改307】暂停态 seek 落点：把 seek 后的第一帧弹入显示（等价自动
    // 帧步进一次）——此前 headless 直接休眠、原生只重画旧帧，暂停后 seek
    // 只有状态更新、画面不动（双平台同一缺陷）。
    bool seek_landed = false;
    if (pause_.paused_seek_frame_pending_.load()) {
        if (video_queue_ && video_queue_->size() > 0) {
            uint64_t landed_gen = 0;
            AVFrame* landed = video_queue_->pop(nullptr, &landed_gen);
            if (landed) {
                const double landed_sec =
                    landed->pts == AV_NOPTS_VALUE ? -1.0 : landed->pts * av_q2d(time_base_);
                const bool k_stage = pause_k_stage_.load(std::memory_order_relaxed);
                const bool k_first = k_stage && !pause_k_shown_.load(std::memory_order_relaxed);
                const uint64_t k_gen = pause_k_gen_.load(std::memory_order_relaxed);
                const double k_pts = pause_k_pts_.load(std::memory_order_relaxed);
                // 【D5】两段显示的三种弹出：
                //   · K（关键帧首帧，普通帧 landed_gen==0）：只换底图，不动时钟/进度；
                //   · T（替换）：世代一致才允许，替换后走原有落点收口；
                //   · 旧世代的 T：丢弃并保留 K（旧 seek 的 T 不得替换新 seek 的 K）。
                constexpr double kPauseKGopLimitSec = 10.0;   // 1 GOP 合理上限（本片 3.07s）
                bool take_as_k = false;
                bool keep_frame = true;
                const char* drop_reason = nullptr;
                if (k_first && landed_gen == 0) {
                    take_as_k = true;
                } else if (k_stage) {
                    const uint64_t cur_gen =
                        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                    if (landed_gen == 0 || landed_gen != k_gen || k_gen != cur_gen) {
                        keep_frame = false;
                        drop_reason = "gen_mismatch";
                    } else if (k_pts >= 0.0 && landed_sec - k_pts > kPauseKGopLimitSec) {
                        keep_frame = false;
                        drop_reason = "gop_exceeded";
                    }
                }
                if (!keep_frame) {
                    video_queue_->releaseFrame(landed);
                    // 丢弃的若是上一拍的落点帧，队列里可能还有本拍的 K：
                    // 保持待弹状态，下一拍立刻弹 K（否则 K 要等 T 入队才上屏）。
                    pause_.paused_seek_frame_pending_.store(
                        video_queue_->size() > 0, std::memory_order_relaxed);
                    if (seektrace::enabled()) {
                        char extra[192];
                        snprintf(extra, sizeof(extra),
                                 "reason=%s gen=%llu land_gen=%llu pts=%.3f k_pts=%.3f",
                                 drop_reason, (unsigned long long)k_gen,
                                 (unsigned long long)landed_gen, landed_sec, k_pts);
                        seektrace::log("pause.t_replace_drop",
                                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                } else {
                {
                    std::lock_guard<std::mutex> lk(last_frame_mu_);
                    if (last_video_frame_) {
                        video_queue_->releaseFrame(last_video_frame_);
                    }
                    last_video_frame_ = landed;   // 所有权移交
                }
                pause_.paused_seek_frame_pending_.store(false);
                if (take_as_k) {
                    // 【D5】K 先上屏：只换底图。时钟/进度/just_seeked 一律不动
                    //（UI 跟 T；K 只负责"按下去马上有画面"）。
                    pause_k_shown_.store(true, std::memory_order_relaxed);
                    paused_seek_shown_.fetch_add(1, std::memory_order_relaxed);
                    seek_landed = true;
                    if (seektrace::enabled()) {
                        struct timespec ts_k;
                        clock_gettime(CLOCK_MONOTONIC, &ts_k);
                        const long long now_ms =
                            ts_k.tv_sec * 1000LL + ts_k.tv_nsec / 1000000LL;
                        const long long req_ms =
                            pause_k_req_ms_.load(std::memory_order_relaxed);
                        const long long wait_ms =
                            req_ms > 0 ? (now_ms - req_ms) : -1;
                        char extra[192];
                        snprintf(extra, sizeof(extra),
                                 "kind=pause_k pts=%.3f gen=%llu req_seq=%llu wait_ms=%lld target=%.3f",
                                 landed_sec, (unsigned long long)k_gen,
                                 (unsigned long long)seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                 wait_ms,
                                 seek_landing_target_.load(std::memory_order_relaxed));
                        seektrace::log("pause.k_present", k_gen,
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                } else {
                    if (k_stage) {
                        // 【D5】T 替换 K：记录差异度量与替换方式。
                        // 淡入受渲染后端无帧级 alpha 限制未实现 ⇒ frames=0。
                        if (seektrace::enabled()) {
                            char extra[192];
                            snprintf(extra, sizeof(extra),
                                     "mode=hard k_pts=%.3f t_pts=%.3f delta_ms=%.1f hist=na",
                                     k_pts, landed_sec,
                                     (k_pts >= 0.0 ? (landed_sec - k_pts) * 1000.0 : -1.0));
                            seektrace::log("pause.t_replace", k_gen,
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           extra);
                            seektrace::log("pause.t_replace_fade", k_gen,
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           "frames=0 duration_ms=0 reason=no_alpha_backend");
                        }
                        pause_k_stage_.store(false, std::memory_order_relaxed);
                        pause_k_shown_.store(false, std::memory_order_relaxed);
                        pause_k_pts_.store(-1.0, std::memory_order_relaxed);
                    }
                // 【seek 时序台账】暂停态落点帧已弹入显示底图（=新画面已换）
                if (seektrace::enabled()) {
                    char extra[160];
                    snprintf(extra, sizeof(extra), "kind=paused_show pts=%.3f landing_gen=%llu",
                             landed->pts == AV_NOPTS_VALUE ? -1.0
                                                           : landed->pts * av_q2d(time_base_),
                             (unsigned long long)landed_gen);
                    seektrace::log("pause.show",
                                   seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                   seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                   extra);
                }
                // 【修改399】本拍落点已弹出（所有权已移交 last_video_frame_，
                // 后续 clear 不会再丢）⇒ 放行 demux 消费下一拍。计数放在
                // 移交之后：入队≠上屏，暂停态唯一的推进证据就是这次弹出。
                paused_seek_shown_.fetch_add(1, std::memory_order_relaxed);
                seek_landed = true;
                // 暂停态不走 applySyncPolicy（无音画同步判定）：落点标记在这里
                // 消费掉，避免同一 PTS 之后重新进入播放路径时再命中一次。
                if (landed->pts != AV_NOPTS_VALUE) {
                    seek_landing_pts_.store(-1.0, std::memory_order_relaxed);
                }
                if (seek_prof_enabled_ && seek_prof_.push_ms.load() != 0) {
                    seek_prof_.pop_ms.store(seekProfNowUs());   // 暂停态落点帧被弹出
                }
                // 【修改316】暂停态落点帧：绝对时间轴校正到它的 PTS
                // （关键帧模式下画面在 T-K 处，字幕/进度不能再按 T 走）
                if (landed->pts != AV_NOPTS_VALUE) {
                    const double landed_sec = landed->pts * av_q2d(time_base_);
                    // 暂停态没有渲染循环，兜底锚定与落点锚定都在这里收口；
                    // 两者都只认本世代帧（跨世代落点=上一拍位置，不得改时钟）。
                    const uint64_t paused_cur_gen =
                        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                    if (landed_gen == 0 || landed_gen == paused_cur_gen) {
                        forceSeekAnchorOnFirstPresented(landed->pts);
                    }
                    adoptSeekLandingClock(landed_sec, landed_gen);
                    // 单发 seek 的落点已真正上屏：清掉"刚 seek"的显示意图，
                    // 让 pos/进度条回到落点 K（门禁判据）。连击拖动中（已有
                    // 下一拍请求）必须保留意图，否则进度条会随每个关键帧
                    // 回退、与手指脱节。
                    if (!seek_coord_.seek_req_pending_.load(std::memory_order_relaxed)) {
                        seek_coord_.just_seeked_.store(false, std::memory_order_relaxed);
                        noteSeekFirstFrame();
                    }
                    // 暂停位置直接取落点帧 PTS：getCurrentTime() 在暂停态读的是
                    // 这里刚写下的冻结值，不能反查（会拿到上一拍）。
                    pause_.paused_media_time_.store(landed_sec,
                                                    std::memory_order_relaxed);
                }
                }
                }
            }
        }
        if (headless_ && seek_landed) {
            AVFrame* shown = nullptr;
            {
                std::lock_guard<std::mutex> lk(last_frame_mu_);
                if (last_video_frame_) {
                    shown = av_frame_alloc();
                    if (shown) av_frame_ref(shown, last_video_frame_);
                }
            }
            if (shown) {
                storeDisplayFrame(shown);   // 显示邮箱 → Qt render_frame
                std::cout << "[Seek] landing frame stored (pts="
                          << shown->pts << ")" << "\n";
                av_frame_free(&shown);
            }
        }
    }
    // 【渲染 API】头less 模式：无窗口渲染——暂停时显示帧保持最后一帧即可
    if (headless_) {
        // 【修改399】有待显示的落点帧（或刚弹出一帧）时快速轮询：暂停态
        // 每拍上屏靠本函数推进，50ms/100ms 的兜底节拍会让连发拍次被合并。
        const bool waiting = pause_.paused_seek_frame_pending_.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(
            (waiting || seek_landed) ? 5 : 50));
        return;
    }
    // 【P4.1】暂停路径不做渲染直通：暂停时无端到端延迟需求，且 OSD 是
    // 唯一的用户反馈通道（音量/seek/音轨提示），跳过会让低延迟模式无反馈。
    // 【P3.1】帧步进：弹出下一帧替换 last_video_frame_，随后走正常暂停渲染
    // （ demux 线程暂停时不预解码，步进范围=已缓冲帧）
    bool stepped_now = false;
    if (frame_step_pending_) {
        stepped_now = true;
        frame_step_pending_ = false;
        // 【修改307】帧步进消费了待显示的落点帧：收口一次放行，避免再自动弹帧
        pause_.paused_seek_frame_pending_.store(false);
        AVFrame* stepped = video_queue_->pop();
        if (stepped) {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                video_queue_->releaseFrame(last_video_frame_);
            }
            last_video_frame_ = video_queue_->acquireFrame();
            if (last_video_frame_) {
                av_frame_ref(last_video_frame_, stepped);
            }
            video_queue_->releaseFrame(stepped);
        }
    }

    if (!pause_.paused_) return;

    // 【#47 第一步】暂停时不再每 100ms 做一次"全量合成 + swap"。
    // 证据（修改131）：暂停 11s 期间最热线程仍烧 6.4 core-%，而播放时是 9.0 ——
    // 也就是说暂停路径的 CPU 几乎全是空转：画面、字幕、OSD 都没变，视频层却每圈
    // 重新上传+绘制（10Hz × ~6ms）。改成"有变化才画"，并留一个 500ms 兜底节拍。
    // 判据刻意取保守的并集（宁可多画一帧，也不能让该更新的东西不更新）：
    //   · 刚进暂停必须画（前缓冲区可能没有我们要显示的内容）；
    //   · 帧步进 / 截图请求 / 外部 requestRepaint ⇒ 必须画（截图消费点就在下面的
    //     swap 之前，跳过会让修改124 接好的"暂停截图"再次静默失效）；
    //   · OSD 还挂着（hasOsdToShow()）或位图脏 ⇒ 必须画，否则提示不会到期消失；
    //   · 窗口尺寸变了 ⇒ 必须画（resize 没有统一的失效通知通道，只能自己比对）；
    //   · 其余情况每 500ms 兜底画一次：遮挡/最小化恢复这类"系统擦了我们却收不到
    //     事件"的情形因此有 500ms 上界，而不是永远停在旧帧。
    // 【修改394b】以下局部变量原以 paused_ 前缀命名（paused_now/paused_size_changed
    // 等），与迁入 PlaybackPauseState 的成员前缀替换规则冲突，改为无前缀命名——
    // 纯重命名，语义与取值一字不变。
    const auto cur_now = std::chrono::steady_clock::now();
    const bool size_changed = (renderer_.getWidth() != pause_.paused_last_w_ ||
                               renderer_.getHeight() != pause_.paused_last_h_);
    // 用"类型变化 + 位图脏"代替 hasOsdToShow()：暂停图标是**常驻** OSD，
    // 用 hasOsdToShow() 会让门控永远为真（第一版实测暂停仍 7.2 core-%，根本没降）。
    // 提示到期由下面的 500ms 兜底节拍负责（到期路径不置脏是现有实现的事实）。
    const auto osd_type_now = subtitle_renderer_.getOsdType();
    const bool osd_changed = (osd_type_now != pause_.paused_last_osd_type_);
    pause_.paused_last_osd_type_ = osd_type_now;
    const bool overdue =
        std::chrono::duration_cast<std::chrono::milliseconds>(cur_now - pause_.paused_last_render_)
            .count() >= 500;
    // 【修改339】暂停态也要画控制条：此前暂停路径整段没有 UI 层，菜单/按钮
    // "看得到（上一帧残留）却点不中"，截图里也完全没有条。periodic=false：
    // 只在 dirty 时重画，保持"暂停不空转渲染"。
    const bool bar_visible =
        loop_driver_->pumpPaused();   // 【修改401·3a/C6】periodic=false 经驱动转发
    const bool bar_changed =
        (bar_visible != pause_.paused_bar_drawn_) ||
        (bar_visible && control_host_.bar().dirty());
    const bool must_render =
        !pause_.paused_rendered_once_ || stepped_now || seek_landed ||
        screenshot_pending_.load() ||
        needs_repaint_.load() || osd_changed ||
        subtitle_renderer_.isOsdBitmapDirty() ||
        size_changed || bar_changed || overdue;
    if (!must_render) {
        // 【修改399】同上：落点帧在等队列（或刚弹出），用 5ms 轮询，
        // 不用 100ms 兜底节拍（33ms 连发会把多拍合并成一拍）。
        const bool waiting = pause_.paused_seek_frame_pending_.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(
            (waiting || seek_landed) ? 5 : 100));
        return;
    }
    pause_.paused_rendered_once_ = true;
    pause_.paused_last_render_ = cur_now;
    pause_.paused_last_w_ = renderer_.getWidth();
    pause_.paused_last_h_ = renderer_.getHeight();

    // 【R-P1】整段改走 IRenderer：env 门控 + GPU 私件的两层判断都在实现里
    if (renderer_.gpuPathActive()) {
        AVFrame* frame_ref = nullptr;
        {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                frame_ref = av_frame_alloc();
                if (frame_ref) av_frame_ref(frame_ref, last_video_frame_);
            }
        }
        if (frame_ref) {
            renderer_.setOverlayPausedFlag(false);
            renderer_.render(frame_ref);
            renderer_.setOverlayPausedFlag(true);
            av_frame_free(&frame_ref);
        } else {
            // 【修改409·④】没有定格底图：这拍只剩覆盖层，D3D11 FLIP_DISCARD 的
            // 后备缓冲内容未定义（用户看到黑屏）。计数供门禁断言"暂停切档不黑屏"。
            paused_base_missing_.fetch_add(1, std::memory_order_relaxed);
        }

        double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
        subtitle_renderer_.render(current_time);
        renderer_.drawSubtitles(subtitle_renderer_.getAssImageList());

        subtitle_renderer_.renderOsdToTexture(nullptr,
                                              renderer_.getWidth(),
                                              renderer_.getHeight());
        if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                              subtitle_renderer_.getOsdBitmapWidth(),
                              subtitle_renderer_.getOsdBitmapHeight(),
                              subtitle_renderer_.isOsdBitmapDirty())) {
            subtitle_renderer_.clearOsdUploadPending();
        }
        // 【修改339】暂停态控制条（含菜单/拖动预览）：画在截图之前，截图包含 UI
        if (bar_visible) {
            int bw = 0, bh = 0;
            const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
            if (bmp && renderer_.drawProgress(
                           const_cast<unsigned char*>(bmp), bw, bh,
                           control_host_.bar().dirty())) {
                control_host_.bar().clearDirty();
            }
        }
        pause_.paused_bar_drawn_ = bar_visible;
        consumePendingScreenshot();   // 【T6-②】暂停时也要能截图（swap 前，内容有效）
        renderer_.swapWindow();  // 【蓝图 K 项】swap 走窗口系统（GL 路径）
    } else {
        double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
        subtitle_renderer_.render(current_time);
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
        pause_.paused_bar_drawn_ = bar_visible;
        consumePendingScreenshot();   // 【T6-②】软件路径同样给反馈（截不成会明说"截图失败"）
        SDL_RenderPresent(renderer_.getSdlRenderer());
    }
    if (seek_prof_enabled_) {
        finishSeekProfile("paused");   // 暂停态 seek 的落点帧已上屏
    }

    // 【修改399】刚显示落点帧（或还有一拍在等）时快速回到顶部轮询；
    // 静止暂停仍保持 100ms 兜底节拍（#47 的"不空转"语义不变）。
    std::this_thread::sleep_for(std::chrono::milliseconds(
        (seek_landed || pause_.paused_seek_frame_pending_.load()) ? 5 : 100));
}

namespace {
// 【R1】这些原本是 renderFrameFromQueue 的函数内 static；拆成多个成员函数后要共享。
// 提到**文件作用域**（而不是成员）是刻意的：保持"每进程共享"的现状语义，改成
// per-instance 属于行为变更（多实例测试下计数会重排），留给单独一轮取证。
int g_dbg_renders = 0;      // SYNCDBG：本窗口渲染帧数
int g_dbg_drops = 0;        // SYNCDBG：本窗口丢弃帧数
int g_sync_log_count = 0;   // [VIDEO SYNC] 打印/速度微调的分帧计数
// 【#97-a】同一帧的两个时刻配对用：applySyncPolicy 里记下"将要画的那一帧的媒体时间"，
// presentGpu 在 swapWindow 返回之后读音频时钟。D3D11 走 `Present(1, 0)`（vsync 阻塞）、
// GL 走 `SwapInterval(1)` ⇒ swap 返回≈已上屏，这一个读数才接近"观众看到的偏移"。
double g_avres_vt = 0.0;
bool g_avres_pending = false;
std::chrono::steady_clock::time_point g_seg0_prev;   // REND-TIMING 的 lap 基准

// 【MEM 取证·MNP_MEM_DIAG】帧像素缓冲字节：与 VideoFrameQueue::heldBytes 同口径
// （按 buf 累加；单帧内不会重复引用同一 buffer）。
static long long mnpFrameBytes(const AVFrame* f) {
    if (!f) return 0;
    long long n = 0;
    for (int i = 0; i < AV_NUM_DATA_POINTERS && f->buf[i]; ++i) {
        n += (long long)f->buf[i]->size;
    }
    return n;
}

// 【MEM 取证】进程 RSS（MB）。Windows 走 startup_probe.h 已有的
// K32GetProcessMemoryInfo 手写布局（不在这里拉 windows.h/psapi.h——那会牵连
// FFmpeg 头且与 startup_probe 的 MnpWinPMC 重定义冲突），Linux 读 /proc/self/statm。
// 只被 MNP_MEM_DIAG 的周期打印调用，默认路径零开销。
static double mnpProcessRssMb() {
#ifdef _WIN32
    MnpProbeMem m = mnpStartupProbeMem();
    return m.ok ? (double)m.ws_bytes / (1024.0 * 1024.0) : -1.0;
#else
    FILE* fp = fopen("/proc/self/statm", "r");
    if (!fp) return -1.0;
    long pages = 0, resident = 0;
    const int ok = fscanf(fp, "%ld %ld", &pages, &resident);
    fclose(fp);
    if (ok != 2) return -1.0;
    return (double)resident * (double)sysconf(_SC_PAGESIZE) / (1024.0 * 1024.0);
#endif
}

// 【修改393a】RenderDiag/renderDiag 迁至 pipeline/render_tuner.{h,cpp}
}  // namespace

// 【R1】每帧固定动作：调度调优 / 进度落盘 / 统计窗口 / A-B 循环
void AsyncPipeline::periodicHousekeeping() {
    // 【P2.3】周期性解码调度调优（每 120 帧 ≈ 4-5s）
    if (++perf_tune_counter_ % 120 == 0) {
        tuneDecodeScheduling();
    }

    // 【P3.4】性能统计：实测渲染 FPS（500ms 窗口）+ 解码耗时 + 容器码率
    // → 顶栏右侧持续显示（MNP_STATS=0 关闭）
    // 【架构债抽取②】窗口累计/结算委托 FrameScheduler::StatsWindow（可单测）
    if (stats_enabled_) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (stats_win_.onFrame(now, &stats_fps_)) {
            const double dec = decode_predictor_ ? decode_predictor_->getAvgDecodeTime() : 0.0;
            const double br = demuxer_.getBitRateMbps();
            char buf[96];
            // 【解码路径可观测】常驻 OSD 带一个不会读错的短标签：
            // "解码在 GPU"与"帧在内存"是两件事，HW·DtoH 说的是硬解但每帧回拷，
            // 不是软解（真软解只有 MNP_NO_HW=1 才是 SW）。
            // 【#91 修改207】映射本身搬进 path_tag.h——原来这段就地三元只认 tm==2 为零拷贝，
            // 于是 Windows 默认路径（D3D11 同 API 直采 = tm 3）常年显示 "HW·DtoH"。
            // 【#90 修改208】"是不是硬解"同样要由帧说话，否则 h264 High 4:4:4 会一直显示
            // "HW·…" 而实际全程 CPU 在解。
            const char* path_tag = mnpPathTag(video_decoder_.isHardwareDecoding() &&
                                                  video_decoder_.hwPathEngaged(),
                                              video_decoder_.getTransferMode());
            if (br > 0.01) {
                snprintf(buf, sizeof(buf), "FPS %4.1f DEC %4.1fms %5.1fMbps [%s]",
                         stats_fps_, dec, br, path_tag);
            } else {
                snprintf(buf, sizeof(buf), "FPS %4.1f DEC %4.1fms [%s]",
                         stats_fps_, dec, path_tag);
            }
            subtitle_renderer_.setStatsText(buf);
            // 【诊断】把 OSD 上的 FPS/DEC 同步进日志（debug 级）：一眼区分
            // "跌到十几帧"是解码慢、还是队列空/同步等待吃掉了节拍。
            MNP_LOGD_STREAM_ERR("Renderer", "stats fps=" << stats_fps_
                                << " dec_ms=" << dec << " mbps=" << br
                                << " q=" << (video_queue_ ? video_queue_->size() : 0)
                                << " aq=" << (audio_queue_ ? audio_queue_->size() : 0));
        }
    }

    // 【P3.1】A-B 循环：媒体时间到达 B 点回跳 A 点（绝对位置含 seek 偏移）
    if (ab_active_ && ab_has_b_ && !pause_.paused_ && !is_seeking_) {
        double media_time = getCurrentTime();
        if (media_time >= ab_b_) {
            std::cout << "[Input] A-B loop: " << ab_a_ << "s ~ " << ab_b_ << "s" << "\n";
            seek(ab_a_);
        }
    }

}

// 【R1】保存最后一帧给暂停渲染用（外壳从池复用）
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

// 【R1】seek 后首帧：打印端到端延迟（seek 请求→画面呈现）
void AsyncPipeline::noteSeekFirstFrame() {
    if (seek_coord_.just_seeked_.exchange(false, std::memory_order_relaxed)) {
        if (seek_prof_enabled_ && seek_prof_.push_ms.load() != 0) {
            // 只有已入队的落点帧才记 pop；请求投递瞬间弹出的旧位帧不算样本
            seek_prof_.pop_ms.store(seekProfNowUs());
        }
        // 【P2.4】seek 后首帧渲染延迟（端到端：seek 请求→画面呈现）
        if (seek_coord_.seek_request_ms_ > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long long now_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            std::cout << "[Seek] first frame after seek: e2e latency "
                      << (now_ms - seek_coord_.seek_request_ms_) << " ms" << "\n";
            seek_coord_.seek_request_ms_ = 0;
        }
    }
    if (seek_coord_.just_seeked_to_eof_.load(std::memory_order_relaxed)) {
        seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);
    }
}

// 【2026-11-05 seek 分段取证】时间点读写都不参与控制流，只被 MNP_SEEK_PROF 打开。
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
    printf("[Seek] src=%s target=%.3f landing=%.3f | req->consume=%.1f "
           "consume->aseek=%.1f aseek->flush=%.1f flush->firstdec=%.1f "
           "firstdec->landing=%.1f landing->push=%.1f push->pop=%.1f "
           "pop->present=%.1f [pop->ready=%.1f ready->preswap=%.1f "
           "preswap->present=%.1f] | ready->render=%.1f render->sub=%.1f sub->preswap=%.1f | "
           "trim_read=%.1f trim_dec=%.1f trim_dec_nf=%.1f nfcalls=%d "
           "pkts=%d frames=%d | park=%.1f parkpre=%.1f aseekcall=%.1f "
           "phase=%d postphase=%d popto=%d | total=%.1f ms\n",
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
    std::fflush(stdout);
}

// 【修改316】把绝对时间轴从"请求目标"校正到"实际落点帧"（每次 seek 一次）。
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
    // 【修改398】记录本次 seek 的落点帧时间（每次 seek 一次；门禁判落点误差）
    last_seek_landing_sec_.store(landing_sec, std::memory_order_relaxed);
    // 【A10】落点参考的代数标签：陈旧门控判定只信"与当前 seek 同拍"的
    // 落点（见 discardStaleAudioGate）。
    landing_gen_.store(gen, std::memory_order_relaxed);
    // 【F5】用"本次 executeSeek 的目标令牌"而不是活的 seek_target_time_：
    // 连击 seek 时 seek_target_time_ 已被下一拍改写，拿它对旧落点算 delta
    // 会把两个 seek 混在一起（诊断里 5~35s 的 delta 即由此而来）。
    // 令牌无效（非 executeSeek 路径）时退回 seek_target_time_ 的旧口径。
    double target = seek_landing_target_.load(std::memory_order_relaxed);
    if (target < 0.0) {
        target = seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    }
    const double delta = landing_sec - target;
    if (std::fabs(delta) > 60.0) {
        std::cout << "[Seek] landing PTS epoch mismatch (" << landing_sec
                  << "s vs target " << target << "s) -> keep target clock"
                  << "\n";
        return;
    }
    // 直接锚定落点，不做 "+= delta"：clock_offset_ 可能被并发 seek 改写/新旧叠加
    // （门禁在 Linux 抓到 offset=28.37 landing=33.37 的漂移）。落点帧的绝对 PTS
    // 就是内容时间，直接赋值与上一个 seek 无关。
    clock_offset_.store(landing_sec, std::memory_order_relaxed);
    // 【F5】不再把 landing 回写 seek_target_time_（修改316 的旧行为）：
    // 请求目标与落点是两个不同概念——进度条/门禁读"请求目标"，
    // 回写后它会变成关键帧时刻，下一次 delta 校正的基准也被污染。
    seek_coord_.seek_landing_known_.store(true, std::memory_order_relaxed);
    std::cout << "[Seek] clock anchored to landing: target=" << target
              << "s landing=" << landing_sec << "s delta=" << delta
              << "s offset=" << clock_offset_.load(std::memory_order_relaxed)
              << "s" << "\n";
    // 【常开自诊断】真实落点（与请求目标的差）——门控陈旧判定的参考基准
    jishi::pipeline::diag::record(jishi::pipeline::diag::kSeekLanding, 0, 0,
                                  target, landing_sec, delta);
}

// 兜底：本世代首个可上屏帧已经拿到，锚定令牌却仍未被消费，说明本拍落点
// 锚定被跳过（裁剪放弃/落点帧没产出/门控抢跑）。此时必须用这一帧的真实
// PTS 锚定，否则 clock_offset_ 停在请求目标而内容在别处，视频被判超前、
// 队列积压、音频饿死，且永不自愈。|delta|>60s 属纪元错位，保持旧锚不动。
void AsyncPipeline::forceSeekAnchorOnFirstPresented(int64_t frame_pts) {
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (cur_gen == 0 ||
        seek_first_frame_gen_.exchange(0, std::memory_order_acq_rel) != cur_gen ||
        frame_pts == AV_NOPTS_VALUE) {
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

// 【修改317】等"音视频统一裁剪决策"落地。返回 true=可以继续解码（决策已落地
// 或已按关键帧模式收口）。为什么必须在**解码任何 seek 后的音频包之前**等：
// 先解出的 <T 帧会建立 gated_first_audio_pts_/门控锚点（实测 seek 11.9 时
// 锚在 9.941，导致音频不裁剪而画面精确落 11.9，反向错开一个 GOP）。
// 超时（视频端迟迟不出帧）则按关键帧模式收口：取消视频裁剪 + 音频不裁剪。
bool AsyncPipeline::awaitAudioSeekDecision() {
    // 【修改399】暂停态的判定与播放态不同：暂停时 audioDecodeLoop 本身就在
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
        seek_coord_.cancelTrimToKeyframe();   // 【修改394a】原 4257-4260 四连 store 收进（含 release 清 pending）
        std::cout << "[Seek] audio decide timeout -> keyframe mode" << "\n";
        return true;
    }
    return false;
}

// 【G1·2026-11-07】门控/锚点比较的参考落点：实际落点优先。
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
           audio_gate_present_pending_.load(std::memory_order_relaxed);
}

long long AsyncPipeline::audioGatePendingSinceMs() const {
    return audio_gate_pending_since_ms_.load(std::memory_order_relaxed);
}

double AsyncPipeline::videoContentClock() const {
    if (first_video_pts_ != AV_NOPTS_VALUE) {
        const double tb = av_q2d(time_base_);
        if (tb > 0.0) return (double)first_video_pts_ * tb;
    }
    return getCurrentTime();
}

// 【G2·2026-11-07】门控放行时把视频相对基线对齐到音频锚点（仅渲染线程调用：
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
        return;   // 冷启动/无落点：由 F6 冷启动钉帧路径负责，这里不碰
    }
    const double tb = av_q2d(time_base_);
    if (tb <= 0.0) {
        return;
    }
    const double baseline = (double)first_video_pts_ * tb;
    const double delta = anchor_pts - baseline;
    // 【G2b·2026-11-11】正向对齐阈值从 0.75 收紧到 0.15（与 checkAudioAnchor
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

// 【修改317/328】陈旧音频门控：连击/暂停态 seek 时，门控里可能还挂着**上一位置**
// 的首个音频帧（解码线程在 flush 生效前解出的一帧），而视频已落到新落点。
// 直接放行会把旧位置的音频播出来（实测 anchor=8.256 vs landing=16.667，错 8.4s）。
// 处理：丢弃门控 + 只丢落点之前的 PCM（dropBefore 保留落点后已解出的音频）
// + 请求解码器 flush + 重新布防；有保留音频就以队首 PTS 为锚点起播，没有则等
// 下一个真正属于本落点的音频帧（重试上限 2）。
bool AsyncPipeline::discardStaleAudioGate(const char* where) {
    if (gated_first_audio_pts_ == AV_NOPTS_VALUE) {
        return false;
    }
    // 【G1·2026-11-07】参考落点用**实际落点**（关键帧模式/连击时可能比请求
    // 目标早一个 GOP），不再拿 seek_target_time_ 当参考。
    // 【A10·2026-11-12】landing 参考陈旧（属于更早的 seek 拍）时不做陈旧
    // 判定与降级：后退方向多拍连击里 last_seek_landing_sec_ 是几拍前的旧
    // 落点，在内容时间上反而**领先**当前拍的音频锚点，把"正处当前拍"的
    // 正确音频误判成陈旧并降级锚回旧落点（实测音频锚偏离视频钟 80~414s）。
    // A5 已保证锚点必然来自当前拍 flush 后的解码产出；落点同拍的陈旧判定
    // 在采纳发生（landing_gen_ 追上当前代数）后照常执行。
    const uint64_t cur_gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (landing_gen_.load(std::memory_order_relaxed) != cur_gen) {
        return false;
    }
    const double landing = audioGateLandingRef();
    if (landing <= 0.0) {
        return false;
    }
    // 【A17·2026-11-13】纯早期放行守卫（只防错误重锚，绝不延迟放行）：
    // 长按 cross-trip 实测（seed 2024，1.mkv）：松手 settle 已被 demux 消费
    // （pending/in-flight 假、A10 的 gen 同手势不变），本函数被上一拍 hop 的
    // 落点帧 present 触发，拿着旧 landing(606.073) 走重裁路径，把**已经对准
    // intent 的好锚点(432s)**替换成旧落点音频(606.08s) → 音频内容领先画面
    // 174.5s、播放钟冻结。intent 不随落点回写（见 seek_coordinator.h）。
    // 判据：landing 与 intent 分离超过 5s（关键帧模式合法滞后一个 GOP，
    // 4K 可到 ~5s；超出只可能是旧 seek 纪元）而门控锚点已≈intent（≤0.75，
    // 新位置的解码产出）⇒ 本次重裁的一切 landing 基准都不可信，直接以当前
    // 锚点放行。锚点也没对准 intent 时不动（维持既有路径，由 A4/重试上限
    // 兜底）——此前版本的"让位重武装"分支会把放行拖到新落点解码完成，
    // 4K10 上 2~5s，触发 audio-invalid/no-recovery 回归，已删除。
    constexpr double kIntentLandingGap = 5.0;
    const double intent_now =
        seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    if (intent_now > 0.0 &&
        std::fabs(intent_now - landing) > kIntentLandingGap &&
        gated_first_audio_pts_ != AV_NOPTS_VALUE &&
        std::fabs(gated_first_audio_pts_ - intent_now) <= 0.75) {
        MNP_LOGD_STREAM_OUT("Audio",
                            "stale-gate skip: landing stale (" << landing
                            << "s) but anchor matches intent (" << intent_now
                            << "s) -> release as-is");
        return false;
    }
    const double delta = gated_first_audio_pts_ - landing;
    // 【G1】只有"落后于参考落点"（上一位置残帧）或"离谱超前"（迟到的旧解码
    // 产出/纪元错位）才算陈旧。落在 [落点−0.75, 落点+3.0] 的是本次 seek 的
    // 正常产出（音频解码读前 0.2~1.5s 很常见）；旧判据用 |delta|≤0.75，
    // 会把正常读前判成陈旧→反复清队→重试上限→带陈旧锚点起播。
    constexpr double kAheadTolSec = 3.0;
    if (gate_ref_fix_ ? (delta >= -0.75 && delta <= kAheadTolSec)
                      : (std::fabs(delta) <= 0.75)) {
        return false;
    }
    // 【修改418·第1档】重试上限不再"带着陈旧锚点硬放行"（旧行为实测锚点比
    // 落点早 0.85~0.94s：起播即带固定偏差，画面靠丢帧追）。改为在候选音频里
    // 挑**离真实落点最近**的一帧当锚：dropBefore 只保留 PTS >= 落点的块，队首
    // 就是最接近落点、可以合法播出的 PCM（保留窗口与正常路径一致 ≤0.75s）。
    // 确实没有可用落点音频时明确降级：清掉旧前缀、锚点回落到落点本身并请求
    // 解码器从落点重解（设备按"落点 + 欠载静音"推进）——绝不拿落点前的音频开播。
    if (seek_coord_.seek_audio_gate_retries_ >= 2) {
        const double stale_anchor = gated_first_audio_pts_;
        double cand = AV_NOPTS_VALUE;
        const bool has_cand =
            audio_queue_ && audio_queue_->dropBefore(landing, &cand) &&
            cand >= landing && (cand - landing) <= 0.75;
        struct timespec cts;
        clock_gettime(CLOCK_MONOTONIC, &cts);
        const long long now_ms =
            (long long)cts.tv_sec * 1000 + cts.tv_nsec / 1000000;
        if (has_cand) {
            first_audio_pts_ = cand;
            gated_first_audio_pts_ = cand;
            gate_first_audio_ms_ = now_ms;
            diag::record(diag::kGateRelease, 3, 0, cand, landing, cand - landing);
            std::cout << "[Audio] retry limit -> adopt nearest landed audio "
                         "anchor=" << cand << "s landing=" << landing
                      << "s (stale " << stale_anchor
                      << "s dev=" << (stale_anchor - landing)
                      << "s) -> dev=" << (cand - landing) << "s" << "\n";
        } else {
            if (audio_queue_) {
                audio_queue_->clear();
            }
            audio_flush_req_.store(true, std::memory_order_relaxed);
            first_audio_pts_ = landing;
            gated_first_audio_pts_ = landing;
            gate_first_audio_ms_ = now_ms;
            diag::record(diag::kGateRelease, 4, 0, landing, landing,
                         stale_anchor - landing);
            std::cout << "[Audio] retry limit -> no landed audio, degrade "
                         "anchor=landing=" << landing << "s (stale "
                      << stale_anchor << "s dev=" << (stale_anchor - landing)
                      << "s) re-align from landing" << "\n";
        }
        return false;
    }
    // 【修改328】先按 PTS 只丢**落点之前**的旧音频，落点之后已解出的 PCM 保留。
    // 旧写法整队 clear()：解码器不会因为清队而后退，重建后的"首个音频帧"其实
    // 已经跑到落点后 0.2~0.7s（实测 anchor=3042.04s 比落点晚 0.72s，起播
    // WARN delta=0.456s）——等于把好音频丢掉，再拿更晚的音频当锚点。
    double kept_pts = AV_NOPTS_VALUE;
    // 【A3·2026-11-06】"保留落点之后已解出音频"必须加窗口：压测实测连击里
    // 音频解码偶尔还停在**上一落点**（如 landing=2280，队首=2320，差 40s），
    // dropBefore(2280) 会把它当"落点后音频"留下，起播后音频内容直接领先画面
    // 40s。只有队首落在 [landing, landing+0.75] 才是本次 seek 的解码产出；
    // 窗口外一律按"没有落点音频"处理（清队重等），与 stale 判定同一容差。
    const bool kept = audio_queue_ && audio_queue_->dropBefore(landing, &kept_pts) &&
                      kept_pts >= landing && (kept_pts - landing) <= 0.75;
    // 【A4·2026-11-11】"期间又发生 seek"改为真实的在途判定。旧判据比较
    // seek_target_time_ 与落点，但关键帧模式下两者几乎必然不等（落点 K 落后
    // 目标 T 一个 GOP 以内）⇒ 单发与连击的每一次陈旧判定都被作废，陈旧锚点
    // 畅通放行（实测 anchor 比落点超前 3.5~5.7s，起播即音画不同步）。真正需要
    // 让位的只有"更新的 seek 请求在途"：它的 executeSeek 会 flush 并重新布防，
    // 这里放弃本次放行并清掉陈旧锚点/首帧标记，解码线程从当前位置重新记录。
    // 【A17】intent 分离判据已前移到 delta 计算之前（见上方），此处保持
    // 原有的 pending/in-flight 在途判定。
    if (seek_coord_.seek_req_pending_.load() ||
        seek_coord_.seek_in_flight_.load()) {
        first_audio_pts_ = AV_NOPTS_VALUE;
        gated_first_audio_pts_ = AV_NOPTS_VALUE;
        gate_first_audio_ms_ = 0;
        audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
        audio_gate_arm_ms_.store(0, std::memory_order_relaxed);   // 【A17】重武装重置看门狗预算
        pause_.audio_start_gate_ = true;
        gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        return true;   // 调用方等下一次呈现（新 seek 的落点帧）
    }
    ++seek_coord_.seek_audio_gate_retries_;
    if (kept) {
        std::cout << "[Audio] stale gate discarded: anchor="
                  << gated_first_audio_pts_ << "s landing=" << landing << "s ("
                  << where << ") -> drop prefix, keep landed audio front="
                  << kept_pts << "s" << "\n";
        diag::record(diag::kGateDiscard, 1, 0, gated_first_audio_pts_,
                     landing, gated_first_audio_pts_ - landing);
    } else {
        std::cout << "[Audio] stale gate discarded: anchor="
                  << gated_first_audio_pts_ << "s landing=" << landing << "s ("
                  << where << ") -> no landed audio, rearm" << "\n";
        diag::record(diag::kGateDiscard, 0, 0, gated_first_audio_pts_,
                     landing, gated_first_audio_pts_ - landing);
    }
    audio_flush_req_.store(true, std::memory_order_relaxed);
    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    pause_.audio_start_gate_ = true;
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    if (kept) {
        // 队首就是落点后第一块可播 PCM：锚点/首音频帧都用它。
        // first_audio_pts_ 非 NOPTS 还让解码线程不再改写 gated_first_audio_pts_
        //（否则锚点会被"更晚解出的帧"覆盖，等于回到旧缺陷）。
        first_audio_pts_ = kept_pts;
        gated_first_audio_pts_ = kept_pts;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        gate_first_audio_ms_ = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    } else {
        if (audio_queue_) {
            audio_queue_->clear();
        }
        first_audio_pts_ = AV_NOPTS_VALUE;
        gated_first_audio_pts_ = AV_NOPTS_VALUE;
        gate_first_audio_ms_ = 0;
    }
    return true;
}

// 【修改317/327】音频锚点一致性自检：比较"音频首帧内容 PTS"与"起播那一刻的
// 视频时钟"，而不是死比视频落点。正常起播两者≈落点；stale-gate 恢复后音频帧
// 比落点晚（解码读过头），只要起播时视频时钟已经追到该帧，A/V 仍是对齐的。
// 只有真正脱节（早播旧位置音频、或视频时钟没追上就起播）才 WARN。
void AsyncPipeline::checkAudioAnchor(double anchor_pts, double video_pts, const char* where) {
    const double landing = audioGateLandingRef();
    if (landing <= 0.0 || anchor_pts == AV_NOPTS_VALUE) {
        return;
    }
    // 【A 定性 2026-11-06】early 的比较对象从"请求目标"改成"真实落点"。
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
    // 【A 取证 2026-11-06】MNP_ANCHOR_DIAG=1：每次起播判定都带上"当时的连击状态"，
    // 用于定性 burst 途中的 anchor vs landing WARN 是否属于新旧落点交叠。
    // 默认关：零行为变化（判定与起播语义完全不变，只是多打一行）。
    static const bool anchor_diag = [] {
        const char* v = mnp_env("MNP_ANCHOR_DIAG");
        return v && strcmp(v, "1") == 0;
    }();
    if (anchor_diag) {
        const uint64_t req = seek_coord_.seek_req_seq_.load(std::memory_order_relaxed);
        const uint64_t cons = seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed);
        struct timespec dts;
        clock_gettime(CLOCK_MONOTONIC, &dts);
        const long long now_ms = (long long)dts.tv_sec * 1000 + dts.tv_nsec / 1000000;
        // 【A 取证 2026-11-06】固定 3 位小数输出：默认流精度在 4 位整数秒上会
        // 退化到 2.2e+03 这种形式，离线解析 anchor−start 时全部变成 0，无法定性。
        std::ostringstream diag;
        diag << std::fixed << std::setprecision(3);
        diag << "[Sync] now=" << now_ms
             << " where=" << (where && *where ? where : "?")
             << " bad=" << (bad ? 1 : 0)
             << " anchor=" << anchor_pts << " landing=" << landing
             << " ref=" << ref_landing
             << " actualLanding="
             << last_seek_landing_sec_.load(std::memory_order_relaxed)
             << " start=" << video_pts << " early=" << early << " late=" << late
             << " gen=" << seek_coord_.seek_gen_.load(std::memory_order_relaxed)
             << " req=" << req << " cons=" << cons
             << " backlog=" << (req - cons)
             << " arrivals="
             << seek_coord_.diag_last_arrivals_.load(std::memory_order_relaxed)
             << " pending=" << (seek_coord_.seek_req_pending_.load() ? 1 : 0)
             << " intent="
             << seek_coord_.seek_intent_time_.load(std::memory_order_relaxed)
             << " retries="
             << seek_coord_.seek_audio_gate_retries_.load(std::memory_order_relaxed)
             << " paused=" << (pause_.paused_.load() ? 1 : 0)
             << " gate=" << (pause_.audio_start_gate_.load() ? 1 : 0)
             << " clockValid=" << (audio_output_.audioClockValid() ? 1 : 0)
             << " aclock=" << audio_output_.audioClockSeconds();
        std::cout << diag.str() << "\n";
    }
    std::ostringstream av;
    av << std::fixed << std::setprecision(3);
    if (bad) {
        av << "[Audio] WARN anchor vs landing: anchor=" << anchor_pts
           << "s landing=" << landing << "s delta=" << d << "s start="
           << video_pts << "s";
    } else {
        av << "[Audio] anchor ok: anchor=" << anchor_pts
           << "s landing=" << landing << "s start=" << video_pts << "s";
    }
    std::cout << av.str() << "\n";
}

// 【修改353】直播起播对齐：首帧视频与首个音频帧的内容时间可能相差 δ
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
    const double baseline = first_video_pts_ * tb;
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

// 【修改353】基线建立时对齐：门控释放后音频从队首（门控期解出的旧内容）起播，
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
    first_video_pts_ += (int64_t)std::llround(decision.delta / av_q2d(time_base_));
    MNP_LOGI_OUT("Sync", "live baseline align: skip %.3fs video (anchor=%.3fs baseline=%.3fs)",
                 decision.delta, anchor, baseline_sec);
}

// 【R1】首帧建立 PTS ↔ 音频时钟映射；音频门控推迟到首帧真正呈现后再放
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
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const bool cross_gen = (landing_gen != 0 && landing_gen != cur_gen);
    // 【音画同步】音频随首帧启动：首帧视频渲染时释放门控——
    // 但释放动作推迟到首帧真正呈现（swap）之后（audio_gate_present_pending_）：
    // 4K 冷启动首帧呈现含 interop/纹理/OSD 初始化（实测 ~1.4s），若此刻起跑，
    // 音频时钟在呈现完成前先行，内容错位
    // headless 模式更进一步：连"门控关闭"都推迟到宿主回报呈现（否则音频首帧
    // 解码晚于基线建立时会立刻起播，同样造成先闻声后见画）。
    // 【修改327】只有**已经拿到门控音频帧**才能关掉门控：stale-gate 重建后
    // 视频下一帧会比音频帧先到，旧写法会先把门控关掉，随后音频帧走非门控路径
    // 立即起播（实测音频领先画面 ~0.4s）。没有音频帧就保持门控，等下一帧。
    if (pause_.audio_start_gate_ && gated_first_audio_pts_ != AV_NOPTS_VALUE) {
        if (!headless_) {
            pause_.audio_start_gate_ = false;
            audio_gate_present_pending_ = true;
            // pending 段起点：设备真正 start 之前音频钟冻结，渲染侧据此钉锚点
            // 并有上限等待（见 applySyncPolicy 的门控期画面钉锚点）。
            audio_gate_pending_since_ms_.store(mnpUiNowMs(), std::memory_order_relaxed);
        }
        if (cross_gen && first_video_pts_ == AV_NOPTS_VALUE) {
            const double tb = av_q2d(time_base_);
            if (tb > 0.0 && gated_first_audio_pts_ > 0.0) {
                first_video_pts_ = (int64_t)std::llround(
                    gated_first_audio_pts_ / tb);
                video_wait_audio_frames_ = 0;
                MNP_LOGD_STREAM_OUT("Sync",
                                    "baseline pinned to audio anchor on cross-gen frame: "
                                    << first_video_pts_);
            }
        }
    }
    if (cross_gen) {
        return;   // 不建基线、不消费锚定令牌（见上方注释）
    }

    // 第一帧视频：建立 PTS ↔ 音频时钟映射
    if (first_video_pts_ == AV_NOPTS_VALUE && frame_pts != AV_NOPTS_VALUE) {
        // 【#86② 改名】这里不是"首帧解码"——它在呈现之后才走到（实测比 first_swapped 晚
        // 47ms），打的其实是"首帧建立时钟基准"。旧名 `first_frame_decode` 会让人把启动
        // 时间读反（本轮读表时我自己就先信过一次），真正的解码完成点是 first_frame_queued。
        // 而且它**每场会走到两次**（第一次进分支时 first_video_pts_ 还没被赋值），所以
        // "first"必须自己一次性锁住，否则第二个读数会盖掉第一个。
        static bool t_clock_baseline = false;
        if (!t_clock_baseline) {
            t_clock_baseline = true;
            mnpStartupProbeTick("first_clock_baseline");
        }
        double time_base_seconds = av_q2d(time_base_);
        bool has_audio = (audio_stream_index_ >= 0 && audio_queue_ != nullptr);

        if (has_audio && synchronizer_.isAudioStarted()) {
            // 【音画同步修复】首帧视频锚定到音频时钟 0 点（相对对齐）：
            // video_time(p) = (p - P1)*tb，与 audio_time（音频锚点起算的相对时间）同一坐标系。
            // 旧实现再加 elapsed_at_pop，会把启动时解码器预热延迟（如 CUDA 初始化 ~0.45s）
            // 固化为恒定音画偏移且永不收敛；相对对齐下该延迟表现为负 diff，
            // 由下方丢帧逻辑自然追平。
            // 注意不能用绝对媒体时间对齐（p*tb - A0）：IPTV 直播流音视频 PTS
            // 纪元可能相差数万秒（如 fmt=ts2hls 转封装流），相对对齐对纪元差免疫。
            first_video_pts_ = frame_pts;
            video_baseline_has_audio_ = true;
            video_wait_audio_frames_ = 0;
            MNP_LOGD_STREAM_OUT("Sync", "First video PTS baseline: " << first_video_pts_
                            << " time_base=" << time_base_.num << "/" << time_base_.den);
            // 【修改353】门控期间音频已解出并压队（实测 0.2~0.8s），音频从队首旧
            // 内容起播、视频基线却锚在"此刻"⇒ 声音落后画面。此处按基线裁旧 PCM。
            alignLiveAudioToBaseline(frame_pts * time_base_seconds);
        } else if (!has_audio || video_wait_audio_frames_ >= 30
                   || anchorWaitExceeded()) {
            // 无音频流、音频迟迟未出帧（等满 30 帧），或**等待已超时间预算**：
            // 以首帧为基准锚定。时间预算是冷启动优化的关键——"等满 30 帧"在
            // 24/30fps 片源上分别是 1.25s/1s，实测吞掉冷启动总耗时的一半。
            first_video_pts_ = frame_pts;
            video_baseline_has_audio_ = false;
            MNP_LOGD_STREAM_OUT("Sync", "First video PTS set (video-led): " << first_video_pts_
                            << " time_base=" << time_base_.num << "/" << time_base_.den);
        } else {
            // 音频流存在但时钟锚点尚未建立：本帧先直接渲染，锚点建立后再做媒体对齐
            if (!anchor_wait_started_) {
                anchor_wait_started_ = true;
                anchor_wait_start_ = std::chrono::steady_clock::now();
            }
            video_wait_audio_frames_++;
        }
    }

    // 【修改316】首个呈现帧就是本次 seek 的落点：把绝对时间轴校正到它。
    // 只有带本世代落点标记的帧能消费锚定令牌；普通帧（landing_gen=0）与
    // 上一代落点帧都不得改写本拍时钟，启动/普通播放无操作。
    if (first_video_pts_ != AV_NOPTS_VALUE && frame_pts != AV_NOPTS_VALUE) {
        adoptSeekLandingClock(frame_pts * av_q2d(time_base_), landing_gen);
    }
}

// 【R1】音画同步判定：等待 / 精确延迟 / 丢帧追赶 / 直播 PTS 重锚。
// 返回 false = 本帧不画（帧已在函数内释放、丢弃或压回队首），调用方直接结束这一圈。
bool AsyncPipeline::applySyncPolicy(AVFrame*& queued_frame, uint64_t pop_epoch,
                                    uint64_t landing_gen) {
    render_sleep_interrupted_ = false;   // 【复检·输入延迟】本帧的事件打断位（渲染线程私有）
    const int64_t frame_pts = queued_frame->pts;

    // ---- 音画同步 ----
    // 【seek 落点直显】落点帧是"用户操作的回显"，必须立刻上屏。它到达渲染线程时
    // 音频刚重锚、首帧尚未起播（音频起播本身门控在首帧呈现之后），按音频时钟
    // 判 Wait/Delay 只会白等一个音频 buffer（实测 30~90ms）甚至等成自锁。
    // 只跳过这一帧：呈现后 establishClockBaseline 会把新坐标系钉在落点上，
    // 后续帧照常按音频时钟节拍（不改显示口径，也不改长按/松手语义）。
    // 落点直显（绕过音画同步判定）用于任意世代带落点标记的帧：连拍时上一拍
    // 落点是渲染端唯一的可画帧，走同步判定会被整帧判迟到丢掉（长按冻屏）。
    // 它的时钟影响在别处拦掉：establishClockBaseline/adoptSeekLandingClock
    // 只认本世代，所以上一代落点既不能消费锚定令牌、也不能建基线。
    // PTS 兜底要求 seek_landing_pts_ 尚未被消费（executeSeek 已置 -1）且差
    // <0.5ms，上一拍的落点 PTS 不可能再命中。
    const double seek_landing_at = seek_landing_pts_.load(std::memory_order_relaxed);
    const bool is_seek_landing =
        landing_gen != 0 ||
        (seek_landing_at >= 0.0 && frame_pts != AV_NOPTS_VALUE &&
         std::fabs(frame_pts * av_q2d(time_base_) - seek_landing_at) < 0.0005);
    if (is_seek_landing) {
        if (first_video_pts_ != AV_NOPTS_VALUE) {
            present_vt_ = (frame_pts - first_video_pts_) * av_q2d(time_base_);
        }
        seek_landing_pts_.store(-1.0, std::memory_order_relaxed);   // 只直显一帧
        if (seektrace::enabled()) {
            char extra[192];
            snprintf(extra, sizeof(extra),
                     "kind=landing pts=%.3f landing_gen=%llu cur_gen=%llu audio_valid=%d",
                     frame_pts == AV_NOPTS_VALUE ? -1.0 : frame_pts * av_q2d(time_base_),
                     (unsigned long long)landing_gen,
                     (unsigned long long)seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                     audio_output_.audioClockValid() ? 1 : 0);
            seektrace::log("render.landing",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
            trace_sync_left_ = 90;   // 落点后 ~3s 的同步判决逐帧入账
        }
    }
    if (!is_seek_landing && frame_pts != AV_NOPTS_VALUE && first_video_pts_ != AV_NOPTS_VALUE) {
        // 【A14/A16·2026-11-13】直播视频输出断档（解码器 missing_reference_at_gop_entry
        // 丢整段 GOP，实测 4K 频道 6 分钟 1046 次；相邻上屏帧 PTS 阶跃 +1.8~+4.6s）
        // 的内容一致性处置。A14 只做"就地重锚"是错的：阶跃是**真实内容跳变**
        // （那段画面永远解不出来），重锚等于把跳变量固化成画面永久领先声音——
        // 实测 4 次阶跃步长和 +6.82s = 最终内容偏移 −6.6s，用户看到"字幕已经
        // 过去、声音才到来"且越播越偏。容器取证音频 PTS 连续（rate=1.000016，
        // 无整流重戳），故阶跃全部来自视频侧内容缺失。处置按符号分流：
        //   正向阶跃：音频快进到新帧内容（丢两位置之间的 PCM + 重锚时钟）——
        //            画面/声音同时跳到同一内容点，标准直播机顶盒行为；
        //   负向阶跃：新帧是陈旧内容，不重锚、丢本帧，交给 BatchDrop 追到时钟。
        // |step|≤1s 不进本分支：走 classify 的 Wait（画面冻 ≤1s 等音频，内容
        // 不丢）。evalJump 仍作时钟侧渐进发散兜底。
        const double tb_jump = av_q2d(time_base_);
        const int64_t prev_frame_pts =
            last_sync_frame_pts_.load(std::memory_order_relaxed);
        if (is_live_stream_ && tb_jump > 0.0 &&
            FrameScheduler::isPtsStepDiscontinuity(
                prev_frame_pts, frame_pts, tb_jump, fsched_.config())) {
            const double step_s = (double)(frame_pts - prev_frame_pts) * tb_jump;
            fsched_.resetJump();
            last_sync_frame_pts_.store(frame_pts, std::memory_order_relaxed);
            if (step_s < 0.0) {
                MNP_LOGW_STREAM_ERR("Sync", "live PTS discontinuity step="
                                    << step_s << "s -> drop stale frames to clock");
                video_queue_->releaseFrame(queued_frame);
                return false;   // 不重锚：BatchDrop 把陈旧帧追平到音频时钟
            }
            // 正向：把音频快进到新帧内容。目标 = 新帧内容 PTS + 最近一次
            // 对齐呈现时的配对偏移 δ_synced。不能用"当前可闻位置+step"：
            // 跳变前若刚发生过解码断档（画面冻结、音频继续走），可闻位置
            // 已领先冻结画面，把 step 加上去会把断档漂移一并固化（实测
            // 音频反超前 2.85s）。δ_synced 取自最后一块 |diff|≤0.15s 的
            // 呈现帧，断档漂移不影响它；被跳过的音频恰是丢失 GOP 的配音，
            // 内容自洽。
            const double audio_at_jump = mediaClock();
            const double anchor_before = audio_output_.anchorPts();
            long long pair_age_ms = sync_pair_ms_.load(std::memory_order_relaxed);
            struct timespec ts_now;
            clock_gettime(CLOCK_MONOTONIC, &ts_now);
            const long long now_ms17 = ts_now.tv_sec * 1000LL + ts_now.tv_nsec / 1000000LL;
            const bool pair_fresh =
                pair_age_ms > 0 && (now_ms17 - pair_age_ms) < 30000;
            if (!audio_output_.audioClockValid() || anchor_before <= 0.0 ||
                audio_at_jump < 0.0 || !pair_fresh) {
                // 时钟不可用/配对偏移过期（极端：欠载、重连、长时间未对齐）：
                // 退回就地重锚，宁可画面领先一个跳变量也不能拿垃圾值裁音频。
                first_video_pts_ = frame_pts - (int64_t)(audio_at_jump / tb_jump);
                MNP_LOGW_STREAM_ERR("Sync", "live PTS discontinuity step="
                                    << step_s << "s -> re-baseline (clock/pair invalid)");
                video_queue_->releaseFrame(queued_frame);
                return false;
            }
            const double target_pts =
                frame_pts * tb_jump + sync_pair_offset_.load(std::memory_order_relaxed);
            double kept_pts = AV_NOPTS_VALUE;
            if (audio_queue_) {
                audio_queue_->dropBefore(target_pts, &kept_pts);
            }
            audio_output_.anchorAudioClock(target_pts);
            synchronizer_.setAudioStartPts(target_pts);
            first_video_pts_ = frame_pts;
            // 时钟阶跃后的一致性：pacer 锚点按旧媒体时间外推会全错，置 0 让
            // 下一帧重新锚定；clock_step 参考读数同步归零，避免单帧误判停滞。
            pace_anchor_wall_ns_ = 0;
            pace_anchor_locked_ = false;
            last_sync_audio_clock_ = 0.0;
            MNP_LOGW_STREAM_ERR("Sync", "live PTS discontinuity step="
                                << step_s << "s -> audio skipped to content "
                                << target_pts << "s (was " << anchor_before
                                << "s, dropped=" << (kept_pts == AV_NOPTS_VALUE ? 0 : 1)
                                << ")");
            video_queue_->releaseFrame(queued_frame);
            return false;
        }
        last_sync_frame_pts_.store(frame_pts, std::memory_order_relaxed);
        double video_time = (frame_pts - first_video_pts_) * av_q2d(time_base_);
        // 【修复】参考时钟统一口径（音频未启动→墙钟回退）
        double audio_time = mediaClock();
        // 【解冻结·时钟停滞】冻结判据不能只看 aclock_underrun_：PCM 偶尔补齐
        // 一小段（实测 6144B≈21ms）时该位会被清，渲染线程就又拿静止的音频时钟
        // 去 Wait/Delay，2x 供数被钉在 40fps（<48fps 需求）→ PCM 永远补不上 →
        // 自锁。这里再比"上一帧判定时的时钟读数"：欠载态下它几乎不动（实测
        // 14s 只走 0.4s，单帧间差 <1ms），健康播放时每帧至少推进一个帧周期。
        // 注意：判据全部基于**音频时钟自身**，绝不用墙钟外推（2026-10-27 的
        // "暂停变速跳 +8.8s"就是墙钟回退造成的）。
        const bool audio_stream = (audio_stream_index_ >= 0 && audio_queue_ != nullptr);
        // 【D6】音频钟"无效→有效"的过渡窗口：恢复瞬间若按墙钟差值判"视频落后"，
        // 会连丢数帧追一个根本不存在的内容差（实测 BatchDrop -2.0s 丢 5 帧）。
        // 刚恢复的 300ms 内把负差值按 0 处理：只呈现、不追赶。
        const bool aclk_valid_now = audio_output_.audioClockValid();
        if (aclk_valid_now && !aclk_was_valid_) {
            aclk_valid_since_ms_ = mnpUiNowMs();
        }
        aclk_was_valid_ = aclk_valid_now;
        const bool aclk_just_valid =
            aclk_valid_now && aclk_valid_since_ms_ > 0 &&
            (mnpUiNowMs() - aclk_valid_since_ms_) < 300;
        const double clock_step =
            last_sync_audio_clock_ >= 0.0 ? audio_time - last_sync_audio_clock_ : 1.0;
        last_sync_audio_clock_ = audio_time;
        double diff = video_time - audio_time;
        // 【门控期画面钉锚点】门控未放行（武装段或"已放行、设备尚未 start"段）
        // 期间设备不消费、音频钟冻结。欠载路径会把这种冻结判成"时钟停走→
        // 立即上屏"，普通帧于是以解码速度抢跑到门控锚点前方；设备起播后这些
        // 帧全部变成"超前"被整帧等待，表现为松手后数秒不恢复。
        // 这里把越过锚点 +0.1s 的普通帧压回队首等起播（不丢内容）：
        //  · 落点帧豁免——它是用户操作的回显，必须立刻上屏；
        //  · 暂停态豁免——暂停路径本就不走本函数；
        //  · pending 段有上限（1600ms，覆盖 burst 250ms + A2 1s 的门控释放
        //    推迟预算）：门控状态异常时最多钉这么久，之后放行回原同步路径，
        //    绝不制造永久冻屏。
        // 等待期间主动尝试一次门控释放：释放要等"下一帧呈现"，而本帧被压回
        // 后不再有呈现，不主动试就会白等到上限。
        // 【D4】钉帧上限：门控武装/待起播超过 300ms 后不再钉帧。旧实现只在
        // pending 段有 1600ms 上限，armed 段无上限 ⇒ 门控一旦异常，渲染会被
        // 永久挡住（无呈现 → 门控更不会放行，闭环）。300ms 外的画面最多超前
        // 音频锚点 0.3s，起播后由一次等待吸收。
        const long long pin_arm_ms = gate_armed_since_ms_.load(std::memory_order_relaxed);
        const bool pin_expired =
            pin_arm_ms > 0 && (mnpUiNowMs() - pin_arm_ms) > 300;
        if (!is_seek_landing && !pause_.paused_ && !pin_expired && audioGateHolding()) {
            const double gate_anchor =
                gated_first_audio_pts_.load(std::memory_order_relaxed);
            const double tb_hold = av_q2d(time_base_);
            if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
                frame_pts != AV_NOPTS_VALUE && tb_hold > 0.0) {
                bool hold_ok = true;
                if (audio_gate_present_pending_.load(std::memory_order_relaxed)) {
                    const long long since = audioGatePendingSinceMs();
                    if (since > 0 && mnpUiNowMs() - since > 1600) {
                        hold_ok = false;
                    }
                }
                if (hold_ok && (double)frame_pts * tb_hold > gate_anchor + 0.10) {
                    if (audio_gate_present_pending_.load(std::memory_order_relaxed)) {
                        releaseAudioGateAfterFirstPresent();
                    }
                    if (seektrace::enabled()) {
                        static long long last_pin_ms = 0;
                        const long long n = mnpUiNowMs();
                        if (n - last_pin_ms > 100) {
                            last_pin_ms = n;
                            char extra[192];
                            snprintf(extra, sizeof(extra),
                                     "kind=gate_pin pts=%.3f anchor=%.3f pending=%d",
                                     frame_pts * tb_hold, gate_anchor,
                                     audio_gate_present_pending_.load() ? 1 : 0);
                            seektrace::log("gate.pin",
                                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           extra);
                        }
                    }
                    video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                    return false;   // 帧已处置：等设备起播后重判
                }
            }
        }
        // 【解冻结·判据第三条】diff>1s 只可能出现在"时钟不走了、画面在往前推"
        // 的欠载自锁里（健康播放的队列前导恒 ≤0.2s，seek 有代数守卫）。
        // 纯视频不走 audio_stream 分支，不受影响。
        // 【切台 4K】diff 阈值从 1.0 抬到 2.5：4K 频道音频内容可能整体
        // 落后视频 0.7~2.0s（见 alignLiveAudioStart 的"视频基线后移"），
        // 起播瞬间 diff 合法地 >1s；若仍按 1.0 判"时钟停走"，画面会跳过
        // 等待直接上屏，正好把这次对齐又废掉。真正的冻结仍由 clock_step
        // 与 underrun 两条判据先命中，不受该阈值影响。
        const bool clock_stalled =
            audio_stream && (!audio_output_.audioClockValid() ||
                             audio_output_.audioClockUnderrun() ||
                             clock_step < 0.001 ||
                             diff > 2.5);
        last_sync_diff_.store(diff, std::memory_order_relaxed);
        // 【A16】维护"已对齐呈现"的内容配对偏移（直播跳变快进的目标基准）。
        // 只有 |diff|≤0.15s（在同步容差内）才更新，解码断档/抖动不污染。
        if (audio_stream && std::fabs(diff) <= 0.15 &&
            audio_output_.audioClockValid()) {
            sync_pair_offset_.store(
                audio_output_.anchorPts() + audio_time - frame_pts * av_q2d(time_base_),
                std::memory_order_relaxed);
            struct timespec ts_pair;
            clock_gettime(CLOCK_MONOTONIC, &ts_pair);
            sync_pair_ms_.store(ts_pair.tv_sec * 1000LL + ts_pair.tv_nsec / 1000000LL,
                                std::memory_order_relaxed);
        }

        // HLS 直播 PTS 跳跃处理：重设基线而非 flush 解码器
        // 【架构债抽取②】持续跳变计数与触发判定委托 FrameScheduler::evalJump
        //（阈值 3s/5 帧与复位语义在组件内，tests/test_frame_scheduler 固化）
        // 【黑屏修复】re-baseline 仅用于直播流 PTS 跳变；本地文件 PTS 单调，
        // diff>3 是渲染节拍发散（渲染超前帧导致），动 baseline 会把队列积压帧
        // 瞬间变成巨负 diff → 丢帧风暴清空队列 → 渲染断流（周期性黑屏）
        if (fsched_.evalJump(video_time, audio_time, is_live_stream_)) {
            MNP_LOGW_STREAM_ERR("Sync", "Persistent PTS jump detected! Re-baselining...");
            // 不 flush 解码器，不断开解码上下文
            // 只重新计算 first_video_pts_ 对齐当前音频时钟
            double time_base_seconds = av_q2d(time_base_);
            int64_t pts_offset = (int64_t)(audio_time / time_base_seconds);
            first_video_pts_ = frame_pts - pts_offset;
            video_queue_->releaseFrame(queued_frame);
            return false;   // 已释放本帧（重锚后下一轮再画）
        }

        // 每 10 帧打印同步信息并微调音频速度
        ++g_sync_log_count;
        // 【第10章 A/修改239】本帧相对视频时刻：presentGpu 用它做显示时刻误差配对
        present_vt_ = (frame_pts - first_video_pts_) * av_q2d(time_base_);
        // 【第10章 B/修改240】音频时钟细粒度取证（短跑门禁用；默认不打印）
        static const bool aclk_trace = jishi::log::envOn("MNP_ACLK_TRACE");
        if (aclk_trace && (g_sync_log_count % 4 == 0)) {
            fprintf(stderr, "[AudioClock] rel=%.6f pos=%d\n", mediaClock(),
                    audio_output_.audioClockPositionMode() ? 1 : 0);
        }
        if (g_sync_log_count % 60 == 0 && renderDiag().syncdbg) {
            fprintf(stderr, "[SYNCDBG] renders=%d drops=%d D=%.3f q=%zu\n",
                    g_dbg_renders, g_dbg_drops, diff,
                    video_queue_ ? video_queue_->size() : 0);
            g_dbg_renders = 0; g_dbg_drops = 0;
        }
        // 【MEM 取证·MNP_MEM_DIAG】每 ~1s 一行：RSS + 三块组成（默认关，只读）
        if (mem_diag_) {
            static auto mem_last = std::chrono::steady_clock::now();
            static double mem_peak = 0.0;
            static size_t mem_qmax = 0;
            const size_t qnow = video_queue_ ? video_queue_->size() : 0;
            if (qnow > mem_qmax) mem_qmax = qnow;
            const auto mem_now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(mem_now - mem_last).count() >= 1000) {
                mem_last = mem_now;
                const double rss = mnpProcessRssMb();
                if (rss > mem_peak) mem_peak = rss;
                const long long qb = video_queue_ ? (long long)video_queue_->heldBytes() : 0;
                const long long cur = mnpFrameBytes(queued_frame);
                const long long cum = jishi::core::Decoder::diagAllocBytes();
                const long long nalloc = jishi::core::Decoder::diagAllocCount();
                printf("[MEM] rss=%.1fMB peak=%.1fMB queue=%.1fMB(%zu帧 qmax=%zu) cur=%.1fMB "
                       "dec_per_frame=%.1fMB(n=%lld)\n",
                       rss, mem_peak, qb / 1048576.0, qnow, mem_qmax,
                       cur / 1048576.0,
                       nalloc > 0 ? (cum / 1048576.0) / (double)nalloc : 0.0, nalloc);
                fflush(stdout);
            }
        }
        if (g_sync_log_count % 10 == 0) {
            // 【读数约定 2026-10-27】下面这行 diff 是**决策之前**的调度提前量
            // （"这帧离到期还差多久"），含一整个帧周期的等待余量，**不是**音画
            // 偏移：24fps 下它常态在 36~60ms 区间内跳动，属正常（1.mkv 实测
            // 中位 48ms，恰为一帧 41.7ms + 采样相位）。观众看到的偏差是睡完、
            // 交 GPU 时的残余，看同帧配对的 [AVRES] after 与 swap 之后的
            // [AVSWAP] post_swap（同一轮实测中位 +9.5ms / +6.7ms）。
            double video_time = (frame_pts - first_video_pts_) * av_q2d(time_base_);
            // 【修复】日志与调整用统一参考时钟口径
            double audio_time = mediaClock();
            MNP_LOGD_STREAM_OUT("Sync", "video_time=" << video_time
                            << " audio_time=" << audio_time
                            << " diff=" << (video_time - audio_time));
            // 【音频时钟诊断】纪元三要素分开打印：rel=相对锚点已播秒（进 diff 的那一侧）、
            // off=clock_offset_（seek 落点/续播原点）、anchor=锚点绝对 PTS（仅诊断，不进时钟）。
            // 定界"恒定偏移"在音频侧（rel 慢/丢帧）还是视频侧（显示超前）；
            // 若 anchor 与 off 不同量级而 diff 仍巨负，说明有人把绝对 PTS 混进了相对口径（W-⑦）。
            if (renderDiag().syncdbg) {
                std::cout << "[AudioClock] rel="
                          << (audio_output_.audioClockValid()
                                  ? audio_output_.audioClockSeconds() * speed_
                                  : -1.0)
                          << "s off=" << clock_offset_.load(std::memory_order_relaxed)
                          << " anchor=" << audio_output_.anchorPts()
                          << " queued=" << (audio_queue_ ? audio_queue_->queuedBytes() : 0)
                          << "B dropped=" << (audio_queue_ ? audio_queue_->droppedBytes() : 0)
                          << "B"
                          // 【#98】padms＝设备里还没播出去的一段（后端 EMA 后）；clock 说明
                          // 上面那个 rel 现在是"交到设备"还是"耳朵正在听"的口径。
                          // 这两列在开关**关着**的时候也有值 ⇒ 能先量大小再决定要不要减。
                          << " padms=" << audio_output_.outputPaddingSeconds() * 1000.0
                          << " clock=" << (audio_output_.audioClockIsAudible() ? "audible"
                                                                              : "delivered")
                          << " pos=" << (audio_output_.audioClockPositionMode() ? 1 : 0)
                          << "\n";
            }
        }

        // 帧分类：超前 → 等待/精确延迟；落后 → 丢帧（阈值语义见 FrameScheduler）
        // 【架构债抽取②】分类判定委托 fsched_.classify（纯函数，36 项单测固化）。
        // 视频超前（帧 PTS 在音频时钟前方，未到期）：等到期再渲染，绝不跳帧。
        // 【发散修复】旧逻辑 diff>0.5 时 release 并继续 pop 下一帧——下一帧 PTS 更超前，
        // diff 以产帧速率净增、永不收敛（实测 SW 渲染下 video_time 冲到音频前方 +27s）。
        // 正确语义：视频超前 = 等音频时钟追上。ahead_wait_s(0.1) 与
        // FrameScheduler::max_delay_ms(100) 刻意对齐：Wait 只负责把 >100ms 的
        // 超前轮询到 ≤100ms，余量交 Delay 一次性精确睡掉 → 渲染在到期时刻开始。
        // 注：此处**不存在**渲染耗时提前量——旧注释"给 ~150ms 的渲染耗时留
        // 提前量，让画面显示窗口覆盖到期时刻"不成立（Wait 跳出后 cls 重算为
        // Delay，delayMsFor 会把剩余 ~0.1s 也睡掉）。故呈现恒定晚一个 render
        // 时长：interop 1.2ms 可忽略；旧 WSL sws 路径 108ms 即蓝图第 5 章
        // 记载的稳态 -0.12s 视频滞后。要真做提前量须从等待目标里扣掉
        // render 耗时估计，本轮未做（现值远小于 50ms 优秀档，无收益）。
        auto cls = fsched_.classify(diff);
        // 【D6】刚恢复的音频钟不参与"落后追赶"判决：差值按 0 分类（只呈现）。
        // 仅本地文件（硬约束：直播路径不动；直播的起播对齐由 A15/A14 负责）。
        if (!is_live_stream_ && audio_stream && aclk_just_valid && diff < 0.0) {
            cls = jishi::pipeline::FrameScheduler::Action::Present;
            if (seektrace::enabled()) {
                char extra[160];
                snprintf(extra, sizeof(extra), "clamped_diff=%.3f since_valid_ms=%lld",
                         diff, mnpUiNowMs() - aclk_valid_since_ms_);
                seektrace::log("sync.clock_recent",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               extra);
            }
        }
        // 【seek 时序台账】落点后逐帧记录调度判决：是"等钟/睡到到期/丢帧追赶"哪一档，
        // 直接回答"恢复期画面为什么停在个位数 fps"。
        if (trace_sync_left_ > 0 && seektrace::enabled()) {
            --trace_sync_left_;
            const char* act = "Present";
            switch (cls) {
                case jishi::pipeline::FrameScheduler::Action::Wait: act = "Wait"; break;
                case jishi::pipeline::FrameScheduler::Action::Delay: act = "Delay"; break;
                case jishi::pipeline::FrameScheduler::Action::BatchDrop: act = "BatchDrop"; break;
                case jishi::pipeline::FrameScheduler::Action::DropOne: act = "DropOne"; break;
                default: break;
            }
            char extra[224];
            snprintf(extra, sizeof(extra),
                     "action=%s diff=%.3f vt=%.3f at=%.3f stalled=%d paused=%d",
                     act, diff, video_time, audio_time,
                     clock_stalled ? 1 : 0, pause_.paused_.load() ? 1 : 0);
            seektrace::log("sync.decision",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        // 【冻结修复 2026-11】音频时钟冻结/无效时，等它推进没有意义。
        // 欠载期间 mediaClock() 按 F2-C 设计**停在最后一段真实 PCM**（不墙钟
        // 外推），旧实现靠 stall_ticks 兜底：每帧烧满 80×10ms=800ms → 实测
        // ~1.25fps，用户看到"画面不动"（[DBGWAIT] vt=0.133 at=0.000 stall=80）。
        // 这里只对"有音频流"的片子生效：纯视频文件时钟本来就该走墙钟，
        // 不能被误判成冻结。
        // 禁止把回退改成墙钟：2026-10-27 记录的"暂停中变速位置跳 +8.8s"
        // （1.mkv 实测 4.63→17.13s）正是回退墙钟造成的，本函数口径必须保持。
        if (cls == jishi::pipeline::FrameScheduler::Action::Wait) {
            double last_audio = audio_time;
            int stall_ticks = 0;
            // 【修改52】代数守卫：executeSeek 的 resetAudioClock 会把音频时钟
            // 归零（audio_started_=false）——若渲染线程恰逢本等待（比较的是
            // 旧坐标系 video_time），归零后循环退化为"等新时钟爬回旧播放
            // 位置"（卡顿时长=旧位置秒数，实测 seek@4s 卡 4.1s、seek@8.3s
            // 卡 8.3s），期间 demux 全速解码 + 队列满丢最旧 → seek 关键帧被
            // 挤掉（落点漂移 +4~16.5s、黑屏）。代数变化 = 坐标系已更换，
            // 立即放弃本帧等待。（is_seeking_ 窗口仅 1-2ms，10ms tick 大概率
            // 错过——代数计数无竞态）
            uint64_t gen0 = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
            while (running_ && !pause_.paused_ &&
                   seek_coord_.seek_gen_.load(std::memory_order_relaxed) == gen0) {
                // 【复检·输入延迟】事件到达立即跳出（本帧交统一收口压回队首，
                // 循环顶 handleEvents 优先处理输入）：stall 的 80×10ms 兜底
                // 是给音频时钟的，不是给用户输入的。
                if (renderer_.hasPendingWindowEvents()) {
                    render_sleep_interrupted_ = true;
                    break;
                }
                // 【冻结修复 2026-11】循环**首拍**就判冻结：欠载/时钟无效/**时钟停滞**
                // 时立即放弃等待（下方 Delay 分支同样跳过睡眠），不再消耗 80 tick。
                // 停滞判据见 applySyncPolicy 顶部：只看 underrun 位会被"PCM 偶有补齐"
                // 骗过（实测 2x 供数被钉在 40fps，正是这条漏网）。
                if (clock_stalled) {
                    break;
                }
                // 【修复】等待比较用统一参考时钟口径
                audio_time = mediaClock();
                if (video_time - audio_time <= 0.1) break;
                if (audio_time == last_audio) {
                    // 音频时钟 ~0.8s 无推进（underrun/EOF）：放弃等待直接渲染
                    if (++stall_ticks > 80) break;
                } else {
                    stall_ticks = 0;
                    last_audio = audio_time;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            diff = video_time - audio_time;  // 等待后刷新 diff
            cls = fsched_.classify(diff);    // 等待后重新分类（供下方丢帧分支）
        }
        // 小差值：延迟后正常展示。
        // 【修改229】这里**不能**是 else-if：Wait 轮询只把 >ahead_wait_s(100ms) 的超前
        // 拉到 ≤100ms，余下 1~100ms 必须由这一段睡掉（ahead_wait_s 与 max_delay_ms
        // 刻意对齐就是为此）。旧写法在 Wait 之后跳过 Delay，余量直接进渲染：实测
        // pre=+136ms 的帧 AVRES 仍 +95ms（2026-10-24，B-2 配对），画面最多早声 0.1s。
        // 【冻结修复 2026-11】欠载态（时钟停在冻结的 rel）不按冻结时钟睡眠：
        // Delay 的睡眠目标由 diff 推算，时钟不动 ⇒ 每帧白睡一段（最长 ~100ms），
        // 与上面的等待叠加就是用户看到的"画面不动"。欠载时直接呈现本帧，
        // 落后仍由下方 BatchDrop 逐帧追上（丢帧策略不动）。
        // 与 Wait 首拍判据同一口径：只对"有音频流"的片子生效，且**禁止**
        // 改成墙钟睡眠——2026-10-27 的"暂停变速跳 +8.8s"就是回退墙钟引入的。
        const bool delay_clock_frozen = clock_stalled;
        if (cls == jishi::pipeline::FrameScheduler::Action::Delay) {
            // 【#104 第二步】开关开着、且后端给得出栅格时，睡到"整格对齐的目标时刻"。
            // paceSleep 退回（开关关 / 没栅格 / 时钟跳变）时按音频时钟睡；
            // 【复检·输入延迟】两条路都改分片（≤13ms/片，片间查事件）——否则
            // Linux（无栅格、每帧都走 fallback）收益为零，而"最长 100ms 不查
            // 事件"正是 122/136ms 输入延迟的主来源。节拍不变：due 是绝对墙钟
            // 时刻，被打断的帧压回后下圈睡的是**同一目标**的剩余时长。
            if (!delay_clock_frozen) {
                if (!paceSleep(video_time, mediaClock())) {
                    if (!render_sleep_interrupted_) {   // paceSleep 自己被事件打断 → 直接进收口，不再补睡
                        const double dms = jishi::pipeline::FrameScheduler::delayMsFor(
                            diff, fsched_.config());
                        if (!sleepMsSliced(dms)) render_sleep_interrupted_ = true;
                    }
                }
            }
        }

        // 【复检·输入延迟】统一收口：睡眠被事件打断 ⇒ 本帧未到期、也绝不能走
        // 释放/丢弃路径——压回队首（下圈重判；事件由循环顶 handleEvents 优先
        // 处理），返回 false = 帧已处置。必须排在 AVRES/丢帧分支**之前**。
        if (render_sleep_interrupted_) {
            video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
            return false;
        }

        // 【#96】等/睡**之后**的残余 = 这一帧真正要上屏时与音频时钟的差。
        // 上面 `[VIDEO SYNC] diff=` 打的是决策**之前**的值，它的语义是"这帧离到期
        // 还差多久"（调度提前量），不是观众看到的偏移——拿它和 mpv 的 avsync
        // （呈现时刻的残余）对比会把一个帧周期的调度余量读成同步误差。
        // 与那行同一个 %10 节拍，所以两行是同一帧的前后两个时刻。
        if (g_sync_log_count % 10 == 0) {
            MNP_LOGD_STREAM_OUT("Sync", "after=" << (video_time - mediaClock()));
            g_avres_vt = video_time;      // 交 presentGpu 在 swap 返回后补第二个读数
            g_avres_pending = true;
        }

        // 视频落后：丢帧追赶
        // 【10-bit mkv 失步修复】旧逻辑按 (|diff|-0.5)/0.04 估算帧数（上限30）弹出，
        // 与实际 PTS 无关：队列深 + demux 持续补帧时会反复触发，把视频推到音频前方
        // 数秒（实测 1.mkv 从 -0.53s 过冲到 +4.5s，正向 diff 每帧仅收敛 58ms，
        // 表现为长时间音画不同步）。改为以音频时钟为对齐目标：逐帧弹出直到
        // 帧媒体时间 >= audio_time，下一轮渲染即追平，机制上杜绝过冲。
        //
        // 【4K 渲染赤字修复】旧 MEDIUM 分支丢帧率固定 50%（隔帧丢），不足以抵消
        // 渲染慢于实时的赤字：原生 4K（WSL/d3d12）实测渲染 108ms/帧 vs 内容
        // 41ms/帧 → 每渲染一帧落后 67ms，50% 丢帧率下净增 26ms/帧 → D 长期停在
        // -0.45~-0.5s（用户报告的音画不同步 0.4~0.5s；SYNCDBG 实测 renders=30
        // drops=0 D=-0.49）。改为落后即逐帧丢（丢帧率自适应：渲染多慢就丢多少），
        // D 被钳制在 [-SYNC_TOLERANCE, +0.1] 区间；渲染不慢时（D≈0）零丢弃。
        // （落后容差 50ms：渲染慢于实时时逐帧丢；实测原生 4K 稳态 -0.13~-0.15s）
        if (cls == jishi::pipeline::FrameScheduler::Action::BatchDrop) {
            video_queue_->releaseFrame(queued_frame);
            int dropped = 0;
            // 90 帧 ≈ 3.75s@24fps 安全上限；判停 = 追到音频时钟位置
            while (video_queue_->size() > 1 && dropped < fsched_.config().batch_drop_cap) {
                AVFrame* dropped_frame = video_queue_->pop();
                if (!dropped_frame) break;
                int64_t dropped_pts = dropped_frame->pts;
                video_queue_->releaseFrame(dropped_frame);
                dropped++;
                if (dropped_pts == AV_NOPTS_VALUE) continue;
                double dropped_time = (dropped_pts - first_video_pts_) * av_q2d(time_base_);
                if (jishi::pipeline::FrameScheduler::batchDropReached(dropped_time,
                                                                      audio_time))
                    break;  // 追到音频位置，立即停手（杜绝过冲的核心语义）
            }
            if (dropped > 0) {
                std::cout << "[Sync] video behind audio by " << -diff
                          << "s -> dropped " << dropped << " frames to re-align" << "\n";
                // 【常开自诊断】视频侧丢帧（数据被丢这一环）
                jishi::pipeline::diag::record(jishi::pipeline::diag::kVideoDropped,
                                              dropped + 1, 0, -diff, audio_time, 0.0);
            }
            // 【修改304】批量追帧也是丢帧：诊断计数器必须覆盖这条路径，否则
            // 对打门禁只看到 DropOne，BatchDrop 的几十帧会被当成"没丢"。
            g_dbg_drops += dropped + 1;   // +1 = 触发本次追帧的当前帧
            return false;   // 本帧已释放（丢帧追赶）
        } else if (cls == jishi::pipeline::FrameScheduler::Action::DropOne) {
            // 落后即丢（渲染瓶颈时丢帧率自动适配，钳制 D 在容差内）
            g_dbg_drops++;
            jishi::pipeline::diag::record(jishi::pipeline::diag::kVideoDropped,
                                          1, 0, -diff, audio_time, 0.0);
            video_queue_->releaseFrame(queued_frame);
            return false;   // 本帧已丢弃
        }
    }
    return true;   // 到期且未丢：交回调用方渲染
}

// 【R1】interop 运行期失败：自动降级为同步 CPU 传输后渲染
bool AsyncPipeline::downgradeBrokenInterop(AVFrame*& queued_frame) {

    // ---- 【方案1】interop 运行期失败：自动降级为同步 CPU 传输后渲染 ----
    // 【蓝图 P 项】D3D11VA 并入：interop 中断（register/lock/copy 失败）时
    // 同样走 setTransferMode(0) + transferHwToCpu（FFmpeg d3d11 hwframes
    // 通用回读路径），渲染线程继续出帧（验证三件套第 3 件的运行期回退）
    if ((queued_frame->format == AV_PIX_FMT_CUDA ||
         queued_frame->format == AV_PIX_FMT_D3D11 ||
         queued_frame->format == AV_PIX_FMT_VAAPI) &&
        renderer_.cudaInteropBroken()) {
        seektrace::log("session.rebuild",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       "kind=interop_downgrade");
        // 【降级风暴修复】D3D11VA 协商下沉（首帧升级 0→2）在 interop 运行期
        // 失败后若不禁用，下一帧协商又升回 2 → 失败 → 循环（实测注册失败
        // 后 reg/0x0 帧风暴）。禁用后保持 SYNC-CPU 直到下一次 load。
        video_decoder_.setInteropAvailable(false);
        // CUDA 同卡登记后首帧注册失败：降到 pinned 异步并说明原因（只降一次，
        // 之后帧已转 CPU，不会再进这条分支）。跨卡 D3D11/VAAPI 仍按同步回读。
        int swfmt = AV_PIX_FMT_NONE;
        if (queued_frame->format == AV_PIX_FMT_CUDA && queued_frame->hw_frames_ctx) {
            swfmt = ((AVHWFramesContext*)queued_frame->hw_frames_ctx->data)->sw_format;
        }
        const char* swfmt_name = av_get_pix_fmt_name((AVPixelFormat)swfmt);
        if (queued_frame->format == AV_PIX_FMT_CUDA &&
            jishi::gfx::cuda_gfx_pinned_available()) {
            video_decoder_.setTransferMode(1);
            // reason/ret 取真实失败环节与驱动返回码；固定写 register_failed
            // 会把 map/copy 失败伪装成注册失败（曾出现 ret=0 却报“注册失败”）。
            if (!interop_downgrade_logged_) {
                interop_downgrade_logged_ = true;
                const char* ireason = jishi::gfx::cuda_gfx_last_gl_interop_reason();
                MNP_LOGW_STREAM_ERR("Pipeline", "cuda.interop state=downgraded"
                                << " reason=" << (ireason ? ireason : "unknown")
                                << " ret=" << jishi::gfx::cuda_gfx_last_gl_interop_error()
                                << " swfmt=" << (swfmt_name ? swfmt_name : "unknown")
                                << " -> pinned 异步 DtoH");
            }
        } else {
            video_decoder_.setTransferMode(0);
            std::cout << "[Pipeline] GL interop broken at runtime, downgraded to SYNC-CPU transfer" << "\n";
        }
        AVFrame* hw_frame = queued_frame;
        AVFrame* cpu_frame = video_decoder_.transferHwToCpu(queued_frame);
        if (cpu_frame) {
            video_queue_->releaseFrame(hw_frame);  // 修复：hw 帧替换前未释放（内存泄漏）
            queued_frame = cpu_frame;
        } else {
            video_queue_->releaseFrame(queued_frame);
            return false;  // 传输失败，本帧不画
        }
    }
    return true;   // 帧可用（原样或已换成 CPU 帧）
}

// 【R1】HDR10 容器/流级 MaxCLL → tone mapping 峰值自适应（sticky：元数据缺席沿用上次值）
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

// 【R1】头less 模式：只更新显示帧快照（外部 GL 宿主经 mnp_render_gl_render_frame 消费），
// 时序决策照常。返回 true = 本帧已被消费，调用方直接结束这一圈。
bool AsyncPipeline::consumeHeadlessFrame(AVFrame* queued_frame) {
    if (!headless_) {
        return false;
    }
    storeDisplayFrame(queued_frame);
    // 【修改398】门禁观测：最近真正上屏的视频帧时间（headless 宿主由外部消费）
    if (queued_frame->pts != AV_NOPTS_VALUE) {
        last_presented_sec_.store(queued_frame->pts * av_q2d(time_base_),
                                  std::memory_order_relaxed);
    }
    first_frame_rendered_ = true;   // 已有帧可画，#63 的"首帧未到"诊断不再适用
    // 【Qt 起播 2026-10-28】有音频时媒体钟/窗口揭示推迟到宿主真正呈现首帧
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
        std::cout << "[IPC] resume playback at " << pos << "s" << "\n";
    }
    video_queue_->releaseFrame(queued_frame);
    return true;
}

// 【R1】一帧的渲染主流程：原先 590 行的单函数，现在只剩驱动序列。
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
    if (!is_live_stream_ || !running_.load()) return;
    // 暂停/seek/EOF 各自有音频启停路径：这里只清掉标记，不抢着 start()。
    if (pause_.paused_.load() || is_seeking_.load() || eof_reached_.load()) {
        rebuffer_hold_ = false;
        return;
    }
    if (audio_stream_index_ < 0 || !audio_queue_ || !video_queue_) return;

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
    // 【seek 时序台账】渲染循环迭代间隔：>100ms 说明循环本身没被驱动
    //（不是"没帧可画"），是定位"松手后画面停住"的第一现场。
    if (seektrace::enabled()) {
        static long long trace_prev_entry_ms = 0;
        const long long now = seektrace::nowMs();
        if (trace_prev_entry_ms && now - trace_prev_entry_ms > 100) {
            char extra[96];
            snprintf(extra, sizeof(extra), "gap_ms=%lld", now - trace_prev_entry_ms);
            seektrace::log("loop.gap",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        trace_prev_entry_ms = now;
    }
    // 【Q4】1s 一次的 seek 状态机不变式巡检（默认关；Debug/开 env 时生效）
    {
        static long long last_inv_ms = 0;
        const long long n = mnpUiNowMs();
        if (n - last_inv_ms > 1000) {
            last_inv_ms = n;
            checkSeekInvariants("render_1s");
        }
    }
    // 【复检·输入延迟】pop 顺带取走 epoch：本帧若被 applySyncPolicy 的统一
    // 收口压回队首，pushFront 用它守卫"压回前发生过 seek/clear"（epoch
    // 不符 = 旧坐标系残帧，归还池而不是进新队列）。
    uint64_t pop_epoch = 0;
    uint64_t landing_gen = 0;
    AVFrame* queued_frame = video_queue_->pop(&pop_epoch, &landing_gen);
    if (!queued_frame) {
        // 【S1 观测】撤防已等呈现放行音频，却无帧可取：空洞定位点（形态 A）。
        if (joint_release_pending_.load(std::memory_order_relaxed) &&
            seektrace::enabled()) {
            const long long n = mnpUiNowMs();
            if (n - joint_wait_frame_log_ms_ >= 100) {
                joint_wait_frame_log_ms_ = n;
                char extra[160];
                snprintf(extra, sizeof(extra), "q=0 demux_phase=%d seeking=%d",
                         demux_phase_.load(std::memory_order_relaxed),
                         is_seeking_ ? 1 : 0);
                seektrace::log("joint.wait_frame",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               extra);
            }
        }
        // 队列空：直播下可能音频仍在跑，先把两边一起停住再等回填。
        maybeHoldForRebuffer();
        return false;
    }
    // 【S1 联合起播】松手等 settle 落点期间：普通帧照常弹出但不上屏（保留当前
    // 画面）。必须继续消费：只停渲染会让视频队列填满、demux 卡在 push 上，
    // settle 的精确 seek 根本到不了消费点（实测 600ms 后按 no_need 丢弃、画面停 1s+）。
    // 落点帧不能丢：settle 被 no_need 丢弃时它就是最终内容，也是音频门控的锚点
    //（丢了会让视频基线钉在后续普通帧上，实测恒定 1.37s 偏置）；压回队首等撤防。
    // 丢弃发生在任何时钟/底图记账之前，旧世代普通帧不会污染基线。
    if (joint_drop_frames_.load(std::memory_order_relaxed)) {
        if (landing_gen != 0) {
            // 落点帧不能丢：settle 被 no_need 丢弃时它就是最终内容，也是音频门控
            // 的锚点（丢了会让视频基线钉在后续普通帧上，实测恒定 1.37s 偏置）。
            // 只保留最新世代（精确 seek 后的 T 会替换 K），撤防时放回队首。
            if (!joint_held_frame_ || landing_gen >= joint_held_gen_) {
                if (joint_held_frame_) {
                    video_queue_->releaseFrame(joint_held_frame_);
                }
                joint_held_frame_ = queued_frame;
                joint_held_gen_ = landing_gen;
                joint_held_epoch_ = pop_epoch;
            } else {
                video_queue_->releaseFrame(queued_frame);
            }
        } else {
            video_queue_->releaseFrame(queued_frame);
        }
        return true;
    }
    // 【拖动方向】连击/松手静默窗内只上屏落点帧：其余帧是上一落点之后的
    // 解码前探，反向拖动时它们的 PTS 更大，画出来会把画面带向反方向；
    // 且此刻音频钟已被 executeSeek 作废，走同步判定只会被整帧判迟到丢掉
    //（播放态长按冻屏的旧机制）。丢弃必须排在 rememberFrameForPause /
    // establishClockBaseline 之前：否则暂停底图与首帧基线会停在这些帧上。
    // 跨世代落点帧不在这里丢：它是连拍间隙渲染端唯一的可画帧，丢掉会让
    // 队列空转、音频门控等不到呈现（实测 20s 长按 stall_hits=1）。它的
    // 时钟影响由下方 establishClockBaseline/forceSeekAnchor 的世代守卫拦掉。
    // 【供数修复·settle 窗不丢】松手静默窗（settle 挂着、120ms 后由 no_need
    // 收口）内普通帧是上一落点之后的连续内容：burst 丢弃会把钟附近的帧整段
    // 丢掉，队列只剩武装段积压的超前帧，渲染端 Wait 等首帧到期（零 present，
    // demux 侧 cap 收敛 ~800ms），空洞拖到下一拍按键（demux5 实测 keyup 后
    // diff=0.93、延迟 1021ms）。settle 窗内放行正常同步判定；拖动中（settle
    // 未挂）保留丢弃语义（防反向拖动画错内容）。
    const bool settle_quiet =
        seek_coord_.settle_req_pending_.load(std::memory_order_relaxed);
    if (landing_gen == 0 && seekBurstActive() && !settle_quiet) {
        if (seektrace::enabled()) {
            static long long last_bd = 0;
            const long long n = mnpUiNowMs();
            if (n - last_bd > 100) {
                last_bd = n;
                char extra[160];
                snprintf(extra, sizeof(extra), "kind=burst_drop pts=%.3f settle=%d idle_ms=%lld",
                         queued_frame->pts == AV_NOPTS_VALUE ? -1.0
                                                             : queued_frame->pts * av_q2d(time_base_),
                         seek_coord_.settle_req_pending_.load(std::memory_order_relaxed) ? 1 : 0,
                         (long long)seekIdleMs());
                seektrace::log("frame.drop",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               extra);
            }
        }
        // 【门控期解码不许空跑】门控未放行时音频钟冻结，且门控武装段
        // （can_trim=false）解码器带 skip-nonref，丢弃速度可达实时数十倍：
        // 只丢不进会让解码位置在几百毫秒内冲出去几十秒，松手后画面整段
        // 超前等钟（实测 avdiff 46s 不恢复）。越过锚点较远的帧改为压回队首：
        // 队列因此填满、demux 被视频队列背压停住，解码位置被钉在锚点附近；
        // 下一次 seek 的 flush 会照常清掉它，落点帧仍在队首、不受影响。
        const long long burst_arm_ms = gate_armed_since_ms_.load(std::memory_order_relaxed);
        const bool burst_pin_expired =
            burst_arm_ms > 0 && (mnpUiNowMs() - burst_arm_ms) > 300;
        if (audioGateHolding() && !burst_pin_expired) {
            const double gate_anchor =
                gated_first_audio_pts_.load(std::memory_order_relaxed);
            const double tb_hold = av_q2d(time_base_);
            if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
                tb_hold > 0.0 && queued_frame->pts != AV_NOPTS_VALUE &&
                (double)queued_frame->pts * tb_hold > gate_anchor + 0.30) {
                video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                return false;
            }
        }
        // 【D4b·读头节拍】拖动期"只丢不画"必须同时限住解码读头：门控已放行
        // （audCLk 有效）时上面的钉帧不生效，逐帧即时丢弃会让读头以解码速度
        // 跑出去——100 次随机短按实测有 13 次松手后要等 0.8~2.2s 让音频追上
        // （视频帧已超前落点数秒）。这里对"越过本次请求目标 0.2s"的帧改为
        // 每帧睡一个帧周期再丢：读头被钳在目标附近，且 demux 继续供音频
        //（不阻塞，不会把 PCM 环抽干）。
        if (queued_frame->pts != AV_NOPTS_VALUE) {
            const double tgt = seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
            const double tb_b = av_q2d(time_base_);
            if (tgt > 0.0 && tb_b > 0.0 &&
                (double)queued_frame->pts * tb_b > tgt + 0.20) {
                double fd = stats_fps_ > 1.0 ? 1.0 / stats_fps_ : 0.033;
                fd = std::max(0.010, std::min(0.050, fd));
                if (!sleepMsSliced(fd * 1000.0)) {
                    video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                    return false;
                }
            }
        }
        video_queue_->releaseFrame(queued_frame);
        return false;
    }
    // 【门控供数上限】音频门控武装段音频钟冻结，普通帧会被"时钟停走→
    // 立即上屏"的欠载路径放行，画面抢跑到门控锚点前方（实测暂停长按恢复后
    // 抢跑 2.5s；音频按锚点起播后画面被判超前 → 整帧等待 → 视频断档，
    // stress 判 resume-dead/video_no_data）。把普通帧限制在锚点之后 0.1s 内：
    // 画面最多推进到锚点（A2 的"画面追锚点"仍可完成），不再越界。
    // 这里用"丢弃"是为了同时给解码/队列降载（武装段整段都是落点帧直显，
    // 普通帧本来就不是可播内容）；"已放行、设备未 start"的 pending 段
    // 改在 applySyncPolicy 里用 pushFront 钉锚点（不丢内容、有 1600ms 上限）——
    // 两段都不能覆盖落点帧：落点帧是用户操作回显，必须立刻上屏。
    if (landing_gen == 0 &&
        pause_.audio_start_gate_.load(std::memory_order_relaxed)) {
        const double gate_anchor =
            gated_first_audio_pts_.load(std::memory_order_relaxed);
        if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
            queued_frame->pts != AV_NOPTS_VALUE) {
            const double fpts = queued_frame->pts * av_q2d(time_base_);
            if (fpts > gate_anchor + 0.10) {
                // 【S1/ISSUE-003·断档破局】连击窗已收口（settle 无补跳/无新
                // 请求）但门控仍挂：丢弃循环里没有任何 present 触发放行 ⇒
                // 死锁到下一拍按键打断（实测松手后空洞 ~750ms）。借本帧尝试
                // 放行（A2/锚点未就绪时本调用自行保持门控）；放行成功则音频
                // 从锚（K 后 PCM）起播，武装段条件随之解除，后续帧正常播放。
                if (!seekBurstActive()) {
                    releaseAudioGateAfterFirstPresent();
                }
                // 【改丢弃为压回】超锚帧是放行后的连续可播内容：丢弃会让队列
                // 空、音频独走、断档到下一拍按键；压回保留内容，放行后本段
                // 武装条件解除（audio_start_gate_=false），帧按同步判定逐帧
                // 正常 present。压回的队列背压由音频包队列（50 包深）缓冲，
                // 等待期间音频钟冻结、无内容丢失。
                if (seektrace::enabled()) {
                    static long long last_gc = 0;
                    const long long n = mnpUiNowMs();
                    if (n - last_gc > 100) {
                        last_gc = n;
                        char extra[160];
                        snprintf(extra, sizeof(extra), "kind=gate_cap_hold pts=%.3f anchor=%.3f",
                                 fpts, gate_anchor);
                        seektrace::log("frame.drop",
                                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                }
                video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                return false;
            }
        }
    }
    {
        struct timespec ts_ok;
        clock_gettime(CLOCK_MONOTONIC, &ts_ok);
        rebuffer_last_frame_ms_ = ts_ok.tv_sec * 1000LL + ts_ok.tv_nsec / 1000000LL;
    }
    // 兜底：持锁期间已经回填但本帧是"超时放行"时进来的 ⇒ 先续接音频再画。
    leaveRebufferHold();
    // 【#86②】首帧被消费的那一刻：与 first_frame_queued 相比就是"队列里等了一会儿"的时长
    static bool t_first_pop = false;
    if (!t_first_pop) { t_first_pop = true; mnpStartupProbeTick("first_frame_popped"); }

    periodicHousekeeping();
    rememberFrameForPause(queued_frame);
    noteSeekFirstFrame();
    // 本世代首个有效上屏帧：兜底锚定 + 落点锚定都只认它。跨世代落点帧
    // （连拍间隙的上一拍画面）不得消费兜底令牌，否则会把绝对时间轴锚回
    // 上一拍位置；它也不建基线（见 establishClockBaseline 的世代守卫）。
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (landing_gen == 0 || landing_gen == cur_gen) {
        forceSeekAnchorOnFirstPresented(queued_frame->pts);
    }
    establishClockBaseline(queued_frame->pts, landing_gen);

    if (!applySyncPolicy(queued_frame, pop_epoch, landing_gen)) {
        return true;   // 等待/丢帧/重锚/事件打断已在内部处理，帧也已处置（不能再释放一次）
    }
    // 【S1 联合起播】撤防后的下一次呈现：先把音频放行、再送显。
    // 不要求本帧是落点帧：长按的 settle 常被 no_need 丢弃（无补跳），撤防时
    // held 里可能没有落点帧，下一次呈现是普通帧——若仍等 swap 后放行，音频
    // 恒定落后一个渲染段（实测 −63~−278ms）。时钟已在上面
    // establishClockBaseline/adoptSeekLandingClock 锚定，此时放行不会触发
    // A2"等视频追上锚点"的长等待；audio.start 与 trace.render.present 落在
    // 同一毫秒级窗口。
    if (joint_release_pending_.load(std::memory_order_relaxed)) {
        joint_release_pending_.store(false, std::memory_order_relaxed);
        if (seektrace::enabled()) {
            char extra[160];
            snprintf(extra, sizeof(extra), "landing_gen=%llu elapsed_ms=%lld",
                     (unsigned long long)landing_gen,
                     joint_release_elapsed_ms_);
            seektrace::log("joint.release",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        releaseAudioGateAfterFirstPresent();
    }
    if (seektrace::enabled()) {
        const int64_t fp = queued_frame->pts;
        const int64_t lfp = last_sync_frame_pts_.load(std::memory_order_relaxed);
        const double lvt =
            (first_video_pts_ != AV_NOPTS_VALUE && lfp != AV_NOPTS_VALUE)
                ? (double)(lfp - first_video_pts_) * av_q2d(time_base_)
                : -1.0;
        char extra[224];
        snprintf(extra, sizeof(extra),
                 "pts=%.3f video_t=%.3f audio_t=%.3f diff=%.3f aclk_valid=%d underrun=%d",
                 fp == AV_NOPTS_VALUE ? -1.0 : (double)fp * av_q2d(time_base_),
                 lvt,
                 mediaClock(),
                 last_sync_diff_.load(std::memory_order_relaxed),
                 audio_output_.audioClockValid() ? 1 : 0,
                 audio_output_.audioClockUnderrun() ? 1 : 0);
        seektrace::log("render.present",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       extra);
    }
    if (!downgradeBrokenInterop(queued_frame)) {
        return true;   // interop 传输失败：本帧跳过（帧已释放）
    }
    if (seek_prof_enabled_) {
        seek_prof_.ready_ms.store(seekProfNowUs());   // 同步策略已放行
    }

    // 【P2.3】渲染耗时计量（predictor 的 render_fps 输入：理论最大帧率取
    // min(解码, 渲染)，仅录解码会让渲染瓶颈不可见）
    auto render_start = std::chrono::steady_clock::now();
    g_dbg_renders++;  // SYNCDBG 临时计数器

    applyToneMapMetadata(queued_frame);
    // 【#60】流中途变分辨率时，字幕的排版空间要跟过来。渲染侧本来就每帧比编码尺寸
    //（d3d11_renderer.cpp 的 `(int)f->width != b->video_w`、GL 的 gl_ensure_config），
    // 只有字幕坐标系停在开播时 codecpar 那一对 ⇒ 同一帧尺寸会因"怎么走到这个尺寸"
    // 把字幕画在别处（bench/verify_sub_resync.sh 的②：墨迹框 693..748 对 709..745）。
    // 只在这一个调用点做：再往下就是各后端各自的尺寸，那就会有两份真相。
    if ((int)queued_frame->width != sub_coded_w_ || (int)queued_frame->height != sub_coded_h_) {
        sub_coded_w_ = queued_frame->width;
        sub_coded_h_ = queued_frame->height;
        subtitle_renderer_.setSubtitleFrameSize(sub_coded_w_, sub_coded_h_);
    }
    if (consumeHeadlessFrame(queued_frame)) {
        return true;   // 头less：只更新显示帧快照，不合成不 swap
    }

    // 【帧耗时分解·interop 定界】渲染循环每圈的分段耗时：
    // render（GL 上传/present/copy/lock/draw）→ subtitle（libass 合成）→
    // swap（VSync/驱动阻塞）——FPS 个位数的耗时定位在此分解
    RenderSegments seg;
    seg.pop = std::chrono::steady_clock::now();
    seg.dt_pop = g_seg0_prev.time_since_epoch().count() == 0
                     ? 0.0
                     : std::chrono::duration<double, std::milli>(
                           seg.pop - g_seg0_prev).count();
    g_seg0_prev = seg.pop;
    seg.pre_swap = seg.pop;   // 【W-⑫】SDL 路径不动这条分界，给个合法初值

    // 【H1】只按渲染器回报的"真的上屏"计数：失败帧不再让 rendered_frames_ 自增，
    // 否则整场失败（黑屏/冻屏）时 `rendered_frames_ == 0` 的 0 帧判据永远不触发。
    const long long trace_render_t0 = seektrace::nowMs();
    const bool presented = renderer_.render(queued_frame);
    if (seektrace::enabled()) {
        const long long el = seektrace::nowMs() - trace_render_t0;
        if (el >= 20) {
            char extra[128];
            snprintf(extra, sizeof(extra), "kind=present elapsed_ms=%lld ok=%d",
                     el, presented ? 1 : 0);
            seektrace::log("wait.end",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
    }
    if (countsAsPresented(presented)) {
        rendered_frames_.fetch_add(1, std::memory_order_relaxed);
    } else {
        // 连续失败按 30s 摘要，禁止逐帧刷屏
        static long long s_fail = 0;
        static long long s_logged = 0;
        static std::chrono::steady_clock::time_point s_last_log{};
        ++s_fail;
        const auto now = std::chrono::steady_clock::now();
        if (s_logged == 0 || now - s_last_log >= std::chrono::seconds(30)) {
            MNP_LOGW_ERR("Pipeline", "render.failed frames=%lld suppressed=%lld",
                         s_fail, s_fail - s_logged - (s_logged == 0 ? 0 : 1));
            s_logged = s_fail;
            s_last_log = now;
        }
    }
    // 【常开自诊断】每帧上屏：视频 pts/视频钟/积压 + 音频钟/门控/PCM 环水位。
    // 只为停摆时能一句话定性，开销是几个原子读。
    {
        const bool paused_now = pause_.paused_.load(std::memory_order_relaxed);
        const double pts_sec = (queued_frame->pts != AV_NOPTS_VALUE)
                                   ? queued_frame->pts * av_q2d(time_base_) : -1.0;
        diag::set_paused(paused_now);
        if (presented) {
            diag::note_present(pts_sec, getCurrentTime(),
                               (int)rendered_frames_.load(std::memory_order_relaxed),
                               audio_queue_ ? (int)audio_queue_->logicalSize() : 0,
                               video_queue_ ? (int)video_queue_->size() : 0);
        }
        diag::note_audio(audio_output_.audioClockValid(), audio_output_.isOpen(),
                         audio_output_.deviceLost(),
                         audio_output_.anchorPts() + audio_output_.audioClockSeconds(),
                         audio_output_.anchorPts(),
                         audio_queue_ ? (double)audio_queue_->queuedBytes() : 0.0,
                         audio_output_.audioClockUnderrun());
    }
    seg.video = std::chrono::steady_clock::now();
    if (seek_prof_enabled_) {
        seek_prof_.render_us.store(seekProfNowUs());   // 视频上传/绘制完成
    }
    {   // 【启动分段计时】以下各合成层首帧各打一点，定位首帧呈现成本
        static bool t = false;
        if (!t) { t = true; mnpStartupProbeTick("first_video_rendered"); }
    }

    composeSubtitleLayer(seg);
    if (seek_prof_enabled_) {
        seek_prof_.sub_us.store(seekProfNowUs());      // 字幕/叠加层合成完成
    }

    // 【R-P2b】这里以前判的是 `RENDER_BACKEND=="gl"`，于是 d3d11 后端掉进 SDL 呈现
    // 分支——而 GPU 路径根本没有 SDL 窗口，presentSdl 什么都不做 ⇒ 一帧都不呈现。
    // 判据统一走 Renderer::gpuPathActive()（gl 与 d3d11 都算 GPU 分层合成），
    // 不在管线里再留第二份"哪些后端算 GPU"的字符串表。
    if (seek_prof_enabled_) {
        seek_prof_.preswap_ms.store(seekProfNowUs());   // 合成完成、即将 swap
    }
    // 【F6·2026-11-06】把"正在呈现的帧"交给门控释放：冷启动基线钉在触发
    // 放行的这一帧，而不是下一次 establish 取到的帧（消 ~0.65s 起播基线差）。
    presenting_frame_pts_.store(queued_frame->pts, std::memory_order_relaxed);
    if (renderer_.gpuPathActive()) {
        composeGpuOverlayLayers(queued_frame, seg);
        presentGpu(seg);
    } else {
        presentSdl();
    }
    presenting_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
    if (seek_prof_enabled_) {
        finishSeekProfile("render");   // swap 返回 ≈ 已上屏：打一次 seek 分段结论
    }

    // 【修改398】门禁观测：本帧已交给后端呈现，记录其媒体时间。
    if (queued_frame->pts != AV_NOPTS_VALUE) {
        last_presented_sec_.store(queued_frame->pts * av_q2d(time_base_),
                                  std::memory_order_relaxed);
    }
    recordRenderCost(render_start);
    video_queue_->releaseFrame(queued_frame);
    return true;
}

// 【R1】字幕层：libass 按**绝对媒体时间**栅格化（P4.1 直通模式跳过）
void AsyncPipeline::composeSubtitleLayer(RenderSegments& seg) {
    // 【P4.1】渲染直通：低延迟模式跳过字幕合成（libass 栅格化 + 位图上传）
    double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
    if (!lowlat_passthrough_) {
        subtitle_renderer_.render(current_time);
        static bool t2 = false;
        if (!t2) { t2 = true; mnpStartupProbeTick("first_subtitle"); }
    }
    seg.sub = std::chrono::steady_clock::now();   // 原 seg2
}

// 【R1】GL 路径的叠加层：字幕位图 GL 合成 → 顶栏 OSD（含时钟注入）→ 进度条 → 频谱
// → 帧转储/截图。低延迟直通整层跳过；段尾在 swap 之前打 pre_swap 分界点（同拆分前位置）。
void AsyncPipeline::composeGpuOverlayLayers(AVFrame* queued_frame, RenderSegments& seg) {
    // 【R2】每帧读一次"视频 pass 的 GPU 实际耗时"（查询结果滞后几帧才可用，
    // 这里读到的是最近若干个已完成查询的滑动均值）。【#61】三态口径：<0 = 这个后端
    // 不提供该能力，0 = 有但样本未回，>0 = 实测；tuneRenderScale() 对 <=0 一律退回
    // 整圈耗时口径，绝不因"测不到"而永不介入。【R-P1】改走接口，不再摸 GL 私件。
    render_tuner_.noteVideoPassMs(renderer_.gpuVideoPassMs());   // 【修改393a】快照迁 RenderTuner
    {
        if (!lowlat_passthrough_ &&
            renderer_.drawSubtitles(subtitle_renderer_.getAssImageList())) {
            {   static bool t = false;   // 【启动分段计时】字幕 GL 合成首帧
                if (!t) { t = true; mnpStartupProbeTick("first_sub_gl"); }
            }
        }

        // 【P4.1】渲染直通：低延迟模式跳过 OSD 合成层（顶栏统计/消息位图绘制）
        if (!lowlat_passthrough_) {
        // 【时钟语义（按用户需求 2026-10-17）】时间文本是"播放/暂停/seek OSD"
        // 的一部分：仅在时间类 OSD 激活期间注入实时时间（时钟在 OSD 存续期
        // 走动）；OSD 过期后停止注入 + compose 清空时间文本 → 时间随 OSD 一起
        // 消失，顶栏只留常驻 FPS/码率。音量/静音 OSD 激活时不注入（不与时间
        // 文本同框）。
        if (subtitle_renderer_.hasOsdToShow()) {
            const auto t = subtitle_renderer_.getOsdType();
            if (t == jishi::render::SubtitleRenderer::OsdStaticType::OSD_PLAY ||
                t == jishi::render::SubtitleRenderer::OsdStaticType::OSD_PAUSE) {
                subtitle_renderer_.setTimeText(formatTime(getCurrentTime()) + " | " +
                                               formatTime(getDuration()));
            }
        }
        subtitle_renderer_.renderOsdToTexture(nullptr,
                                              renderer_.getWidth(),
                                              renderer_.getHeight());
        {   static bool t = false;   // 【启动分段计时】顶栏位图合成首帧
            if (!t) { t = true; mnpStartupProbeTick("first_osd_tex"); }
        }
        // 【R-P1】位图有效性、GL 目标可用性都在 drawOsd 里判；返回真才算"上传过了"，
        // 于是 pending 标志的清除条件与搬之前逐字等价。
        if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                               subtitle_renderer_.getOsdBitmapWidth(),
                               subtitle_renderer_.getOsdBitmapHeight(),
                               subtitle_renderer_.isOsdBitmapDirty())) {
            // 【性能对打】位图未变则跳过纹理重新上传（每帧只发 draw call）
            subtitle_renderer_.clearOsdUploadPending();
            {   static bool t = false;   // 【启动分段计时】顶栏纹理上传首帧
                if (!t) { t = true; mnpStartupProbeTick("first_osd_gl"); }
            }
        }
        }

        {   // 【启动分段计时】OSD 首帧合成点
            static bool t3 = false;
            if (!t3) { t3 = true; mnpStartupProbeTick("first_osd"); }
        }

        // 【修改400·任务C】底部细进度条（P3.4）已删除：控制栏隐藏时画面只保留
        // 内容本身；控制栏自身的进度条/时间不受影响（同块 tickControlBar 保留）。
        bool bar_showing = false;   // 【修改338】控制条占底部时，频谱不叠在条上
        if (!lowlat_passthrough_) {
            double dur = getDuration();
            double cur = getCurrentTime();
            // 【修改339】控制条统一 tick：轨道快照/拖动预览/显隐淡入淡出
            const bool bar_visible = tickControlBar(
                pause_.paused_.load(std::memory_order_relaxed), cur, dur, true);
            bar_showing = bar_visible;
            if (bar_visible) {
                int bw = 0, bh = 0;
                const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
                if (bmp && renderer_.drawProgress(
                               const_cast<unsigned char*>(bmp), bw, bh,
                               control_host_.bar().dirty())) {
                    control_host_.bar().clearDirty();
                }
            }
        }

        // 【P3.3 频谱 OSD】回调旁路快照 → FFT 分带 → 位图 → 左下角绘制
        // （compute false = 快照被覆盖/无数据，跳过本帧；SDL纹理路径不画，仅 GL）
        // 【R-P1】"有没有可画目标"必须留在调用方：画不到就不该做 FFT。
        if (spectrum_enabled_ && !lowlat_passthrough_ && !bar_showing &&
            renderer_.gpuOverlayTargetReady()) {
            float bars[SpectrumAnalyzer::MAX_BARS];
            if (spectrum_.compute(bars, SpectrumAnalyzer::MAX_BARS)) {
                subtitle_renderer_.renderSpectrum(
                    bars, spectrum_.barCount(), renderer_.getWidth());
                renderer_.drawSpectrum(subtitle_renderer_.getSpectrumBitmapData(),
                                       subtitle_renderer_.getSpectrumBitmapWidth(),
                                       subtitle_renderer_.getSpectrumBitmapHeight());
            }
        }

        // 【P2.2 基准】帧转储（MNP_DUMP_FRAME=N，比色验证用；未设置时零开销）
        // pts 一并落日志：门禁按"渲染圈数"取帧，两路圈数相同不代表媒体帧相同
        // 【#72】第二个实参=相对首个视频 PTS 的时间（字幕/OSD/进度条用的就是这条轴）。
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

        // 【P3.1】截图（swap 前落盘，内容有效）
        consumePendingScreenshot();

        {   // 【启动分段计时】swap 前后各一点：区分合成成本与 VSync/驱动阻塞
            static bool t4 = false;
            if (!t4) { t4 = true; mnpStartupProbeTick("first_pre_swap"); }
        }
        seg.pre_swap = std::chrono::steady_clock::now();   // 【W-⑫】合成层到此为止
    }
}

// 【R1】GL 呈现：swapWindow（present/VSync）+ 分段耗时打印 + 冷启动门控释放 + 续播
// 【#104 第二步 / MNP_VSYNC_PACE，现默认开】把"这一帧睡到什么时候"交给 vsync 栅格而不是
// 音频时钟读数。#105 用显示器自己报的边界量到：呈现间隔是 32.19ms 这种**非整格**的数
// （1.932 格），相位每帧游走 ⇒ 4K 47~56%、30fps 对照 27~32% 的帧停在错误的 vsync 数上，
// 而交付速率一分不差（均值 2.0000/2.5025）。所以坏的不是快慢，是**顺序**。
// 这里的目标醒来时刻只由 PTS 相对锚点推出（`pace_anchor_*`），因此 10ms 量子的音频
// 时钟进不了排布。**粗校正仍归 FrameScheduler**（|diff|>100ms 走 Wait/Drop，那条是闭环），
// 节拍器只接管 ≤100ms 这一档：只决定"落在哪个 vsync"，不承担长期跟音频。
// 返回 false = 本帧不接管（开关关、后端不知道栅格、映射失准、或睡 >100ms 视为时钟跳变），
// 调用方必须退回原来的 `delayMsFor(diff)`——不能"睡 0"，那是把等待直接删掉。
// 【#107】一行把"接管了多少帧 / 因为什么退回 / 整格平移了几次"说清楚。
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
    // 【默认开，`MNP_VSYNC_PACE=0` 退回旧行为】判据（5 对同轮交替，两臂只差这几个 env）：
    //   30fps@60Hz 对照（理想＝每帧恰好 2 格）错位 27.1~38.4% ⇒ **0.00~0.86%**
    //   4K 23.976@60 同值游程≥2 43.6~53.4% ⇒ **3.4~6.5%**（理想 ≈1%，最长游程 2）
    //   A-V 呈现后残余 3/3 对全部变好（absmed −3.3/−6.7/−10.0ms，absP90 −10.7~−14.0）
    //   CPU/RSS/交付帧数 3 对配对量不出差别（bench/pace_cpu_ab.ps1）
    // 拿不到栅格的后端（GL 回退、Vulkan、Linux）自动退回原逻辑 ⇒ 默认开只在 D3D11 生效。
    static const bool pace_off = [] {
        const char* s = mnp_env("MNP_VSYNC_PACE");
        return s && s[0] == '0';
    }();
    if (pace_off) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            fprintf(stderr, "[Sync] 关（MNP_VSYNC_PACE=0）⇒ 按音频时钟睡（旧行为）\n");
        }
        return false;
    }
    const long long vs = (long long)renderer_.gpuVsyncNs();
    if (vs <= 0) {
        ++pace_n_grid_;
        if (!pace_no_grid_logged_) {
            pace_no_grid_logged_ = true;
            MNP_LOGD_ERR("Sync", "开关已开但栅格未知（vsync_ns=%lld：负=后端不提供这条能力，"
                                "0=这次没问到）⇒ 本会话退回按音频时钟睡", vs);
        }
        return false;
    }
    const long long now = (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // 【#120】锚点映射的斜率：媒体按 display_tempo 倍速走时，1 秒墙上时间
    // 对应 tempo 秒媒体。tempo=1 时下面所有式子逐字节不变。
    const double tempo = (display_tempo_.load() > 0.0) ? display_tempo_.load() : 1.0;
    const uint64_t gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (pace_anchor_wall_ns_ == 0 || gen != pace_seek_gen_) {
        pace_seek_gen_ = gen;
        pace_anchor_wall_ns_ = now;
        pace_anchor_media_ = audio_time;
        pace_anchor_locked_ = false;
        MNP_LOGD_ERR("Sync", "锚点重对齐 vsync=%.3fms（%.4fHz）seek_gen=%llu",
                     vs / 1e6, 1e9 / (double)vs, (unsigned long long)gen);
    }
    // 【#116 实验】锚点决定 target = anchor + n·vs 的相位；旧代码拿任意 now 作锚，
    // 每场的 submit→vblank 相位随机，AVDISP 静态水平随之差 ~12ms。这里改用最近的
    // 真实 vblank + 半格（mid-window）作锚；观察线程只在 MNP_PACE_PHASE_LOCK=1 时启动。
    static const bool pace_phase_lock = [] {
        const char* s = mnp_env("MNP_PACE_PHASE_LOCK");
        return !(s && s[0] == '0');   // 默认开；=0 回退任意 now 锚
    }();
    if (pace_phase_lock && !pace_anchor_locked_) {
        static int lock_tries = 0;
        ++lock_tries;
        const long long vb = mnp_present_sync_last_vblank_steady_ns();
        if (vb > 0 && now >= vb && now - vb < 2 * vs) {
            long long wall = vb + vs / 2;
            if (wall > now) wall -= vs;
            const long long back = now - wall;
            pace_anchor_wall_ns_ = wall;
            pace_anchor_media_ = audio_time - (double)back / 1e9 * tempo;
            pace_anchor_locked_ = true;
            MNP_LOGD_ERR("Sync", "anchor phase-locked to vblank (back=%.1fms)",
                         back / 1e6);
        } else if (lock_tries == 120) {
            MNP_LOGD_ERR("Sync", "phase lock unavailable (vb=%lld age=%.1fms)",
                         vb, (vb > 0) ? (double)(now - vb) / 1e6 : -1.0);
        }
    }
    // lead：醒来之后还要画 + swap，不给提前量的话目标格醒来后呈现必然落到**下一个**
    // vsync，整条序列恒晚一格（不抖，但白丢一格）。
    static const double lead_override_ms = [] {
        const char* s = mnp_env("MNP_VSYNC_PACE_LEAD_MS");
        return s ? atof(s) : -1.0;
    }();
    // 位置时钟是"耳朵正在听"的口径，比 delivered 晚一段缓冲；lead 必须相应缩短。
    // 实测（相位锁开、位置时钟开）：lead 20/16/12/8ms → AVDISP +15.2/+4.3/+0.8/−2.1ms；
    // 12ms 三场 +0.84/−0.84/+0.86，present_trace 14/0。回退 delivered 时仍用 1.2 格。
    const bool pos_clock = audio_output_.audioClockPositionMode();
    // 只有"位置时钟 + 相位锁已真正生效"才用 0.60 格；锁不上/seek 重锚瞬间回退 1.2 格。
    const bool sync_v2 = pos_clock && pace_phase_lock && pace_anchor_locked_;
    const long long lead_ns = lead_override_ms >= 0.0
        ? (long long)(lead_override_ms * 1e6)
        : (sync_v2 ? (vs * 3) / 5 : (vs * 6) / 5);
    // 【修改320】按 0.01ms 桶 + 时钟/覆盖模式去重：旧版比较原始 ns，vsync 估计
    // 每帧微抖就会反复打印同一行（实测 10s 45 条，显示全是 10.00ms）。
    static long long last_lead_bucket = -1;
    static bool last_lead_pos = false;
    static bool last_lead_env = false;
    const long long lead_bucket = lead_ns / 10000;
    const bool lead_env = lead_override_ms >= 0.0;
    if (lead_bucket != last_lead_bucket || pos_clock != last_lead_pos ||
        lead_env != last_lead_env) {
        last_lead_bucket = lead_bucket;
        last_lead_pos = pos_clock;
        last_lead_env = lead_env;
        MNP_LOGD_ERR("Sync", "lead=%.2fms (%.2f vsync) clock=%s%s", lead_ns / 1e6,
                     (double)lead_ns / (double)vs, pos_clock ? "pos" : "delivered",
                     lead_env ? " env-override" : "");
    }
    long long due = pace_anchor_wall_ns_
                  + (long long)((video_time - pace_anchor_media_) * 1e9 / tempo) - lead_ns;
    // 按音频时钟，这一帧真正的墙上到期 = 现在 + diff（diff 是媒体秒 ⇒ 除以 tempo）
    const long long audio_due = now + (long long)((video_time - audio_time) * 1e9 / tempo);
    // 【锚点是一条"媒体↔墙上"的线性映射，它只在媒体以 1× 匀速走时成立】
    // 暂停（媒体停、墙上不停）、变速（媒体按倍速走）、seek（两侧一起跳）都会让它失真。
    // 失真的方向不确定：往未来偏会被下面那个 sleep>100ms 的守卫接住，往过去偏**不会**
    // （算出来 n 很小 ⇒ 睡 0 ⇒ 自由跑）。所以两侧一起查，超容差就地重锚。
    // 【修改229】旧门限直接拿 map_err 与 100ms 比，可 map_err 里含着 lead（25ms）
    // ⇒ 实际允许锚点漂 ~75ms 而不失效。漂移 60~90ms 时 due 落到"过去"，paceFor
    // 算出的目标 ≤ now ⇒ 睡 0，画面最多早声 ~0.1s（2026-10-24：pre=+122ms 的帧
    // after 仍 +90ms）。改为判**扣掉 lead 的锚点误差**，容差 2 格（≈33ms）；
    // 超了就就地重锚并**按新锚点继续走栅格**——不能退回"按音频时钟睡"：
    // 那条路不减 lead，fallback 帧会晚一个 lead（实测交付率 100%→97.3%）。
    const long long anchor_err = (audio_due - due) - lead_ns;
    if (anchor_err > 2 * vs || anchor_err < -2 * vs) {
        if (!pace_remap_logged_) {
            pace_remap_logged_ = true;
            MNP_LOGD_ERR("Sync", "锚点映射偏离 %.0fms（容差 %.0fms）⇒ 就地重锚，按新锚点继续",
                    anchor_err / 1e6, 2 * vs / 1e6);
        }
        pace_anchor_wall_ns_ = now;
        pace_anchor_media_ = audio_time;
        ++pace_n_map_;
        due = now + (long long)((video_time - audio_time) * 1e9 / tempo) - lead_ns;
    }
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
    // 不开 SYNCDBG 也有，因为它不加逐帧开销（修改157：逐帧 fprintf 会改被测路径）。
    if (g_sync_log_count % 300 == 0) paceStatLine();
    // 【归因用，别省】醒来晚了多久：目标格是算出来的，实际醒来受系统定时器粒度影响。
    // 剩下那两三成"滑一格"的帧可能是
    //   ① 醒来就晚了（定时器粒度 ⇒ 要换等待方式），也可能是
    //   ② 醒来准时、但画+swap 跨过了一格（⇒ 要加提前量 lead）。
    // 两种修法完全不同，所以先把 miss 打出来再决定，不凭猜调 lead。
    const long long woke = (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // 【每帧都记，不能只打 %10】第一版只在 %10 那帧打 miss，拿到 n=11 个样本、
    // med=+1.2ms，看起来"落地很准"；而同一段的 hold 直方是 17% 停 1 格 + 17% 停 3 格
    // ⇒ 相位每 ~6 帧就翻一次边。两者不可能同时对 ⇒ 那 11 个样本根本不足以证明任何事。
    // 所以这里改成逐帧累计，每 60 帧出一行分位数：min/p50/p90/max 与"超过半格的次数"。
    if (pace_miss_n_ < kPaceHistCap) pace_miss_hist_[pace_miss_n_++] = woke - p.target_ns;
    if (g_sync_log_count % 60 == 0 && renderDiag().syncdbg && pace_miss_n_ > 10) {
        // 排序取分位数用**副本**：原数组要接着收下一批，不能被排乱
        long long tmp[kPaceHistCap];
        const int n = pace_miss_n_;
        for (int i = 0; i < n; ++i) tmp[i] = pace_miss_hist_[i];
        std::sort(tmp, tmp + n);
        int over = 0;
        const long long half = vs / 2;
        for (int i = 0; i < n; ++i) if (tmp[i] > half || tmp[i] < -half) ++over;
        MNP_LOGD_ERR("Sync", "落地精度 n=%d miss p50=%+.2fms p90=%+.2fms min=%+.2f max=%+.2f"
                        " 超半格=%d（%.1f%%）",
                n, tmp[n / 2] / 1e6, tmp[(9 * n) / 10] / 1e6, tmp[0] / 1e6,
                tmp[n - 1] / 1e6, over, 100.0 * over / n);
        pace_miss_n_ = 0;   // 每 60 帧一个窗口，看的是"当前"而不是累计历史
    }
    if (renderDiag().syncdbg && g_sync_log_count % 10 == 0) {
        MNP_LOGD_ERR("Sync", "n=%lld sleep=%.2fms resid=%+.2fms shift_total=%lld",
                p.n, p.sleep_ns / 1e6, p.resid_ms, (long long)pace_n_map_);
    }
    return true;
}

void AsyncPipeline::presentGpu(const RenderSegments& seg) {
    renderer_.swapWindow();  // 【蓝图 K 项】swap 走窗口系统（GL 路径）
    // 【第10章 A/修改239】提交 QPC ↔ 下一个 vblank：只在 MNP_AVDISP=1 时记录
    if (mnp_present_sync_enabled()) {
        mnp_present_sync_submit(present_vt_, mediaClock());
    }
    // 【#97-a】与上面那行 [AVRES] 同帧配对：swap 返回之后的残余。
    if (g_avres_pending) {
        g_avres_pending = false;
        MNP_LOGD_STREAM_OUT("Sync", "post_swap=" << (g_avres_vt - mediaClock()));
    }
    {   static bool t5 = false;
        if (!t5) { t5 = true; mnpStartupProbeTick("first_swapped"); }
    }
    // 【帧耗时分解】渲染各段 + 距上一圈的间隔（圈周期 = 总耗时 + 等待）
    if (renderDiag().syncdbg) {
        auto seg3 = std::chrono::steady_clock::now();
        // 【W-⑫】原来 swap 这一桶从字幕合成之后一路计到 swapWindow 结束，
        // 把 OSD 顶栏/进度条/位图上传与真正的 present 混在一起，看不出该动谁。
        // 现在拆开：osd=OSD/字幕/进度/位图上传，swap=只剩 swapWindow（present/VSync）。
        // 【#61】gpums 这一列分不清三种情况时全打成 "0.0ms"。修过一次：没能力打 NA。
        // 【修改167 补剩下的那一半】小数一位**又让另外两种撞回去了**：640×360 窗口的
        // 视频 pass 真值 ~0.0x ms，四舍五入打成 0.0 ⇒ 与"样本未回"同形，门禁在轻场景上
        // 永远读不出"接上了"（⑬-1/⑬-2 就是被这条撞红的，不是打点断了）。
        // 现在一位→三位：0.000 只剩"样本未回"一种解释（一整个全屏 pass 不可能 <0.5µs）。
        // 同轮 1920×1080 的对照读数（0.6/1.1/2.1ms）本来就不受这个精度影响。
        const double gpm = render_tuner_.gpuVideoPassMs();   // 【修改393a】读取迁 RenderTuner（同线程）
        char gpm_txt[40];
        if (gpm < 0.0) snprintf(gpm_txt, sizeof(gpm_txt), "NA(后端无计时)");
        else snprintf(gpm_txt, sizeof(gpm_txt), "%.3fms", gpm);
        fprintf(stderr, "[Renderer] render=%.1fms sub=%.1fms osd=%.1fms swap=%.1fms lap=%.1fms gpums=%s q=%zu d=%.0f\n",
                std::chrono::duration<double, std::milli>(seg.video - seg.pop).count(),
                std::chrono::duration<double, std::milli>(seg.sub - seg.video).count(),
                std::chrono::duration<double, std::milli>(seg.pre_swap - seg.sub).count(),
                std::chrono::duration<double, std::milli>(seg3 - seg.pre_swap).count(),
                seg.dt_pop, gpm_txt,
                // 【#103】大 lap 只有两种可能：等帧（队列空）或睡过头（队列满着也没用）。
                // 不带 q 就没法分，实测 4K 24s 里 16 次 >60ms 停顿的 render/swap 都是 0.1/0.3ms
                // ⇒ 时间不在这三段里，只能在"取帧之前"。
                video_queue_ ? video_queue_->size() : 0u,
                // d＝上一帧决策时的同步差（ms）。q 满而 d 很大 ⇒ 是 Wait 分支在等音频时钟；
                // q 满而 d 正常 ⇒ 才是真的睡过头/被抢占。这两件事的修法完全不同。
                last_sync_diff_.load(std::memory_order_relaxed) * 1000.0);
    }
    // 【冷启动对齐】首帧呈现完成后才释放音频门控（时钟此刻归零起跑）
    releaseAudioGateAfterFirstPresent();
    // 【P4.4】自动续播：首帧呈现后跳到上次进度
    if (resume_position_ > 0.0) {
        double pos = resume_position_;
        resume_position_ = 0.0;
        char osd[96];
        snprintf(osd, sizeof(osd), "已恢复到上次进度: %s", formatTime(pos).c_str());
        seek(pos);
        showOsd(osd, 2000, 1);
        std::cout << "[IPC] resume playback at " << pos << "s" << "\n";
    }
}

// 【R1】SDL 路径呈现：整层合成走 renderTo（P4.1 直通跳过）+ SDL_RenderPresent
void AsyncPipeline::presentSdl() {
    // 【P4.1】渲染直通：SDL 路径同样跳过字幕/OSD 合成（renderTo 内部合成层）
    if (!lowlat_passthrough_) {
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
    }
    SDL_RenderPresent(renderer_.getSdlRenderer());
    releaseAudioGateAfterFirstPresent();
}

// 【R1】渲染耗时回灌：既是 predictor 的 render_fps 输入，也是降分辨率自证闭环的样本源。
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
    // 【修改393a】窗口喂样 + 自证推进迁至 RenderTuner（每帧同点同线程）
    render_tuner_.noteRenderSample(*this, render_ms);
}

bool AsyncPipeline::handleEof() {
    if (!eof_reached_) return false;

    // 【片尾重播 2026-10-26】已有 seek 在途时不要在这几毫秒里把整条管线收掉：
    // "片尾按播放 = seek(0) + resume" 的请求刚投递、demux 线程尚未消费，
    // 渲染循环看到 eof+空队列就会走自然 EOF，播放随即失效。
    if (seek_coord_.seek_req_pending_.load() || seek_coord_.seek_in_flight_.load()) {
        return false;
    }

    if (seek_coord_.just_seeked_to_eof_.load(std::memory_order_relaxed)) {
        seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return false;
    }

    if (seek_coord_.reached_eof_by_seek_.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return false;
    }

    if (pause_.eof_during_pause_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return false;
    }

    // 队列中可能还有未渲染的帧
    if (video_queue_->size() > 0) {
        return false;
    }

    // 【P4.4】广播 EOF（自然播放到结尾）
    // 【内核事件口径】EOF 位置钳到 duration：内部时钟可能已越过片长；
    // 宿主看到的 EOF 位置应与状态快照的 pos 同口径。
    double eof_pos = getCurrentTime();
    {
        const double dur = getDuration();
        if (eof_pos < 0) eof_pos = 0;
        if (dur > 0 && eof_pos > dur) eof_pos = dur;
    }
    dispatchPluginEvent(MNP_EVENT_EOF, eof_pos, nullptr);

    // 【修改73 门禁可证性】自然 EOF 路径此前从未被 42 项门禁覆盖（全部用
    // timeout/kill 终止进程），native X11 teardown 的堆腐蚀缺陷因此逃逸。
    // 此处留一行确定性标记，供 verify_eof_teardown.sh 断言"确实播到了结尾"
    // 而非"因其它原因提前退出"。
    MNP_LOGI_OUT("Pipeline", "playback finished: natural EOF at %.2fs", eof_pos);

    // 【#84】"播完了"与"一帧都没画"是两件事，必须分开说。
    // 症状来源：帧从来没有进入/离开渲染队列时（反证钩子 MNP_FF_DIAG_STARVED 造的就是这个
    // 形状），背压消失 ⇒ demux 一路冲到文件尾 ⇒ 上面这行"natural EOF"照样打印、进程以
    // rc=0 结束。用户看到的是"打开文件、闪一下、什么都没有"，而任何只看退出码的门禁都会
    // 把它记成成功——这与修改189 那条"读不到当成 0 行⇒正常"是同一个形状。
    // 为什么排除 headless：无头模式在 consumeHeadlessFrame 里就 return 了，
    // rendered_frames_ 本来恒 0，把它当失败等于每次无头跑都谎报一次事故。
    if (zeroPresentationVerdict(headless_, video_stream_index_,
                                rendered_frames_.load(std::memory_order_relaxed))) {
        zero_presentation_.store(true, std::memory_order_relaxed);
        printf("[Pipeline] 会话结束但 0 帧呈现（有视频流、非无头）⇒ 这不是播完，是失败\n");
    }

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
    // 【修改327】同上：没有门控音频帧时保持门控，等音频先到再在下一帧释放。
    if (pause_.audio_start_gate_ && gated_first_audio_pts_ != AV_NOPTS_VALUE) {
        pause_.audio_start_gate_ = false;
        audio_gate_present_pending_ = true;
        audio_gate_pending_since_ms_.store(mnpUiNowMs(), std::memory_order_relaxed);
    }
    releaseAudioGateAfterFirstPresent();
}

// 【首帧就绪·非音频部分】揭示窗口 / 启动 OSD / 墙钟回退原点。
// 与"放行音频"拆开：headless 下仍要在 storeDisplayFrame 时刻建立媒体钟
//（wait_first_frame 以 pos>0 为判据，推迟会死锁），但音频要等宿主呈现。
void AsyncPipeline::markStartupFrameReady() {
    // 【S2 消除首帧前空白窗】本函数是"首帧已呈现"的汇聚点，在此揭示窗口 →
    // 用户看到的第一个画面就是视频本身。revealWindow 幂等。
    renderer_.revealWindow();
    // 【修复 2026-10-17】启动类 OSD 首帧呈现后再显示（一次性）。
    //  expire 从此刻起算：首帧出来 → OSD 显示 2s → 消失，播放开头可见。
    // （此前在 load/start 前调用，冷启动 ~3s > 时限 → 播放开头永远看不到。）
    if (!startup_osd_shown_) {
        startup_osd_shown_ = true;
        if (!startup_notice_.empty()) {
            showOsd(startup_notice_, 4000, 1);
            std::cout << "[IPC] startup notice: " << startup_notice_ << "\n";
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
    if (demux_wall_origin_ms_.load(std::memory_order_relaxed) == 0) {   // 【修改389d】原子化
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

// 【A12·2026-11-12】连击静默窗判定（音频线程超时兜底/F2 看门狗共用）。
// 400ms：覆盖压测/真实长按的 60~90ms 连击节奏并留余量；单发点按的音频
// 起步至多延迟一个窗长，换取锚点/基线/参考严格同拍。
bool AsyncPipeline::seekQuietWindowActive() const {
    return seekIdleMs() < 400;
}

bool AsyncPipeline::seekBurstActive() const {
    // 【D3】连击 = "最近一次 seek 请求之后不足 250ms"；结算在途（已松手）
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
    const long long arm_ms = gate_armed_since_ms_.load(std::memory_order_relaxed);
    auto emit = [&](const char* name) {
        fprintf(stderr,
                "[Seek] invariant.violated name=%s where=%s decide_pending=%d "
                "exact=%.3f in_flight=%d settle=%d gen=%llu req_seq=%llu "
                "trim_until=%.3f paused=%d\n",
                name, where ? where : "-", decide ? 1 : 0, exact,
                inflight ? 1 : 0, settle ? 1 : 0, (unsigned long long)gen,
                (unsigned long long)seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed),
                pause_.paused_.load() ? 1 : 0);
        seektrace::dumpRecent(name, 10);
    };
    // I1：双方到齐后 exact target 必须已清零（D1 的直接判据）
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

// 【直播守卫】D1–D6 改动的结算标记（seek_exact_target_ / decide_pending）在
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
    // 【S1 联合起播】松手后、最终 settle 落点帧尚未呈现前不得启动音频：
    // 否则声音从"中途落点"起播，等精确落点再重锚一次（实测 −85~−772ms，
    // 且中途会先响一段即将被丢弃的内容）。放行由 jointPresentHoldTick 在
    // 落点帧到来时解除，再由呈现路径调用本函数（先放行、后送显）。
    if (joint_present_arm_ms_.load(std::memory_order_relaxed) != 0 &&
        !joint_release_pending_.load(std::memory_order_relaxed)) {
        seektrace::log("gate.release.defer",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       "reason=joint");
        return;
    }
    markStartupFrameReady();
    if (!audio_gate_present_pending_) {
        // 【S1/ISSUE-003·武装段自锁修复】放行第一段只能由 establishClockBaseline
        // 的武装段分支启动，而它要求 gated 锚已就绪：gated 首块晚于落点帧解出时
        // （音频读前/裁剪节奏），该分支空转、pending 恒 false——此后 gate_cap_hold
        // 每帧调用的"借帧尝试放行"全部在本行空转，武装段挂死；渲染端对超前帧
        // 走 Wait 等到期（武装段钟冻结或起步慢 ⇒ 零 present），空洞一直拖到
        // 下一拍按键/看门狗（demux4 实测 keyup→present 1054ms，主体在此）。
        // 这里补齐第一段：武装段挂着且锚点已就绪时就地启动 pending 段，与
        // establishClockBaseline 同语义（gate 清、pending 置、计时锚定）。
        if (pause_.audio_start_gate_.load(std::memory_order_relaxed) &&
            gated_first_audio_pts_ != AV_NOPTS_VALUE) {
            if (!headless_) {
                pause_.audio_start_gate_.store(false, std::memory_order_release);
                audio_gate_present_pending_ = true;
                audio_gate_pending_since_ms_.store(mnpUiNowMs(),
                                                   std::memory_order_relaxed);
            }
        } else {
            audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
            return;
        }
    }
    seektrace::log("gate.release.attempt",
                   seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                   "");
    // 【F1】精确追赶放弃的重锚尚未被音频线程消费时保持门控：否则落点帧已呈现
    // 但 gated 锚点仍停在旧目标 T，present 路径会拿 T 起播造成音画分叉。等音频
    // 线程 flush 重锚（清 gated 锚点）后，由下一次呈现按真实落点放行。
    if (audio_gate_reanchor_req_.load(std::memory_order_relaxed)) {
        return;
    }
    // 【A8·2026-11-11】executeSeek 在途/请求待消费时不得放行。放行在渲染线程
    // 读 gated 锚点并启动设备，而 demux 线程的 executeSeek 正在改写
    // clock_offset_/门控/锚点——实测连击里放行拿到"上一拍锚点 + 下一拍
    // clock_offset_"的混合态起播（WARN anchor 比基线 −4.1s / 偏离 30s，
    // 音频内容错位）。让位后由新 seek 的落点帧呈现触发下一次放行，锚点/
    // 基线均属同一拍。
    // 【A12·2026-11-12】连击静默：连击节奏（50~120ms/拍）下两拍之间
    // pending/in_flight 都会短暂为 false，仅看这两项会让音频在长按中途
    // 反复起停，而视频供数被逐拍 trim 解码挤压 ⇒ 渐进式落后。
    // 这里按"最后一次请求时刻"判仍在连击（250ms 内）：长按全程音频静音，
    // 松手后落点呈现即放行；单发点按的音频起步最多延迟 250ms。
    // 播放态"只上屏落点帧"用同一判据，音画同时恢复，不会出现视频先跑。
    // 【S1 松手即恢复】最近事件是松手结算且之后没有新 seek 时，不等 120ms
    // 收口窗：松手后的下一次呈现就放行音频，与首帧送显对齐（拖动静音负责
    // 遮住收口窗内的旧音频）。连击时 settleLatest 为假，仍按原窗口让路。
    if (seekBurstActive()) {
        seektrace::log("gate.release.defer",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       "reason=burst");
        return;
    }
    // 【修改328】陈旧门控先处理：它会用 dropBefore 裁掉落点前的前缀、把门控
    // 锚点换成保留队首（落点后第一块 PCM）。迟到补偿必须按这个真正会播出的
    // 锚点计算——旧顺序先按陈旧锚点算（|差|>0.75 永远跳过补偿）再整队清空，
    // 于是重建后的首帧已在落点后 0.2~0.7s，起播 WARN delta=0.456s。
    // 没有保留音频时保持门控，等真正属于落点的下一帧再释放。
    if (discardStaleAudioGate("present") &&
        gated_first_audio_pts_ == AV_NOPTS_VALUE) {
        return;
    }
    // 【修改327】迟到锚点补偿：stale-gate 恢复后音频首帧可能比视频落点晚 δ
    //（音频解码已读过头，实测 186~250ms）。立即起播会让音频内容领先画面
    //（实测 diff=-0.4s 并触发丢帧）；这里等视频时钟走到锚点再起播，用 δ 的
    // 静音补齐被丢掉的那段。只在播放态等待（暂停时视频时钟不走），上限 1s。
    // 【S1/ISSUE-003】武装段（audio_start_gate_ 挂着）媒体钟冻结——"等视频
    // 追上锚"物理不可能，等满 1s 纯浪费（实测松手空洞的剩余段）。武装段
    // 跳过 A2 等待；放行后钟起步，pending 段（gate 已清）A2 原逻辑照走。
    const double anchor = gated_first_audio_pts_;
    const double landing = seek_coord_.seek_target_time_.load(std::memory_order_relaxed);
    if (!pause_.paused_.load(std::memory_order_relaxed) &&
        !pause_.audio_start_gate_.load(std::memory_order_relaxed) &&
        anchor != AV_NOPTS_VALUE && landing > 0.0) {
        const double video_now = getCurrentTime();
        // 【A2 2026-11-06】提前放行补偿：旧判据用 anchor−请求目标 决定是否等，
        // 请求目标在关键帧之外时 ahead 为负 ⇒ 直接起播；压测实测音频内容比
        // 当前视频钟早 0.85~0.91s（WARN anchor vs landing 现场，present/backlog=0），
        // 随后靠丢帧追回。改为按 anchor−当前视频钟 判"超前"，窗口仍 1s 封顶，
        // 门控布防/三条放行路径语义不变，只是把起播时刻等视频追上。
        // MNP_A2_LEAD_FIX=0 回退旧判据（anchor−请求目标、窗口 0.5s）。
        const double lead = a2_lead_fix_ ? (anchor - video_now) : (anchor - landing);
        const double lead_bound = a2_lead_fix_ ? 1.0 : 0.5;
        if (lead > 0.05 && lead <= lead_bound) {
            if (video_now + 0.02 < anchor) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                const long long now_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
                long long since = audio_gate_delay_since_ms_.load(std::memory_order_relaxed);
                if (since == 0) {
                    since = now_ms;
                    audio_gate_delay_since_ms_.store(since, std::memory_order_relaxed);
                    std::cout << "[Audio] audio start delayed ~"
                              << (long long)((anchor - video_now) * 1000)
                              << "ms (anchor ahead of video)" << "\n";
                }
                if (now_ms - since < 1000) {
                    return;  // 保持 pending，下一次呈现再试
                }
            }
        }
    }
    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    if (gated_first_audio_pts_ != AV_NOPTS_VALUE) {
        double anchor_pts = gated_first_audio_pts_;
        // 【G2·2026-11-07】音频锚点比落点基线晚（读前/等待）时把相对基线后移，
        // 否则 mediaClock 与 video_time 原点不同，AVRES 恒定偏移且画面追不上钟。
        alignVideoBaselineToAudioAnchor(anchor_pts, "present");
        // 【F6·2026-11-06】冷启动基线钉帧（开关 MNP_F6_PIN_RELEASE，默认开）：
        // 首次基线只在 establishClockBaseline 里建立，而它要等"下一次"取帧；
        // 4K 冷启动首帧呈现含 UI/interop 初始化（实测 ~1.4s），期间解码已跑前，
        // 下一次取到的帧可能已在 +0.65s ⇒ 音频钟（锚在队首）与视频基线错位。
        // 这里直接用"触发本次放行的呈现帧"建基线；只碰 first_video_pts_==NOPTS
        // 的首次路径。**限定 seek_gen==0（真正冷启动/首播）**：一旦本会话发生过
        // seek，落点对齐由 adoptSeekLandingClock 的令牌负责，基线不在这里改，
        // 保证"精确落点/时钟锚定口径"不受影响。门控布防与三条释放路径不变。
        if (f6_pin_release_ && first_video_pts_ == AV_NOPTS_VALUE &&
            seek_coord_.seek_gen_.load(std::memory_order_relaxed) == 0) {
            const int64_t rel_pts =
                presenting_frame_pts_.load(std::memory_order_relaxed);
            if (rel_pts != AV_NOPTS_VALUE) {
                first_video_pts_ = rel_pts;
                video_baseline_has_audio_ = true;
                video_wait_audio_frames_ = 0;
                anchor_wait_started_ = false;
                MNP_LOGD_STREAM_OUT("Sync",
                                    "[Pipeline] baseline pinned to gate-release frame pts="
                                    << rel_pts << " anchor=" << anchor_pts);
            }
        }
        const double start_video_rel = getCurrentTime();
        // 【A15·2026-11-12】直播起播：源封装里音频段首常比首个视频关键帧早
        // 0.36~1.0s（ffprobe 实测 4K 频道 video start 79886.9016 /
        // audio 79886.5437）。队内 PCM 全早于视频基线时，旧路径
        // alignLiveAudioStart 把视频基线往回调 δ ⇒ 起播画面冻结约 1s 等音频
        // （用户感知"画面不对、字幕与声音不同步"）。改为裁掉这段没有画面的
        // 音频前缀：本次不放行设备、解码器 trim 到基线、清门控锚点重布防；
        // 音频解码接着产出第一块 ≥baseline 的 PCM，下一次呈现以它为锚点
        // 起播，画面从第一帧就与声音同点。音频久不出的极端情形由门控超时
        // 兜底（届时仍走旧的 delay-video 对齐）。
        if (is_live_stream_ && first_video_pts_ != AV_NOPTS_VALUE) {
            const double tb15 = av_q2d(time_base_);
            if (tb15 > 0.0 && audio_queue_) {
                const double baseline15 = (double)first_video_pts_ * tb15;
                double kept15 = AV_NOPTS_VALUE;
                if (!audio_queue_->dropBefore(baseline15, &kept15)) {
                    audio_queue_->clear();
                    audio_decoder_.setTrimUntil(baseline15);
                    gated_first_audio_pts_ = AV_NOPTS_VALUE;
                    first_audio_pts_ = AV_NOPTS_VALUE;
                    gate_first_audio_ms_ = 0;
                    pause_.audio_start_gate_ = true;
                    audio_gate_present_pending_ = false;
                    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
                    struct timespec ts15;
                    clock_gettime(CLOCK_MONOTONIC, &ts15);
                    audio_gate_arm_ms_.store(
                        ts15.tv_sec * 1000LL + ts15.tv_nsec / 1000000LL,
                        std::memory_order_relaxed);
                    MNP_LOGI_OUT("Sync",
                                 "live audio start deferred to first video frame "
                                 "(baseline=%.3fs prefix dropped)", baseline15);
                    return;   // 等第一块 ≥baseline 的 PCM 后由下一次呈现放行
                }
            }
        }
        // 【修改353】直播起播按视频基线对齐内容；A15 未接管的情形（队里已有
        // 基线之后的 PCM）走原有 trim / skip 对齐。
        alignLiveAudioStart(anchor_pts);
        // checkAudioAnchor 比较的是"绝对内容时间"：这里取本会话基线
        // （门控放行后可能已后移），不能再用 getCurrentTime() 的相对秒。
        double start_video = start_video_rel;
        if (first_video_pts_ != AV_NOPTS_VALUE) {
            const double tb = av_q2d(time_base_);
            if (tb > 0.0) start_video = (double)first_video_pts_ * tb;
        }
        audio_gate_present_pending_ = false;
        gate_armed_since_ms_.store(0, std::memory_order_relaxed);
        mnpStartupProbeTick("audio_gate_released");   // 【启动分段计时】首帧呈现后放行音频
        synchronizer_.setAudioStartPts(anchor_pts);
        gated_first_audio_pts_ = AV_NOPTS_VALUE;
        // 【修改327】先锚定时钟再启动设备：旧顺序 start→anchor 之间回调会读到
        // 上一位置的旧锚点，起播瞬态实测 -0.8s（丢帧后才收敛）。
        audio_output_.anchorAudioClock(anchor_pts);
        // 【S1 拖动静音】门控起播=音频可听起点：恢复增益（连击窗内仍保持静音）
        endScrubMute("gate");
        if (audio_queue_) {
            // 【供数取证】放行水位：此刻 PCM 环领先秒数/包队列深度直接决定
            // 音频钟能否连续推进（环空 ⇒ underrun ⇒ 钟冻 ⇒ demux 节流停供）。
            {
                char sb_extra[192];
                const int ar_sb = audio_decoder_.getSampleRate();
                const double bps_sb =
                    (double)(ar_sb > 0 ? ar_sb : 48000) * 2.0 * 2.0;
                snprintf(sb_extra, sizeof(sb_extra),
                         "pcm_ms=%d aq=%d underrun=%d valid=%d aclock=%.3f gate=%d",
                         (bps_sb > 0.0 && audio_queue_)
                             ? (int)(audio_queue_->logicalSize() / bps_sb * 1000.0) : -1,
                         audio_packet_queue_ ? (int)audio_packet_queue_->size() : -1,
                         audio_output_.audioClockUnderrun() ? 1 : 0,
                         audio_output_.audioClockValid() ? 1 : 0,
                         audio_output_.audioClockSeconds(),
                         pause_.audio_start_gate_.load(std::memory_order_relaxed) ? 1 : 0);
                seektrace::log("audio.start.begin",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                               sb_extra);
            }
            audio_output_.start();
            seektrace::log("audio.start.end",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           "");
            // 【起播跳变】Windows 的 IAudioClient::Start 会让设备位置一次性跳过
            // 设备缓冲（与暂停恢复同源，实测 +0.44~0.55s）。start 之前锚的时钟
            // 会把这跳变算进"已播秒"：音频钟凭空领先 0.3s，同步回路只能靠永久
            // 丢帧消化（实测画面恒定 15fps、avdiff 恒 -0.31s）。
            // start 之后按当前位置重建锚点（frozen=0），与暂停恢复同一口径。
            audio_output_.resumeAudioClockAfterPause(0.0);
        }
        // 起播补偿：绝对时间锚必须等于本次设备钟锚点，否则 pos 会回退到
        // clock_offset_（旧请求目标），并在每次欠载重启后重复。
        compensateAudioStartClock(anchor_pts);
        if (seektrace::enabled()) {
            char extra[192];
            snprintf(extra, sizeof(extra), "anchor=%.3f start_video=%.3f",
                     anchor_pts, start_video);
            seektrace::log("audio.start",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        // 【A17】放行即复位看门狗计时：后续 A4/A17 重武装时预算从零重算，
        // 否则旧 arm 时间戳会让看门狗在重武装后立即抢跑（实测覆盖掉刚锚定
        // 的正确锚点，二次 start 用陈旧 landing 重锚 → 锚点偏离 295s）。
        audio_gate_arm_ms_.store(0, std::memory_order_relaxed);
        checkAudioAnchor(anchor_pts, start_video, "present");
        MNP_LOGD_OUT("Audio", "Audio output started after first frame present");
        jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 0, 0,
                                      anchor_pts, landing, start_video);
        jishi::pipeline::diag::set_gate_armed(false);
    } else {
        // 门控里没有首音频帧（已被超时/陈旧路径清掉）：本拍没有可放行内容，
        // pending 收口，避免每帧空转重试。
        audio_gate_present_pending_ = false;
        audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    }
}

// 【F2·2026-11-06】门控看门狗（demux 线程）。死亡链实测形态：音频解码线程
// 卡在 PCM 背压 ⇒ gated_first_audio_pts_ 永不置位 ⇒ 呈现路径的门控释放
// 永远不成立 ⇒ 设备不启动、没人 pop ⇒ 背压永远解不开。F1 修掉了根因，
// 本看门狗保证即使再出现别的阻塞，设备也一定会在 1500ms 内起来当消费者。
void AsyncPipeline::maybeForceAudioGateStart() {
    if (!audio_queue_ || audio_stream_index_ < 0) {
        return;
    }
    if (!pause_.audio_start_gate_.load(std::memory_order_acquire)) {
        audio_gate_arm_ms_.store(0, std::memory_order_relaxed);
        return;
    }
    // 暂停 / seek 中 / 退出：不抢跑，也不计时（暂停时长不该消耗门控预算）
    // 【A9/A12·2026-11-12】请求在途或连击静默窗内同样让位：连击里 landing
    // 参考滞后几拍，抢跑降级会把音频锚到旧落点（与音频线程超时路径同一缺陷）。
    if (pause_.paused_.load(std::memory_order_acquire) ||
        is_seeking_.load(std::memory_order_acquire) ||
        seekQuietWindowActive() ||
        !running_.load(std::memory_order_acquire)) {
        return;
    }
    const long long now = mnpUiNowMs();
    long long arm = audio_gate_arm_ms_.load(std::memory_order_relaxed);
    if (arm == 0) {
        audio_gate_arm_ms_.store(now, std::memory_order_relaxed);
        return;
    }
    if (now - arm < 1500) {
        return;   // 与音频线程门控超时同参数（exact 预算 1500ms）
    }
    // 抢占释放权：渲染线程同一时刻也可能在放行门控，CAS 保证只有一方动设备。
    bool expected = true;
    if (!pause_.audio_start_gate_.compare_exchange_strong(expected, false)) {
        return;
    }
    audio_gate_arm_ms_.store(0, std::memory_order_relaxed);
    // 【连续性守卫】设备已经在播放（时钟有效）时，看门狗的职责是"别让音频
    // 永远起不来"，而不是"把正在播的设备按旧锚点重启"。陈旧判定重武装门控
    // 后音频供数被拖空，此时按 landing 重启会把媒体钟回退到旧落点：画面已
    // 按媒体钟推进到前方，回退后被判超前 → 每帧等待 → 视频断档（实测 6s
    // 长按后 avdiff 2.2s、[Diag] stalled(video_stall) video_no_data）。
    // 这里只收口门控状态；解码线程随即恢复供数，欠载自然补齐。
    if (audio_output_.isOpen() && audio_output_.audioClockValid()) {
        audio_gate_present_pending_ = false;
        gated_first_audio_pts_ = AV_NOPTS_VALUE;
        MNP_LOGD_STREAM_OUT("Audio",
                            "gate watchdog skipped: device already playing at "
                            << getCurrentTime() << "s (landing " << audioGateLandingRef()
                            << "s)");
        return;
    }
    const double landing = audioGateLandingRef();
    // 【A17】与 discardStaleAudioGate 同一保护：landing 属旧 seek 纪元
    // （|intent−landing|>5s，超出合法 GOP 滞后）而门控锚点已对准 intent 时，
    // 锚点选门控值而非陈旧 landing 的保留队首（实测覆盖好锚点 → 偏离 295s）。
    const double intent_w =
        seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    const bool a17_anchor_guard =
        intent_w > 0.0 &&
        std::fabs(intent_w - landing) > 5.0 &&
        gated_first_audio_pts_ != AV_NOPTS_VALUE &&
        std::fabs(gated_first_audio_pts_ - intent_w) <= 0.75;
    double kept = AV_NOPTS_VALUE;
    double anchor = AV_NOPTS_VALUE;
    if (a17_anchor_guard) {
        // 【A17】landing 属旧 seek 纪元而门控锚点已对准 intent：锚门控值。
        // 必须先于 landing 基准的 dropBefore 判定，否则保留队首又是旧纪元音频。
        anchor = gated_first_audio_pts_;
    } else if (audio_queue_->dropBefore(landing, &kept) && kept != AV_NOPTS_VALUE &&
               kept >= landing && (kept - landing) <= 0.75) {
        // 落点之后确实有已解出的 PCM：锚到保留队首（绝不播落点前的内容）。
        // 【A6·2026-11-11】与 discardStaleAudioGate 同窗口：保留队首落在落点
        // 后 0.75s 之外（解码读前过头/旧位置残帧）不能当锚点，否则音频内容
        // 超前画面起播（实测超前方差 3.5~5.7s）。
        anchor = kept;
    } else if (gated_first_audio_pts_ != AV_NOPTS_VALUE &&
               (landing <= 0.0 || gated_first_audio_pts_ >= landing - 0.05)) {
        anchor = gated_first_audio_pts_;
    } else {
        // 没有落在基线之后的 PCM：清掉旧前缀并把解码器裁到基线，按基线锚定
        // 先让设备跑起来（静音欠载），等基线后的 PCM 到达自然接上。
        // 【切台】旧实现会把落后基线 ~1s 的 gated 锚点直接起播，内容永久
        // 落后画面；这里宁可短暂静音也不用旧内容。
        audio_queue_->clear();
        if (landing > 0.0) audio_decoder_.setTrimUntil(landing);
        anchor = (landing > 0.0) ? landing
                                 : gated_first_audio_pts_.load(std::memory_order_relaxed);
    }
    if (anchor == AV_NOPTS_VALUE) {
        // 既无落点也无 PCM（纯视频/未知位置）：恢复门控，下一圈再判
        pause_.audio_start_gate_.store(true, std::memory_order_release);
        audio_gate_arm_ms_.store(now, std::memory_order_relaxed);
        return;
    }
    audio_gate_present_pending_ = false;
    audio_gate_delay_since_ms_.store(0, std::memory_order_relaxed);
    gated_first_audio_pts_ = AV_NOPTS_VALUE;
    synchronizer_.setAudioStartPts(anchor);
    audio_output_.anchorAudioClock(anchor);   // 先锚后启：避免回调读到旧锚点
    audio_output_.start();
    // 看门狗强制放行也必须走同一补偿，绝不能把媒体钟落成 0。
    compensateAudioStartClock(anchor);
    if (!audio_output_.isOpen()) {
        // 【F3】端点失效/重建失败：把门控重新武装，1.5s 后重试——否则一次
        // 重建失败会让音频永久无声（而这正是原始现场"再也起不来"的形态）。
        pause_.audio_start_gate_.store(true, std::memory_order_release);
        audio_gate_arm_ms_.store(now, std::memory_order_relaxed);
        fprintf(stderr, "[Audio] gate watchdog start failed, retry in 1500ms\n");
        return;
    }
    checkAudioAnchor(anchor, videoContentClock(), "watchdog");
    std::cout << "[Audio] gate watchdog forced start at " << anchor
              << "s (armed " << (now - arm) << "ms, landing " << landing << "s)"
              << "\n";
    jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 1, 0,
                                  anchor, landing, (double)(now - arm));
}

// 【F1/F2 回归口径】测试用只读观测（不改变任何播放语义）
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

// 【乱序长按验收 2026-11-06】MNP_OBS=1：500ms 一行的只读验收快照。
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
    std::cout << "[Diag] now=" << mnpUiNowMs()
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
              << " landing=" << lastSeekLandingSec()
              << std::defaultfloat << "\n" << std::flush;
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
    fprintf(stderr,
            "[Sync] av.drift t_ms=%lld gen=%llu paused=%d valid=%d "
            "vpts_ms=%.1f apos_ms=%.1f drift_ms=%.1f aclk_ms=%.1f underrun=%d\n",
            now,
            (unsigned long long)seek_coord_.seek_gen_.load(std::memory_order_relaxed),
            isPaused() ? 1 : 0, valid ? 1 : 0, vpts * 1000.0, apos * 1000.0,
            drift_ms, audio_output_.audioClockSeconds() * 1000.0,
            audio_output_.audioClockUnderrun() ? 1 : 0);
    fflush(stderr);
}

// 【S1 联合起播】松手：投递结算意图，并登记"这一拍松手"的联合窗。
// 只登记时刻与请求序号快照；是否真的保持画面由渲染循环按"结算仍是最新事件"
// 判定——X11 自动重复会成对发 KeyRelease/KeyPress，伪 KeyUp 之后紧跟的
// KeyDown 会前移 seek_req_seq_，本次布防随即作废（长按期间画面照常跟手）。
void AsyncPipeline::seekSettle() {
    seek_coord_.postSettleRequest();
    // 【ISSUE-003·所见即所得结算】松手时上一拍 K→T 裁剪还在解码途中：把结算
    // 目标从 intent(T) 改写为**当前上屏位置**（last_presented_sec_）——用户看到
    // 什么就停在什么。四项裁剪目标（视频 trim/音频 trim/精确目标/意图）统一改
    // 写为 shown，既有精确路径自然收敛：落点≈shown、音频锚=shown PCM、时钟锚
    // =shown——音画/意图三者一致，不再付 K→T 追赶长尾（实测松手额外 +409ms）。
    // 对比首版（清 trim→落点变"当前解码位置"、锚链三处语义连环炸）：本版不改
    // 令牌分配、不动 F1/deadline/burst 语义，只是"目标改写"。
    // 暂停态豁免：D5 的"K 先上屏 + T 替换"依赖 T 的裁剪解码。
    if (!pause_.paused_.load(std::memory_order_relaxed) &&
        seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
        const double shown = last_presented_sec_.load(std::memory_order_relaxed);
        if (shown > 0.0) {
            const double trim_v = seek_coord_.seek_trim_video_until_.exchange(
                shown, std::memory_order_relaxed);
            seek_coord_.seek_exact_target_.store(shown, std::memory_order_relaxed);
            seek_coord_.seek_intent_time_.store(shown, std::memory_order_relaxed);
            audio_decoder_.setTrimUntil(shown);
            // 【回滚记录 2026-11-16】曾在此置 settle_immediate_ 让结算立即消费
            // （flush 重跳 shown）：实测 over400 11%→14.7%（demux11）——重跳收益
            // 取决于 shown 前关键帧距离，远的样本反而比"等裁剪段续解"更差；
            // 仅 max 改善（868→741）。净效果为负，回滚，标志机制保留在
            // SeekCoordinator（三处清零路径已就位，暂无置位点）。
            // 【实测回退记录】曾在此加 audio_queue_->dropBefore(shown) 试图让
            // 音频锚跟随 shown——实测 over400 15.5%→28.4% 恶化（锚跟随与
            // discardStaleAudioGate 的重算时机交互出新的等待形式），已回退。
            // 断档的完整机制仍需专项（见 MEMORY §15.12 的下轮入口）。
            if (seektrace::enabled()) {
                char extra[160];
                snprintf(extra, sizeof(extra),
                         "shown=%.3f old_trim=%.3f", shown, trim_v);
                seektrace::log("settle.retarget_shown",
                               seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                               seek_coord_.settle_post_seq_.load(std::memory_order_relaxed),
                               extra);
            }
        }
    }
    // 【S1 联合起播·测试开关】MNP_JOINT_PRESENT=0 回退旧路径（松手立即恢复
    // 呈现/音频），供 ISSUE-003 的 keyup→present 口径做无 hold 对照。默认开。
    if (!joint_present_enabled_) {
        return;
    }
    // 音频门控已放行（音频正在播）时不布防：此时没有"等落点再起播"可言，
    // hold 只会白白压住呈现、让音画差距变大（实测上一点按的 audio.start 与
    // keyup 同毫秒竞速时 +906ms）。暂停/直播同理。
    // 【观测】这里会清掉上一拍布防——穿透类 bug（present 先于音频 444ms）
    // 的清零来源曾无法归因，清零必须留痕。
    if (pause_.paused_.load(std::memory_order_relaxed) || is_live_stream_ ||
        !audioGateHolding()) {
        const long long prev = joint_present_arm_ms_.exchange(
            0, std::memory_order_relaxed);
        joint_release_pending_.store(false, std::memory_order_relaxed);
        if (prev != 0 && seektrace::enabled()) {
            seektrace::log("joint.disarm",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.settle_post_seq_.load(std::memory_order_relaxed),
                           pause_.paused_.load(std::memory_order_relaxed)
                               ? "reason=paused"
                               : (is_live_stream_ ? "reason=live"
                                                  : "reason=no_gate"));
        }
        return;
    }
    const long long now = mnpUiNowMs();
    joint_arm_settle_seq_.store(
        seek_coord_.settle_post_seq_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    joint_arm_done_count_.store(
        seek_coord_.settle_done_count_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    joint_arm_gen_.store(seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                         std::memory_order_relaxed);
    joint_present_arm_ms_.store(now, std::memory_order_relaxed);
    joint_release_pending_.store(false, std::memory_order_relaxed);
    if (seektrace::enabled()) {
        char extra[128];
        snprintf(extra, sizeof(extra), "target=%.3f budget_ms=%d",
                 seek_coord_.seek_intent_time_.load(std::memory_order_relaxed),
                 kJointPresentBudgetMs);
        seektrace::log("joint.arm",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.settle_post_seq_.load(std::memory_order_relaxed),
                       extra);
    }
}

// 【S1 联合起播】渲染循环每圈问一次：true=本圈不取帧（保留当前画面等结算）。
// 撤防的三种出口：结算已完成（置 release_pending，立刻呈现落点并先放行音频）、
// 超预算（最多冻结 kJointPresentBudgetMs）、或又出现了新的 seek 请求（照常跟手）。
bool AsyncPipeline::jointPresentHoldTick() {
    const long long arm = joint_present_arm_ms_.load(std::memory_order_relaxed);
    if (arm == 0) {
        return false;
    }
    // 【S1·根因①】executeSeek 在 demux 线程开头把 paused_ 置 true（"seek
    // 期间的暂停同样要重画一帧"，#47 历史语义），executeSeek 结束才恢复——
    // 播放态长按的每一拍 executeSeek 都制造一个几十 ms 的**假暂停**窗口。
    // 联合窗若被它拆除（实测 disarm reason=paused_tick → present 抢跑，
    // 音频晚 135/177ms）。假暂停的特征：seek 执行状态仍活跃；真暂停
    // （用户暂停）两者皆假。仅有 is_seeking_ 不够（executeSeek 与消费点
    // 之间有窗口），加 seek_in_flight_。
    if (pause_.paused_.load(std::memory_order_relaxed) && !is_seeking_ &&
        !seek_coord_.seek_in_flight_.load(std::memory_order_relaxed)) {
        const long long prev = joint_present_arm_ms_.exchange(
            0, std::memory_order_relaxed);
        joint_release_pending_.store(false, std::memory_order_relaxed);
        joint_drop_frames_.store(false, std::memory_order_relaxed);
        if (joint_held_frame_) {   // 暂停：暂存帧交给暂停路径重新取，直接归还
            video_queue_->releaseFrame(joint_held_frame_);
            joint_held_frame_ = nullptr;
        }
        if (prev != 0 && seektrace::enabled()) {
            seektrace::log("joint.disarm",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.seek_req_seq_.load(std::memory_order_relaxed),
                           "reason=paused_tick");
        }
        return false;
    }
    const long long now = mnpUiNowMs();
    const bool latest =
        seek_coord_.seek_req_seq_.load(std::memory_order_relaxed) ==
        joint_arm_settle_seq_.load(std::memory_order_relaxed);
    if (!latest) {
        // 松手后又出现按键/拖动：联合窗作废，落点帧照常呈现（长按跟手）。
        joint_present_arm_ms_.store(0, std::memory_order_relaxed);
        joint_release_pending_.store(false, std::memory_order_relaxed);
        joint_drop_frames_.store(false, std::memory_order_relaxed);
        if (joint_held_frame_) {   // 新请求会重新 seek，暂存帧已过期
            video_queue_->releaseFrame(joint_held_frame_);
            joint_held_frame_ = nullptr;
        }
        if (seektrace::enabled()) {
            seektrace::log("joint.cancel",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.seek_req_seq_.load(std::memory_order_relaxed),
                           "reason=new_request");
        }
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
    if (elapsed >= kJointPresentBudgetMs) {
        // 超预算：宁可牺牲联合起播也不能无限冻住画面。仍置 pending，让下一次
        // 呈现（多半就是迟到的落点帧）先放行音频再送显。
        joint_present_arm_ms_.store(0, std::memory_order_relaxed);
        joint_release_pending_.store(true, std::memory_order_relaxed);
        joint_drop_frames_.store(false, std::memory_order_relaxed);
        if (joint_held_frame_) {   // 暂存落点放回队首，走正常呈现/提前放行
            video_queue_->pushFront(joint_held_frame_, joint_held_epoch_,
                                    joint_held_gen_);
            joint_held_frame_ = nullptr;
        }
        joint_release_elapsed_ms_ = elapsed;
        if (seektrace::enabled()) {
            char extra[128];
            snprintf(extra, sizeof(extra), "elapsed_ms=%lld settle_done=%d",
                     elapsed, settle_done ? 1 : 0);
            seektrace::log("joint.timeout",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.seek_req_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        return false;
    }
    // 结算"真正落地"的判据不能只是 settle_done：demux 消费结算与 executeSeek
    // 开跑之间有窗口，此时 is_seeking_/in_flight 可能短暂为假，提前撤防会让
    // 音频先起、落点后到（实测 +151/−368ms）。只认"本世代落点已产出"：
    //   · settle_ready：精确目标的视频落点+音频裁剪双双确认（D1 口径）；
    //   · 暂存帧已是本世代落点：关键帧落点（不做精确裁剪）也覆盖。
    const uint64_t cur_gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const bool new_gen = cur_gen > joint_arm_gen_.load(std::memory_order_relaxed);
    const bool settle_ready =
        new_gen &&
        seek_coord_.settle_ready_gen_.load(std::memory_order_relaxed) == cur_gen &&
        seek_coord_.settle_ready_mask_.load(std::memory_order_relaxed) == 3u;
    const bool held_cur_landing =
        new_gen && joint_held_frame_ != nullptr && joint_held_gen_ == cur_gen;
    const bool landing_ready = settle_done && !is_seeking_ &&
                               (settle_ready || held_cur_landing);
    // ready 额外要求连击静默窗收口：否则 pre-present 放行会被门控的 burst
    // 判定挡回（reason=burst），音频退回 swap 之后才起（实测恒定 −130ms）。
    if ((settle_dropped || landing_ready) && !seek_running && !seekBurstActive()) {
        joint_present_arm_ms_.store(0, std::memory_order_relaxed);
        joint_release_pending_.store(true, std::memory_order_relaxed);
        joint_drop_frames_.store(false, std::memory_order_relaxed);
        if (joint_held_frame_) {   // 暂存落点放回队首，走正常呈现/提前放行
            video_queue_->pushFront(joint_held_frame_, joint_held_epoch_,
                                    joint_held_gen_);
            joint_held_frame_ = nullptr;
        }
        joint_release_elapsed_ms_ = elapsed;
        if (seektrace::enabled()) {
            char extra[224];
            snprintf(extra, sizeof(extra),
                     "elapsed_ms=%lld done=%d dropped=%d q=%zu held_gen=%llu cur_gen=%llu",
                     elapsed, settle_done ? 1 : 0, settle_dropped ? 1 : 0,
                     video_queue_ ? video_queue_->size() : 0u,
                     (unsigned long long)joint_held_gen_,
                     (unsigned long long)cur_gen);
            seektrace::log("joint.ready",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.seek_req_seq_.load(std::memory_order_relaxed),
                           extra);
        }
        return false;
    }
    if (seektrace::enabled() && (joint_hold_log_ms_ == 0 ||
                                 now - joint_hold_log_ms_ >= 200)) {
        joint_hold_log_ms_ = now;
        char extra[160];
        snprintf(extra, sizeof(extra),
                 "elapsed_ms=%lld settle_pending=%d done=%d seek_running=%d",
                 elapsed, settle_pending ? 1 : 0, settle_done ? 1 : 0,
                 seek_running ? 1 : 0);
        seektrace::log("joint.hold",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.seek_req_seq_.load(std::memory_order_relaxed),
                       extra);
    }
    // 保持：照常弹帧但丢弃（见 renderFrameFromQueue 的 joint_drop_frames_ 分支）。
    joint_drop_frames_.store(true, std::memory_order_relaxed);
    return false;
}

// 【S1 拖动静音】结束拖动静音：连击窗还在（仍按住/连按）就保持静音，交给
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
    // 【S4】seek 收口后补执行被推迟的恢复（请求不再被 is_seeking_ 丢弃）
    if (resume_pending_.load(std::memory_order_relaxed) && !is_seeking_) {
        resume_pending_.store(false, std::memory_order_relaxed);
        resumePlayback();   // 内部 guard：非暂停态直接返回
    }
    // 【S1 联合起播】松手后等 settle 落点期间保持静音：此时 is_seeking_ 可能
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
    // 【复审修复】OSD-only 重绘也要先重画视频：D3D11 的 FLIP_DISCARD 在 Present
    // 之后后备帧内容未定义，只叠图层会把 OSD 画在残影/黑底上。
    {
        AVFrame* base = nullptr;
        {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                base = av_frame_alloc();
                if (base) av_frame_ref(base, last_video_frame_);
            }
        }
        if (base) {
            renderer_.render(base);
            av_frame_free(&base);
        }
    }

    double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
    subtitle_renderer_.render(current_time);

    // 【R-P1】整段改走 IRenderer（env 门控 + GL 目标判断都在实现里，语义不变）
    if (renderer_.gpuPathActive()) {
        renderer_.drawSubtitles(subtitle_renderer_.getAssImageList());

        subtitle_renderer_.renderOsdToTexture(nullptr,
                                              renderer_.getWidth(),
                                              renderer_.getHeight());
        if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                              subtitle_renderer_.getOsdBitmapWidth(),
                              subtitle_renderer_.getOsdBitmapHeight(),
                              subtitle_renderer_.isOsdBitmapDirty())) {
            subtitle_renderer_.clearOsdUploadPending();
        }
        // 【修改389b】OSD-only 重绘也要带上控制栏：renderOsdOnce 是 seek 期间
        //（handleSeekingState 长按连发）与重绘请求/获焦路径唯一的合成点，
        // 缺这段控制栏只在帧流恢复后由 renderFrameFromQueue 补画——进度条
        // "长按不跟手、松手才更新"。与正常渲染路径同一段位图绘制（drawProgress
        // 内部按 GL/D3D11 分发；SDL 软件路径不支持控制栏，与播放路径一致返回 false）。
        if (!lowlat_passthrough_) {
            int bw = 0, bh = 0;
            const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
            if (bmp && renderer_.drawProgress(
                           const_cast<unsigned char*>(bmp), bw, bh,
                           control_host_.bar().dirty())) {
                control_host_.bar().clearDirty();
            }
        }
        renderer_.swapWindow();  // 【蓝图 K 项】swap 走窗口系统（GL 路径）
        releaseAudioGateAfterFirstPresent();  // 【冷启动对齐】暂停路径首帧呈现同样释放
    } else {
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
        SDL_RenderPresent(renderer_.getSdlRenderer());
        releaseAudioGateAfterFirstPresent();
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
    // 【P3.5】窗口几何：--width/--height 或配置覆盖（0=跟随视频尺寸）
    int w = (window_width_ > 0) ? window_width_ : codecpar->width;
    int h = (window_height_ > 0) ? window_height_ : codecpar->height;
    if (!renderer_.init(w, h, "MyNextPlayer")) {
        return false;
    }
    return true;
}

// 【修改346】覆盖层布局坐标系 = drawable：窗口被拖动缩放/最大化后，若仍用建窗时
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

// 【#48-A】解码器本体已在 load() 里与 GL 初始化并行完成（video_decoder_.init +
// time_base_），这里只做"需要 renderer_/字幕/预测器"的剩余接线。
bool AsyncPipeline::initVideoDecoderRest(AVFormatContext* fmt_ctx) {
    AVCodecParameters* codecpar = fmt_ctx->streams[video_stream_index_]->codecpar;
    int width = codecpar->width;
    int height = codecpar->height;

    MNP_LOGD_STREAM_OUT("Pipeline", "Resolution: " << width << "x" << height);

    // 【#59】字幕坐标系必须在这里交给字幕层：渲染侧（GL 的 priv->width、D3D11 的
    // video_w）除的是**解码帧尺寸**，而 libass 一直是按窗口尺寸排版的，两者不同源
    // ⇒ 字幕画在上半屏且小 3 倍（默认 GL 路径的用户可见缺陷，实测 NDC y 为正）。
    subtitle_renderer_.setSubtitleFrameSize(width, height);

    // 【P2.3】目标帧率与解码预测器：所有分辨率接线（性能分级驱动队列预取/降级）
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

    // 4K/2K 时启用高级优化
    if (width >= 2560 || height >= 1440) {
        advanced_optimization_enabled_ = true;
        is_4k_resolution_ = (width >= 3840 || height >= 2160);

        video_decoder_.setHighPerformanceDecode(is_4k_resolution_);

        if (is_4k_resolution_ && codecpar->codec_id == AV_CODEC_ID_HEVC) {
            decode_predictor_->setTargetFps(25.0);
            if (video_decoder_.isHardwareDecoding()) {
                // 4K NVDEC：输出队列过长会占用过多解码 surface（与 DPB 竞争），
                // 导致 "Error constructing the frame RPS" 参考链断裂。
                // 深预取留给软解/低分辨率，硬解 4K 收紧到 8（P2.3 调优上限同步约束）。
                // 【修改126】这里原本**无条件** setCapacity(8)：MNP_LOWLAT 在之前已经把
                // 队列设成 3，于是被静默顶回 8 —— 实测 LOWLAT 驻留 p50=231ms 反而比
                // NORMAL 的 211ms 更大，"低延迟模式"在这条路径上从未落地。
                // 语义改成**只收紧不放宽**：既有容量比 8 小（低延迟=3）就保留，且把
                // P2.3 的上限也钉在同一个值，避免调优器再把它放大回去。
                const size_t cap_now = video_queue_->capacity();
                const size_t cap_want = (cap_now < 8) ? cap_now : 8;
                if (cap_now != cap_want) video_queue_->setCapacity(cap_want);
                queue_capacity_max_ = cap_want;
                std::cout << "[Pipeline] 4K HEVC 硬解队列容量收紧 -> " << cap_want
                          << (lowlat_ ? "（LOWLAT 保压，不再被顶高）" : "") << "\n";
            }
        }
    }

    return true;
}

// 【#120】display-tempo 决策（默认关，MNP_DISPLAY_TEMPO 显式开启）。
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
    // 【修改343】换台重入：上一部片子的音轨索引不能带进新容器（实测 720p
    // 无音轨片源沿用旧索引 1，直接越界读 fmt->streams[1] 进程消失）。
    audio_stream_index_ = -1;
    for (unsigned int i = 0; i < fmt_ctx->nb_streams; i++) {
        if (fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_stream_index_ = i;
            break;
        }
    }
    // 【复审修复】Demuxer 已按 语言 > DEFAULT > 首条 算好选择（并打印 "selected"），
    // 但这里一直取第一条 ⇒ 多音轨片永远播 0 轨、日志与实际相反。
    {
        const int sel = demuxer_.getAudioStreamIndex();
        if (sel >= 0 && sel < (int)fmt_ctx->nb_streams &&
            fmt_ctx->streams[sel]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_stream_index_ = sel;
        }
    }

    if (audio_stream_index_ < 0) {
        // 【修改343】换到无音频源：设备不重开，但要停播并摘掉旧队列——
        // 旧 AudioFrameQueue 随后会被替换/析构，解码器与输出不能还指着它。
        audio_output_.stop();
        audio_output_.invalidateAudioClock();
        audio_decoder_.setQueue(nullptr);
        audio_output_.setQueue(nullptr);
        audio_queue_.reset();
        return true;
    }

    // 【#120】在解码器 init 前定 tempo：swr 的输入率必须在建上下文时虚标。
    // 头less/无渲染器时 vsync=-1 ⇒ auto 不启用（不改变默认行为）。
    double tempo_refresh = 0.0, tempo_fps = 0.0;
    int tempo_k = 0;
    const double tempo_req = resolveDisplayTempo(fmt_ctx, video_stream_index_,
                                                 renderer_.gpuVsyncNs(),
                                                 &tempo_refresh, &tempo_fps, &tempo_k);
    audio_decoder_.setTempo(tempo_req);

    // 【修改343】换源时设备不重开：输出率固定为首个会话的采样率，新文件
    // 由 swr 重采样到它（否则 44.1k 频道在 48k 设备上会变调）
    const bool dev_open = audio_output_.isOpen();
    audio_decoder_.setOutputRate(
        dev_open && audio_out_rate_ > 0 ? audio_out_rate_ : 0);

    if (!audio_decoder_.init(audio_stream_index_, fmt_ctx)) {
        return true;
    }
    display_tempo_ = audio_decoder_.appliedTempo();
    if (mnp_env("MNP_DISPLAY_TEMPO")) {
        fprintf(stderr, "[Pipeline] refresh=%.3fHz fps=%.3ffps k=%d req=%.6f applied=%.6f\n",
                tempo_refresh, tempo_fps, tempo_k, tempo_req, display_tempo_.load());
    }

    audio_queue_ = std::make_unique<AudioFrameQueue>();
    audio_decoder_.setQueue(audio_queue_.get());
    // 【音频背压 2026-10-28】队列满时解码线程等待消费，绝不丢 PCM；
    // 退出/seek/flush 立即放弃（seek 的 clear 世代检查在队列内部）。
    audio_decoder_.setQueueAbortCheck([this] {
        return !running_.load(std::memory_order_relaxed) ||
               is_seeking_.load(std::memory_order_relaxed) ||
               audio_flush_req_.load(std::memory_order_relaxed);
    });
    audio_output_.setQueue(audio_queue_.get());

    if (!audio_output_.init(audio_decoder_.getSampleRate(),
                            audio_decoder_.getChannels(),
                            audio_decoder_.getSampleFormat())) {
        // 【复审修复】队列被 reset 前必须摘掉两侧裸指针：音频解码线程仍会
        // pushBlocking 到 queue_，留悬垂指针就是无声卡/设备占用失败时的 UAF。
        audio_decoder_.setQueue(nullptr);
        audio_output_.setQueue(nullptr);
        audio_queue_.reset();
        audio_output_.invalidateAudioClock();
        fprintf(stderr, "[Audio] 输出初始化失败（无设备/被占用）⇒ 本次静音播放，"
                        "视频继续\n");
    }
    // 【修改340】记录设备输出率：换轨时 swr 统一重采样到它（设备不重开，
    // 否则 44.1k 轨在 48k 设备上会变调/出噪声）
    if (!dev_open) {
        audio_out_rate_ = audio_decoder_.getSampleRate();
    }

    return true;
}

bool AsyncPipeline::initSubtitleRenderer() {
    // 【G⑧】init/尺寸/异步派发已提前到 renderer_init 之后（见 load）。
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
    // 【连击落点】seek 路径（keep_last_frame=true）不能整段清空：只保留
    // 尚未上屏的最新落点帧。render 线程在两次 executeSeek 之间可能只有
    // 几毫秒可运行（A09 seek 分支 10ms 轮询），整段 clear 会把每拍落点都
    // 吞掉，表现为拖动中 2s 无画、lp 持续增长而 ls 不动。
    if (keep_last_frame) {
        video_queue_->clearKeepingLatestLanding();
    } else {
        video_queue_->clear();
    }
    if (audio_queue_) {
        audio_queue_->clear();
    }
    if (audio_packet_queue_) {
        audio_packet_queue_->clear();
    }
    if (!keep_last_frame) {   // 【修改395】seek 路径保留：renderOsdOnce 的底图
        std::lock_guard<std::mutex> lk(last_frame_mu_);
        if (last_video_frame_) {
            video_queue_->releaseFrame(last_video_frame_);
            last_video_frame_ = nullptr;
        }
    }
    video_decoder_.flush();
    // 【缺陷修复】audio_decoder_.flush（avcodec_flush_buffers）禁止跨线程调用
    // （audioDecodeLoop 正在 avcodec 收发）→ 请求化，音频解码线程循环顶部消费。
    // 极小概率 flush 请求前已 decode 出 1 帧旧数据：首帧重锚逻辑容忍（旧行为
    // 的并发 flush 才是崩溃源）。
    audio_flush_req_.store(true);
    first_audio_pts_ = AV_NOPTS_VALUE;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 【A14】新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 【A16】配对偏移随会话失效
    sync_pair_ms_.store(0, std::memory_order_relaxed);
    video_baseline_has_audio_ = false;
    video_wait_audio_frames_ = 0;
    // 【音画同步】seek 后门控不再适用（音频输出已在播放），按既有行为重锚
    pause_.audio_start_gate_ = false;
    gated_first_audio_pts_ = AV_NOPTS_VALUE;
    synchronizer_.resetAudioStartPts();
    // 【修复】flush = 完全时钟重锚：墙钟原点一并复位（无音频流路径此前
    // 保留旧原点 → seek 后媒体时间继续从旧原点累计）。绝对位置由调用方
    // 经 clock_offset_ 恢复（seek=target / setSpeed=当前值 / 换轨重连=0）
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 【修改389d】原子化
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
