// load()/start() 的会话准备段（自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "core/config/mnp_env.h"
#include "core/config/config.h"
#include "core/plugin/plugin_manager.h"
#include "render/render_backend.h"
#include "pipeline/render_loop_driver.h"
#include "pipeline/diag_ring.h"
#include "pipeline/startup_probe.h"
#include "pipeline/session_volume_restore.h"
#include "pipeline/session_prefs_restore.h"
#include "pipeline/stats_visibility.h"
#include "util/log.h"
#include "common/mnp_open_policy.h"   // 网络源判定与协议白名单同源
#include "util/mnp_home.h"
#include "util/utf8_file.h"
#include "util/thread_factory.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

extern "C" {
#include <libavutil/pixdesc.h>   // av_pix_fmt_desc_get：软解 4K10 队列收紧
}

namespace jishi { namespace pipeline {

// 与 async_pipeline.cpp 同源：启动 OSD 的时间文本格式。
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

// 厂商判据（与 async_pipeline.cpp 同源）：解码卡与 GL 卡不同厂商时，
// 零拷贝必须按厂商拒绝。
static std::string gpuVendorOf(const std::string& s) {
    return jishi::core::gpuVendorTag(s);
}

void AsyncPipeline::logSessionMetrics() {
    // 自报两行：驻留延迟与 AVFrame 外壳池。
    // 存在的理由：里"端到端 <50ms"与"消除每帧 alloc"这两句话从来没有可测口径，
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
}

bool AsyncPipeline::allocateRenderPacket(AVPacket** out) {
    // ---- 主线程渲染循环 ----
    AVPacket* pkt = av_packet_alloc();
    // 测试钩子：模拟 AVPacket 分配失败（OOM 路径），验证不会 terminate/挂死。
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
        return false;
    }
    *out = pkt;
    return true;
}

void AsyncPipeline::startIpcAndIoWorker() {
    // ---- 跨进程控制通道（默认关闭；MNP_IPC_PORT=端口 或
    // MNP_IPC_SOCK=路径 启用）。TCP 仅绑定 127.0.0.1。
    {
        const char* p = mnp_env("MNP_IPC_PORT");
        const char* s = mnp_env("MNP_IPC_SOCK");
        if ((p || s) && !ipc_started_) {
            uint16_t port = p ? (uint16_t)atoi(p) : 0;
            if (ipc_.start(port, s ? std::string(s) : std::string())) {
                ipc_started_ = true;   // 二次 start 不重复绑定端口
            } else {
                MNP_LOGE_STREAM_ERR("IPC", "start failed (port=" << port
                                    << " sock=" << (s ? s : "-") << ")");
            }
        }
    }

    // ---- 启动可抛弃 IO worker（阻塞读独立线程；MNP_IOWORKER=0 回退直读）----
    {
        const char* iw = mnp_env("MNP_IOWORKER");
        io_worker_wanted_ = !(iw && strcmp(iw, "0") == 0);
        io_worker_active_ = io_worker_wanted_;
        if (io_worker_active_) {
            io_worker_->start(&demuxer_);
            MNP_LOGD_OUT("IoWorker", "started (disposable read thread)");
        }
    }
}

void AsyncPipeline::applySessionSettings() {
    // 顶栏性能统计默认隐藏（同 mpv：按 i 键才显示，MNP_STATS=1 启动即显示）。
    // 环境初值只在首次会话应用：用户运行期按 i 切换后，换台不能被重新覆盖。
    if (!stats_env_applied_) {
        stats_enabled_.store(statsVisibleFromEnv(mnp_env("MNP_STATS")),
                             std::memory_order_relaxed);
        stats_env_applied_ = true;
    }
    if (!stats_enabled_.load(std::memory_order_relaxed)) {
        subtitle_renderer_.setStatsText("");
    }

    // MNP_SPECTRUM=1 或 config spectrum=1 开启（回调旁路 + 渲染循环绘制）
    {
        const char* sp = mnp_env("MNP_SPECTRUM");
        auto& cfgsp = jishi::config::ConfigManager::getInstance();
        spectrum_enabled_ = (sp && strcmp(sp, "1") == 0) ||
                            (cfgsp.isLoaded() && cfgsp.getInt("spectrum", 0) != 0);
        if (spectrum_enabled_) {
            audio_output_.attachSpectrum(&spectrum_);
            MNP_LOGI_STREAM_OUT("Audio", "spectrum OSD enabled");
        }
    }

    // 恢复上次会话的用户设置（音量/视图模式/倍速）
    {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        // 音量是全局运行时选项（同 mpv：换台/切源保持当前音量，不回落启动值）：
        // 每场 start() 都从内存配置恢复"当前音量"并经控制器镜像同步；用户
        // setVolume 时已写入内存配置，所以这里不依赖 cfg.isLoaded()——启动时
        // 没有配置文件、本次会话内调过音量，换台也能保持。0..150 全值域有效
        //（口径与可达性见 pipeline/session_volume_restore.h）。
        jishi::pipeline::applySessionVolumeFromConfig(cfg, controller_.get(), *this);
        // 视图模式与倍速同样是会话内可写的全局偏好（cycleViewMode/setSpeed 写入
        // 内存配置，stop() 统一落盘）：恢复不能依赖 cfg.isLoaded()——启动时没有
        // 配置文件时 MNP_VIEW_MODE 门禁要生效，且 VOD 2x → 直播（强制 1x）→ 回
        // VOD 仍要从内存配置恢复 2x；getter 未加载时返回默认值，无条件读取安全。
        {
            // MNP_VIEW_MODE 覆盖配置那一份：像素门禁必须能钉住某一档画面模式，
            // 而 view_mode 原本只有"按键 + 持久化配置"两个来源——门禁不该去写用户的
            // 配置文件（那是共享状态）。与 MNP_DUMP_PTS / MNP_D3D11_DIAG_CLEAR 同一类：
            // 为验收而存在的诊断开关，不是特性位。
            int vm = 0;
            if (jishi::pipeline::resolveSessionViewMode(
                    mnp_env("MNP_VIEW_MODE"), cfg.getInt("view_mode", 0), vm)) {
                renderer_.setViewMode(vm);
            }
        }
        {
            const double saved = cfg.getDouble("speed", 1.0);
            double sp = 1.0;
            const auto act = jishi::pipeline::resolveSessionSpeed(saved, is_live_stream_, sp);
            if (act == jishi::pipeline::SessionSpeedRestore::kApply) {
                setSpeed(sp);
            } else if (act == jishi::pipeline::SessionSpeedRestore::kLiveSkip) {
                // 【直播边界】直播没有"未来数据"可追赶：2x 只会把已解码
                // 音频/视频耗尽后失步。配置里的倍速是给 VOD 的偏好，不能
                // 套到直播上；本会话强制 1x，配置值保留，下一条 VOD 再恢复。
                MNP_LOGD_STREAM_OUT("Pipeline",
                    "speed.restore skipped reason=live_stream saved=" << saved);
            }
        }
        // 字幕字号缩放统一在 SubtitleRenderer::applyStyleOverrides 处理
        // （subtitle.font_scale 为规范键，subtitle_scale 仅作兼容别名），
        // 管线不再调用渲染器级 setFontScale，避免两套键相乘。
    }

    // 门控激活时音频输出不启动（等首帧视频）；无音频流或门控已释放才立即启动
    if (audio_queue_ && !pause_.audio_start_gate_) {
        audio_output_.start();
    }
}

void AsyncPipeline::beginSessionTimeline() {
    pause_.paused_ = false;
    // 【诊断会话边界】从这里到 stop() 才是"有播放会话"；load 间隙的
    // 2~5s 网络打开不计停摆（否则每次慢切台都误落一张 video_stall）。
    jishi::pipeline::diag::set_session_active(true);
    first_audio_pts_ = AV_NOPTS_VALUE;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 配对偏移随会话失效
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
    audio_gate_.first_pts = AV_NOPTS_VALUE;
    audio_gate_.first_audio_ms = 0;
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    audio_gate_.arm_ms.store(0, std::memory_order_relaxed);   // 重新武装计时
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    headless_gate_timeout_.store(false, std::memory_order_relaxed);
    // 【切台关键帧门】新会话首个视频包可能落在半 GOP：先等关键帧再喂解码器。
    video_wait_key_ = video_stream_index_ >= 0;
    video_skip_pkts_ = 0;
    video_wait_key_start_ms_ = 0;
    // 新会话新时间轴：DTS 基线作废（跨台 PTS 无连续性可言）。
    demux_last_video_dts_ = AV_NOPTS_VALUE;

    // 低延迟模式：跳非参考帧环路滤波（解码提速，画质略降）
    if (lowlat_) {
        video_decoder_.setSkipLoopFilterNonRef(true);
    }
}

void AsyncPipeline::resetStartSession() {
    // 同一管线二次 start：清上一会话的结局标志与已关闭队列
    // （stop_done_ 的清零与 running_ 的置位挪到下面与 stop() 同一把锁里）
    user_quit_.store(false, std::memory_order_relaxed);
    ffwd_stalled_.store(false, std::memory_order_relaxed);
    zero_presentation_.store(false, std::memory_order_relaxed);
    start_alloc_failed_ = false;
    render_fault_reason_.clear();
    screenshot_pending_.store(false);
    // 墙钟回退原点随新会话重锚：无音频片源走 wallMediaClock()，
    // 沿用上一场的原点会把 diff 直接拉成"负十几秒"⇒ 连续丢帧、几秒钟播完整部片子。
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 原子化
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
    audio_gate_.landing_gen.store(0, std::memory_order_relaxed);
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
    // 换台也是一次"新会话"：允许首帧再次弹启动 OSD。
    // 旧标志只在进程内第一次置真，换台前 load() 刚清掉 OSD 事件，于是
    // 顶部播放图标/时间要等用户按空格才回来（用户实测"切频道后 OSD 丢失"）。
    startup_osd_shown_ = false;
    if (video_queue_) video_queue_->reopen();
    if (audio_packet_queue_) audio_packet_queue_->reopen();
    // 换台/重载也要清已解码 PCM：只 reopen 压缩包队列时，上一频道
    // 残留的 0.5~1s 音频会先播出来，并把起播锚点带偏（实测 δ 143~395ms）。
    if (audio_queue_) audio_queue_->clear();
    // 【切台 vs 暂停语义】pause 只 cork、保留设备内未播样本（恢复要连续）；
    // 换台是新内容，设备里上一频道的 ~40ms PCM 必须在起播前丢弃，否则新
    // 频道的音频时钟从 0 起算、耳朵先听到旧频道的尾巴 ⇒ 恒定音画偏差。
    // 这里无条件 flush（设备未开时是 no-op；只影响新会话起播，不动暂停路径）。
    audio_output_.flushDevice();
}

void AsyncPipeline::negotiateHwTransferMode() {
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
}

void AsyncPipeline::applySoftwarePrefillCap(const AVCodecParameters* codecpar) {
    // ── 【MEM】软解 4K 10bit 队列收紧 ──────────────────────────────────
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
                queue_capacity_max_ = (size_t)cap;   // 调优不得再放大（同 4K 硬解口径）
                video_queue_->setCapacity((size_t)cap);
                MNP_LOGI_STREAM_OUT("MEM", "queue.tighten mode=sw_4k10 from=" << cur_cap
                                    << " to=" << cap << " env=MNP_SW_PREFILL(0=off)");
            }
        }
    }
}

