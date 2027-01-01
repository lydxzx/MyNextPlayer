#ifndef ASYNC_PIPELINE_H
#define ASYNC_PIPELINE_H

#include <thread>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <chrono>
#include <condition_variable>
#include <vector>
#include <mutex>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

#include <deque>
#include "platform/mnp_event.h"   // 平台无关事件（SDL_Event 摘除）
#include "dash_abr.h"  // 含 hls_abr.h（HlsVariant 共用 + DashRep）

#include "core/demuxer/demuxer.h"
#include "core/decoder/decoder.h"
#include "core/decoder/hw_decoder_factory.h"   // 【架构抽取】传输模式协商 + gpuVendorTag
#include "core/synchronizer/synchronizer.h"
#include "pipeline/io_worker.h"   // 可抛弃 IO worker
#include "pipeline/network_resilience.h"  // 【架构债抽取】网络韧性决策（纯逻辑）
#include "pipeline/frame_scheduler.h"     // 【架构债抽取】帧调度决策（纯逻辑）
#include "control/mnp_ipc.h"      // 跨进程控制通道
#include "core/subtitle/subtitle_manager.h"
#include "core/subtitle/bitmap_subtitle_decoder.h"   // 位图字幕解码/时间轴（PGS/VobSub）
#include "audio/AudioDecoder.h"
#include "audio/AudioOutput.h"
#include "audio/AudioFrameQueue.h"
#include "audio/AudioPacketQueue.h"
#include "audio/SpectrumAnalyzer.h"
#include "video/VideoFrameQueue.h"
#include "render/renderer.h"
#include "render/subtitle_renderer.h"
#include "ui/control_bar.h"   // 原生控制条
#include "ui/seek_preview.h"  // 拖动预览缩略图（独立解码线程）
#include "ui/control_bar_host.h"  // 控制栏宿主职责收口
#include "control/player_controller.h"
#include "core/predict/DecodePredictor.h"
#include "core/plugin/telemetry.h"
#include "pipeline/render_tuner.h"   // 渲染调优域（渲染/解码调优，宿主经 Host 纯转发）
#include "pipeline/seek_coordinator.h"  // seek 状态域（请求/意图/trim/门控判定）
#include "pipeline/audio_gate_state.h"  // 音频门控状态唯一所有者
#include "pipeline/playback_clock_state.h"  // 音频设备时钟守卫状态
#include "pipeline/pause_state.h"       // 暂停/恢复状态族（PlaybackPauseState）
#include "common/i_pipeline.h"
#include "pipeline/loop_observer.h"   // 渲染循环对外通知接口
#include "pipeline/render_loop_view.h"  // 渲染循环观测接口
#include "pipeline/loop_services.h"    // 渲染循环公共服务接口
#include "pipeline/control_bar_pump.h" // 控制栏 tick 接口
#include "pipeline/overlay_composer.h" // 覆盖层合成接口

namespace jishi { namespace subtitle {
    class OsdManager;
}}

namespace jishi { namespace core { namespace plugin {
    class PluginManager;  // 前向声明（头内只存指针）
}}}

