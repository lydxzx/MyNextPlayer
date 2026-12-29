// 一帧的呈现段：拖动/门控帧准入与渲染/合成/送显记账
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "pipeline/diag_ring.h"
#include "pipeline/present_count.h"
#include "pipeline/startup_probe.h"
#include "pipeline/seek_coordinator.h"
#include "pipeline/sync_diag.h"
#include "util/log.h"

#include "../core/decoder/cuda_gfx.h"

extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

namespace jishi { namespace pipeline {

// 与 async_pipeline.cpp 同源：续播 OSD 的时间文本格式。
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

// 与 async_pipeline.cpp 同源：联合起播等待 settle 落点帧的上限（毫秒）。
static constexpr int kJointPresentBudgetMs = 700;

namespace {
std::chrono::steady_clock::time_point g_seg0_prev;   // REND-TIMING 的 lap 基准
}  // namespace

// 拖动/门控期的帧准入：连击窗丢弃、门控钉帧、读头钳制、门控供数上限。
// 返回 true = 本帧已处置（压回队首或释放），调用方直接 return false。
bool AsyncPipeline::holdOrDropFrameBeforePresent(AVFrame* queued_frame,
                                                 uint64_t pop_epoch,
                                                 uint64_t landing_gen) {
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
        const long long burst_arm_ms = audio_gate_.armed_since_ms.load(std::memory_order_relaxed);
        const bool burst_pin_expired =
            burst_arm_ms > 0 && (mnpUiNowMs() - burst_arm_ms) > 300;
        if (audioGateHolding() && !burst_pin_expired) {
            const double gate_anchor =
                audio_gate_.first_pts.load(std::memory_order_relaxed);
            const double tb_hold = av_q2d(time_base_);
            if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
                tb_hold > 0.0 && queued_frame->pts != AV_NOPTS_VALUE &&
                (double)queued_frame->pts * tb_hold > gate_anchor + 0.30) {
                video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                return true;
            }
        }
        // 【读头节拍】拖动期"只丢不画"必须同时限住解码读头：门控已放行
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
                const double cur_fps = stats_fps_.load(std::memory_order_relaxed);
                double fd = cur_fps > 1.0 ? 1.0 / cur_fps : 0.033;
                fd = std::max(0.010, std::min(0.050, fd));
                if (!sleepMsSliced(fd * 1000.0)) {
                    video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                    return true;
                }
            }
        }
        video_queue_->releaseFrame(queued_frame);
        return true;
    }
    // 【门控供数上限】音频门控武装段音频钟冻结，普通帧会被"时钟停走→
    // 立即上屏"的欠载路径放行，画面抢跑到门控锚点前方（实测暂停长按恢复后
    // 抢跑 2.5s；音频按锚点起播后画面被判超前 → 整帧等待 → 视频断档，
    // stress 判 resume-dead/video_no_data）。把普通帧限制在锚点之后 0.1s 内：
    // 画面最多推进到锚点（"画面追锚点"仍可完成），不再越界。
    // 这里用"丢弃"是为了同时给解码/队列降载（武装段整段都是落点帧直显，
    // 普通帧本来就不是可播内容）；"已放行、设备未 start"的 pending 段
    // 改在 applySyncPolicy 里用 pushFront 钉锚点（不丢内容、有 1600ms 上限）——
    // 两段都不能覆盖落点帧：落点帧是用户操作回显，必须立刻上屏。
    const long long gate_pin_arm_ms =
        audio_gate_.armed_since_ms.load(std::memory_order_relaxed);
    const bool gate_pin_expired =
        gate_pin_arm_ms > 0 && (mnpUiNowMs() - gate_pin_arm_ms) > 300;
    if (landing_gen == 0 && !gate_pin_expired &&
        pause_.audio_start_gate_.load(std::memory_order_relaxed)) {
        const double gate_anchor =
            audio_gate_.first_pts.load(std::memory_order_relaxed);
        if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
            queued_frame->pts != AV_NOPTS_VALUE) {
            const double fpts = queued_frame->pts * av_q2d(time_base_);
            if (fpts > gate_anchor + 0.10) {
                // 【断档破局】连击窗已收口但门控仍挂：标记下一次成功呈现后放行。
                // 本帧仍压回；武装段钉帧超过 300ms 后放行，真实 swap 成功才启动音频。
                if (!seekBurstActive()) {
                    requestAudioGateReleaseAfterPresent();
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
                return true;
            }
        }
    }
    return false;
}