bool AsyncPipeline::recheckSameAdapterHwDecode(AVFormatContext* fmt_ctx) {
    // 显式性能模式必须同时满足 NVIDIA GL 与 CUDA；任一不成立就失败，
    // 避免调用方把核显渲染或 CPU 回拷误当成独显性能模式。
    const char* performance = mnp_env("MNP_PERFORMANCE_MODE");
    if (performance && strcmp(performance, "1") == 0) {
        const std::string glv = gpuVendorOf(renderer_.gpuRendererName());
        if (glv != "nvidia" ||
            video_decoder_.getActiveHwBackend() != jishi::core::HwBackend::CUDA) {
            MNP_LOGE_STREAM_ERR(
                "ERROR", "gpu.performance state=failed reason=path_mismatch gl_vendor="
                         << (glv.empty() ? "unknown" : glv)
                         << " decoder=" << jishi::core::hwBackendName(
                             video_decoder_.getActiveHwBackend()));
            return false;
        }
        MNP_LOGI_OUT("Config", "gpu.performance state=active renderer=nvidia decoder=cuda");
    }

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
    return true;
}

bool AsyncPipeline::writeDashMpd(const std::string& body) {
    static std::atomic<uint64_t> sequence{0};
#ifdef _WIN32
    const unsigned long long pid = GetCurrentProcessId();
#else
    const unsigned long long pid = static_cast<unsigned long long>(::getpid());
#endif
    std::string target = dash_mpd_path_;
    if (target.empty()) {
        // 统一家目录语义（Windows 原生进程没有 HOME，旧写法会直接失败）。
        const std::string home = jishi::util::homeDirUtf8();
        if (home.empty()) return false;
        target = home + "/.jishi_player_dash." +
                 std::to_string(pid) + "." +
                 std::to_string(sequence.fetch_add(1)) + ".mpd";
    }

    const std::string temp = target + ".tmp." + std::to_string(pid) + "." +
                             std::to_string(sequence.fetch_add(1));
    // 临时 MPD 的路径随后会作为 open_url 交给 FFmpeg（按 UTF-8 解析），
    // 写入/替换也必须走 UTF-8 宽字符 API，中文用户名下才不落空。
    FILE* file = jishi::util::openCFileUtf8(temp, "wb");
    if (!file) return false;

    const size_t wrote = fwrite(body.data(), 1, body.size(), file);
    bool ok = wrote == body.size() && fflush(file) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(file)) == 0;