namespace jishi { namespace pipeline {

class RenderLoopDriver;   // 渲染主循环驱动（前向声明）
enum class LoopOutcome;   // 渲染循环退出原因（render_loop_driver.h）

/**
 * 异步解码 Pipeline
 *
 * 解码在独立线程中运行，渲染在主线程中运行，通过有界队列通信。
 * 音频输出由 SDL 回调线程驱动（与原来一致）。
 * 音画同步逻辑与同步版 Pipeline 保持一致。
 */
class AsyncPipeline : public IPipeline,
                      public RenderTuner::Host,
                      public jishi::ui::ControlBarHost::Host,
                      public ILoopObserver,        // 渲染循环对外通知
                      public IRenderLoopView,      // 渲染设备观测
                      public ILoopServices,        // 渲染循环公共服务
                      public IControlBarPump,      // 控制栏 tick
                      public IOverlayComposer {    // 覆盖层合成
    friend struct AsyncPipelineTestAccess;   // 私有回归测试访问桥（不改可见性/ABI）
public:
    using RenderCallback = std::function<void(int)>;

    // headless=true：渲染 API 模式——无 SDL 窗口/事件/GL 上下文，渲染循环只做
    // 帧决策（PTS 对齐/丢帧）并维护显示帧快照，由外部 GL 上下文经
    // mnp_render_gl_render_frame 消费（mpv_render_context 同款形态）。
    AsyncPipeline(jishi::subtitle::OsdManager* osd_manager = nullptr,
                  bool headless = false);
    ~AsyncPipeline();

    // ========== 生命周期 ==========
    bool load(const std::string& path);
    void start();       // 运行渲染循环，阻塞直到结束（可不在 owner 线程，见下）
    // load() 的会话准备段（pipeline_setup.cpp，原样迁出）
    void resetSessionForLoad();                                  // 会话级状态复位
    std::string prepareStreamUrl(const std::string& path);       // HLS/DASH 选档
    bool writeDashMpd(const std::string& body);
    bool recheckSameAdapterHwDecode(AVFormatContext* fmt_ctx);   // 同适配器硬解复核
    void applySoftwarePrefillCap(const AVCodecParameters* codecpar);  // 软解 4K10 队列收紧
    void negotiateHwTransferMode();                              // HW 帧传输模式协商
    // start() 的会话准备段（pipeline_setup.cpp，原样迁出）
    void resetStartSession();          // 开局状态复位
    void beginSessionTimeline();       // 时间轴/门控/关键帧门复位
    void applySessionSettings();       // 统计/频谱/用户设置恢复
    void startIpcAndIoWorker();        // 控制通道 + IO worker
    bool allocateRenderPacket(AVPacket** out);   // 渲染包分配（OOM 路径自收尾）
    void logSessionMetrics();          // 驻留延迟/帧外壳池口径
    void readAnchorWaitBudget();       // 首帧锚点等待预算（MNP_ANCHOR_WAIT_MS）
    // load()/start() 的初始化分段（pipeline_setup.cpp，原样迁出）
    bool initRendererWithDecoder(AVCodecParameters* codecpar, AVFormatContext* fmt_ctx);
    bool beginSessionRun();
    void translateSignalQuit();
    void prepareStartupOsd();          // 启动 OSD 文本/启动提示
    void startSessionThreads();        // demux/音频解码/停摆看门狗线程启动
    void resetRenderSessionFlags();    // 渲染循环前的会话标志复位
    void applyLoopOutcome(LoopOutcome outcome);   // 循环退出原因 → 公开标志
    void finishSessionAfterLoop(AVPacket** pkt);  // QUIT/关队列/join/stop 收尾
    // load() 的初始化段（pipeline_setup.cpp，原样迁出）
    void preInitSubtitlesForLoad(const AVCodecParameters* codecpar, bool had_renderer);
    void forceLiveSpeedOneX();                         // 直播会话强制 1x
    void recordLoadedSource(const std::string& path);  // 源 URL/预览/LOAD 事件
    void stop();
    void wait();

    // ── 窗口消息泵与渲染循环解耦 ──
    // Win32 拖拽边框时系统进入模态 resize/move 循环：单线程下渲染+输入全部停摆。
    // 宿主（main）把 start() 放到独立线程后，自己只负责 pumpWindowEvents /
    // waitWindowEvents；事件经窗口层的线程安全队列交给渲染线程。
    // 只有原生 Win32 窗口后端支持；X11/SDL 返回 false，宿主保持单线程旧路径。
    bool supportsRenderThreadSplit() const { return renderer_.supportsRenderThreadSplit(); }
    void pumpWindowEvents() { renderer_.pumpWindowEvents(); }
    void waitWindowEvents(int timeout_ms) { renderer_.waitWindowEvents(timeout_ms); }
    void releaseRenderThreadContext() { renderer_.releaseGlCurrent(); }
    void adoptCurrentThreadContext() { renderer_.takeGlCurrent(); }
    // 拆分时置 true：渲染线程只消费事件队列，消息泵归 owner 线程（main）。
    void setExternalWindowPump(bool on) { renderer_.setExternalEventPump(on); }

    // ========== 播放控制 ==========
    void pausePlayback();
    void resumePlayback();
    void stopPlayback();
    void setVolume(int volume);
    // 静音/取消静音：只切输出增益（0 / 当前 volume_），不改 volume_、不写配置
    // volume —— 静音后换台/退出再恢复仍是用户音量，不会归零。
    void setMuted(bool muted) override;
    // 显示/隐藏顶栏性能统计（i 键；默认隐藏，按需查看）。
    void toggleStats() override;
    void requestImmediateRender();

    // ========== 字幕 ==========
    // 外挂字幕文件接口（字幕注册表 subtitle_files_ + 可选外挂 VobSub 虚拟轨）。
    // switchSubtitle(i) 按统一字幕轨下标激活（文本轨在前、外挂 VobSub 在末尾），
    // i<0 关闭字幕；失败保留原轨道。
    bool loadSubtitle(const std::string& filepath);
    void switchSubtitle(int track_index) override;
    void toggleSubtitle(bool show);
    bool subtitlesVisible() const override { return subtitle_renderer_.subtitlesVisible(); }
    int getCurrentTrackIndex() const { return getActiveSubtitleIndex(); }
    size_t getSubtitleTrackCount() const override;

    // ========== 状态查询 ==========
    bool isRunning() const { return running_; }
    bool isSeeking() const { return is_seeking_; }
    double getCurrentTime() const override;   // 经 ILoopServices
    double getAudioClock() const;
    // 【嵌入式前端·窗口自适应】视频原始尺寸。
    // 供 Qt 嵌入式前端在首帧后按宽高比设定窗口大小——消除信箱黑边
    //（窗口比例≠视频比例时必然留边）。
    // 取 **load 时确定的视频源尺寸**（成员）：headless 模式（嵌入式引擎）
    // 不建渲染器，renderer_.getWidth() 恒为 0，不能用它当来源。
    int getVideoWidth() const { return video_src_w_; }
    int getVideoHeight() const { return video_src_h_; }
    // 【门禁】同步纪元的两个可观测面（供常驻回归判据，见 OPTIMIZATION_RECORD）：
    //   lastSyncDiff()   = 渲染循环最近一次有效同步判定的 video_time - audio_time
    //   renderedFrames() = 实际送显成功帧数的实例生命周期累计（不是 SYNCDBG 入口计数；
    //                      load/换台/stop 不复位，单场数据取窗口差值）
    // seek 后 diff 若恒等于 −落点，说明两条时钟不同纪元（画面会进入丢帧风暴、不再呈现）。
    double lastSyncDiff() const override { return last_sync_diff_.load(std::memory_order_relaxed); }
    long long renderedFrames() const override { return rendered_frames_.load(std::memory_order_relaxed); }
    long long droppedFrames() const override { return dropped_frames_.load(std::memory_order_relaxed); }
    int videoQueueDepth() const override;
    double statsFps() const override;
    double gpuVideoPassMs() const override;
    std::string decodeBackendName() const override;
    std::string renderBackendName() const override;
    std::string stallCauseName() const override;
    // 音频端点丢失/默认端点变化的原位重开结果（供渲染驱动调度退避与日志）。
    struct AudioReopenOutcome {
        bool ok = false;            // 本次动作已落地（播放态设备已开或延后态已就绪）
        double pos_s = 0.0;         // 入口观察到的绝对媒体位置（诊断/日志用）
        bool clock_bridged = false; // 播放态已桥接原相对音频钟，mediaClock() 连续
        bool deferred = false;      // 暂停态/门控未放行态延后到恢复/放行时再开设备
    };
    // 原位重开音频设备：不 seek、不改 clock_epoch_/first_video_pts_/clock_offset_。
    // 播放态设备重开后用 resumeAudioClockAfterPause 桥接原 audioClockSeconds()，
    // 使 video_time 与 mediaClock() 保持同原点；队列内 PCM 与解码器连续供数。
    AudioReopenOutcome reopenAudioDeviceInPlace();
    // 【回归口径】暂停/播放/seek 循环测试的硬判据：
    // 音频设备时钟必须有效且持续推进；包队列安全阀丢包计数必须为 0。
    double audioClockSecondsForTest() const;
    bool audioClockValidForTest() const;
    bool audioClockUnderrunForTest() const;
    uint64_t audioOverflowDropsForTest() const;
    // 松手结算（keyup）：只投递"松手意图"，由 demux 线程在最后
    // 一拍落点帧产出后消费，补一次精确 seek 到累积目标。不覆盖 pending 请求，
    // 因此连击中"每拍一帧上屏"不受影响。可在任意线程调用。
    void seekSettle() override;
    // seekSettle 的分段（render_frame_present.cpp，原样迁出）
    void retargetSettleToShown();
    bool disarmJointPresentOnSettle();
    void armJointPresentForSettle();
    // jointPresentHoldTick 的分段（render_frame_present.cpp，原样迁出）
    bool jointLandingReady(bool settle_done, uint64_t cur_gen);
    void logJointHold(long long now, long long elapsed, bool settle_pending,
                      bool settle_done, bool seek_running);
    // 门禁观测器：累积目标（用户以为自己在哪儿，不随落点回写）、
    // 最近真正上屏的帧时间、松手结算请求次数。
    double seekIntentTime() const {
        return seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    }
    double lastPresentedPts() const {
        return last_presented_sec_.load(std::memory_order_relaxed);
    }
    uint64_t seekSettleCount() const {
        return seek_coord_.settle_req_count_.load(std::memory_order_relaxed);
    }
    // 结算真正被 demux 线程消费的次数（单发点按必须为 0 增量）。
    uint64_t seekSettleDoneCount() const {
        return seek_coord_.settle_done_count_.load(std::memory_order_relaxed);
    }
    // 最近一次 seek 的**落点帧**媒体时间（adoptSeekLandingClock 处记录）：
    // 精确模式应≈请求目标；关键帧模式≈目标前一个 GOP 内的 K。
    double lastSeekLandingSec() const {
        return last_seek_landing_sec_.load(std::memory_order_relaxed);
    }
    // 暂停态每拍落点帧被 `handlePausedState` 真正弹出的次数。
    // 暂停中没有渲染循环推进帧，"每拍上屏"只能靠这个计数取证（入队≠上屏）。
    uint64_t pausedSeekFramesShown() const {
        return paused_seek_shown_.load(std::memory_order_relaxed);
    }
    // 暂停重绘时"没有定格底图"的次数（0 = 暂停画面始终有底图）。
    // 暂停中切档若释放了 last_video_frame_，D3D11 FLIP_DISCARD 下后备缓冲内容
    // 未定义 ⇒ 黑屏；这是可观测面（与 pausedSeekFramesShown 同类的门禁计数）。
    uint64_t pausedBaseMissingCount() const {
        return paused_base_missing_.load(std::memory_order_relaxed);
    }
    // 控制栏观测器（快照收在 ControlBarHost，此处转发；测试/诊断用）：
    // controlBarVisible：键盘 seek 后必须为 true——原先方向键不续期控制栏，
    // hold 到期即淡出。controlBarDisplayTime：长按方向键期间必须随每次 seek
    // 递进，而不是松手后一次跳终值。
    bool controlBarVisible() const { return control_host_.visible(); }
    double controlBarDisplayTime() const { return control_host_.displayTime(); }
    double getDuration() const override;   // 经 ILoopServices
    // 【内核 API】基础播放状态（宿主/前端只读；语义由内核状态机定义）
    bool isPaused() const { return pause_.paused_.load(); }   // 随迁
    bool eofReached() const { return eof_reached_.load(); }
    int getVolume() const { return volume_; }
    // start() 返回后：true=用户主动退出（ESC/关窗），false=自然播完
    // 首帧看门狗：8s 仍没有首帧 **且 帧已就绪却没被消费** ⇒ 本会话判定为停摆。
    // 后半句是这一轮加上的：只按墙上时钟判会误杀弱网/HLS 起播（那时"没有首帧"
    // 是因为"还没有数据"，不是病）；形状判据见 start() 里的 ready_not_consumed。
    // 为什么这里只**报告**而不自己换后端：后端选择是 main 的既有职责（--backend 与配置
    // 都写进 RENDER_BACKEND），管线里再造一套选择逻辑就会有两份真相。
        bool firstFrameStalled() const {
            return ffwd_stalled_.load(std::memory_order_relaxed);
        }
    // 本次会话是"自然播完"但**一帧都没呈现**（有视频流、非无头）。
    // 调用方必须把它当失败：OSD/日志说清楚，并以非零码退出——否则"闪一下就没了"会被
    // 任何只看退出码的脚本读成成功。与停摆分开：那是 8s 无帧且不声明就被处置，这是
    // 流确实读到了结尾而屏幕上什么都没有。
    bool zeroPresentation() const {
        return zero_presentation_.load(std::memory_order_relaxed);
    }
    // 渲染设备故障（D3D11 设备移除/TDR）：非空 ⇒ 本次会话已因此终止。
    // main 据此打 [ERROR] 并以非零码退出，不能让 Present 的错误被丢掉后静默冻结。
    const std::string& renderFaultReason() const { return render_fault_reason_; }
    // start() 在 AVPacket 分配失败（OOM）时已收尾退出；main 据此 rc=1。
    bool startAllocFailed() const { return start_alloc_failed_; }
    // 告诉管线"这已经是回退之后的会话"。
    // 为什么需要它：处置分支原本写死 `renderBackendIsD3D11()`——GL 会话只打 [FIRSTFRAME]
    // 采样、从不声明停摆，所以 #64 的回退**目的地 gl** 一旦也不出帧，就没人收口
    // （用户依旧对着静止窗口无限等，而 main 里"已回退过一次 ⇒ 停止"那条不可达）。
    // 只在**第二次**会话上打开，第一次会话的行为一字不变：慢网络/HLS 起播本来就可能
    // 超过 8s，那属于"慢而健康"，不该被终局处置误杀。
    void setFirstFrameRetryUsed(bool v) { ffwd_retry_used_ = v; }
    // 渲染器建不起来（后端在这台机器上不可用）。与停摆不同：这条不需要等 8s，
    // load() 当场就知道，所以由 main 在 load 失败处决定是否换后端重开。
    bool rendererInitFailed() const { return renderer_.initFailedForBackend(); }
    // 【同窗口切台】渲染器是否已就绪（窗口/GL 上下文属于本管线实例）。
    // load() 失败时宿主据此决定"保留窗口继续下一条"还是"重建管线"。
    bool rendererReady() const { return renderer_ready_; }
    // 【直播边界】当前源是否按直播处理（RTSP/RTMP、无 ENDLIST 的 HLS、
    // 未知/超长 duration）。直播禁止倍速；宿主可用它置灰倍速入口。
    bool isLiveStream() const { return is_live_stream_; }
    bool userQuitRequested() const {
        return user_quit_.load(std::memory_order_relaxed);
    }

    // 【信号收尾】SIGINT/SIGTERM 处理器里只能做异步信号安全的一件事：置停止位。
    // 线程 join / 落盘 / 插件卸载必须留在主线程的正常退出路径里做
    // （并发 join＝UB；在信号处理器里拿锁则可能死锁在刚被打断的锁上）。
    // signal_quit_ 让 start() 尾部把它翻译成"用户主动退出"，从而不再推进下一曲。
    void requestQuitFromSignal() {
        signal_quit_.store(true, std::memory_order_relaxed);
        running_.store(false, std::memory_order_relaxed);
    }

    // 【媒体边界】传输级停止：宿主媒体层收到切曲意图后调用本函数结束
    // 当前会话；内核不知道列表，也不决定下一条 URL。
    void requestStopPlayback();
    // 下一曲/上一曲意图交给宿主处理器（控制器只转发；无 handler 时忽略）
    void setMediaNavHandler(std::function<void(int)> handler) {
        controller_->setMediaNavHandler(handler);
    }

    // 启动提示（上次异常退出恢复等），起播后 OSD 展示一次
    void setStartupNotice(const std::string& text) { startup_notice_ = text; }
    // 【内核边界】宿主/媒体层决定起始位置（续播策略不在内核）；首帧后 seek。
    void setStartPosition(double seconds) {
        resume_position_ = seconds > 0.0 ? seconds : 0.0;
    }

    // 【缺陷修复】本次会话强制续播（CLI --resume；默认关，避免片头被跳过）

    // ========== SEEK ==========
    void seek(double timestamp) override;   // 经 ILoopServices
    // seek() 的分段（pipeline_seek.cpp，原样迁出）
    void beginScrubMuteForSeek();
    void clearQueueUnlessLandingForSeek();
    void notifySeekToControlBar(double target_pts);
    // 相对 seek（用户方向键/seek_by）。基准 = max(当前显示位置, 上次请求目标)：
    // 关键帧模式落点 K 落后目标一个 GOP，只按显示位置累加会反复落回同一个 K。
    double seekBy(double delta) override;
    void detectLiveStream(const std::string& path, AVFormatContext* fmt_ctx);

    // ========== OSD ==========
    void showOsd(const std::string& text, int duration_ms = 2000, int position = 0) override;  // 

    // ========== ILoopObserver（渲染主循环对外通知） ==========
    // 驱动只声明"发生了什么"（仍在渲染线程），这里翻译成既有插件事件：
    //   onSeekCompleted   → dispatchPluginEvent(MNP_EVENT_SEEK, 落点)
    //   onHeadlessEofPaused → dispatchPluginEvent(MNP_EVENT_PAUSE, 片长)
    void onSeekCompleted(double target_sec) override;
    void onHeadlessEofPaused(double duration_sec) override;

    // ========== IRenderLoopView（渲染设备观测三处） ==========
    // 纯转发 renderer_： 故障取走、 窗口延迟判定与揭示；语义不变。
    bool takeRenderFault(std::string& why) override;
    bool windowDeferred() const override;
    void revealWindow() override;

    // ========== 【复检·端点自愈】音频设备恢复 ==========
    // maybeRecoverAudioDevice() 与三个调度字段已整套迁入
    // RenderLoopDriver（唯一调用方是渲染主循环；语义与退避参数不变）。

    // ========== 播放控制 ==========
    void setSpeed(double speed);              // 倍速 0.25-4.0（音频 WSOLA 音调不变）
    double getSpeed() const { return speed_; }
    void toggleFullscreen();                  // 全屏切换
    // 【全屏光标自动隐藏】每圈收敛一次（tickUiMain 调用，渲染线程）：全屏下
    // 无键鼠操作超时或控制栏不可见 ⇒ 隐藏；任意输入/控制栏可见 ⇒ 立即显示。
    void updateCursorVisibility();
    void cycleViewMode();                     // 窗口缩放模式：适应→填充→拉伸
    void requestScreenshot();                 // 截图（下一帧 swap 前落盘；读配置/环境）
    void requestScreenshot(const std::string& format, bool include_overlays) override;
    void toggleAbLoop();                      // A-B 循环：设A→设B→清除
    void frameStep();                         // 帧步进（暂停时前进一帧）
    void switchAudioTrack() override;         // 循环切换音轨
    // 控制条音轨菜单：枚举 + 按索引切换
    int getAudioTrackCount() const override;
    int getCurrentAudioTrack() const override;
    std::string getAudioTrackName(int index) const override;
    bool switchAudioTrack(int index) override;
    std::string trackListJson() override;     // 音轨/外挂字幕清单（IPC/C ABI 状态查询）
    std::string getSubtitleTrackName(int index) const override;
    int getActiveSubtitleIndex() const override;

    // 播放列表运行时管理（宿主注入 sink；未注入时一律拒绝）
    bool playlistAdd(const std::string& url, const std::string& title) override;
    bool playlistInsert(int index, const std::string& url, const std::string& title) override;
    bool playlistRemove(int index) override;
    bool playlistClear() override;
    bool playlistShuffle(unsigned seed) override;
    bool playlistSort() override;
    bool playlistSetRepeat(int mode) override;
    bool playlistSave(const std::string& path) override;
    bool playlistLoad(const std::string& path) override;
    bool playlistPlayIndex(int index) override;
    std::string playlistJson() override;
    // 宿主注入播放列表操作槽（media_list 归 main 所有，内核不持有列表）
    struct PlaylistCommandOps {
        std::function<bool(const std::string&, const std::string&)> add;
        std::function<bool(int, const std::string&, const std::string&)> insert;
        std::function<bool(int)> remove;
        std::function<bool()> clear;
        std::function<bool(unsigned)> shuffle;
        std::function<bool()> sort;
        std::function<bool(int)> set_repeat;
        std::function<bool(const std::string&)> save;
        std::function<bool(const std::string&)> load;
        std::function<bool(int)> play_index;
        std::function<std::string()> json;
    };
    void setPlaylistCommands(PlaylistCommandOps ops) { playlist_ops_ = std::move(ops); }

    // 容器章节与元数据（IPC state chapters/meta + chapter 命令）
    int chapterCount() const override;
    double chapterStartTime(int index) const override;
    std::string chaptersJson() override;
    std::string mediaMetaJson() override;
    std::string streamsJson() override;
    void adjustSubtitleDelay(double delta);   // 字幕延迟 ±0.5s
    void setSubtitleDelay(double sec) override;
    double getSubtitleDelay() const override;
    bool setSubtitleStyle(const std::string& key,
                          const std::string& value) override;
    void setAudioDelay(double sec) override;
    void adjustAudioDelay(double delta) override;
    double getAudioDelay() const override;
    void nextSubtitleTrack() override;        // 循环切换外挂字幕
    bool addSubtitle(const std::string& filepath) override;  // 注册外挂字幕

    // 音频输出设备
    std::vector<std::string> listAudioDevices() override;
    bool setAudioDevice(const std::string& name) override;
    std::string currentAudioDevice() const override;
    void setWindowSize(int w, int h);         // 窗口几何覆盖（0=用视频尺寸）

    // 控制条播放列表面板：列表归宿主（媒体层），内核不持有。
    // source 周期拉取标题/当前项；select 由宿主切歌并停当前会话。
    using PlaylistSourceFn =
        std::function<bool(std::vector<std::string>* titles, int* current)>;
    using PlaylistSelectFn = std::function<void(int index)>;
    void setPlaylistSource(PlaylistSourceFn fn) { playlist_source_ = std::move(fn); }
    void setPlaylistSelect(PlaylistSelectFn fn) { playlist_select_ = std::move(fn); }

    // ========== 插件系统 ==========
    void setPluginManager(jishi::core::plugin::PluginManager* pm);  // 注入并绑定 controller

    // ========== 外部文件入口 ==========
    // 播放列表归 main 所有，管线只负责将拖放/loadfile 转发给它。
    // 返回 false = sink 拒绝（非法/不支持的路径）。
    void setOnDroppedFile(std::function<bool(const std::string&)> sink);

    // ========== 宿主 GL 渲染 sink（头less 引擎） ==========
    // 宿主在拿到自己的 GL 上下文后调用：若解码确为 D3D11VA 且与 GL 同厂商，
    // 把后续 HW 帧切为零拷贝直通（tmode 2），由宿主用 WGL_NV_DX_interop2
    // 采样；否则返回 false 并保持 SYNC-CPU。运行期可调用（无需重启引擎）。
    bool enableExternalGlInterop(const char* gl_renderer);
    // CUDA→GL 零拷贝：只有 CUDA 后端 + 当前 GL 上下文探测通过才启用。
    bool enableExternalCudaInterop(unsigned gl_probe_texture);
    // 当前解码后端（HwBackend 枚举值；宿主据此选择 sink 探测方式）。
    int activeDecodeBackend() const {
        return static_cast<int>(video_decoder_.getActiveHwBackend());
    }
    // interop 注册/锁定失败时回退：下一帧起恢复 SYNC-CPU。
    void disableExternalGlInterop();
    // 宿主报告外部 sink 的最终决定（成功/回退）与自己的 GL 渲染器名。
    // headless 引擎没有自己的 Renderer 可描述，[DECODE] 结论必须由宿主状态说话；
    // 快照变化时会在解码线程补打一行「[DECODE] 路径更新」。
    void noteExternalSinkDecision(bool attached, const char* host_renderer);

    // ========== 解码后端偏好（--hwdec） ==========
    // 必须是 load 前调用（与 setWindowSize 同一时序契约）；NONE = 强制软解。
    // 这条存在的意义是让 Decoder::setPreferredHwBackend 不再是死接口：
    // 之前只有 MNP_NO_HW=1 这一个"全有或全无"的开关，无法单独排除某个后端。
    void setHwBackend(jishi::core::HwBackend backend);

    // D3D11VA 解码适配器（--gpu-adapter）；空=默认。同样须 load 前调用。
    void setGpuAdapter(const std::string& s) { video_decoder_.setGpuAdapter(s); }

    // ========== 【缺陷修复】seek 键压测（门禁用） ==========
    // start() 渲染循环内模拟用户连续敲击左右键：首帧稳定 5s 后，每 80ms 向
    // 本进程 SDL 事件队列注入 SDL_KEYDOWN（Right/Left 交替，共 n 键）——
    // 走真实 handleInput → controller::seek → 请求化 → demuxLoop 消费路径，
    // 复现"连续快进/快退"竞态场景。跨平台、门禁自包含（不依赖 xdotool）。
    void setSeekStress(int n);

    // ========== 【门禁接缝】UI 事件注入（仅测试） ==========
    // 走与窗口事件**完全相同**的 handleEvents 路径（含控制栏命中测试与动作派发），
    // 用于验证"控制栏点击 → 管线动作 → 真正切档"整链，而不是只断言 action 值。
    // 生产中由窗口层自己投递事件，本函数不被调用。
    void injectUiEventForTest(const jishi::platform::MnpEvent& ev);

    // ========== 渲染回调 ==========
    void setRenderCallback(RenderCallback cb);
    void requestRepaint();

private:
    // 渲染主循环驱动需要逐支触达管线私有状态
    // （只搬体不搬意 ⇒ 不加访问器，避免"搬一次再包一层"把取值点搬歪）。
    friend class RenderLoopDriver;

    // ---- stop()/resumePlayback() 的资源收尾与恢复段（playback_lifecycle.cpp）----
    void stopSessionRuntime();          // IO worker/配置落盘/音频/队列/watchdog
    void resetForLiveSmartSeek();       // 直播长暂停恢复前的全链路清场
    void restoreAudioAfterResume();     // 按门控状态恢复设备与时钟
    void resetResumeSampling();         // 恢复瞬间重置音频钟采样

    // ---- 线程方法 ----
    void demuxLoop();           // demux线程：读取所有包，分发到视频/音频队列
    // demux 音频包入队（门控让位/背压）；true=本包已丢弃，调用方 continue。
    bool enqueueAudioPacketFromDemux(AVPacket* pkt);
    // demux 读包后的 ABR 慢读累计/切档（hls_active_ && abr_enabled_ 时生效）。
    void accountDemuxAbr(double read_ms);
    // demux 视频拍节流睡眠（按倍速/队列水位/音频预取让路），更新 pace_mark。
    void demuxPaceSleep(std::chrono::steady_clock::time_point decode_end,
                        std::chrono::steady_clock::time_point& pace_mark,
                        double frame_interval_ms);
    // 直播视频包 DTS 步长超阈值：清暂存 + flush 解码器 + 重新武装关键帧门。
    void handleLiveVideoPtsResync(AVPacket* pkt, std::deque<AVPacket*>& v_pending);
    // 关键帧门：true=本包已 unref（调用方 continue）；false=可继续解码。
    bool videoKeyframeGateSkip(AVPacket* pkt);
    // 严格码流顺序：新包压回队尾、取最老暂存包送解码。
    void restoreStreamOrderBeforeDecode(AVPacket*& pkt,
                                        std::deque<AVPacket*>& v_pending,
                                        bool have_pkt);
    // 视频队列满时暂存/等待/丢弃；true=本包已消费（调用方 continue）。
    bool stashVideoPacketIfQueueFull(AVPacket* pkt, std::deque<AVPacket*>& v_pending);
    // 视频解码/trim/落点入队/节拍；true=本包已消费（调用方 continue）。
    bool decodeAndEnqueueVideoPacket(AVPacket* pkt, double& decode_busy_ms,
                                     int& decode_frames,
                                     std::chrono::steady_clock::time_point& pace_mark,
                                     double frame_interval_ms);
    // demuxLoop 拆分（只搬体，不改行为）：seek/结算请求消费 + 暂停/正在 seek
    // 等待；返回 true=本拍已消费请求，调用方应 continue。
    bool handleSeekRequest(const std::function<void(double, bool)>& runSeekOnDemuxThread);
    // handleSeekRequest 的分段（pipeline_seek.cpp，原样迁出）
    bool consumePendingSeekRequest(const std::function<void(double, bool)>& runSeekOnDemuxThread);
    bool consumeSettleRequest(const std::function<void(double, bool)>& runSeekOnDemuxThread);
    // demux 线程内 seek 的公共收尾（park 握手 + executeSeek + 恢复 worker）。
    void runSeekOnDemuxThread(double t, bool settle);
    // 解码吞吐窗口（2s）结算：忙碌时间/产出帧数喂给预测器。
    void settleDecodeWindow(double& decode_busy_ms, int& decode_frames,
                            std::chrono::steady_clock::time_point& window_start);
    // 读包结果：ok=false 时由 handleEofOrFailure 处置；worker_timeout 区分
    // "worker 队列空超时" 与真实读失败；read_ms 供 ABR 慢读计量。
    struct DemuxReadResult {
        bool ok = false;
        bool worker_timeout = false;
        int last_ret = 0;     // 本次读取的真实 av_read_frame 返回码（归属本次会话/本次调用）
        double read_ms = 0.0;
    };
    DemuxReadResult pumpPacket(AVPacket* pkt);   // 读包 + 读失败分类
    // 读失败/EOF/断流重连路径：所有分支 sleep 后回到循环顶部。
    void handleEofOrFailure(bool worker_timeout, int read_ret);
    // handleEofOrFailure 的分段（demux_supply.cpp，原样迁出）
    void classifyEofOrNetworkFailure(int read_ret);
    void maybeReconnectAfterReadFailure();
    // demuxLoop 的包分发（demux_supply.cpp，原样迁出）。true=本包已消费。
    bool dispatchDemuxPacket(AVPacket* pkt, std::deque<AVPacket*>& v_pending,
                             bool have_pkt, double& decode_busy_ms, int& decode_frames,
                             std::chrono::steady_clock::time_point& pace_mark,
                             double frame_interval_ms);
    // demuxLoop 的取包段（demux_supply.cpp，原样迁出）。false=读失败已处置。
    bool fetchDemuxPacket(AVPacket* pkt, std::deque<AVPacket*>& v_pending, bool* have_pkt);
    void stallWatchdogLoop();   // 停摆看门狗
    // stallWatchdogLoop 的分段（playback_lifecycle.cpp，原样迁出）
    bool readStallWatchdogConfig(int* stall_sec, int* exit_sec);
    void abortOnLongStall(bool reported, double idle, int exit_sec);
    void audioDecodeLoop(); // 音频解码线程：从AudioPacketQueue取包解码
    // 音频解码线程的决策段（audio_gate.cpp，原样迁出）
    void applyAudioSwitchRequest();                  // 音轨切换/解码器重建
    void applyAudioReinitRequest();                  // reopen 后音频解码器重建（音频线程）
    bool reinitAudioDecoderOnAudioThread(int stream_index, int timeout_ms);
    void teardownAudioDecoderForNoTrack();           // 无音轨会话：释放解码器/清空音频状态
    void applyAudioFlushRequest();                   // flush 请求 + 重锚请求消费
    // 音频链分段（audio_gate.cpp，原样迁出）
    bool resolveAudioTrackSwitch(int index, int* new_stream);
    void reanchorAudioTrackSwitch();
    bool audioLoopShouldWait();
    bool popAudioPacketForDecode(AVPacket* pkt);
    bool audioGateLeadWaitPending(double anchor, double landing);
    void pinBaselineToGateReleaseFrame(double anchor_pts);
    void selectAudioStreamIndexFrom(AVFormatContext* fmt_ctx);
    bool teardownAudioForMissingTrack();
    void initAudioQueueAndOutput();
    void noteAudioTrimAck(double audio_pts);         // 精确裁剪确认
    bool handleFirstAudioFrame(double audio_pts);    // true=陈旧帧已请求 flush
    bool handleAudioGateTimeout();                   // true=包已消费

    // ---- 渲染循环子方法 ----
    bool handleEvents() override;          // 经 ILoopServices
    // 事件处理分段（ui_events.cpp，原样迁出）
    bool handleControlBarEvent(const jishi::platform::MnpEvent& event, bool* quit);
    // 鼠标手势（视频区域右键按住拖动 → 松开按主方向触发 gesture 动作）
    bool handleMouseGesture(const jishi::platform::MnpEvent& event);
    bool gesture_active_ = false;
    float gesture_x0_ = 0.0f, gesture_y0_ = 0.0f;
    float gesture_cur_x_ = 0.0f, gesture_cur_y_ = 0.0f;
    bool drainExternalCommands();
    void handleSeekingState() override;    // 
    void handlePausedState() override;     // 
    // screenshot_pending_ 的唯一消费者（播放与暂停两条呈现路径都调用）
    void consumePendingScreenshot();
    // 控制条统一 tick（播放/暂停两条路径共用：定尺/轨道快照/预览/显隐）
    bool tickControlBar(bool paused, double cur, double dur, bool periodic) override;  // 
    bool renderFrameFromQueue();
    // renderFrameFromQueue 的分段（render_frame_present.cpp，原样迁出）
    void logRenderLoopGap();
    void tickSeekInvariantCheck();
    void logJointWaitFrame();
    // 联合起播：等 settle 落点期间只保存落点帧、普通帧释放。
    // true = 帧已处置（保存或释放），调用方直接 return true。
    bool holdJointFrameIfDropping(AVFrame* frame, uint64_t pop_epoch,
                                  uint64_t landing_gen);
    // 呈现前的同步准入（基线锚定/applySyncPolicy/联合放行/interop 降级）：
    // true = 帧已处置，调用方直接 return true。
    bool prepareFrameForPresent(AVFrame*& frame, uint64_t pop_epoch,
                                uint64_t landing_gen);
    // 拖动/门控期的帧准入（连击窗丢弃/门控钉帧/读头钳制/供数上限）：
    // true = 帧已处置（压回队首或释放），调用方直接 return false。
    bool holdOrDropFrameBeforePresent(AVFrame* frame, uint64_t pop_epoch,
                                      uint64_t landing_gen);
    // 渲染/合成/送显/上屏记账：true = 帧已在本函数内释放（headless），
    // false = 调用方负责 releaseFrame。
    bool presentAndAccountFrame(AVFrame* frame);

    // 渲染主循环（原 start() 的 while 块，–+圈尾）
    // 与两个 UI tick 入口（C6：periodic=true 只主循环调 / periodic=false 只暂停
    // 与单帧路径调，禁止在驱动内重复 tick）。声明顺序上只存引用，构造即建。
    std::unique_ptr<RenderLoopDriver> loop_driver_;

    // ---- renderFrameFromQueue 的分段（原 590 行单函数，按原顺序拆）----
    // 计时分段的取值点与拆分前完全一致，结构体只是把 4 个时间戳传给打日志的那一段。
    struct RenderSegments {
        std::chrono::steady_clock::time_point pop;       // 圈起点（lap 基准）
        std::chrono::steady_clock::time_point video;     // renderer_.render 之后
        std::chrono::steady_clock::time_point sub;       // libass 字幕栅格化之后
        std::chrono::steady_clock::time_point pre_swap;  // GL 叠加层合成完、swap 之前
        double dt_pop = 0.0;                             // 距上一圈圈起的间隔
    };
    void periodicHousekeeping();                  // 调度调优/进度落盘/A-B 循环
    void notePresentedFrame();                    // 实际上屏帧的 FPS 统计（弹帧不计数）
    void rememberFrameForPause(AVFrame* frame);   // 暂停渲染用的最后一帧快照
    void noteSeekFirstFrame();                    // seek→首帧 e2e 延迟打印
    // 绝对时间轴锚到实际落点；gen 必须与布防时的世代一致，
    // 否则直接放弃（陈旧世代帧不得改写本拍时钟）。
    void adoptSeekLandingClock(double landing_sec, uint64_t gen);
    // 本世代首个可上屏帧已到而锚定令牌仍未消费：强制用该帧 PTS 锚定，
    // 保证任何情况下都不会出现"媒体钟停在请求目标、内容在别处"的永久错开。
    void forceSeekAnchorOnFirstPresented(int64_t frame_pts);
    // 音频起播把绝对时间锚钉到本次锚点 PTS：等价于给设备钟 elapsed 基补
    // anchor−clock_offset_，避免每次重启把媒体钟落成 0 并回退一个 GOP。
    void compensateAudioStartClock(double anchor_pts);
    void checkAudioAnchor(double anchor_pts, double video_pts,
                          const char* where = ""); // 音频首帧 vs 起播时视频时钟
    // checkAudioAnchor 的分段（sync_policy.cpp，原样迁出）
    void logAudioAnchorDiag(double anchor_pts, double video_pts, double landing,
                            double ref_landing, double early, double late, bool bad,
                            const char* where);
    void logAudioAnchorResult(double anchor_pts, double video_pts, double landing,
                              double d, bool bad);
    // 直播起播按视频首帧基线对齐音频内容：音频内容更早 ⇒ 裁掉基线
    // 之前的 PCM；更晚 ⇒ 视频基线后移同样时长（丢 δ 的视频）。修正上限 1s，
    // 两路纪元差过大（如 ts2hls 转封装）时不做，保留原有相对对齐。
    bool alignLiveAudioStart(double& anchor_pts, bool* no_kept_pcm = nullptr);
    // 视频基线刚建立时（门控已放行音频、队列里仍压着门控期音频）
    // 按基线裁掉更早的 PCM 并重锚音频时钟 —— 这是换台后"声音落后画面"的主修正点。
    void alignLiveAudioToBaseline(double baseline_sec);
    bool awaitAudioSeekDecision();                    // 等音视频统一裁剪决策
    // 门控陈旧判定/音频锚点比较的参考落点：优先**实际落点**
    // （seek_landing_known_ 后 last_seek_landing_sec_），否则退回请求目标。
    // 为什么：关键帧模式/连击 seek 时实际落点可比请求目标早一个 GOP（实测 4.23s），
    // 拿请求目标当参考会把落点附近合法音频判成"陈旧 4s"→反复清队/重试上限→
    // 带着陈旧锚点 start anyway（音画永久偏移 + 帧调度等音频钟 → 画面不动）。
    double audioGateLandingRef() const;
    // 门控"未放行"统一判据：武装段（audio_start_gate_）或已放行、设备尚未
    // start 的 pending 段（audio_gate_.present_pending）。两段里设备都不消费，
    // PCM/包队列会填满——demux 音频入队据此让位给视频，渲染侧据此把画面
    // 钉在门控锚点附近等起播。
    bool audioGateHolding() const;
    // pending 段起点（毫秒，0=未进入）。渲染侧钉锚点用：等待有上限，
    // 门控异常时不能让画面永久冻在锚点。
    long long audioGatePendingSinceMs() const;
    // 【切台】当前视频内容时间（绝对 PTS 秒，与音频 anchor 同口径）。
    // checkAudioAnchor 必须拿它比较；getCurrentTime() 是相对秒，换台把
    // clock_offset_ 复位后会差出整段绝对 PTS（实测 WARN delta=36109s）。
    double videoContentClock() const;
    // 门控放行时把视频相对基线对齐到音频锚点：音频首帧比
    // 落点基线晚 δ(0.75~3s) 时，把 first_video_pts_ 后移 δ，使
    // video_time=(frame−baseline) 与 mediaClock=(已播秒) 同原点；否则相对钟
    // 恒偏 δ，帧调度会等一个永不追上自己的音频钟（实测 AVRES 2.14 不收敛）。
    // 只动相对基线，不动 clock_offset_（上屏/字幕/进度的绝对口径保持落点）。
    void alignVideoBaselineToAudioAnchor(double anchor_pts, const char* where);
    bool discardStaleAudioGate(const char* where);    // 陈旧门控检测与重布防
    // discardStaleAudioGate 的分段（audio_gate.cpp，原样迁出）
    bool audioGateEarlyReleaseMatched(double landing);
    bool degradeAudioGateOnRetryLimit(double landing);
    // 陈旧门控分段（audio_gate.cpp，原样迁出）
    void adoptNearestLandedAudioOrDegrade(double landing);   // 重试上限降级
    bool abandonGateForPendingSeek();                          // true=让位新 seek
    void applyStaleGateDiscard(double landing, bool kept, double kept_pts,
                               const char* where);             // 收尾/重布防
    // 连击静默窗：请求待消费 / executeSeek 在途 / 最近 400ms 内有过
    // seek 请求 任一成立即视为"连击进行中"。门控放行（present）、音频线程
    // 超时兜底、 看门狗三处共用，保证长按期间音频完全静默、松手结算落点
    // 呈现后一次放行，三处口径不会互相抢跑。
    bool seekQuietWindowActive() const;
    // 距最后一次 seek 请求的毫秒数（请求待消费/在途时按 0 计）。
    long long seekIdleMs() const;
    // 【拖动跟手】"仍在拖动/连击"判定：请求待消费 / executeSeek 在途 /
    // 最近 250ms 内有过 seek 请求。播放态拖动期间只放行落点帧、音频门控
    // 保持静默；松手 250ms 后两者一起恢复。与 seekQuietWindowActive() 的
    // 400ms 口径分开：后者服务音频线程的兜底/看门狗。
    bool seekBurstActive() const;
    // seek 状态机不变式（MNP_SEEK_ASSERT=1 或 Debug 常开）：
    // 触发时打印现场 + 最近 10 条 seek trace，不改变任何调度行为。
    void checkSeekInvariants(const char* where) const;
    // 【直播守卫】– 的结算标记只应出现在点播 seek 上；直播路径命中
    // exact target / decide_pending 时打印现场并 dump 最近 10 条 SEEK-TRACE。
    // 开关 MNP_LIVE_GUARD=1（默认关），只观测、不改调度。
    void checkLiveSeekPollution(const char* where) const;
    // seek_audio_gate_retries_ 已随 seek 状态域迁 SeekCoordinator
    double audioAnchorAtSeekLanding(double first_audio_pts);  // 音频锚点/前缀丢弃
    // 首帧 PTS↔音频时钟映射；landing_gen 为本帧携带的落点世代（0=普通帧），
    // 只有本世代落点帧才允许消费锚定令牌。
    void establishClockBaseline(int64_t frame_pts, uint64_t landing_gen);
    // establishClockBaseline 的分段（sync_policy.cpp，原样迁出）
    bool prepareBaselineGateRelease(uint64_t landing_gen);
    void establishFirstVideoBaseline(int64_t frame_pts);
    bool applySyncPolicy(AVFrame*& queued_frame, uint64_t pop_epoch,
                         uint64_t landing_gen);
    // applySyncPolicy 的分段（sync_policy.cpp，原样迁出，纯搬移 + 参数化）。
    // true = 本帧已处置（释放/压回队首），调用方直接 return false；false = 未处置，继续。
    bool handleLivePtsJump(AVFrame*& queued_frame, int64_t frame_pts, double tb_jump);
    // 门控钉帧：越过锚点的普通帧压回队首等起播。true = 已钉帧，调用方 return false。
    bool pinGateFrameIfHolding(AVFrame*& queued_frame, uint64_t pop_epoch,
                               uint64_t landing_gen, int64_t frame_pts,
                               bool is_seek_landing, bool pin_expired);
    // 维护"已对齐呈现"的配对偏移（|diff|≤容差才更新）。
    void maintainSyncPairOffset(bool audio_stream, double diff, double audio_time,
                                int64_t frame_pts);
    // Wait 等待循环：超前帧轮询到到期/stall/打断/世代变化；跳出后刷新 diff 并重分类。
    void waitForLeadingFrame(double video_time, bool clock_stalled,
                             jishi::pipeline::FrameScheduler::Action& cls,
                             double& diff, double& audio_time);
    // BatchDrop 批量追帧：逐帧弹出直到追到音频时钟位置。true = 本帧已释放，调用方 return false。
    bool dropBatchBehindFrame(AVFrame*& queued_frame, double diff, double audio_time);
    // false=本帧不画（内部已释放/丢弃/**压回队首**：睡眠被输入事件打断时）
    bool downgradeBrokenInterop(AVFrame*& queued_frame);  // false=本帧不画
    // downgradeBrokenInterop 的降级动作（render_frame_present.cpp，原样迁出）
    bool applyInteropDowngrade(AVFrame*& queued_frame);
    void applyToneMapMetadata(AVFrame* frame);      // HDR10 MaxCLL → tone mapping 峰值
    bool consumeHeadlessFrame(AVFrame* frame);      // true=头less 已消费本帧
    void composeSubtitleLayer(RenderSegments& seg); // libass 栅格化（绝对媒体时间）
    void composeGpuOverlayLayers(AVFrame* frame, RenderSegments& seg);  // 字幕/OSD/进度/频谱
    // GL 合成层分段（overlay_layers.cpp，原样迁出）
    void composeOsdLayer();
    bool composeControlBarLayer();
    void composeSpectrumLayer(bool bar_showing);
    bool presentGpu(const RenderSegments& seg);     // swapWindow + 分段耗时 + 门控/续播
    // presentGpu 的分段（render_frame_present.cpp，原样迁出）
    void logPresentDiag(const RenderSegments& seg);
    void maybeResumeAtSavedPosition();
    bool presentSdl();                              // renderTo + SDL_RenderPresent
    void recordRenderCost(const std::chrono::steady_clock::time_point& render_start);
    bool handleEof() override;   // 经 ILoopServices
    // handleEof 的分段（render_frame_present.cpp，原样迁出）
    bool eofBlockedByPendingSeek();
    void reportZeroPresentationOnEof();
    void renderOsdOnce() override;   // 
    // renderOsdOnce 的分段（overlay_layers.cpp，原样迁出）
    bool redrawLastFrameForOsd();
    void renderOsdOnGpuPath(bool video_redrawn);

    // ---- 解码调度调优 ----
    // 调优决策整体迁至 RenderTuner（render_tuner.{h,cpp}）；
    // tuneDecodeScheduling 保留为 periodicHousekeeping 既有调用点的转发。
    void tuneDecodeScheduling();
    RenderTuner render_tuner_;   // 调优状态与决策（渲染线程独占）

    // ---- RenderTuner::Host 纯转发（取值点与调用时序一字不变）----
    bool renderScaleSupported() override;
    int  renderScale() override;
    void setRenderScale(int divisor) override;
    double videoFpsIntervalMs() override;   // demux 会话流帧率（无会话返回 0，由 tuner 按缺省处理）
    double avgRenderMs() override;
    double avgDecodeMs() override;
    jishi::core::DecodePredictor::PerformanceLevel performanceLevel() override;
    bool tuningAllowed() override;         // 原 tuneDecodeScheduling 的两处早退合并（语义相同）
    size_t queueCapacityMax() override;
    void applyQueueCapacity(size_t target) override;   // 含 target 记账 + video_queue_->setCapacity + 变更日志
    bool hwDecoding() override;
    void setSkipLoopFilterNonRef(bool on) override;

    // ---- ControlBarHost::Host 纯转发（取值点与调用时序一字不变）----
    void getDrawableSize(int* w, int* h) override;
    int  rendererWidth() override;
    int  rendererHeight() override;
    int  volume() override;
    size_t subtitleTrackCount() override;
    std::string subtitleTrackName(size_t i) override;
    int  activeSubtitleIndex() override;
    int  audioTrackCount() override;
    std::string audioTrackName(int i) override;
    int  currentAudioTrack() override;
    double speed() override;
    bool hasPlaylistSource() override;
    std::vector<std::string> customMenuLabels() override;
    bool playlistSource(std::vector<std::string>* titles, int* cur) override;

    // 确定性 vsync 节拍的状态（默认关，见 paceSleep）。
    // anchor 是"媒体时钟 ↔ 墙上时钟"的一对读数；之后每帧的目标墙上时刻由 **PTS 相对锚点**
    // 推出再取整到整格，所以睡多久不取决于本帧那个 10ms 量子的 diff 读数——那正是
    // #103/#105 量到的 27~56% 停错格的成因。音频漂移只能**整格**搬锚点（死区半格）。
    long long pace_anchor_wall_ns_ = 0;
    double pace_anchor_media_ = 0.0;
    uint64_t pace_seek_gen_ = ~0ULL;   // 与 seek_gen_ 不一致 ⇒ 锚点作废，重新对齐
    bool pace_no_grid_logged_ = false;
    bool pace_remap_logged_ = false;   // 映射失准（暂停/变速/seek）只说明一次
    // 落地精度直方（miss = 实际醒来 − 目标醒来）：逐帧收，每 60 帧打一分位数行后清零。
    // 容量 240 > 60：留足余量给"某轮没打出去"的情况，越界只会覆盖最后一个槽。
    // 用 enum 而不是 static constexpr 成员：后者在 C++14 下被取值比较会 odr-use，
    // 需要类外定义，而这里没有那个必要（本仓库同时编 C++14/17 两侧）。
    enum { kPaceHistCap = 240 };
    long long pace_miss_hist_[kPaceHistCap] = {0};
    int pace_miss_n_ = 0;
    // 分类计数：4K 上五场 3.4~7.0%、另一场 30.9% ⇒ "有时还漏"是真的，但
    // 「没接管」与「接管了却滑格」是**两种完全不同的病**（前者查为什么没接管，后者查
    // 落地精度/提前量）。没有这组计数就只能靠 [PACE] 逐帧行猜，而那行要 SYNCDBG——
    // 打开它本身会改逐帧开销（记过）。所以计数与汇总行都无条件走，成本是
    // 每 300 帧一行。
    long long pace_n_take_ = 0;     // 由节拍器接管的帧数
    long long pace_n_grid_ = 0;     // 退回：拿不到栅格（GL/Vulkan/Linux）
    long long pace_n_map_ = 0;      // 退回：媒体↔墙上映射失准（暂停/变速/seek）
    long long pace_n_jump_ = 0;     // 退回：目标在未来 >100ms（时钟跳变）
    void paceStatLine();           // 把上面几个数打成一行
    // 【直播欠载协同暂停】视频队列被抽空、音频却还在播时，音频会单独跑远，
    // 之后只能靠丢帧快进追上（用户可见的"FPS 掉到十几 + 音画不同步"）。
    // 这里把音频设备一并停住，回填够再按冻结秒数续接时钟，两边关系不变。
    bool rebuffer_hold_ = false;
    long long rebuffer_hold_start_ms_ = 0;
    double rebuffer_hold_clock_ = 0.0;
    long long rebuffer_last_frame_ms_ = 0;
    void maybeHoldForRebuffer();
    void leaveRebufferHold();
    // 暂存满时视频包被丢弃的计数（此前静默）
    long long video_drop_pkts_ = 0;
    long long video_drop_logged_ = 0;
    long long video_drop_last_ms_ = 0;
    // 本帧该睡到什么时候。true = 节拍器接管了本帧；false = 调用方必须走原来的按时钟睡。
    bool paceSleep(double video_time, double audio_time);
    // vsync 节拍分段（pace_control.cpp，原样迁出）
    bool paceVsyncGrid(long long* vs_out);                     // false=退回音频钟
    long long paceComputeDue(double video_time, double audio_time,
                             long long vs, long long* now_out); // 目标到期时刻
    void paceRecordMiss(long long target_ns, long long vs);     // 落地精度统计

    // 【复检·输入延迟】睡眠是否被输入事件打断（paceSleep/Wait/Delay 置位；
    // applySyncPolicy 入口清零）。打断的帧由统一收口 pushFront 压回队首，
    // 事件交给循环顶 handleEvents 优先处理。渲染线程私有。
    bool render_sleep_interrupted_ = false;
    // 【复检·输入延迟】分片睡眠：total_ms 切成 ≤13ms 的片，片间查
    // hasPendingWindowEvents；有事件返回 false（调用方压回帧、回循环顶
    // 处理输入，下圈再睡剩余——due 是绝对墙钟时刻，两段睡眠拼同一目标，
    // 不提前呈现、不累积超睡）。睡满返回 true。
    bool sleepMsSliced(double total_ms);

    // 首帧停滞自证：本会话是否已经成功走过一次"取帧→渲染"。
    // 用它而不是"窗口是否已显示"，因为 那条兜底会把窗口提前亮出来——那时首帧还没到。
    bool first_frame_rendered_ = false;
    // 本次 load 的 interop 降级原因只报一次（同一源里可能还有多帧排队 CUDA 帧）
    bool interop_downgrade_logged_ = false;
    // 会话结局三布尔：渲染线程写、宿主在 start() 返回（thread join）
    // 后读。按"跨线程只读 ⇒ 原子只读快照"统一成 atomic<bool>，公开 getter 的
    // 返回类型与语义不变；first_frame_rendered_ 的两个写点不动（本轮硬约束）。
    std::atomic<bool> ffwd_stalled_{false};              // 本会话是否已判定首帧停摆
    std::atomic<bool> zero_presentation_{false};         // 自然播完却一帧没呈现（=失败，不是播完）
    // 渲染故障原因是**字符串**（不能原子化），写点只在
    // （渲染线程），读点是宿主 join 之后 ⇒ 与上面两布尔同一发布时序；留原位，
    // 由"start() 返回"这一 join 边界提供 happens-before，不引入锁/二次快照。
    std::string render_fault_reason_;        // 渲染后端故障原因（非空=已终止）
    // 音频端点丢失提示（audio_loss_reported_）与恢复调度
    // （audio_recover_next_ms_/audio_recover_backoff_）已随
    // maybeRecoverAudioDevice() 整套迁入 RenderLoopDriver（纯渲染线程私有）。
    bool start_alloc_failed_ = false;        // start() 因 AVPacket 分配失败退出
    bool ffwd_retry_used_ = false;           // main 回退前声明"这是第二次会话"（不随会话复位）
    // 上一帧的**编码尺寸**：字幕的排版空间必须跟着它走（渲染侧本来就每帧比这个，
    // 只有字幕坐标系是开播时 codecpar 里那一对 ⇒ 中途变尺寸时两边会分家）。
    int sub_coded_w_ = 0, sub_coded_h_ = 0;

    // ---- 位图字幕（PGS/VobSub 等内嵌图形字幕） ----
    // demux 线程解码进 track；渲染线程按当前时间取活动事件合成全屏 RGBA，
    // 经覆盖层 slot 3（全屏）叠加（文本字幕优先，同时存在时不叠加位图字幕）。
    void setupBitmapSubtitles();
    void teardownBitmapSubtitles();
    void resetBitmapSubtitleState();
    void handleBitmapSubtitlePacket(AVPacket* pkt);
    void composeBitmapSubtitleLayer();
    // 外挂 VobSub（.idx/.sub）：一次性解码成位图事件表；存在时独占位图层。
    // 作为统一字幕轨表中的最后一条虚拟轨（文本轨之后），activate=false 时
    // 仅注册不选中（addSubtitle）。
    bool loadExternalBitmapSubtitle(const std::string& idx_path, bool activate);
    void clearExternalBitmapSubtitle();
    // 内嵌文本字幕（容器内 SRT/ASS 等）：本地文件提取合成 ASS，作为统一字幕轨
    // 表末尾虚拟轨；默认仅在没有外挂字幕时选中。
    void setupEmbeddedTextSubtitles(const std::string& path);
    void clearEmbeddedTextSubtitle();
    bool embedded_text_loaded_ = false;
    bool embedded_text_selected_ = false;
    std::string embedded_text_ass_;
    std::string embedded_text_name_;
    std::unique_ptr<jishi::subtitle::BitmapSubtitleTrack> external_bitmap_track_;
    std::string external_bitmap_path_;
    bool external_bitmap_selected_ = false;  // 外挂 VobSub 是否为当前选中字幕轨
    bool bitmap_sub_canvas_ext_ = false;   // 画布缓存来自外挂位图（代际命名空间隔离）
    std::unique_ptr<jishi::subtitle::BitmapSubtitleDecoder> bitmap_sub_decoder_;
    int bitmap_sub_stream_ = -1;
    jishi::subtitle::BitmapSubtitleTrack bitmap_sub_track_;
    bool bitmap_sub_enabled_ = true;
    std::vector<uint8_t> bitmap_sub_canvas_;   // 渲染线程私有缓存（重合成用）
    uint64_t bitmap_sub_canvas_gen_ = 0;  // 已合成事件的 generation（0=无缓存）
    int bitmap_sub_canvas_w_ = 0;
    int bitmap_sub_canvas_h_ = 0;
    bool bitmap_sub_canvas_dirty_ = false;

    // 解码器本体与 GL 初始化并行完成，这里只做需要 renderer_ 的剩余接线
    bool initVideoDecoderRest(AVFormatContext* fmt_ctx);
    // 4K/2K 高级优化与 4K HEVC 硬解队列收紧（pipeline_setup.cpp）。
    void applyResolutionOptimizations(const AVCodecParameters* codecpar,
                                      int width, int height);
    bool initAudioDecoder(AVFormatContext* fmt_ctx);
    bool initRenderer(AVCodecParameters* codecpar);
    bool initSubtitleRenderer();

    // ---- 工具 ----
    static double clamp(double value, double min_val, double max_val);
    // keep_last_frame=true：seek 路径专用——last_video_frame_（renderOsdOnce 的
    // 视频底图）随 flush 保留，长按连发 seek 期间 osd_once 合成仍有"上一帧"
    // 可画（画面定格+控制栏跟手），不与黑/残影交替。
    void flush(bool keep_last_frame = false);
    // flush() 的分段（pipeline_seek.cpp，原样迁出）
    void clearQueuesForFlush(bool keep_last_frame);
    void resetFlushClockState();

    // ---- 组件 ----
    jishi::core::Demuxer demuxer_;
    jishi::core::Decoder video_decoder_;
    AudioDecoder audio_decoder_;
    AudioOutput audio_output_;
    SpectrumAnalyzer spectrum_;  // 音频输出旁路快照 + FFT 分析
    bool spectrum_enabled_ = false;  // MNP_SPECTRUM=1 或 config spectrum=1
    jishi::core::Synchronizer synchronizer_;
    jishi::render::Renderer renderer_;
    jishi::subtitle::SubtitleManager subtitle_manager_;
    jishi::render::SubtitleRenderer subtitle_renderer_;
    // control_bar_/seek_preview_/预览与轨道节流字段已收进
    // jishi::ui::ControlBarHost（ui/control_bar_host.{h,cpp}）；本类保留：
    // 播放列表宿主回调。
    // OSD 合成节流（bar_osd_once_ms_）随渲染主循环迁入
    // RenderLoopDriver（纯渲染线程私有）。
    jishi::ui::ControlBarHost control_host_;
    // paused_bar_drawn_（暂停路径绘制标记）已随暂停状态族迁
    // PlaybackPauseState 第②段（渲染线程私有）。
    PlaylistSourceFn playlist_source_;    // 宿主播放列表（标题/当前项）
    PlaylistSelectFn playlist_select_;    // 面板选中项 → 宿主切歌
    std::unique_ptr<jishi::control::PlayerController> controller_;
    // 【内核 API v1】mnp_ctl_get_state 的状态提供者桥（直读 controller）
    static int stateProviderThunk(void* user, const char* key,
                                  char* buf, size_t cap);

    // ---- 队列 ----
    std::unique_ptr<VideoFrameQueue> video_queue_;
    std::unique_ptr<AudioFrameQueue> audio_queue_;
    std::unique_ptr<jishi::audio::AudioPacketQueue> audio_packet_queue_;  // demux到音频解码的包队列

    // ---- 线程 ----
    std::thread demux_thread_;           // demux线程
    std::thread audio_decode_thread_;    // 音频解码线程
    // 停摆看门狗：渲染主循环心跳不动 ⇒ 落一行现场 + 写 minidump。
    // #63 的 1/105 停摆 200 次复跑都没再出现（当前上界 ≤3%），所以这里不是
    // “修一个已知根因”，而是把下一次挂起变成可诊断的证据（线程栈）。
    std::thread stall_watchdog_thread_;
    // 【stop 幂等】start() 收尾（渲染线程）与宿主 stop()（主线程）
    // 会并发调用 stop()；两边同时 join 同一个 watchdog thread 会抛
    // std::system_error（实测间歇 0xe06d7363）。这把锁 + 完成位让 stop 只做一次。
    std::mutex stop_mutex_;
    bool stop_done_ = false;
    // 【复审修复】停止意图闩：宿主可能在引擎线程进入 start() 之前就调 stop()，
    // 旧实现 start 无条件 running_=true ⇒ 停止被覆盖、join 永久挂起。
    bool stop_requested_ = false;
    // 同一管线二次 load：窗口/渲染器只建一次
    bool renderer_ready_ = false;
    bool ipc_started_ = false;
    std::atomic<bool> stall_watchdog_stop_{false};
    // render_heartbeat_ 的唯一写点是渲染主循环（驱动 ），
    // 按"渲染线程独占状态归驱动"迁入 RenderLoopDriver（原子读接口仍供
    // stallWatchdogLoop 跨线程只读）。

    // ---- 状态 ----
    std::atomic<bool> running_{false};
    std::atomic<bool> is_seeking_{false};
    std::atomic<bool> needs_repaint_{false};

    // 暂停/恢复状态族（paused_ /
    // paused_rendered_once_ / paused_seek_decode_one_ / paused_seek_frame_pending_ /
    // paused_last_* / paused_bar_drawn_ / eof_during_pause_ / audio_start_gate_ /
    // pause_wall_start_ / paused_media_time_ / paused_audio_elapsed_* /
    // paused_clock_epoch_）已集中到 pipeline/pause_state.h 的 PlaybackPauseState
    //（唯一归属点；跨线程原子 / 渲染线程私有 / 编排快照三段成文，388 原子口径
    // 原样随搬）；写点位置与线程拓扑零变化，cpp 经 pause_. 前缀触达。
    PlaybackPauseState pause_;
    std::atomic<double> last_sync_diff_{0.0};
    // 【解冻结·时钟停滞】渲染线程私有：上一帧同步判定时的音频时钟读数。
    // 欠载判据只看 aclock_underrun_ 不够——PCM 偶有一小段补齐时该位会被清，
    // 渲染线程于是又按冻结时钟去 Wait/Delay，实测把 2x 供数钉在 40fps（见 ②）。
    double last_sync_audio_clock_ = -1.0;
    std::atomic<long long> rendered_frames_{0};
    // 本场 start() 时的 rendered_frames_ 基线，只供 0 帧呈现判据按场求差。
    std::atomic<long long> rendered_frames_baseline_{0};
    // 【只读诊断指标】同步策略 DropOne/BatchDrop 丢帧总数（与 SYNCDBG drops 同口径，
    // 不随 SYNCDBG 的窗口计数复位；不含 seek 清队/重锚/直播 PTS 阶跃/联合起播窗/
    // interop 失败/解码 NONREF 跳帧等；实例生命周期累计，load/换台/stop 不复位）；
    // 供 IPC state drops / 诊断面板读取。
    std::atomic<long long> dropped_frames_{0};
    // 卡顿归因：渲染线程在统计窗口发现 dropped_frames_ 增长时按当时指标写入，
    // 查询线程只读原子码（StallCause 的整型值；0=none）。last_attributed_drops_
    // 仅渲染线程读写，用于识别本窗口是否发生了新的同步丢帧。
    std::atomic<int> stall_cause_{0};
    long long last_attributed_drops_ = 0;
    // 暂停路径重绘时 last_video_frame_ 为空的次数（门禁可观测面）
    std::atomic<long long> paused_base_missing_{0};

    std::atomic<bool> user_quit_{false};  // 同上：渲染线程写、宿主 join 后读 ⇒ 原子只读快照
    std::atomic<bool> signal_quit_{false};  // 【信号收尾】退出由 SIGINT/SIGTERM 触发
    std::atomic<bool> eof_reached_{false};
    std::atomic<bool> external_gl_interop_{false};  // 宿主 GL sink 已切零拷贝
    // just_seeked_to_eof_/reached_eof_by_seek_ 已迁入
    // SeekCoordinator（原子化；demux 写点与渲染读点随迁）。
    int volume_ = 100;
    // seek 请求/intent 记账、trim 区间、
    // 音画门控判定状态族（seek_target_time_ / seek_intent_time_ / just_seeked_ /
    // seek_anchor_gen_ / seek_trim_* / seek_exact_target_ /
    // seek_audio_decide_* / seek_landing_known_ / seek_request_ms_）已整体
    // 迁 SeekCoordinator（pipeline/seek_coordinator.h）：类型与 memory_order
    // 原样随搬，执行位置与线程拓扑零变化；pure 状态迁移（postRequest /
    // takePendingRequest / armTrimRegion / decideTrimBudget 等）见该类。
    // seek → 控制栏点亮的请求化通道已收进 ControlBarHost
    //（controlbar_seek_notify_/target_ 及可见性/显示时间快照随迁）；
    // seek() 调 control_host_.noteSeekRequested()，渲染线程 tick 消费。
    // 音频锚点家族是跨线程的单标量快照（音频解码线程写、
    // 渲染/解复用线程读；无跨字段不变量），用 atomic 而非加锁：门控/超时
    // 判定每次只依赖其中一两个标量，混序读到"旧时间戳+新 PTS"最多晚/早
    // 一拍，属于既有超时判据可容忍的瞬态；加锁反而会在解码/呈现热路径上
    // 引入竞争，且容易与 seek 的队列锁形成锁序问题。
    std::atomic<double> first_audio_pts_{AV_NOPTS_VALUE};
    // 视频基线族同样跨线程：音频解码线程建立锚点时会清它，渲染线程会做
    // `+=` 修正；用原子消除数据竞争（不加锁，读多写少，无跨字段不变量）。
    std::atomic<int64_t> first_video_pts_{AV_NOPTS_VALUE};
    std::atomic<bool> video_baseline_has_audio_{false};  // 视频时间轴锚定时音频锚点是否已建立（媒体对齐锚定为 true）
    std::atomic<int> video_wait_audio_frames_{0};        // 等待音频锚点建立期间已直接渲染的帧数
    // 【冷启动优化】首帧锚点的"等音频"上限改为时间制（默认 300ms）。
    // 原判据是"等满 30 帧"——帧数制在高帧率片源上过短、低帧率上过长
    // （24fps≈1.25s、30fps≈1s），实测占冷启动总耗时的一半（2991ms 中的 ~1490ms）。
    std::chrono::steady_clock::time_point anchor_wait_start_{};
    bool anchor_wait_started_ = false;
    int anchor_wait_budget_ms_ = 300;        // MNP_ANCHOR_WAIT_MS 可覆盖（0=立即 video-led）

    // 首帧锚点"等音频"是否已超时间预算（冷启动优化；未开始等待=未超时）
    bool anchorWaitExceeded() {
        if (!anchor_wait_started_) return false;
        const auto waited = std::chrono::steady_clock::now() - anchor_wait_start_;
        return std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()
               >= anchor_wait_budget_ms_;
    }
    // 立即渲染请求已迁入 RenderLoopDriver（atomic，任意线程
    // post）；本入口保持公开、只转发，语义不变（下一圈 renderOsdOnce）。

    // 【音画同步】音频随首帧启动门控：音频时钟与音频输出统一推迟到
    // 第一个视频帧渲染时启动（内容同时起步，消除启动期音画偏斜）。
    // 音频解码线程在门控期间只往环形缓冲写（不时钟、不播放）；
    // 首帧渲染 / 视频超时(1.5s) / seek 后 三者之一释放门控。
    // 音频门控的跨线程快照统一由 AudioGateState 持有；写线程与内存序保持不变。
    AudioGateState audio_gate_;
    bool f6_pin_release_ = true;
    bool a2_lead_fix_ = true;
    bool gate_ref_fix_ = true;
    // 【修复】启动类 OSD 首帧后显示（一次性）；▶ 时间文本在 load 时生成
    bool startup_osd_shown_ = false;
    std::string startup_time_osd_;
    // 跨线程裸 long long 改原子（388 同族漏网字段）：demux 线程
    //（flush/executeSeek 置 0）与渲染线程（markStartupFrameReady 置非零、
    // wallMediaClock/demuxLoop 读）并发访问，TSan 实测报告（基线即有，389b 的
    // 主循环 renderOsdOnce 扩大了暴露窗口）。
    std::atomic<long long> demux_wall_origin_ms_{0};   // demux 节流墙钟回退原点（首帧基线锚定时刻）
    bool pace_anchor_locked_ = false;        // pacer anchor 是否已锁到 vblank 网格
    double present_vt_ = 0.0;                // 本帧相对视频时刻（presentGpu 配对用）
    // 上一帧参与同步判定的原始 PTS（直播 PTS 不连续检测）。渲染线程
    // 读写，flush/换台由 demux 线程置无效（原子，避免跨线程数据竞争）。
    std::atomic<int64_t> last_sync_frame_pts_{AV_NOPTS_VALUE};
    // 最近一次"已对齐呈现"（|diff|≤0.15s）时的内容配对偏移
    // = 音频内容PTS(anchor+mediaClock) − 上屏帧PTS。渲染线程维护；
    // 跳变快进用它把新帧内容映射回音频坐标（解码断档期间音频多走的
    // 秒数不会污染目标值）。换台随会话失效。
    std::atomic<double> sync_pair_offset_{0.0};
    std::atomic<long long> sync_pair_ms_{0};

    // ---- 【冷启动对齐】首帧呈现后释放音频门控 ----
    void markStartupFrameReady();       // 揭示窗口/OSD/媒体钟（幂等，不含音频）
    void requestAudioGateReleaseAfterPresent();
    void releaseAudioGateAfterFirstPresent();
    // 门控释放分段（audio_gate.cpp，原样迁出）
    bool audioGateReleaseBlocked();              // true=保持门控
    bool deferLiveAudioToVideoBaseline();        // true=已延后（裁前缀重布防）
    void startAudioAtAnchor(double anchor_pts, double start_video_rel, double landing);
    void startAudioOutputAndRebase();
    // 门控看门狗（demux 线程每圈调用）：播放态门控超过
    // 1500ms 未释放时强制按落点起播，参数与既有 exact 预算一致。
    void maybeForceAudioGateStart();
    // 看门狗强制放行分段（audio_gate.cpp，原样迁出）
    double selectWatchdogAnchor(double landing);
    bool startWatchdogAudio(double anchor, double landing, long long now, long long arm);
    // 渲染循环每圈调用：headless 模式等宿主回报"已呈现"后才放行音频门控
    void maybeReleaseHeadlessAudioGate() override;   // 经 ILoopServices
    // 【乱序长按验收】MNP_OBS=1 时每 500ms 的只读快照（默认关）
    void acceptanceTick() override;
    // 【音画同步独立指标】MNP_AVSYNC_TRACE=1 时每 100ms 一行 [Sync] av.drift：
    // av.drift = 上屏帧 PTS − 音频当前播放位置（媒体钟）。只观测，不参与决策。
    void avSyncTick() override;
    // 【拖动静音】拖动结束/门控起播后恢复 PCM 增益（见 endScrubMute）
    void scrubAudioTick() override;
    // 【联合起播】渲染循环每圈调用：松手结算仍在途时返回 true（本圈不取帧，
    // 保留当前画面）；结算完成/超时后撤防并置 joint_release_pending_，由下一次
    // 成功呈现释放音频门控。
    bool jointPresentHoldTick();
    // 联合起播分段（render_frame_present.cpp，原样迁出）
    bool disarmJointPresentIfPaused();
    bool cancelJointPresentIfNewRequest();
    bool timeoutJointPresent(long long elapsed, bool settle_done, long long budget_ms);
    bool releaseJointPresentIfReady(bool settle_dropped, bool landing_ready,
                                    bool seek_running, long long elapsed,
                                    uint64_t cur_gen, bool settle_done);

    // ---- 【修复】统一参考时钟（音频未启动时墙钟回退，原点=首帧基线） ----
    double wallMediaClock() const;
    double mediaClock() const;
    // 设备时钟停走守卫（sync_policy.cpp，原样迁出）
    double audioClockWithStallGuard(double rel) const;
    // 变速分段（playback_lifecycle.cpp，原样迁出）
    bool rejectLiveSpeedChange(double speed);
    void reanchorAfterSpeedChange(double abs_before);

    // ---- 去隔行（blend 线性混合，interlaced_frame 自动检测） ----
    void deinterlaceBlendFrame(AVFrame* frame);
    // deinterlaceBlendFrame 的分段（render_frame_present.cpp，原样迁出）
    bool deintSkipUnsupportedFrame(AVFrame* f);
    void blendDeinterlacePlanes(AVFrame* f, const AVPixFmtDescriptor* desc, int step);
    // 【解码路径可观测】首帧/路径变化时打一行"解码/帧位置/传输/渲染/适配器"结论
    void logDecodePathOnce(const AVFrame* f);
    // logDecodePathOnce 的分段（decode_diag.cpp，原样迁出）
    const char* decodeRenderDesc(bool gpu_render, int sink_state);
    std::string resolveDecodeAdapter(bool gpu_render, bool have_host,
                                     const std::string& host_name, bool hwdec,
                                     bool* from_gl);
    void logDecodePathConclusion(bool first, bool hw_used, bool frame_on_gpu,
                                 const std::string& dec_desc, const char* xfer,
                                 const char* render, const std::string& adapter,
                                 bool adapter_from_gl);
    // HW 表面池收紧与容量账（decode_diag.cpp，原样迁出）。
    void logHwSurfaceAccounting(const AVFrame* f, bool hw_used);
    bool decode_path_logged_ = false;
    int decode_path_sig_ = -1;   // 上次报告时的路径签名（变化才重报）
    std::atomic<int> external_sink_state_{0};  // 0=未决 1=零拷贝 2=CPU 上传
    mutable std::mutex host_gl_name_mutex_;
    std::string host_gl_renderer_;
    bool hostGlRendererName(std::string& out) const;
    int deint_mode_ = 1;        // MNP_DEINT: 0=off 1=blend（默认）
    bool deint_logged_ = false;

    // ---- 低延迟模式（MNP_LOWLAT=1：小队列+禁预取+跳环路滤波） ----
    bool lowlat_ = false;
    // 渲染直通：低延迟模式跳过字幕/OSD/进度条/频谱合成层
    // （MNP_LOWLAT_OSD=1 保留合成层）
    bool lowlat_passthrough_ = false;

    // ---- 跨进程控制通道（MNP_IPC_PORT / MNP_IPC_SOCK 启用，默认关） ----
    jishi::control::IpcServer ipc_;
    // 实时状态导出节流（ipc_state_ms_）随渲染主循环迁入
    // RenderLoopDriver（纯渲染线程私有）。

    // ---- 可抛弃 IO worker（阻塞读独立线程，seek 停车握手/抛弃） ----
    // 【复审修复】shared_ptr：abandon 的 detached 线程持有引用，活到线程退出
    std::shared_ptr<jishi::pipeline::IoWorker> io_worker_;
    bool io_worker_wanted_ = false;  // MNP_IOWORKER=0 关闭（启动期决定）
    bool io_worker_active_ = false;  // 运行时：worker 线程是否在岗（抛弃后置 false）

    // ---- 网络韧性（网络源连续读失败 → 重连） ----
    void reconnectLiveStream();
    // 直播/重连分段（live_reconnect.cpp，原样迁出）
    bool parkIoWorkerForReopen();
    bool reopenAndInitDecoders(const std::string& url);
    void resetAfterReopen(bool worker_was_active);
    void beginReconnectRound(long long now_ms);
    bool abortReconnectIfExhausted(long long now_ms);
    void logReconnectAttempt(bool reparse_hls);
    void onReconnectSucceeded(long long now_ms, double abs_before);
    bool buildAbrOpenTarget(int target, const jishi::pipeline::HlsVariant& v,
                            const char* abr_src, std::string* open_target);
    void onAbrSwitchSucceeded(int target, const std::string& open_target, bool up,
                              double abs_before, const jishi::pipeline::HlsVariant& v);
    // 直播重连分段（live_reconnect.cpp，原样迁出）
    bool reconnectProbeGate(bool can_reparse_hls, bool reparse_hls, long long now_ms);
    bool reparseHlsBeforeReconnect(bool reparse_hls);
    std::string source_url_;
    bool is_network_source_ = false;
    // 【架构债抽取】读失败节流 + 重连预算已迁入 NetworkResilience（纯逻辑、可单测）。
    // 这里只保留"执行侧"需要的续播目标；判定状态一律问 net_。
    jishi::pipeline::NetworkResilience net_;
    // 断流重连日志聚合（只被 demux 线程访问，无需加锁）：
    // 同一目标/同一原因连续失败只打首条，之后每 30s 一条摘要（suppressed=N），
    // 原因变化/开始真实重连/恢复/放弃时立即打——避免断网时每秒刷一行。
    struct ReconnectLog {
        bool active = false;            // 一轮断流进行中
        bool gave_up = false;           // 已输出放弃行（防重复）
        long long start_ms = 0;         // 本轮首个重连事件时刻（单调时钟）
        long long last_summary_ms = 0;  // 上次输出等待行的时刻
        int probe_fail = 0;             // 本轮 TCP 预探测失败次数（不消耗重连预算）
        int suppressed = 0;             // 被聚合掉的同类重复行数
        std::string last_reason;        // 上次输出的失败原因（变化即输出）
        std::string last_host;          // 上次输出的探测目标（回源切换也算状态变化）
        int last_port = 0;
        long long last_probe_ms = 0;    // 上次真实 TCP 探测时刻（最小探测间隔用）
    };
    ReconnectLog rlog_;
    // TCP 预探测最小间隔（ms）：构造期从 MNP_PROBE_MIN_INTERVAL_MS 读一次，
    // 断流热路径只读本成员；0 = 关闭限频，语义与旧实现一致。
    int probe_min_interval_ms_ = 500;
    // 本轮连续读失败的起点（单调时钟 ms；成功读即清零）。
    // 用于 outage_ms = 真实断流总时长，而不是"从首次重连触发算起"（后者会
    // 少算 2~8s 的失败累积期）。
    long long first_read_fail_ms_ = 0;
    // 【架构债抽取】同步帧决策（跳变重锚定/分类/丢帧判停）+ FPS 统计窗
    jishi::pipeline::FrameScheduler fsched_;
    double reconnect_resume_pos_ = 0.0;  // 本轮断线的 VOD 续播目标

    // ---- HLS/DASH ABR 自适应（master playlist 多码率 variant） ----
    // flush→close→open(url)→重建解码器→时钟重锚（重连/ABR 切档共用 reopen 链）
    bool reopenAndRebuild(const std::string& url);
    void abrTick(double stall_ratio);           // 5s 窗口结算 + 切档执行
    void switchHlsVariant(int target, bool up); // 借 reopen 链切 variant（VOD 续播/直播回边缘）
    std::vector<jishi::pipeline::HlsVariant> hls_variants_;  // master 全部档位（解析后绝对 URL）
    std::string hls_open_url_;      // 当前实际打开的 URL（variant 媒体清单；空=非 master）
    // 当前 variant 失效后，下一轮重连先回原始 master 重新解析；健康时不回源。
    bool reconnect_reparse_hls_ = false;
    int hls_cur_ = -1;              // 当前档位下标
    bool hls_active_ = false;       // master 解析成功（≥2 档）
    // ---- DASH ABR（复用 hls_variants_/abr_/reopen 链） ----
    bool hls_is_dash_ = false;      // DASH 接管中（hls_variants_ 存视频 Representation）
    std::vector<jishi::pipeline::DashRep> dash_reps_;  // 视频档（含原文区间，供改写删除）
    std::string dash_mpd_body_;     // 原始 manifest 缓存（切档改写零网络依赖）
    std::string dash_mpd_path_;     // 本实例唯一的改写 MPD 路径
    bool abr_enabled_ = true;       // MNP_ABR=0 关闭运行期切档（初始选档仍生效）
    jishi::pipeline::HlsAbr abr_;   // 决策状态机（纯逻辑，可单测）
    // 【架构债抽取】5s 窗口累计与结算判定已迁入 net_（abrAccumulate）

    // ---- 网络无进展看门狗（拒绝型长断连可感知化） ----
    void networkWatchdogTick() override;   // 渲染循环每轮调用；判定委托 net_.watchdogTick()

    // ---- 播放进度持久化（3s 节流落盘；同文件自动续播） ----
    double resume_position_ = 0.0;  // 宿主给的起始位置（>0 时首帧呈现后 seek）
    std::string startup_notice_;    // 启动提示（异常退出恢复等）
    // 跨线程读：渲染/控制/解码线程都会读它，而写来自
    // executeSeek / setSpeed / 设备重建。普通 double 的读改写并发会让两个
    // 线程看到不同的"当前偏移"（诊断日志里 L132/L133 紧邻两拍 offset 不一致
    // 即此竞争）。改原子后单个读要么见旧值要么见新值，不再撕裂。
    std::atomic<double> clock_offset_{0.0};   // 【修复】seek 后媒体时间锚（绝对位置：
                                              // flush 重锚 first_video_pts_ + 时钟归零后，
                                              // 时钟只计 seek 后经过时间，需加回目标位置）
    // 本次 executeSeek 的请求目标令牌（-1 = 无）。adoptSeekLandingClock 用它
    // 做 delta 校正：活的 seek_target_time_ 可能已被下一次连击 seek 改写，拿它对
    // 旧落点算 delta 会把两个 seek 混在一起；而且旧实现还把 landing 回写到
    // seek_target_time_，污染了"请求目标"这一语义（进度条/门禁都读它）。
    std::atomic<double> seek_landing_target_{-1.0};

    // ---- 音频设备时钟停走守卫 ----
    // 设备欠载（Pulse 40ms 目标缓冲被掏空、WSLg 调度抖动）或暂停恢复瞬间，
    // "已交付样本"可以几秒不推进；而视频调度把 diff>0 读成"未到期，等音频"，
    // 每帧等满 stall 逃逸(0.8s) ⇒ 恢复播放后 2~3 秒无声无画（实测用户现场
    // write cb 20ms/0.33s、audio_time 0.03/0.33s）。判据只看"采样时刻前进"，
    // 与平台/后端无关；设备真推进即回设备时钟。跨线程只写原子量，
    // 竞争最坏是一帧抖动。
    PlaybackClockState aclk_;

    // ---- 流信息 ----
    int video_stream_index_ = -1;
    std::atomic<int> audio_stream_index_{-1};  // demux 线程分发依据，切轨跨线程改
    std::atomic<bool> v_pending_clear_req_{false};  // reopen 失败后清旧档暂存包
    AVRational time_base_ = {0, 1};

    // ---- 暂停渲染 ----
    // 【复审修复】last_video_frame_ 会被 demux 线程（flush/seek）与渲染线程同时
    // 触碰：所有权、释放、渲染全部经这把锁；渲染时在锁内取一份引用再放开，
    // 实时路径不持锁做 GPU 工作。
    std::mutex last_frame_mu_;
    AVFrame* last_video_frame_ = nullptr;
    bool first_pause_rendered_ = false;

    // 窗口几何覆盖（--width/--height 或配置文件；0=跟随视频尺寸）
    int window_width_ = 0;
    int window_height_ = 0;
    // 窗口逻辑尺寸（Resize 事件给的值，用于鼠标坐标换算）；
    // 覆盖层布局坐标系已改为 drawable，两者在 Win32/X11 上相同，SDL HiDPI 下不同。
    int window_logical_w_ = 0;
    // D3D11VA 静态表面池容量：消费端卡顿（拖窗口/暂停）时输出队列
    // 不能超过池的余额，否则 FFmpeg 报 Static surface pool size exceeded。
    int hw_pool_cap_applied_ = -1;
    int window_logical_h_ = 0;
    // 把覆盖层布局坐标系同步到当前 drawable（窗口缩放/最大化/首帧）。
    void syncOverlayLayoutToDrawable();

    // ---- MPV 风格智能 Seek ----
    // pause_wall_start_ / paused_media_time_ / paused_audio_elapsed_ /
    // paused_audio_elapsed_valid_ / paused_clock_epoch_ 已随暂停状态族迁
    // PlaybackPauseState（pipeline/pause_state.h 第③段）。
    // clock_epoch_ 被渲染线程（恢复路径读比较，acquire）与 demux/渲染
    // 线程（seek/变速/重开 fetch_add）并发访问 ⇒ 原子化。
    // paused_clock_epoch_ 是渲染线程私有快照，保持普通字段（现随迁 pause_state.h）。
    std::atomic<uint64_t> clock_epoch_{0};
    bool is_live_stream_ = false;
    static constexpr double SEEK_THRESHOLD = 5.0;
    double seek_audio_offset_ = 0.0;
    bool just_did_smart_seek_ = false;

    // ---- 回调 ----
    RenderCallback render_cb_;

    // ---- 高级优化模块 ----
    std::unique_ptr<jishi::core::DecodePredictor> decode_predictor_;

    // ---- 性能统计（顶栏 OSD）----
    std::atomic<bool> stats_enabled_{false};  // 默认隐藏；i 键切换，MNP_STATS=1 启动显示
    bool stats_env_applied_ = false;          // 环境初值只应用一次，换台不覆盖运行期切换
    std::mutex stats_text_mu_;
    std::string last_stats_text_;             // 上次结算的统计文本，切回显示时立即复用
    // 【架构债抽取】窗口累计/结算已迁入 FrameScheduler::StatsWindow（可单测）
    jishi::pipeline::FrameScheduler::StatsWindow stats_win_;
    std::atomic<double> stats_fps_{0.0};   // 渲染线程写、demux 线程读（帧时长回退）
    // 最近一次"确定上屏"的墙钟毫秒（渲染线程读写）：tickUiMain 用它区分
    // "正常帧间空窗"与"真的没有帧"，避免空窗里多做一次整屏 OSD pass。
    std::atomic<long long> last_present_wall_ms_{0};
    std::atomic<int64_t> demux_buffered_pts_{AV_NOPTS_VALUE};  // demux 已解出的最后视频帧 PTS（进度条缓冲终点）
    // 【切台/起播关键帧门】新会话从 HLS 直播沿进入时，首个视频包常落在
    // 半 GOP 上：HEVC 参考帧缺失会刷 "Could not find ref with POC" /
    // "Error constructing the frame RPS"（两条帧线程上下文交替报，看起来
    // 像两个解码器，其实是 FFmpeg 每帧线程各有一个 AVCodecContext）。
    // 新会话先跳到第一个关键帧再喂解码器；最多等 600 包，超过则放行并留一行
    // warn（不能为了等 IDR 把整场卡死）。只有 demux 线程读写。
    bool video_wait_key_ = false;
    int video_skip_pkts_ = 0;
    int64_t video_wait_key_start_ms_ = 0;
    // 【直播 PTS 断续重同步】demux 层跟踪上一视频包 DTS（demux 线程私有，
    // 与 video_decoder_.decode 同线程）：包级 DTS 步长超阈值 = 时间轴断了
    // （源侧 re-baseline / 长暂停后追直播沿，实测 +19/+30/+49s）。处置 =
    // flush 解码器 + 重新武装关键帧门，杜绝孤儿 GOP 错误解码
    //（"Could not find ref with POC" 以 ~65ms/帧拖垮 demux → 音视频双断供）。
    int64_t demux_last_video_dts_ = AV_NOPTS_VALUE;
    bool advanced_optimization_enabled_ = false;
    bool is_4k_resolution_ = false;
    // 【嵌入式前端·窗口自适应】load 时确定的视频源尺寸（headless 无渲染器，
    // 故不能从 renderer_ 取；见 getVideoWidth/Height 注释）
    int video_src_w_ = 0;
    int video_src_h_ = 0;
    std::atomic<size_t> queue_capacity_target_{0};  // 性能等级驱动的当前队列容量目标
    std::atomic<size_t> queue_capacity_max_{30};    // 容量调整上限（NVDEC 4K=8，防 DPB 竞争）
    // 【MEM】软解 4K 10bit 队列收紧（MNP_SW_PREFILL，默认 5 帧，0=关）：
    // FFmpeg 帧线程池只涨不缩，队列峰值 = 池永久驻留，故收紧容量即收紧常驻内存。
    int  sw_prefill_cap_ = 0;
    int perf_tune_counter_ = 0;         // 调优节流计数（每 120 帧一次）

    // ---- 播放控制状态 ----
    // 倍速是跨线程单标量：setSpeed 写，throttleClock/wallMediaClock/
    // demux 步进节流/渲染端同步读（demux、音频、渲染线程）。用 atomic 而非加锁：
    // 读侧只是一个乘法因子，混序读到上一拍倍速属于既有节流/同步判据可容忍的
    // 瞬态。原 `demux_pace_speed_` 原子镜像（解冻结-3）随本修复删除，同一真值
    // 不再保留两份。
    std::atomic<double> speed_{1.0};    // 倍速（媒体时间 = 墙钟音频时钟 × speed）
    std::atomic<double> audio_delay_sec_{0.0};  // 音频延迟补偿（秒；正=音频延后）
    // display-tempo：音频实际重采样倍率（媒体时间还要再乘它）。
    // 只有音频在播时才有意义；无音频/未开启时为 1.0，墙钟回退分支不乘。
    // 换轨后的实际 tempo 由音频线程写入、渲染线程读取
    std::atomic<double> display_tempo_{1.0};
    // 音轨切换请求：解码器重建必须在 audioDecodeLoop 线程执行
    //（旧实现从渲染线程 init，与音频线程的 avcodec 收发并发 ⇒ 噪声/卡死）
    std::atomic<int> audio_switch_req_{-1};
    // reopen/ABR/重连后音频解码器重建请求（demux 线程投递，音频线程执行并握手）。
    // 超时/停止时由请求方取消 pending；done_seq 标识每次请求的完成结果。
    static constexpr int kAudioReinitNoTrack = -2;  // 音频重建请求：新会话无音轨
    std::mutex audio_reinit_mu_;
    std::condition_variable audio_reinit_cv_;
    int audio_reinit_stream_ = -1;
    bool audio_reinit_pending_ = false;
    bool audio_reinit_ok_ = false;
    uint64_t audio_reinit_req_seq_ = 0;
    uint64_t audio_reinit_done_seq_ = 0;
    int audio_out_rate_ = 0;          // 设备输出采样率（换轨用 swr 转换到它）
    bool fullscreen_ = false;
    // 【全屏光标自动隐藏】渲染线程私有（handleEvents 写、tickUiMain 读）
    long long ui_last_input_ms_ = 0;      // 最近一次键鼠输入（空闲计时基准）
    bool cursor_visible_applied_ = true;  // 已下发到窗口的光标可见性（幂等去重）
    // fullscreen_ 是 toggle 请求的期望态（WM 可能拒绝）；光标自动隐藏看实际态，
    // fullscreen_=true 时按 kFullscreenProbeIntervalMs 节流刷新缓存。
    bool window_fullscreen_actual_ = false;
    long long window_fullscreen_poll_ms_ = 0;
    std::atomic<bool> screenshot_pending_{false};   // 截图请求（swap 前消费）
    std::atomic<int> screenshot_fmt_{0};            // 0=ppm 1=png 2=jpg
    std::atomic<bool> screenshot_no_overlay_{false}; // true=仅视频，不含字幕/OSD/控制栏
    PlaylistCommandOps playlist_ops_;   // 播放列表运行时操作槽（main 注入；构造后设置一次）
    bool ab_active_ = false;            // A-B 已设 A 点
    bool ab_has_b_ = false;             // A-B 已设 B 点（循环中）
    double ab_a_ = 0.0;
    double ab_b_ = 0.0;
    bool frame_step_pending_ = false;   // 帧步进请求

    // ---- 插件系统与遥测 ----
    jishi::core::plugin::PluginManager* plugins_ = nullptr;  // main 持有，非拥有
    std::string plugin_media_path_;     // 当前媒体路径（load 时记录，遥测导出）
    long long plugin_tick_ms_ = 0;      // TICK 1s 节流锚
    jishi::core::Telemetry telemetry_;  // MNP_TELEMETRY=1 启用（构造读 env）
    void dispatchPluginEvent(int ev, double arg, const char* str);  // 判空广播
    void tickPlugins() override;        // 渲染循环每轮调用（内部 1s 节流）

    // ---- 【缺陷修复】SEEK 请求化（连续快进/快退键崩溃根治） ----
    // 旧实现：渲染线程同步调 demuxer_.seek（av_seek_frame）+ flush
    // （audio_decoder_.flush），与 demuxLoop 的 av_read_frame / audioDecodeLoop
    // 的 avcodec 收发并发访问同一 AVFormatContext/AVCodecContext = 数据竞争
    // （is_seeking_ 只能让循环下一轮停手，已进入的调用不中断）→ 连续快速
    // 敲击左右键必撞窗口崩溃。现渲染线程只投递请求，demuxLoop 循环顶部
    // 单线程消费执行；连击合并（新请求覆盖 pending target）。
    // settle=true：松手结算——强制精确模式并放宽追赶预算，
    // 把落点从关键帧 K 补到累积目标 T；其余调用点保持默认（行为不变）。
    void executeSeek(double target_pts, bool settle = false);   // demuxLoop 内执行
    // executeSeek 分段（pipeline_seek.cpp，原样迁出）
    bool trySkipRedundantSettle(double target_pts, bool settle);   // 落点重合直接收口
    bool prepareSeekExecution(double target_pts, bool settle);     // 布防/裁剪/取证
    void finishSeekExecution(double target_pts, bool was_paused);  // 清场/门控/记账
    // 连击消费节流（demux 线程私有，读写都在 demuxLoop）：
    // seek_landing_out_——上次 executeSeek 后是否已有落点帧入队；未产出前
    // 推迟消费新请求（攒请求攒落点，节拍=落点帧产出周期，保证每个执行节拍
    // 必有一帧上屏——12s 真实节奏实测：无节流时 4K HEVC 的 K 帧永远解不完
    // 即被下一拍 flush，队列 5s+ 恒空、画面完全定格）。
    // seek_exec_ms_——上次 executeSeek 完成时刻；兜底：落点帧 500ms 未产出
    // 强制消费（坏流/纯音频防死锁，保护性上限不改正常路径）。
    bool seek_landing_out_ = true;
    long long seek_exec_ms_ = 0;
    // ---- 【seek 分段取证】MNP_SEEK_PROF=1 ----
    // 一次 seek 的墙钟分段（毫秒，CLOCK_MONOTONIC），只为定位"哪一段慢"：
    //   req(投递) → consume(demux 线程收到请求) → aseek(av_seek_frame 返回)
    //   → flush(视频已刷、时钟已重锚) → firstdec(seek 后首个解码帧返回=关键帧 K)
    //   → landing(落点帧通过 trim) → push(入队) → pop(渲染线程取走)
    //   → present(swap 返回=已上屏)
    // 未设 MNP_SEEK_PROF 时各写点只是一次 bool 判断；设了也只多几次原子写，
    // 不改任何控制流（取证版与修复版可同源对比）。
    struct SeekProfTimes {
        std::atomic<long long> req_ms{0};
        std::atomic<long long> consume_ms{0};
        std::atomic<long long> aseek_ms{0};
        std::atomic<long long> flush_ms{0};
        std::atomic<long long> firstdec_ms{0};
        std::atomic<long long> landing_ms{0};
        std::atomic<long long> push_ms{0};
        std::atomic<long long> pop_ms{0};
        std::atomic<long long> ready_ms{0};    // 同步策略已放行（可开始合成）
        std::atomic<long long> preswap_ms{0};  // 合成完成、即将 swap
        // ready->preswap 内部再拆：视频上传/绘制 vs 字幕合成
        std::atomic<long long> render_us{0};
        std::atomic<long long> sub_us{0};
        std::atomic<double> target{0.0};
        std::atomic<double> landing_pts{-1.0};
        // trim 段内部再拆：读包（IoWorker+lavf）与解码（avcodec receive）各占多少
        std::atomic<long long> trim_read_us{0};
        std::atomic<long long> trim_decode_us{0};
        std::atomic<int> trim_pkts{0};
        std::atomic<int> trim_frames{0};
        // 被 skip_frame 丢弃的包（未出帧）的解码调用耗时/次数：
        // 与 trim_dec 分开才能判断尾段是"真解码"还是"跳帧仍要付的解析成本"
        std::atomic<long long> trim_dec_nf_us{0};
        std::atomic<int> trim_nf_calls{0};
        // 【控制面取证】consume->aseek 内部再拆：IO 停车握手、停车
        // 前 prologue、av_seek_frame 调用本身各占多少；req_phase=请求被看见时
        // demux 线程上一段正在做什么（见 kDemuxPhase*，用于 req->consume 归因）
        std::atomic<long long> park0_us{0};
        std::atomic<long long> park1_us{0};
        std::atomic<long long> aseek0_us{0};
        std::atomic<int> req_phase{-1};   // 请求被消费时 demux 线程所在阶段
        std::atomic<int> post_phase{-1};  // 请求投递那一刻 demux 线程所在阶段
        // trim 期间 IoWorker 是否供不上（pop 超时次数；>0 才说明预读真的空转）
        std::atomic<int> trim_pop_timeouts{0};
        std::atomic<uint64_t> seq{0};
    };
    // demux 线程当前所处的阶段（只在本线程写；seek 请求到达时由消费点取样）。
    // 取值不是"精确状态机"，只用于把 req->consume 的等待归因到某个阻塞点。
    enum DemuxPhase {
        kDemuxPhaseOther = 0,
        kDemuxPhasePop = 1,          // 等 IoWorker 交包 / 直读 lavf
        kDemuxPhaseDecode = 2,       // 视频解码
        kDemuxPhaseThrottleSleep = 3,// 等音频时钟推进（每 tick 10ms）
        kDemuxPhasePaceSleep = 4,    // 实时速率节制（≤5ms 片）
        kDemuxPhaseAudioPush = 5,    // 音频包背压
        kDemuxPhaseSeekExec = 6,     // 正在执行上一拍 seek
        kDemuxPhaseVideoPush = 7,    // 视频帧队列满时的 push 背压
    };
    std::atomic<int> demux_phase_{kDemuxPhaseOther};
    // 【seek 时序台账】每个 seek 世代只记一次"首帧解码"（demux 线程私有）
    uint64_t trace_decode_gen_ = ~0ull;
    // 【seek 时序台账】落点呈现后继续记录 N 帧同步判决（渲染线程私有）
    int trace_sync_left_ = 0;
    // 音频钟"无效→有效"的时刻（渲染线程私有）：恢复 ≤300ms 内不追墙钟
    bool aclk_was_valid_ = false;
    long long aclk_valid_since_ms_ = 0;
    // 音频裁剪确认的世代（音频解码线程私有；每代只确认一次）
    uint64_t audio_ack_gen_ = ~0ull;
    // 【音画同步独立指标】av.drift 采样节流锚（渲染线程私有，100ms）
    long long avsync_last_ms_ = 0;
    // 【拖动静音】拖动期 PCM 增益目标（seek 置真；连击窗结束/门控起播清假）
    std::atomic<bool> scrub_mute_on_{false};
    // 【联合起播】松手时刻与本次结算的请求序号快照（0=未布防）。
    // 布防只记"哪一拍松手"；是否真的保持由渲染循环按"结算仍是最新事件"判定，
    // X11 自动重复产生的伪 KeyUp 会被随后的 KeyDown（序号前移）作废。
    std::atomic<long long> joint_present_arm_ms_{0};
    std::atomic<uint64_t> joint_arm_settle_seq_{0};
    std::atomic<uint64_t> joint_arm_done_count_{0};
    std::atomic<uint64_t> joint_arm_gen_{0};
    // 【联合起播·测试开关】MNP_JOINT_PRESENT=0 关闭 hold（登记 TEST_HOOKS）
    bool joint_present_enabled_ = true;
    // 撤防后等“下一次成功呈现”放行音频。渲染线程私有写。
    std::atomic<bool> joint_release_pending_{false};
    // 保持期间照常弹帧但普通帧不上屏（排空队列，避免 demux 被背压卡在 push 上
    // 导致 settle 决策/精确 seek 到不了消费点）；落点帧暂存到这里，撤防时放回
    // 队首由呈现路径统一处理，呈现成功后再释放音频门控。渲染线程私有。
    std::atomic<bool> joint_drop_frames_{false};
    AVFrame* joint_held_frame_ = nullptr;
    uint64_t joint_held_gen_ = 0;
    uint64_t joint_held_epoch_ = 0;
    long long joint_hold_log_ms_ = 0;        // joint.hold 打印节流（渲染线程私有）
    long long joint_release_elapsed_ms_ = 0; // 撤防时的等待时长（joint.release 取证）
    long long joint_wait_frame_log_ms_ = 0;  // joint.wait_frame 打印节流（渲染线程私有）
    // seek 在途时收到的恢复请求：不丢弃，等 executeSeek 收口后在本圈补执行
    std::atomic<bool> resume_pending_{false};
    // 拖动结束/门控起播时恢复增益；连击窗未结束时交给 scrubAudioTick 收口
    void endScrubMute(const char* why);
    SeekProfTimes seek_prof_;
    bool seek_prof_enabled_ = false;
    // 【MEM 取证·MNP_MEM_DIAG】每 ~1s 打印 RSS 与"队列/解码池/尾帧引用"三块字节。
    // 默认关；只读诊断，不改变任何调度或缓冲策略。
    bool mem_diag_ = false;
    // 【控制面】throttle 等拍睡眠是否可被请求投递打断。
    // MNP_SEEK_WAITABLE=0 仅用于 A/B 取证（关掉即回到 sleep_for(10ms)）。
    bool seek_waitable_ = true;
    // demux 线程私有：只有 executeSeek 之后的帧才算本拍样本（请求投递到
    // demux 消费之间仍在解码的旧位帧既非关键帧也非落点，必须排除）
    bool seek_prof_armed_ = false;
    // 【seek 落点直显】demux 侧标记"本拍还有落点帧未入队"；落点帧入队时记下它的
    // PTS，渲染侧据此跳过音画等待/延迟（落点帧必须立刻上屏，不能等音频时钟）。
    bool seek_landing_pending_frame_ = false;
    // 产出本拍落点帧的 seek 世代（随帧入队；渲染侧据此区分"本拍落点"与
    // 连击时保留下来的上一拍落点——后者可上屏但不得改写本拍音频锚点）。
    uint64_t seek_landing_gen_ = 0;
    std::atomic<double> seek_landing_pts_{-1.0};
    // 本世代"首个可上屏帧"兜底锚定标记：executeSeek 末尾武装，渲染/暂停路径
    // 首个有效帧消费；令牌仍在时用该帧 PTS 强制锚定（gen=0 表示已消费）。
    std::atomic<uint64_t> seek_first_frame_gen_{0};
    void resetSeekProfile(double target_pts);
    void finishSeekProfile(const char* src);
    static long long seekProfNowUs();   // 单调微秒（QPC 级，不受 15.6ms tick 限制）
    // 最近真正交给渲染器呈现的视频帧时间（秒，媒体时间轴）。
    // 只写渲染线程、只读诊断/门禁；-1=尚未呈现过视频帧。
    std::atomic<double> last_presented_sec_{-1.0};
    // 最近一次 seek 的落点帧时间（渲染线程在 adoptSeekLandingClock
    // 里写；门禁用它判"最终落点 vs 累积目标"，不受松手后继续播放影响）。
    std::atomic<double> last_seek_landing_sec_{-1.0};
    // 暂停态 seek 节流：demux 不再只按"落点帧入队"消费下一拍——
    // 暂停中没有渲染循环推动，队列里的落点帧要等 handlePausedState 弹出；
    // 只按入队节流时下一拍 executeSeek 的 clear 会把未弹出的帧丢掉。
    // 计数由渲染线程写、demux 线程读；paused_shown_at_exec_ 仅在 demux 线程读写。
    std::atomic<uint64_t> paused_seek_shown_{0};
    uint64_t paused_shown_at_exec_ = 0;
    // 暂停态两段显示：精确 seek 解出的关键帧 K 先上屏（不等 K→T 解码），
    // T 到达后再替换（硬切；淡入受渲染后端无帧级 alpha 限制未实现）。
    // 写点：executeSeek（布防/复位）、demux 解码路径（K/T 入队）、暂停上屏路径
    //（K 上屏 / T 替换），全部以 pause_.paused_ 为门；播放态不读写这些字段。
    std::atomic<bool> pause_k_deliver_{false};   // 本拍允许把首个解码帧当 K 直送
    std::atomic<bool> pause_k_stage_{false};     // 当前显示的是 K，等 T 替换
    std::atomic<bool> pause_k_shown_{false};     // K 已经上屏（下一次弹出=替换）
    // 【MNP_REL_SEEK / MNP_DRAG_PREVIEW】下一次 seek() 是否只要关键帧落点。
    // 由 UI 线程在调用 seek() 前写入，seek() 读取后复位；默认 false=exact。
    std::atomic<bool> seek_mode_keyframes_{false};
    std::atomic<uint64_t> pause_k_gen_{0};       // K 的 seek 世代（替换前校验）
    std::atomic<double> pause_k_pts_{-1.0};      // K 的 PTS（替换日志/单测）
    std::atomic<long long> pause_k_req_ms_{0};   // K 所属请求的投递时刻（算 wait_ms）
    // 请求化通道字段（seek_req_pending_ / seek_in_flight_ /
    // seek_post_ms_ / seek_req_target_ / seek_done_flag_ / seek_done_target_ /
    // seek_gen_）已迁 SeekCoordinator；本类仅持唯一实例，消费仍由 demuxLoop
    // 顶部原位置执行（线程归属与连击合并语义一字不变）。
    SeekCoordinator seek_coord_;   // seek 状态域唯一归属点
    std::atomic<bool> audio_flush_req_{false};      // audio_decoder_.flush 请求化
                                                    // （avcodec_flush_buffers 须在
                                                    //  音频解码线程内执行）
    // 精确追赶超预算放弃后，音频需从新落点重解重锚。demux 线程置位，
    // 音频线程 flush 时消费并重置 gated 锚点；呈现路径放行前若仍待消费则保持
    // 门控，堵死"落点帧已呈现但 gated 锚点仍停在旧目标 T"的音画分叉竞态。
    std::atomic<bool> audio_gate_reanchor_req_{false};

    // ---- 【缺陷修复】seek 键压测状态（门禁用，渲染循环内注入） ----
    // seek_stress_count_/last_ms_/start_ms_ 已迁入
    // RenderLoopDriver（count 原子化后随迁）；setSeekStress 保留在公开入口，仅转发。
    // 注入事件队列（原 SDL_PushEvent 替换：渲染循环自产自销）
    std::mutex injected_mu_;
    std::deque<jishi::platform::MnpEvent> injected_events_;
    bool drainInjectedEvent(jishi::platform::MnpEvent& out);

    // ---- 【渲染 API】头less 模式（外部 GL 上下文消费显示帧快照） ----
    bool headless_ = false;             // 构造决定（跳窗口 init/事件/GL 合成）
    AVFrame* display_frame_ = nullptr;  // 当前应显示帧（引用计数，外部 clone 消费）
    std::mutex display_mutex_;
    std::atomic<uint64_t> display_seq_{0};  // 显示帧序号（脏帧检测：宿主跳过重绘）
    std::atomic<uint64_t> presented_seq_{0};    // 宿主已实际画到屏幕的显示帧序号
    std::atomic<uint64_t> gate_arm_seq_{0};     // 音频门控重新激活时的显示帧序号基线
    // 【Qt 起播】headless 门控兜底已触发：宿主迟迟不呈现首帧时放行视频，
    // 退回"音频先起、视频继续"的旧行为（只可能是宿主坏了）
    std::atomic<bool> headless_gate_timeout_{false};
    std::atomic<float> display_tonemap_peak_{0.0f};  // 【渲染 API HDR】MaxCLL/203
                                                   // 源峰值（sticky：元数据缺席帧
                                                   // 沿用上次值；0=未采集按 TRC 默认）
    void storeDisplayFrame(AVFrame* f);             // 渲染循环内更新快照
public:
    // 外部 GL 上下文线程调用：取显示帧（引用计数 +1，调用方 av_frame_free 释放）
    // 返回 nullptr = 当前无可显示帧
    AVFrame* lockDisplayFrame();
    // 显示帧序号（每次更新 +1）——宿主据此跳过同帧重复绘制
    uint64_t displayFrameSeq() { return display_seq_.load(std::memory_order_relaxed); }
    // 【Qt 起播】是否已存下可画的显示帧。headless 起播的宿主就绪判据：
    // 不能用 pos（headless 会冻住媒体钟直到宿主真正画完首帧）。
    bool hasDisplayFrame() const {
        return display_seq_.load(std::memory_order_relaxed) > 0;
    }
    // 纯音频没有可画帧：宿主就绪判据直接算满足（否则会等满预算）
    bool hasVideoStream() const { return video_stream_index_ >= 0; }
    // 【冷启动对齐】宿主 GL 线程每成功画完一帧回报序号：headless 模式下音频
    // 门控必须等到"真正画到屏幕"后才放行（此前在 storeDisplayFrame 就放行，
    // 宿主首帧着色器/纹理初始化 1~2s 期间音频已先跑）。
    void notifyFramePresented(uint64_t seq) {
        presented_seq_.store(seq, std::memory_order_release);
    }
    // HDR tone mapping 源峰值（MaxCLL/203，SDR 白=1 倍数；0=未采集按 TRC 默认）
    // ——渲染 API（Qt 前端）每帧消费，与 SDL 路径 setTonemapPeak 同源
    float displayTonemapPeak() {
        return display_tonemap_peak_.load(std::memory_order_relaxed);
    }
    // seek 代数（executeSeek 每次 +1）——渲染等待循环据此逃逸坐标系更换
    uint64_t seekGen() { return seek_coord_.seek_gen_.load(std::memory_order_relaxed); }  // 随迁
};

}} // namespace jishi::pipeline

#endif // ASYNC_PIPELINE_H