// 渲染/合成/送显/上屏记账（原 renderFrameFromQueue 尾段，按原顺序）。
// 返回 true = 帧已在本函数内释放（headless），false = 调用方负责释放。
bool AsyncPipeline::presentAndAccountFrame(AVFrame* queued_frame) {
    // 【启动分段计时】account 入口：与 present_dispatch_enter 配对，核对两入口间无插入段
    {
        static bool t_account = false;
        if (!t_account) { t_account = true; mnpStartupProbeTick("account_enter"); }
    }
    // 渲染耗时计量（predictor 的 render_fps 输入：理论最大帧率取
    // min(解码, 渲染)，仅录解码会让渲染瓶颈不可见）
    auto render_start = std::chrono::steady_clock::now();
    g_dbg_renders++;  // SYNCDBG 临时计数器

    applyToneMapMetadata(queued_frame);
    // 流中途变分辨率时，字幕的排版空间要跟过来。渲染侧本来就每帧比编码尺寸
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

    const long long trace_render_t0 = seektrace::nowMs();
    {
        static bool t_render_in = false;
        if (!t_render_in) { t_render_in = true; mnpStartupProbeTick("render_enter"); }
    }
    const bool drawn = renderer_.render(queued_frame);
    {
        static bool t_render_out = false;
        if (!t_render_out) { t_render_out = true; mnpStartupProbeTick("render_done"); }
    }
    if (seektrace::enabled()) {
        const long long el = seektrace::nowMs() - trace_render_t0;
        if (el >= 20) {
            char extra[128];
            snprintf(extra, sizeof(extra), "kind=present elapsed_ms=%lld ok=%d",
                     el, drawn ? 1 : 0);
            seektrace::log("wait.end",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
        }
    }
    auto account_failure = [] {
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
    };
    diag::set_paused(pause_.paused_.load(std::memory_order_relaxed));
    diag::note_audio(audio_output_.audioClockValid(), audio_output_.isOpen(),
                     audio_output_.deviceLost(),
                     audio_output_.anchorPts() + audio_output_.audioClockSeconds(),
                     audio_output_.anchorPts(),
                     audio_queue_ ? (double)audio_queue_->queuedBytes() : 0.0,
                     audio_output_.audioClockUnderrun());
    if (!drawn) {
        account_failure();
        recordRenderCost(render_start);
        return false;
    }
    seg.video = std::chrono::steady_clock::now();
    if (seek_prof_enabled_) {
        seek_prof_.render_us.store(seekProfNowUs());
    }

    composeSubtitleLayer(seg);
    if (seek_prof_enabled_) {
        seek_prof_.sub_us.store(seekProfNowUs());
    }

    if (seek_prof_enabled_) {
        seek_prof_.preswap_ms.store(seekProfNowUs());
    }
    audio_gate_.presenting_frame_pts.store(queued_frame->pts, std::memory_order_relaxed);
    bool presented = false;
    if (renderer_.gpuPathActive()) {
        composeGpuOverlayLayers(queued_frame, seg);
        presented = presentGpu(seg);
    } else {
        presented = presentSdl();
    }
    audio_gate_.presenting_frame_pts.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
    if (!presented) {
        account_failure();
        recordRenderCost(render_start);
        return false;
    }

    rendered_frames_.fetch_add(1, std::memory_order_relaxed);
    rememberFrameForPause(queued_frame);
    notePresentedFrame();
    const double pts_sec = queued_frame->pts != AV_NOPTS_VALUE
                               ? queued_frame->pts * av_q2d(time_base_) : -1.0;
    diag::note_present(pts_sec, getCurrentTime(),
                       (int)rendered_frames_.load(std::memory_order_relaxed),
                       audio_queue_ ? (int)audio_queue_->logicalSize() : 0,
                       video_queue_ ? (int)video_queue_->size() : 0);
    if (queued_frame->pts != AV_NOPTS_VALUE) {
        last_presented_sec_.store(queued_frame->pts * av_q2d(time_base_),
                                  std::memory_order_relaxed);
    }
    {
        static bool t = false;
        if (!t) { t = true; mnpStartupProbeTick("first_video_rendered"); }
    }
    if (seek_prof_enabled_) {
        finishSeekProfile("render");
    }
    recordRenderCost(render_start);
    return false;
}

// 联合起播：松手等 settle 落点期间只保存落点帧，普通帧直接释放。
// 返回 true = 本帧已处置（保存或释放），调用方直接 return true。
bool AsyncPipeline::holdJointFrameIfDropping(AVFrame* queued_frame, uint64_t pop_epoch,
                                             uint64_t landing_gen) {
    // 【联合起播】松手等 settle 落点期间：普通帧照常弹出但不上屏（保留当前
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

    return false;
}

// 呈现前的同步准入：rebuffer 收尾、周期任务、暂停底图/首帧锚定、
// applySyncPolicy、联合起播放行、render.present 取证、interop 降级。
// 返回 true = 帧已处置（等待/丢弃/重锚/事件打断/传输失败），调用方直接 return true。
bool AsyncPipeline::prepareFrameForPresent(AVFrame*& queued_frame, uint64_t pop_epoch,
                                           uint64_t landing_gen) {
    {
        struct timespec ts_ok;
        clock_gettime(CLOCK_MONOTONIC, &ts_ok);
        rebuffer_last_frame_ms_ = ts_ok.tv_sec * 1000LL + ts_ok.tv_nsec / 1000000LL;
    }
    // 兜底：持锁期间已经回填但本帧是"超时放行"时进来的 ⇒ 先续接音频再画。
    leaveRebufferHold();
    // 首帧被消费的那一刻：与 first_frame_queued 相比就是"队列里等了一会儿"的时长
    static bool t_first_pop = false;
    if (!t_first_pop) { t_first_pop = true; mnpStartupProbeTick("first_frame_popped"); }

    periodicHousekeeping();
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

    {
        static bool t_sync_in = false;
        if (!t_sync_in) { t_sync_in = true; mnpStartupProbeTick("sync_policy_enter"); }
    }
    if (!applySyncPolicy(queued_frame, pop_epoch, landing_gen)) {
        return true;   // 等待/丢帧/重锚/事件打断已在内部处理，帧也已处置（不能再释放一次）
    }
    {
        static bool t_sync_out = false;
        if (!t_sync_out) { t_sync_out = true; mnpStartupProbeTick("sync_policy_done"); }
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

    return false;
}

// 联合起播：真暂停时撤防并归还暂存帧。true = 调用方直接返回。
bool AsyncPipeline::disarmJointPresentIfPaused() {
    // 【根因】executeSeek 在 demux 线程开头把 paused_ 置 true（"seek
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
        return true;
    }

    return false;
}

// 联合起播：松手后又出现新请求时作废联合窗。true = 调用方直接返回。
bool AsyncPipeline::cancelJointPresentIfNewRequest() {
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
        return true;
    }

    return false;
}