#else
    ok = ok && fsync(fileno(file)) == 0;
#endif
    const int close_rc = fclose(file);
    ok = ok && close_rc == 0;

#ifdef _WIN32
    const std::wstring wtemp = jishi::util::utf8ToWidePathString(temp);
    const std::wstring wtarget = jishi::util::utf8ToWidePathString(target);
    ok = ok && !wtemp.empty() && !wtarget.empty() &&
         MoveFileExW(wtemp.c_str(), wtarget.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    ok = ok && rename(temp.c_str(), target.c_str()) == 0;
#endif
    if (!ok) {
        jishi::util::removeFileUtf8(temp);
        return false;
    }
    dash_mpd_path_ = target;
    return true;
}

std::string AsyncPipeline::prepareStreamUrl(const std::string& path) {
    // HLS master playlist 预解析：lavf 对多码率 master 的档位选择不可控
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
                    vs.size() > 1 && !jishi::pipeline::HlsAbr::hasIndependentAudio(body)) {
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
                    MNP_LOGI_STREAM_OUT("ABR", "abr.master source=hls variants="
                              << hls_variants_.size() << " selected=" << hls_cur_
                              << " width=" << hls_variants_[hls_cur_].width
                              << " height=" << hls_variants_[hls_cur_].height
                              << " kbps="
                              << (long)(hls_variants_[hls_cur_].bandwidth / 1000)
                              << " abr_enabled=" << (abr_enabled_ ? 1 : 0)
                              << " env=MNP_ABR");
                    for (size_t i = 0; i < hls_variants_.size(); i++) {
                        MNP_LOGI_STREAM_OUT("ABR", "abr.variant source=hls index=" << i
                                  << " width=" << hls_variants_[i].width
                                  << " height=" << hls_variants_[i].height
                                  << " kbps="
                                  << (long)(hls_variants_[i].bandwidth / 1000)
                                  << " uri=" << hls_variants_[i].uri);
                    }
                }
            } else {
                MNP_LOGW_STREAM_ERR("ABR", "abr.master_fail source=hls reason=fetch"
                                    " -> lavf direct");
            }
        }
        // DASH manifest：解析视频 Representation → 改写为仅含目标档的
        // 临时 mpd 交 dashdec（分段展开/时间轴/直播 reload 全交 lavf，我方只管
        // 选档）；切档 = 缓存 body 改写 + 借 reopen 链重开临时文件。
        // 单 Representation / 解析失败 / 抓取失败 → 直通 lavf（行为退化安全）
        else if (lower.find(".mpd") != std::string::npos) {
            std::string body;
            if (fetchHlsUrl(path, body, 5000)) {
                int n = jishi::pipeline::DashAbr::parseMpd(body, path, dash_reps_);
                if (n > 1 && !jishi::pipeline::DashAbr::isDynamicMpd(body)) {
                    std::vector<jishi::pipeline::HlsVariant> vs;
                    for (const auto& r : dash_reps_) {
                        vs.push_back(r.v);
                    }
                    hls_variants_ = std::move(vs);
                    hls_cur_ = jishi::pipeline::HlsAbr::selectInitial(hls_variants_);
                    std::string rewritten;
                    if (jishi::pipeline::DashAbr::rewriteMpd(
                            body, dash_reps_, hls_cur_, path, rewritten)) {
                        // 本实例唯一文件；切档时以临时文件原子替换，避免多实例互相覆盖。
                        if (writeDashMpd(rewritten)) {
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
                            MNP_LOGI_STREAM_OUT("ABR", "abr.master source=dash reps=" << n
                                      << " selected=" << hls_cur_
                                      << " width=" << hls_variants_[hls_cur_].width
                                      << " height=" << hls_variants_[hls_cur_].height
                                      << " kbps="
                                      << (long)(hls_variants_[hls_cur_].bandwidth / 1000)
                                      << " abr_enabled=" << (abr_enabled_ ? 1 : 0)
                                      << " env=MNP_ABR");
                            for (size_t i = 0; i < hls_variants_.size(); i++) {
                                MNP_LOGI_STREAM_OUT("ABR", "abr.rep source=dash index=" << i
                                          << " width=" << hls_variants_[i].width
                                          << " height=" << hls_variants_[i].height
                                          << " kbps="
                                          << (long)(hls_variants_[i].bandwidth / 1000)
                                          << " uri=" << hls_variants_[i].uri);
                            }
                        } else {
                            dash_reps_.clear();
                            MNP_LOGW_STREAM_ERR("ABR", "abr.master_fail source=dash reason=mpd_write"
                                                " -> lavf direct");
                        }
                } else {
                    dash_reps_.clear();
                    MNP_LOGW_STREAM_ERR("ABR", "abr.fallback source=dash reps=" << n
                              << (jishi::pipeline::DashAbr::isDynamicMpd(body)
                                      ? " reason=dynamic_manifest" : " reason=single_or_parse")
                              << " -> lavf direct");
                }
                }
            } else {
                MNP_LOGW_STREAM_ERR("ABR", "abr.master_fail source=dash reason=fetch"
                                    " -> lavf direct");
            }
        }
    }
    return open_url;
}

void AsyncPipeline::resetSessionForLoad() {
    // 【复审修复】新会话清除停止闩（上一次 stop 的意图不该带进新片）
    {
        std::lock_guard<std::mutex> lk(stop_mutex_);
        stop_requested_ = false;
    }
    // ABR 状态复位（load 可重入： 播放列表切曲）
    hls_variants_.clear();
    hls_open_url_.clear();
    reconnect_reparse_hls_ = false;
    hls_cur_ = -1;
    hls_active_ = false;
    abr_enabled_ = true;
    // 新会话完整重置网络韧性问题，避免上一源的失败计数/重连预算污染下一源。
    net_.resetForLoad();
    // DASH 状态复位
    hls_is_dash_ = false;
    dash_reps_.clear();
    dash_mpd_body_.clear();
    // 【缺陷修复】seek/flush 请求与完成标志复位（防止上次播放遗留请求
    // 影响本次播放；demuxLoop 未运行时遗留的 pending 无害但应干净）
    seek_coord_.resetForLoad();   // 原 246-248 三行状态复位收进 SeekCoordinator
    // 暂停态 seek 的"已上屏"计数与新片的 demux 基准一并复位
    paused_seek_shown_.store(0, std::memory_order_relaxed);
    paused_shown_at_exec_ = 0;
    // 暂停态两段显示状态不带进新片
    pause_k_deliver_.store(false, std::memory_order_relaxed);
    pause_k_stage_.store(false, std::memory_order_relaxed);
    pause_k_shown_.store(false, std::memory_order_relaxed);
    pause_k_gen_.store(0, std::memory_order_relaxed);
    pause_k_pts_.store(-1.0, std::memory_order_relaxed);
    pause_k_req_ms_.store(0, std::memory_order_relaxed);
    control_host_.resetSeekNotify();   // 上一片的控制栏通知不带进新片
    decode_path_logged_ = false;   // 【解码路径可观测】换片子要重新给一行结论
    hw_pool_cap_applied_ = -1;     // 新片重新按池容量约束队列
    decode_path_sig_ = -1;         // 路径签名一并复位（否则新片子不重报）
    // 上一片的 interop 失败不该锁住本片（只置位、无复位 = 进程余生走 CPU 回读）。
    // 打在复位之前：门禁要证的是"复位发生在 load 时序里、且知道上一片的状态"。
    MNP_LOGD_STREAM_OUT("Config", "interop health reset (was_broken=" <<
                    (renderer_.anyInteropBroken() ? "1" : "0") << ")");
    renderer_.resetInteropHealth();
    interop_downgrade_logged_ = false;      // 每个源允许报一次真实降级原因
    seek_coord_.seek_done_flag_.store(0);   // 随迁
    audio_flush_req_.store(false);

    // 同一管线换源：窗口/渲染器/控制条保留，只重置会话级状态。
    // 换台不应重建窗口（用户看到的是"画面消失又重启"），列表也不应关闭。
    if (renderer_ready_) {
        if (video_queue_) video_queue_->reopen();
        if (audio_packet_queue_) audio_packet_queue_->reopen();
        // 【C3 接线】换源复位解码预测器 EWMA/帧率历史：否则 4K→轻量源后开头
        // 十余帧平均解码耗时仍背着旧源高值（α=0.3，十余帧才收敛），解码等级偏
        // 保守。reset() 内部持 mutex_；此刻旧会话解码/渲染线程已在 start() 返回
        // 前 join，无并发喂样。复位后首条样本按 avg==0 直接锚定，无需补喂冷启动值。
        if (decode_predictor_) decode_predictor_->reset();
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
}

// 4K/2K 高级优化与 4K HEVC 硬解队列收紧。
void AsyncPipeline::applyResolutionOptimizations(const AVCodecParameters* codecpar,
                                                 int width, int height) {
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
                // 深预取留给软解/低分辨率，硬解 4K 收紧到 8（调优上限同步约束）。
                // 这里原本**无条件** setCapacity(8)：MNP_LOWLAT 在之前已经把
                // 队列设成 3，于是被静默顶回 8 —— 实测 LOWLAT 驻留 p50=231ms 反而比
                // NORMAL 的 211ms 更大，"低延迟模式"在这条路径上从未落地。
                // 语义改成**只收紧不放宽**：既有容量比 8 小（低延迟=3）就保留，且把
                // 的上限也钉在同一个值，避免调优器再把它放大回去。
                const size_t cap_now = video_queue_->capacity();
                const size_t cap_want = (cap_now < 8) ? cap_now : 8;
                if (cap_now != cap_want) video_queue_->setCapacity(cap_want);
                queue_capacity_max_ = cap_want;
                MNP_LOGI_STREAM_OUT("Pipeline", "queue.tighten mode=hw_4k_hevc to=" << cap_want
                                    << (lowlat_ ? " state=lowlat_locked" : ""));
            }
        }
    }
}