// 联合起播超预算：放行并归还落点帧。true = 调用方直接返回。
bool AsyncPipeline::timeoutJointPresent(long long elapsed, bool settle_done,
                                        long long budget_ms) {
    if (elapsed >= budget_ms) {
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
        return true;
    }

    return false;
}

// 联合起播就绪：放行并归还落点帧。true = 调用方直接返回。
bool AsyncPipeline::releaseJointPresentIfReady(bool settle_dropped, bool landing_ready,
                                               bool seek_running, long long elapsed,
                                               uint64_t cur_gen, bool settle_done) {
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
        return true;
    }

    return false;
}

// renderFrameFromQueue 的循环间隔取证（原样迁出）。
void AsyncPipeline::logRenderLoopGap() {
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
}

// renderFrameFromQueue 的 1s 不变式巡检（原样迁出）。
void AsyncPipeline::tickSeekInvariantCheck() {
    // 1s 一次的 seek 状态机不变式巡检（默认关；Debug/开 env 时生效）
    {
        static long long last_inv_ms = 0;
        const long long n = mnpUiNowMs();
        if (n - last_inv_ms > 1000) {
            last_inv_ms = n;
            checkSeekInvariants("render_1s");
        }
    }
}

// renderFrameFromQueue 的 joint 空洞取证（原样迁出）。
void AsyncPipeline::logJointWaitFrame() {
    // 【观测】撤防已等呈现放行音频，却无帧可取：空洞定位点（形态 A）。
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
}