// 启动 OSD 文本与启动提示准备（原 start() 段，行为不变）。
void AsyncPipeline::prepareStartupOsd() {
    double duration = getDuration();
    // 【修复】启动 OSD 延迟到首帧呈现后显示（见
    // releaseAudioGateAfterFirstPresent）：expire 从 showOsd 调用时刻起算，
    // 而冷启动到首帧 ~3s > OSD 时限 → 在这里调用等于永远看不到。
    startup_time_osd_ = "\u25b6 " + formatTime(0) + " | " + formatTime(duration);

    // 启动提示（上次异常退出恢复等）——内容保留，延后显示
    if (!startup_notice_.empty()) {
        MNP_LOGI_STREAM_OUT("IPC", "startup notice: " << startup_notice_);
        startup_notice_.clear();   // 换台不再重复提示上一场的通知
    }
}

// demux/音频解码/停摆看门狗线程启动（原 start() 段，行为不变）。
void AsyncPipeline::startSessionThreads() {
    // ---- 启动 demux 线程（读取所有包，分发到视频解码和音频包队列） ----
    demux_thread_ = util::ThreadFactory::create(&AsyncPipeline::demuxLoop, this);
    
    // 启动音频解码线程（从 audio_packet_queue_ 取包解码）
    if (audio_stream_index_ >= 0 && audio_packet_queue_) {
        audio_decode_thread_ = util::ThreadFactory::create(&AsyncPipeline::audioDecodeLoop, this);
    }

    // 停摆看门狗：与渲染主循环并行，只在心跳停住时记录现场。
    stall_watchdog_stop_ = true;
    if (stall_watchdog_thread_.joinable()) stall_watchdog_thread_.join();
    stall_watchdog_stop_ = false;
    stall_watchdog_thread_ = util::ThreadFactory::create(&AsyncPipeline::stallWatchdogLoop, this);
}