// handleEof 的在途 seek/暂停守卫（原样迁出）。true=本拍不处理 EOF。
bool AsyncPipeline::eofBlockedByPendingSeek() {
    // 【片尾重播】已有 seek 在途时不要在这几毫秒里把整条管线收掉：
    // "片尾按播放 = seek(0) + resume" 的请求刚投递、demux 线程尚未消费，
    // 渲染循环看到 eof+空队列就会走自然 EOF，播放随即失效。
    if (seek_coord_.seek_req_pending_.load() || seek_coord_.seek_in_flight_.load()) {
        return true;
    }

    if (seek_coord_.just_seeked_to_eof_.load(std::memory_order_relaxed)) {
        seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }

    if (seek_coord_.reached_eof_by_seek_.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }

    if (pause_.eof_during_pause_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }
    return false;
}

// handleEof 的 0 帧呈现判定（原样迁出）。
void AsyncPipeline::reportZeroPresentationOnEof() {
    // "播完了"与"一帧都没画"是两件事，必须分开说。
    // 症状来源：帧从来没有进入/离开渲染队列时（反证钩子 MNP_FF_DIAG_STARVED 造的就是这个
    // 形状），背压消失 ⇒ demux 一路冲到文件尾 ⇒ 上面这行"natural EOF"照样打印、进程以
    // rc=0 结束。用户看到的是"打开文件、闪一下、什么都没有"，而任何只看退出码的门禁都会
    // 把它记成成功——这与那条"读不到当成 0 行⇒正常"是同一个形状。
    // 为什么排除 headless：无头模式在 consumeHeadlessFrame 里就 return 了，
    // rendered_frames_ 本来恒 0，把它当失败等于每次无头跑都谎报一次事故。
    // 本场帧数 = 实例累计 - 本场 start() 基线：播放列表换台后上一曲帧数不能替
    // 本曲兜底，否则"上一曲有上屏、本曲 0 帧播完"会漏报。
    const long long session_frames = sessionPresentedFrames(
        rendered_frames_.load(std::memory_order_relaxed),
        rendered_frames_baseline_.load(std::memory_order_relaxed));
    if (zeroPresentationVerdict(headless_, video_stream_index_, session_frames)) {
        zero_presentation_.store(true, std::memory_order_relaxed);
        MNP_LOGE_OUT("Pipeline", "eof.zero_present video=1 headless=0 verdict=failed");
    }
}