// 渲染循环前的会话标志复位（原 start() 段，行为不变）。
void AsyncPipeline::resetRenderSessionFlags() {
    eof_reached_ = false;
    user_quit_.store(false, std::memory_order_relaxed);
    signal_quit_.store(false);   // 【信号收尾】本次会话的退出原因复位
    // 首帧停滞自证：每次会话重新开始计时与计数（播放列表切换不能继承上一场的话）
    first_frame_rendered_ = false;
    ffwd_stalled_.store(false, std::memory_order_relaxed);   // 每次会话重新判：上一次停摆不替这一次作决定
    zero_presentation_.store(false, std::memory_order_relaxed);  // 上一场"0 帧播完"不污染这一场的判定
    // 0 帧呈现判据按场求差：rendered_frames_ 是实例生命周期累计值，跨曲不复位。
    rendered_frames_baseline_.store(rendered_frames_.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
    // 卡顿归因按会话重新观察：上一场的丢帧不归因到这一场。
    last_attributed_drops_ = dropped_frames_.load(std::memory_order_relaxed);
    stall_cause_.store(0, std::memory_order_relaxed);
    render_fault_reason_.clear();   // 上一场的设备故障不继承到这一场
    // 音频端点丢失/恢复调度按会话复位已随字段迁入
    // RenderLoopDriver::run() 头部。
    start_alloc_failed_ = false;    // OOM 退出标志按会话复位
    // 【兜底】延迟显示窗口的时限基准 / 首帧停滞自证的两个采样点计数 /
    // "就绪未消费"两次采样判据 / 【反证钩子 MNP_FF_DIAG_HANG】：
    // 以上局部量已随迁移入 RenderLoopDriver 的成员
    // （每次 run() 重置，与原初始化点等价），此处不再声明。
}

// 渲染循环退出原因 → 既有公开标志（原 start() 段，行为不变）。
void AsyncPipeline::applyLoopOutcome(LoopOutcome outcome) {
    switch (outcome) {
        case LoopOutcome::UserQuit:
            user_quit_.store(true, std::memory_order_relaxed);   // ESC/关窗 ⇒ 不推进下一曲
            break;
        case LoopOutcome::FirstFrameStalled:
            ffwd_stalled_.store(true, std::memory_order_relaxed);   // 首帧看门狗判停摆
            break;
        case LoopOutcome::RenderFault:      // 原因字符串已在 处写入
        case LoopOutcome::NaturalEof:       // eof_reached_ 已在 处写入
        case LoopOutcome::ExternalStop:     // stop/stopPlayback/信号路径，无需额外标志
            break;
    }
}

// 循环结束收尾：QUIT 广播 / 关队列 / join / stop（原 start() 段，行为不变）。
void AsyncPipeline::finishSessionAfterLoop(AVPacket** pkt) {
    // 广播 QUIT（本次播放会话结束：退出/切曲/自然播完均触发）
    dispatchPluginEvent(MNP_EVENT_QUIT, getCurrentTime(), nullptr);

    av_packet_free(pkt);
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

// 字幕/OSD 预初始化（原 load() 段，行为不变）。
void AsyncPipeline::preInitSubtitlesForLoad(const AVCodecParameters* codecpar,
                                            bool had_renderer) {
    // 字幕/OSD 预初始化提前：renderer 已就绪、decoder 还在收尾。
    // GPU 路径没有 SDL_Renderer（libass 首渲染 + OSD 静态层预渲染只用 CPU），
    // 放到 worker 上与 decoder_init/首帧准备重叠；实测这段串行 32~47ms。
    // SDL 软件路径的 SDL_Renderer 非线程安全 ⇒ 保持原来的懒加载串行。
    // 字幕坐标系在此先按 codecpar 尺寸设好（initVideoDecoderRest 随后再设同值）。
    if (!headless_) {
        // 二次 load 不再 init：渲染坐标系没变，init() 会把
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
}

// 直播会话强制 1x（原 load() 段，行为不变）。
void AsyncPipeline::forceLiveSpeedOneX() {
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
}

// 记录源 URL/网络判定/预览源/插件 LOAD 事件（原 load() 段，行为不变）。
void AsyncPipeline::recordLoadedSource(const std::string& path) {
    // 网络韧性：记录源 URL + 网络源判定（重连条件）
    source_url_ = path;
    // 与协议白名单同一份前缀表（含 rtmps/mmst/mmsh，大小写不敏感）
    is_network_source_ = jishi::media::inputPathIsNetwork(path);

    // 拖动预览：换片源即换预览解码源；旧图/旧请求作废
    control_host_.preview().setSource(path);
    control_host_.sessionReset();   // 清预览 + 节流窗口重开

    // 记录媒体路径（遥测导出）+ 广播 LOAD 事件
    plugin_media_path_ = path;
    if (plugins_) {
        plugins_->notifyMediaLoaded(path);
    }
}
// start() 的锚点等待预算（原 start() 段原样迁出）。
void AsyncPipeline::readAnchorWaitBudget() {
    // 【冷启动优化】首帧锚点"等音频"的时间预算（ms），0=不等（立即 video-led）
    {
        const char* aw = mnp_env("MNP_ANCHOR_WAIT_MS");
        if (aw && aw[0]) {
            int v = atoi(aw);
            if (v >= 0 && v <= 5000) anchor_wait_budget_ms_ = v;
        }
    }
}

// load() 的渲染器/解码器并发初始化（原 load() 段原样迁出）。false=初始化失败。
bool AsyncPipeline::initRendererWithDecoder(AVCodecParameters* codecpar,
                                            AVFormatContext* fmt_ctx) {
    // 解码器初始化与 GL/着色器初始化**互不依赖**（前者只碰 video_decoder_ 与
    // 只读的 fmt_ctx，后者只碰窗口与 GL 上下文），但历史上是串行的。本机原生 Windows
    // 实测：GL 段 ~437ms（含 187ms 冷编译，且该驱动没有
    // GL_KHR_parallel_shader_compile，并行编译帮不上），解码+字幕段 ~79ms。
    // 把"视频解码器 init + time_base_"挪到 worker 线程上与 GL 重叠 ⇒ 这 ~79ms 变成免费。
    // 边界（刻意不越）：initVideoDecoder 的尾段要用 renderer_ 的尺寸初始化字幕渲染器，
    // 所以只提前这两件事；GL 上下文的属主线程模型完全不动
    //（上下文不能被抢是本项目踩过的静默黑屏坑）。
    bool dec_init_ok = false;
    // 渲染 API 决定解码纹理的绑定标志：D3D11 后端直接采样解码器自己的
    // 纹理（同 API 零拷贝），纹理必须能做 SRV；GL 后端不需要（跨 API 走共享纹理）。
    // 判据走 render_backend.h 的唯一那份表；**不能**用 renderer_.usingD3D11()
    // ——解码 init 与 renderer init 并发（#48-A），那个状态此刻还没定。
    video_decoder_.setHwTexSrvBind(jishi::render::renderBackendIsD3D11());
    std::thread dec_thr = util::ThreadFactory::create([this, fmt_ctx, &dec_init_ok]() {
        dec_init_ok = video_decoder_.init(video_stream_index_, fmt_ctx);
    });
    // 异常安全守卫：joinable 的 std::thread 一旦在 unwind 中析构就直接
    // std::terminate。当前 initRenderer 只返回 bool 不抛，但这条路径上
    // 任何未来新增的 throw（std::stoi / std::string 分配失败等）都会变成
    // 整进程静默终止。守卫在正常路径下与显式 join 互为兜底（判 joinable）。
    struct DecThreadJoiner {
        std::thread& t;
        ~DecThreadJoiner() { if (t.joinable()) t.join(); }
    } dec_join_guard{dec_thr};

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
        // 换源**不再改渲染坐标系**：窗口没有随新片重开，覆盖层
        // （控制栏/OSD/列表面板）仍是按旧窗口尺寸栅格化的，再把坐标系换成
        // 新视频尺寸会被非等比拉伸到窗口上——分辨率/宽高比一变，所有文字
        // 都变形（720×576 频道最明显）。视频尺寸由每帧的 frame 宽高决定，
        // 与渲染坐标系无关；窗口真被用户拉伸时由 Resize 事件更新。
        // 建窗后（含换源前用户已拉伸过）把坐标系对齐到 drawable，
        // 保证首帧排版就是 1:1。
        syncOverlayLayoutToDrawable();
    }
    mnpStartupProbeTick("renderer_init");

    // 当前后端没有 render_scale（D3D11/Vulkan 空槽）：说清楚
    // 自适应降分辨率关闭；若用户显式设了 MNP_DOWNSCALE，也一并说明被忽略。
    if (!renderer_.renderScaleSupported()) {
        MNP_LOGD_STREAM_OUT("Renderer", "render.scale_unsupported"
                        " action=adaptive_downscale_off"
                        << (mnp_env("MNP_DOWNSCALE") ? " note=MNP_DOWNSCALE_ignored" : ""));
    }

    preInitSubtitlesForLoad(codecpar, had_renderer);

    dec_thr.join();
    if (!dec_init_ok) {
        // 原 initVideoDecoder 内部就有这句清理；挪到线程后失败路径必须由调用方收尾。
        // 二次 load 时窗口必须保留（重建管线由 main 走回退路径）
        if (!had_renderer) {
            renderer_.cleanup();
            renderer_ready_ = false;
        }
        return false;
    }
    return true;
}

// start() 的会话启动锁（原 start() 段原样迁出）。false=停止已请求，放弃启动。
bool AsyncPipeline::beginSessionRun() {
    {
        // 【复审修复】与 stop() 同锁：若宿主已在 start 之前请求停止，
        // 这里不能把 running_ 再翻回 true（否则 stop 的 join 永不返回）。
        // try_lock：stop 正在收尾时直接放弃启动，避免等它整段 join。
        std::unique_lock<std::mutex> lk(stop_mutex_, std::try_to_lock);
        if (!lk.owns_lock() || stop_requested_) {
            running_ = false;
            return false;
        }
        stop_done_ = false;
        running_ = true;
    }
    return true;
}

// start() 的信号退出翻译（原 start() 段原样迁出）。
void AsyncPipeline::translateSignalQuit() {
    // 【信号收尾】渲染循环已经回到主线程：把"信号触发的停止"翻译成用户主动退出，
    // 否则播放列表会把它当成自然播完而推进下一曲（Ctrl+C 之后又开一部片子）。
    // 放在这里而不是信号处理器里：user_quit_ 只允许本线程写（原子化后仍只有本线程写）。
    if (signal_quit_.exchange(false)) {
        user_quit_.store(true, std::memory_order_relaxed);
        MNP_LOGI_STREAM_OUT("Pipeline", "signal.quit state=normal_teardown");
    }

}

}} // namespace jishi::pipeline