// seekSettle 的"所见即所得"结算目标改写（原样迁出）。
void AsyncPipeline::retargetSettleToShown() {
    // 【所见即所得结算】松手时上一拍 K→T 裁剪还在解码途中：把结算
    // 目标从 intent(T) 改写为**当前上屏位置**（last_presented_sec_）——用户看到
    // 什么就停在什么。四项裁剪目标（视频 trim/音频 trim/精确目标/意图）统一改
    // 写为 shown，既有精确路径自然收敛：落点≈shown、音频锚=shown PCM、时钟锚
    // =shown——音画/意图三者一致，不再付 K→T 追赶长尾（实测松手额外 +409ms）。
    // 对比首版（清 trim→落点变"当前解码位置"、锚链三处语义连环炸）：本版不改
    // 令牌分配、不动 /deadline/burst 语义，只是"目标改写"。
    // 暂停态豁免： 的"K 先上屏 + T 替换"依赖 T 的裁剪解码。
    if (!pause_.paused_.load(std::memory_order_relaxed) &&
        seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
        const double shown = last_presented_sec_.load(std::memory_order_relaxed);
        if (shown > 0.0) {
            const double trim_v = seek_coord_.seek_trim_video_until_.exchange(
                shown, std::memory_order_relaxed);
            seek_coord_.seek_exact_target_.store(shown, std::memory_order_relaxed);
            seek_coord_.seek_intent_time_.store(shown, std::memory_order_relaxed);
            audio_decoder_.setTrimUntil(shown);
            // 【回滚记录】曾在此置 settle_immediate_ 让结算立即消费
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
}

// seekSettle 的联合起播撤防判定（原样迁出）。true=已撤防并直接返回。
bool AsyncPipeline::disarmJointPresentOnSettle() {
    // 【联合起播·测试开关】MNP_JOINT_PRESENT=0 回退旧路径（松手立即恢复
    // 呈现/音频），供 ISSUE-003 的 keyup→present 口径做无 hold 对照。默认开。
    if (!joint_present_enabled_) {
        return true;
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
        return true;
    }
    return false;
}

// seekSettle 的联合起播布防记账（原样迁出）。
void AsyncPipeline::armJointPresentForSettle() {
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

// jointPresentHoldTick 的落点就绪判定（原样迁出）。
bool AsyncPipeline::jointLandingReady(bool settle_done, uint64_t cur_gen) {
    const bool new_gen = cur_gen > joint_arm_gen_.load(std::memory_order_relaxed);
    const bool settle_ready =
        new_gen &&
        seek_coord_.settle_ready_gen_.load(std::memory_order_relaxed) == cur_gen &&
        seek_coord_.settle_ready_mask_.load(std::memory_order_relaxed) == 3u;
    const bool held_cur_landing =
        new_gen && joint_held_frame_ != nullptr && joint_held_gen_ == cur_gen;
    const bool landing_ready = settle_done && !is_seeking_ &&
                               (settle_ready || held_cur_landing);
    return landing_ready;
}

// jointPresentHoldTick 的保持态取证（原样迁出）。
void AsyncPipeline::logJointHold(long long now, long long elapsed, bool settle_pending,
                                 bool settle_done, bool seek_running) {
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
}

// 去隔行：不支持的格式/首次日志（原样迁出）。true=本帧跳过。
bool AsyncPipeline::deintSkipUnsupportedFrame(AVFrame* f) {
    // HW 帧（CUDA/D3D11 interop 直通）不支持 CPU 域混合，跳过
    //（补 D3D11：data[0] 是 D3D11 纹理指针，CPU 域混合会写坏）
    if (f->format == AV_PIX_FMT_CUDA || f->format == AV_PIX_FMT_D3D11 ||
        f->format == AV_PIX_FMT_D3D11VA_VLD) {
        if (!deint_logged_) {
            deint_logged_ = true;
            MNP_LOGI_OUT("Pipeline", "deint.skipped reason=hw_frame");
        }
        return true;
    }

    const AVPixFmtDescriptor* desc =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    // blend 按平面逐行混合，只支持 planar（含 NV12/P010 等半平面）；
    // packed（YUYV/UYVY/RGB24/BGRA…）各分量交织在同一行，既不能按平面
    // 行宽读取，也不能对交织字节做逐分量垂直混合，必须整帧跳过。
    if (!desc || !(desc->flags & AV_PIX_FMT_FLAG_PLANAR)) {
        if (!deint_logged_) {
            deint_logged_ = true;
            MNP_LOGI_OUT("Pipeline", "deint.skipped reason=non_planar");
        }
        return true;
    }

    if (!deint_logged_) {
        deint_logged_ = true;
        MNP_LOGI_OUT("Pipeline", "deint.blend tff=%d",
                     (int)((f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0));
    }

    return false;
}

// 去隔行：逐平面混合（原样迁出）。
void AsyncPipeline::blendDeinterlacePlanes(AVFrame* f, const AVPixFmtDescriptor* desc,
                                           int step) {
    for (int p = 0; p < 4 && f->data[p]; p++) {
        const int ch = (p == 0) ? f->height : (f->height + 1) >> desc->log2_chroma_h;
        if (ch < 3 || f->linesize[p] <= 0) {
            continue;
        }
        // 行宽由 FFmpeg 按像素格式统一算出：width 必须传整帧宽度（API 内部
        // 按 plane 做色度降采样与半平面交织步长换算），返回值为该平面有效
        // 像素行字节数；校验不超过实际 linesize，padding 字节不参与混合。
        const int line_bytes = av_image_get_linesize(
            static_cast<AVPixelFormat>(f->format), f->width, p);
        if (line_bytes <= 0 || line_bytes > f->linesize[p]) {
            continue;
        }
        const size_t row_bytes = static_cast<size_t>(line_bytes);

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

// 呈现段的耗时取证（原 presentGpu 段原样迁出）。
void AsyncPipeline::logPresentDiag(const RenderSegments& seg) {
    // 【帧耗时分解】渲染各段 + 距上一圈的间隔（圈周期 = 总耗时 + 等待）
    if (renderDiag().syncdbg) {
        auto seg3 = std::chrono::steady_clock::now();
        // 【W-⑫】原来 swap 这一桶从字幕合成之后一路计到 swapWindow 结束，
        // 把 OSD 顶栏/进度条/位图上传与真正的 present 混在一起，看不出该动谁。
        // 现在拆开：osd=OSD/字幕/进度/位图上传，swap=只剩 swapWindow（present/VSync）。
        // gpums 这一列分不清三种情况时全打成 "0.0ms"。修过一次：没能力打 NA。
        // 小数一位**又让另外两种撞回去了**：640×360 窗口的
        // 视频 pass 真值 ~0.0x ms，四舍五入打成 0.0 ⇒ 与"样本未回"同形，门禁在轻场景上
        // 永远读不出"接上了"（⑬-1/⑬-2 就是被这条撞红的，不是打点断了）。
        // 现在一位→三位：0.000 只剩"样本未回"一种解释（一整个全屏 pass 不可能 <0.5µs）。
        // 同轮 1920×1080 的对照读数（0.6/1.1/2.1ms）本来就不受这个精度影响。
        const double gpm = render_tuner_.gpuVideoPassMs();   // 读取迁 RenderTuner（同线程）
        char gpm_txt[40];
        if (gpm < 0.0) snprintf(gpm_txt, sizeof(gpm_txt), "NA(no_gpu_timer)");
        else snprintf(gpm_txt, sizeof(gpm_txt), "%.3fms", gpm);
        MNP_LOGD_ERR("Renderer",
                     "present.segs render_ms=%.1f sub_ms=%.1f osd_ms=%.1f swap_ms=%.1f "
                     "lap_ms=%.1f gpums=%s q=%zu d_ms=%.0f",
                     std::chrono::duration<double, std::milli>(seg.video - seg.pop).count(),
                std::chrono::duration<double, std::milli>(seg.sub - seg.video).count(),
                std::chrono::duration<double, std::milli>(seg.pre_swap - seg.sub).count(),
                std::chrono::duration<double, std::milli>(seg3 - seg.pre_swap).count(),
                seg.dt_pop, gpm_txt,
                // 大 lap 只有两种可能：等帧（队列空）或睡过头（队列满着也没用）。
                // 不带 q 就没法分，实测 4K 24s 里 16 次 >60ms 停顿的 render/swap 都是 0.1/0.3ms
                // ⇒ 时间不在这三段里，只能在"取帧之前"。
                video_queue_ ? video_queue_->size() : 0u,
                // d＝上一帧决策时的同步差（ms）。q 满而 d 很大 ⇒ 是 Wait 分支在等音频时钟；
                // q 满而 d 正常 ⇒ 才是真的睡过头/被抢占。这两件事的修法完全不同。
                last_sync_diff_.load(std::memory_order_relaxed) * 1000.0);
    }

}

// 首帧呈现后的续播定位（原 presentGpu 段原样迁出）。
void AsyncPipeline::maybeResumeAtSavedPosition() {
    // 自动续播：首帧呈现后跳到上次进度
    if (resume_position_ > 0.0) {
        double pos = resume_position_;
        resume_position_ = 0.0;
        char osd[96];
        snprintf(osd, sizeof(osd), "已恢复到上次进度: %s", formatTime(pos).c_str());
        seek(pos);
        showOsd(osd, 2000, 1);
        MNP_LOGI_STREAM_OUT("IPC", "resume playback at " << pos << "s");
    }

}

// interop 运行期失败的降级动作（原 downgradeBrokenInterop 段原样迁出）。
// true=帧可用（原样或已换成 CPU 帧）；false=传输失败，本帧不画。
bool AsyncPipeline::applyInteropDowngrade(AVFrame*& queued_frame) {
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
            MNP_LOGW_STREAM_ERR("Pipeline", "GL interop broken at runtime, downgraded to SYNC-CPU transfer");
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
    return true;
}

}} // namespace jishi::pipeline
