// 音画同步策略：等待/延迟/丢帧/门控钉帧/直播 PTS 跳变处置。
// 自 async_pipeline.cpp 原样迁出（只换编译单元，不改任何逻辑与调用时序）。
#include "pipeline/async_pipeline.h"

#include "pipeline/seek_coordinator.h"
#include "pipeline/diag_ring.h"
#include "pipeline/frame_scheduler.h"
#include "pipeline/startup_probe.h"
#include "pipeline/sync_decision.h"
#include "pipeline/sync_diag.h"
#include "pipeline/sync_windows.h"
#include "util/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>

namespace jishi { namespace pipeline {

// 与 async_pipeline.cpp 同源：音频设备时钟"停走"判定窗口。
static constexpr long long kAudioClockStallMs = 200;
// 起播瞬态时间域窗口：设备 start 后尚未稳定交付样本的这段时间，停走守卫不外推。
// 仅 audioClockWithStallGuard 单点使用，不进 sync_windows.h（无跨函数复用）。
static constexpr long long kAclkStartupTransientMs = 1200;
// 尚未出声值域判据：prev/rel 都接近 0 时按设备原文返回，不外推。
static constexpr double kAclkNearZeroS = 0.05;
// 回跳下跳容差：rel 比 prev 低出该幅度才判时钟回退；与上条近零值判据语义不同，不共用。
static constexpr double kAclkJumpBackToleranceS = 0.05;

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
            // 帧 PTS 侧 NOPTS 由纯决策回落 0.0：落点世代标记分支（landing_gen!=0）
            // 不经 52 行的 fabs 守卫，旧手写式会拿 INT64_MIN 减法包装出垃圾值。
            present_vt_ = sync::relativeVideoTimeSec(
                frame_pts, first_video_pts_.load(), av_q2d(time_base_));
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
        // 直播视频输出断档（解码器 missing_reference_at_gop_entry
        // 丢整段 GOP，实测 4K 频道 6 分钟 1046 次；相邻上屏帧 PTS 阶跃 +1.8~+4.6s）
        // 的内容一致性处置。 只做"就地重锚"是错的：阶跃是**真实内容跳变**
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
        if (handleLivePtsJump(queued_frame, frame_pts, tb_jump)) {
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
        // 音频钟"无效→有效"的过渡窗口：恢复瞬间若按墙钟差值判"视频落后"，
        // 会连丢数帧追一个根本不存在的内容差（实测 BatchDrop -2.0s 丢 5 帧）。
        // 刚恢复的 300ms 内把负差值按 0 处理：只呈现、不追赶。
        const bool aclk_valid_now = audio_output_.audioClockValid();
        if (aclk_valid_now && !aclk_was_valid_) {
            aclk_valid_since_ms_ = mnpUiNowMs();
        }
        aclk_was_valid_ = aclk_valid_now;
        const bool aclk_just_valid =
            aclk_valid_now && aclk_valid_since_ms_ > 0 &&
            (mnpUiNowMs() - aclk_valid_since_ms_) < sync_window::kAclkValidSettleMs;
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
        // · pending 段有上限（1600ms，覆盖 burst 250ms + 1s 的门控释放
        //    推迟预算）：门控状态异常时最多钉这么久，之后放行回原同步路径，
        //    绝不制造永久冻屏。
        // 等待期间标记“下一次成功呈现后放行”：本帧被压回后不再有呈现，
        // 钉帧到期后放行的帧会在真实 swap 成功后触发门控释放。
        // 钉帧上限：门控武装/待起播超过 300ms 后不再钉帧。旧实现只在
        // pending 段有 1600ms 上限，armed 段无上限 ⇒ 门控一旦异常，渲染会被
        // 永久挡住（无呈现 → 门控更不会放行，闭环）。300ms 外的画面最多超前
        // 音频锚点 0.3s，起播后由一次等待吸收。
        const long long pin_arm_ms = audio_gate_.armed_since_ms.load(std::memory_order_relaxed);
        const bool pin_expired =
            pin_arm_ms > 0 && (mnpUiNowMs() - pin_arm_ms) > sync_window::kGatePinExpireMs;
        if (pinGateFrameIfHolding(queued_frame, pop_epoch, landing_gen, frame_pts,
                                  is_seek_landing, pin_expired)) {
            return false;
        }
        // 【解冻结·判据第三条】diff>1s 只可能出现在"时钟不走了、画面在往前推"
        // 的欠载自锁里（健康播放的队列前导恒 ≤0.2s，seek 有代数守卫）。
        // 纯视频不走 audio_stream 分支，不受影响。
        // 【切台 4K】diff 阈值从 1.0 抬到 2.5：4K 频道音频内容可能整体
        // 落后视频 0.7~2.0s（见 alignLiveAudioStart 的"视频基线后移"），
        // 起播瞬间 diff 合法地 >1s；若仍按 1.0 判"时钟停走"，画面会跳过
        // 等待直接上屏，正好把这次对齐又废掉。真正的冻结仍由 clock_step
        // 与 underrun 两条判据先命中，不受该阈值影响。
        // 判定口径收口在 sync_decision.h（纯函数，tests/test_sync_decision 固化）
        const bool clock_stalled = sync::audioClockStalled(
            audio_stream, audio_output_.audioClockValid(),
            audio_output_.audioClockUnderrun(), clock_step, diff);
        last_sync_diff_.store(diff, std::memory_order_relaxed);
        maintainSyncPairOffset(audio_stream, diff, audio_time, frame_pts);

        // HLS 直播 PTS 跳跃处理：重设基线而非 flush 解码器
        // 【架构债抽取】持续跳变计数与触发判定委托 FrameScheduler::evalJump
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
        // 本帧相对视频时刻：presentGpu 用它做显示时刻误差配对
        present_vt_ = (frame_pts - first_video_pts_) * av_q2d(time_base_);
        // 音频时钟细粒度取证（短跑门禁用；默认不打印）
        static const bool aclk_trace = jishi::log::envOn("MNP_ACLK_TRACE");
        if (aclk_trace && (g_sync_log_count % 4 == 0)) {
            MNP_LOGD_ERR("AudioClock", "clock.rel rel=%.6f pos_mode=%d",
                         mediaClock(),
                         audio_output_.audioClockPositionMode() ? 1 : 0);
        }
        if (g_sync_log_count % 60 == 0 && renderDiag().syncdbg) {
            MNP_LOGD_ERR("SYNCDBG", "dbg.stats renders=%d drops=%d D=%.3f q=%zu",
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
                MNP_LOGD_ERR("MEM", "mem.rss rss_mb=%.1f peak_mb=%.1f "
                                    "queue_mb=%.1f q=%zu qmax=%zu cur_mb=%.1f "
                                    "dec_per_frame_mb=%.1f n=%lld",
                             rss, mem_peak, qb / 1048576.0, qnow, mem_qmax,
                             cur / 1048576.0,
                             nalloc > 0 ? (cum / 1048576.0) / (double)nalloc : 0.0, nalloc);
            }
        }
        if (g_sync_log_count % 10 == 0) {
            // 【读数约定】下面这行 diff 是**决策之前**的调度提前量
            // （"这帧离到期还差多久"），含一整个帧周期的等待余量，**不是**音画
            // 偏移：24fps 下它常态在 36~60ms 区间内跳动，属正常（1.mkv 实测
            // 中位 48ms，恰为一帧 41.7ms + 采样相位）。观众看到的偏差是睡完、
            // 交 GPU 时的残余，看同帧配对的 [AVRES] after 与 swap 之后的
            // [AVSWAP] post_swap（同一轮实测中位 +9.5ms / +6.7ms）。
            double video_time_log = (frame_pts - first_video_pts_) * av_q2d(time_base_);
            // 【修复】日志与调整用统一参考时钟口径
            double audio_time_log = mediaClock();
            MNP_LOGD_STREAM_OUT("Sync", "video_time=" << video_time_log
                            << " audio_time=" << audio_time_log
                            << " diff=" << (video_time_log - audio_time_log));
            // 【音频时钟诊断】纪元三要素分开打印：rel=相对锚点已播秒（进 diff 的那一侧）、
            // off=clock_offset_（seek 落点/续播原点）、anchor=锚点绝对 PTS（仅诊断，不进时钟）。
            // 定界"恒定偏移"在音频侧（rel 慢/丢帧）还是视频侧（显示超前）；
            // 若 anchor 与 off 不同量级而 diff 仍巨负，说明有人把绝对 PTS 混进了相对口径。
            if (renderDiag().syncdbg) {
                MNP_LOGD_STREAM_OUT("AudioClock", "rel="
                          << (audio_output_.audioClockValid()
                                  ? audio_output_.audioClockSeconds() * speed_
                                  : -1.0)
                          << "s off=" << clock_offset_.load(std::memory_order_relaxed)
                          << " anchor=" << audio_output_.anchorPts()
                          << " queued=" << (audio_queue_ ? audio_queue_->queuedBytes() : 0)
                          << "B dropped=" << (audio_queue_ ? audio_queue_->droppedBytes() : 0)
                          << "B"
                          // padms＝设备里还没播出去的一段（后端 EMA 后）；clock 说明
                          // 上面那个 rel 现在是"交到设备"还是"耳朵正在听"的口径。
                          // 这两列在开关**关着**的时候也有值 ⇒ 能先量大小再决定要不要减。
                          << " padms=" << audio_output_.outputPaddingSeconds() * 1000.0
                          << " clock=" << (audio_output_.audioClockIsAudible() ? "audible"
                                                                              : "delivered")
                          << " pos=" << (audio_output_.audioClockPositionMode() ? 1 : 0));
            }
        }

        // 帧分类：超前 → 等待/精确延迟；落后 → 丢帧（阈值语义见 FrameScheduler）
        // 【架构债抽取】分类判定委托 fsched_.classify（纯函数，36 项单测固化）。
        // 视频超前（帧 PTS 在音频时钟前方，未到期）：等到期再渲染，绝不跳帧。
        // 【发散修复】旧逻辑 diff>0.5 时 release 并继续 pop 下一帧——下一帧 PTS 更超前，
        // diff 以产帧速率净增、永不收敛（实测 SW 渲染下 video_time 冲到音频前方 +27s）。
        // 正确语义：视频超前 = 等音频时钟追上。ahead_wait_s(0.1) 与
        // FrameScheduler::max_delay_ms(100) 刻意对齐：Wait 只负责把 >100ms 的
        // 超前轮询到 ≤100ms，余量交 Delay 一次性精确睡掉 → 渲染在到期时刻开始。
        // 注：此处**不存在**渲染耗时提前量——旧注释"给 ~150ms 的渲染耗时留
        // 提前量，让画面显示窗口覆盖到期时刻"不成立（Wait 跳出后 cls 重算为
        // Delay，delayMsFor 会把剩余 ~0.1s 也睡掉）。故呈现恒定晚一个 render
        // 时长：interop 1.2ms 可忽略；旧 WSL sws 路径 108ms 即
        // 记载的稳态 -0.12s 视频滞后。要真做提前量须从等待目标里扣掉
        // render 耗时估计，本轮未做（现值远小于 50ms 优秀档，无收益）。
        const auto raw_cls = fsched_.classify(diff);
        // 刚恢复的音频钟不参与"落后追赶"判决（判定口径收口在
        // sync_decision.h，纯函数，tests/test_sync_decision 固化）。
        auto cls = sync::clampRecentAudioClock(raw_cls, is_live_stream_,
                                               audio_stream, aclk_just_valid,
                                               diff);
        if (cls != raw_cls && seektrace::enabled()) {
            char extra[160];
            snprintf(extra, sizeof(extra), "clamped_diff=%.3f since_valid_ms=%lld",
                     diff, mnpUiNowMs() - aclk_valid_since_ms_);
            seektrace::log("sync.clock_recent",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           extra);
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
        // 欠载期间 mediaClock() 按 -C 设计**停在最后一段真实 PCM**（不墙钟
        // 外推），旧实现靠 stall_ticks 兜底：每帧烧满 80×10ms=800ms → 实测
        // ~1.25fps，用户看到"画面不动"（[DBGWAIT] vt=0.133 at=0.000 stall=80）。
        // 这里只对"有音频流"的片子生效：纯视频文件时钟本来就该走墙钟，
        // 不能被误判成冻结。
        // 禁止把回退改成墙钟：2026-10-27 记录的"暂停中变速位置跳 +8.8s"
        // （1.mkv 实测 4.63→17.13s）正是回退墙钟造成的，本函数口径必须保持。
        if (cls == jishi::pipeline::FrameScheduler::Action::Wait) {
            waitForLeadingFrame(video_time, clock_stalled, cls, diff, audio_time);
        }
        // 小差值：延迟后正常展示。
        // 这里**不能**是 else-if：Wait 轮询只把 >ahead_wait_s(100ms) 的超前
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
            // 开关开着、且后端给得出栅格时，睡到"整格对齐的目标时刻"。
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

        // 等/睡**之后**的残余 = 这一帧真正要上屏时与音频时钟的差。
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
            // 批量追帧也是丢帧：诊断计数器必须覆盖这条路径，否则
            // 对打门禁只看到 DropOne，BatchDrop 的几十帧会被当成"没丢"。
            if (dropBatchBehindFrame(queued_frame, diff, audio_time)) {
                return false;   // 本帧已释放（丢帧追赶）
            }
        } else if (cls == jishi::pipeline::FrameScheduler::Action::DropOne) {
            // 落后即丢（渲染瓶颈时丢帧率自动适配，钳制 D 在容差内）
            g_dbg_drops++;
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            jishi::pipeline::diag::record(jishi::pipeline::diag::kVideoDropped,
                                          1, 0, -diff, audio_time, 0.0);
            video_queue_->releaseFrame(queued_frame);
            return false;   // 本帧已丢弃
        }
    }
    return true;   // 到期且未丢：交回调用方渲染
}

// applySyncPolicy 分段 ①：直播 PTS 阶跃处置（原 L87-148，原样迁出）。
// 命中阶跃的三条出路（负向丢陈旧帧 / 时钟或配对无效重锚 / 正向裁音频快进）
// 都已在本函数内 releaseFrame，返回 true ⇒ 调用方 return false；未命中返回 false。
bool AsyncPipeline::handleLivePtsJump(AVFrame*& queued_frame, int64_t frame_pts,
                                       double tb_jump) {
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
            return true;   // 不重锚：BatchDrop 把陈旧帧追平到音频时钟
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
            pair_age_ms > 0 && (now_ms17 - pair_age_ms) < sync_window::kPairFreshMs;
        if (!audio_output_.audioClockValid() || anchor_before <= 0.0 ||
            audio_at_jump < 0.0 || !pair_fresh) {
            // 时钟不可用/配对偏移过期（极端：欠载、重连、长时间未对齐）：
            // 退回就地重锚，宁可画面领先一个跳变量也不能拿垃圾值裁音频。
            first_video_pts_ = frame_pts - (int64_t)(audio_at_jump / tb_jump);
            MNP_LOGW_STREAM_ERR("Sync", "live PTS discontinuity step="
                                << step_s << "s -> re-baseline (clock/pair invalid)");
            video_queue_->releaseFrame(queued_frame);
            return true;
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
        return true;
    }
    return false;
}

// applySyncPolicy 分段 ②：门控期画面钉锚点（原 L195-232，原样迁出）。
// 越过锚点的普通帧压回队首等起播（不丢内容）；返回 true ⇒ 调用方 return false。
bool AsyncPipeline::pinGateFrameIfHolding(AVFrame*& queued_frame, uint64_t pop_epoch,
                                          uint64_t landing_gen, int64_t frame_pts,
                                          bool is_seek_landing, bool pin_expired) {
    if (!is_seek_landing && !pause_.paused_ && !pin_expired && audioGateHolding()) {
        const double gate_anchor =
            audio_gate_.first_pts.load(std::memory_order_relaxed);
        const double tb_hold = av_q2d(time_base_);
        if (gate_anchor != AV_NOPTS_VALUE && gate_anchor > 0.0 &&
            frame_pts != AV_NOPTS_VALUE && tb_hold > 0.0) {
            bool hold_ok = true;
            if (audio_gate_.present_pending.load(std::memory_order_relaxed)) {
                const long long since = audioGatePendingSinceMs();
                if (since > 0 && mnpUiNowMs() - since > sync_window::kGatePendingCapMs) {
                    hold_ok = false;
                }
            }
            if (hold_ok && (double)frame_pts * tb_hold > gate_anchor + sync_window::kGatePinAdvanceS) {
                if (audio_gate_.present_pending.load(std::memory_order_relaxed)) {
                    requestAudioGateReleaseAfterPresent();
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
                                 audio_gate_.present_pending.load() ? 1 : 0);
                        seektrace::log("gate.pin",
                                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                }
                video_queue_->pushFront(queued_frame, pop_epoch, landing_gen);
                return true;   // 帧已处置：等设备起播后重判
            }
        }
    }
    return false;
}

// applySyncPolicy 分段 ③：维护"已对齐呈现"的内容配对偏移（原 L248-257，原样迁出）。
// 只有 |diff|≤容差（在同步容差内）才更新，解码断档/抖动不污染。
void AsyncPipeline::maintainSyncPairOffset(bool audio_stream, double diff,
                                            double audio_time, int64_t frame_pts) {
    if (audio_stream && std::fabs(diff) <= sync_window::kPairToleranceS &&
        audio_output_.audioClockValid()) {
        sync_pair_offset_.store(
            audio_output_.anchorPts() + audio_time - frame_pts * av_q2d(time_base_),
            std::memory_order_relaxed);
        struct timespec ts_pair;
        clock_gettime(CLOCK_MONOTONIC, &ts_pair);
        sync_pair_ms_.store(ts_pair.tv_sec * 1000LL + ts_pair.tv_nsec / 1000000LL,
                            std::memory_order_relaxed);
    }
}

// applySyncPolicy 分段 ④：Wait 等待循环（原 L413-455，原样迁出）。
// 超前帧轮询到到期/stall/打断/世代变化；跳出后刷新 diff 并重分类，经引用写回调用方。
void AsyncPipeline::waitForLeadingFrame(double video_time, bool clock_stalled,
                                        FrameScheduler::Action& cls, double& diff,
                                        double& audio_time) {
    double last_audio = audio_time;
    int stall_ticks = 0;
    // 代数守卫：executeSeek 的 resetAudioClock 会把音频时钟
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
        // 阈值与 classify 的 Wait 入口（diff > ahead_wait_s）同口径，取调度器配置。
        if (video_time - audio_time <= fsched_.config().ahead_wait_s) break;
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

// applySyncPolicy 分段 ⑤：BatchDrop 批量追帧循环（原 L519-545，原样迁出）。
// 逐帧弹出直到追到音频时钟位置；本帧已释放，返回 true ⇒ 调用方 return false。
bool AsyncPipeline::dropBatchBehindFrame(AVFrame*& queued_frame, double diff,
                                         double audio_time) {
    video_queue_->releaseFrame(queued_frame);
    int dropped = 0;
    // 90 帧 ≈ 3.75s@24fps 安全上限；判停 = 追到音频时钟位置
    while (video_queue_->size() > 1 && dropped < fsched_.config().batch_drop_cap) {
        AVFrame* dropped_frame = video_queue_->pop();
        if (!dropped_frame) break;
        int64_t dropped_pts = dropped_frame->pts;
        video_queue_->releaseFrame(dropped_frame);
        dropped++;
        // 循环内重读基线原子；基线 NOPTS（跨线程清基线窄窗）由纯决策判停，
        // 不拿 INT64_MIN 做减法包装出大负值把 >=clock 打成恒假（一路丢到 cap）。
        const int64_t baseline = first_video_pts_.load(std::memory_order_relaxed);
        if (sync::batchDropStopReached(baseline, dropped_pts,
                                       av_q2d(time_base_), audio_time))
            break;  // 追到音频位置，立即停手（杜绝过冲的核心语义）
    }
    if (dropped > 0) {
        MNP_LOGI_STREAM_OUT("Sync", "video behind audio by " << -diff
                            << "s -> dropped " << dropped << " frames to re-align");
        // 【常开自诊断】视频侧丢帧（数据被丢这一环）
        jishi::pipeline::diag::record(jishi::pipeline::diag::kVideoDropped,
                                      dropped + 1, 0, -diff, audio_time, 0.0);
    }
    // 批量追帧也是丢帧：诊断计数器必须覆盖这条路径，否则
    // 对打门禁只看到 DropOne，BatchDrop 的几十帧会被当成"没丢"。
    g_dbg_drops += dropped + 1;   // +1 = 触发本次追帧的当前帧
    dropped_frames_.fetch_add(dropped + 1, std::memory_order_relaxed);
    return true;
}

// 设备时钟停走守卫：欠载/起播瞬态/纪元跳变时按墙钟外推。
double AsyncPipeline::audioClockWithStallGuard(double rel) const {
        if (aclk_.guard_off.load(std::memory_order_relaxed)) {
            return rel;
        }
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
        // 真欠载：设备这一轮拿到的是补零静音。此时音频时钟只随真实
        // PCM 前进（AudioOutput 不再把静音计入已播），画面必须等在同一位置，
        // 绝不能走下面的"停走外推"——那会让视频单独跑出去，正好复现用户
        // 现场看到的音画不同步。数据恢复后 rel 从冻结处继续，双方仍对齐。
        // 例外：demux 已到文件尾（eof_reached_）时不再冻结——音频流可能比视频短，
        // 尾巴必须能按墙钟走完；此时也没有"音画相对偏移"可保（声音已经结束）。
        if (audio_output_.audioClockUnderrun() && !eof_reached_.load(std::memory_order_relaxed)) {
            aclk_.last_rel.store(rel, std::memory_order_relaxed);
            aclk_.last_ms.store(now_ms, std::memory_order_relaxed);
            aclk_.stalled.store(false, std::memory_order_relaxed);
            return rel;
        }
        const double prev = aclk_.last_rel.load(std::memory_order_relaxed);
        // 【起播瞬态≠中途停走】设备刚 start、还没稳定交付样本时位置停在 ~0
        // 或小值。若走下面的外推，音频钟会凭空前移设备启动耗时（实测
        // 266ms ⇒ avdiff 恒 -0.2s ⇒ 渲染端为追钟每帧丢一帧，画面 15fps
        // 且永不收敛）。两种判据都拦：值域（尚未出声）+ 时间域（起播 1.2s 内）。
        const long long since_start = audio_output_.msSinceStart();
        if (since_start >= 0 && since_start < kAclkStartupTransientMs) {
            aclk_.last_rel.store(rel, std::memory_order_relaxed);
            aclk_.last_ms.store(now_ms, std::memory_order_relaxed);
            aclk_.stalled.store(false, std::memory_order_relaxed);
            return rel;
        }
        if (prev < kAclkNearZeroS && rel < kAclkNearZeroS) {
            aclk_.last_rel.store(rel, std::memory_order_relaxed);
            aclk_.last_ms.store(now_ms, std::memory_order_relaxed);
            aclk_.stalled.store(false, std::memory_order_relaxed);
            return rel;
        }
        if (prev < 0.0 || rel > prev + 1e-6 || rel < prev - kAclkJumpBackToleranceS) {
            aclk_.last_rel.store(rel, std::memory_order_relaxed);
            aclk_.last_ms.store(now_ms, std::memory_order_relaxed);
            aclk_.stalled.store(false, std::memory_order_relaxed);
            return rel;
        }
        const long long frozen_ms = aclk_.last_ms.load(std::memory_order_relaxed);
        if (!aclk_.stalled.load(std::memory_order_relaxed) &&
            now_ms - frozen_ms > kAudioClockStallMs) {
            aclk_.stalled.store(true, std::memory_order_relaxed);
            MNP_LOGW_ERR("AudioClock",
                         "clock.stalled pos=%.3f elapsed_ms=%lld "
                         "action=wall_clock_extrapolation",
                         prev, now_ms - frozen_ms);
        }
        if (aclk_.stalled.load(std::memory_order_relaxed)) {
            return prev + (double)(now_ms - frozen_ms) / 1000.0 * speed_;
        }
        return rel;
}

// establishClockBaseline 的跨世代门控放行段（原样迁出）。返回 cross_gen。
bool AsyncPipeline::prepareBaselineGateRelease(uint64_t landing_gen) {
    const uint64_t cur_gen =
        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    const bool cross_gen = (landing_gen != 0 && landing_gen != cur_gen);
    // 【音画同步】音频随首帧启动：首帧视频渲染时释放门控——
    // 但释放动作推迟到首帧真正呈现（swap）之后（audio_gate_.present_pending）：
    // 4K 冷启动首帧呈现含 interop/纹理/OSD 初始化（实测 ~1.4s），若此刻起跑，
    // 音频时钟在呈现完成前先行，内容错位
    // headless 模式更进一步：连"门控关闭"都推迟到宿主回报呈现（否则音频首帧
    // 解码晚于基线建立时会立刻起播，同样造成先闻声后见画）。
    // 只有**已经拿到门控音频帧**才能关掉门控：stale-gate 重建后
    // 视频下一帧会比音频帧先到，旧写法会先把门控关掉，随后音频帧走非门控路径
    // 立即起播（实测音频领先画面 ~0.4s）。没有音频帧就保持门控，等下一帧。
    if (pause_.audio_start_gate_ && audio_gate_.first_pts != AV_NOPTS_VALUE) {
        if (!headless_) {
            pause_.audio_start_gate_ = false;
            audio_gate_.present_pending = true;
            // pending 段起点：设备真正 start 之前音频钟冻结，渲染侧据此钉锚点
            // 并有上限等待（见 applySyncPolicy 的门控期画面钉锚点）。
            audio_gate_.pending_since_ms.store(mnpUiNowMs(), std::memory_order_relaxed);
        }
        if (cross_gen && first_video_pts_ == AV_NOPTS_VALUE) {
            const double tb = av_q2d(time_base_);
            if (tb > 0.0 && audio_gate_.first_pts > 0.0) {
                first_video_pts_ = (int64_t)std::llround(
                    audio_gate_.first_pts / tb);
                video_wait_audio_frames_ = 0;
                MNP_LOGD_STREAM_OUT("Sync",
                                    "baseline pinned to audio anchor on cross-gen frame: "
                                    << first_video_pts_.load());
            }
        }
    }
    // 不建基线、不消费锚定令牌（见上方注释）：两个分支返回值相同，收口为一处。
    return cross_gen;
}

// establishClockBaseline 的首帧基线建立段（原样迁出）。
void AsyncPipeline::establishFirstVideoBaseline(int64_t frame_pts) {
    // 第一帧视频：建立 PTS ↔ 音频时钟映射
    if (first_video_pts_ == AV_NOPTS_VALUE && frame_pts != AV_NOPTS_VALUE) {
        // 这里不是"首帧解码"——它在呈现之后才走到（实测比 first_swapped 晚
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
            // video_time(p) = (p - pts0)*tb，与 audio_time（音频锚点起算的相对时间）同一坐标系。
            // 旧实现再加 elapsed_at_pop，会把启动时解码器预热延迟（如 CUDA 初始化 ~0.45s）
            // 固化为恒定音画偏移且永不收敛；相对对齐下该延迟表现为负 diff，
            // 由下方丢帧逻辑自然追平。
            // 注意不能用绝对媒体时间对齐（p*tb - audio0）：IPTV 直播流音视频 PTS
            // 纪元可能相差数万秒（如 fmt=ts2hls 转封装流），相对对齐对纪元差免疫。
            first_video_pts_ = frame_pts;
            video_baseline_has_audio_ = true;
            video_wait_audio_frames_ = 0;
            MNP_LOGD_STREAM_OUT("Sync", "First video PTS baseline: " << first_video_pts_.load()
                            << " time_base=" << time_base_.num << "/" << time_base_.den);
            // 门控期间音频已解出并压队（实测 0.2~0.8s），音频从队首旧
            // 内容起播、视频基线却锚在"此刻"⇒ 声音落后画面。此处按基线裁旧 PCM。
            alignLiveAudioToBaseline(frame_pts * time_base_seconds);
        } else if (!has_audio || video_wait_audio_frames_ >= 30
                   || anchorWaitExceeded()) {
            // 无音频流、音频迟迟未出帧（等满 30 帧），或**等待已超时间预算**：
            // 以首帧为基准锚定。时间预算是冷启动优化的关键——"等满 30 帧"在
            // 24/30fps 片源上分别是 1.25s/1s，实测吞掉冷启动总耗时的一半。
            first_video_pts_ = frame_pts;
            video_baseline_has_audio_ = false;
            MNP_LOGD_STREAM_OUT("Sync", "First video PTS set (video-led): " << first_video_pts_.load()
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
}

// checkAudioAnchor 的取证输出段（原样迁出）。
void AsyncPipeline::logAudioAnchorDiag(double anchor_pts, double video_pts,
                                       double landing, double ref_landing,
                                       double early, double late, bool bad,
                                       const char* where) {
    // 【取证】MNP_ANCHOR_DIAG=1：每次起播判定都带上"当时的连击状态"，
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
        // 【取证】固定 3 位小数输出：默认流精度在 4 位整数秒上会
        // 退化到 2.2e+03 这种形式，离线解析 anchor−start 时全部变成 0，无法定性。
        std::ostringstream diag;
        diag << std::fixed << std::setprecision(3);
        diag << "now=" << now_ms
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
        MNP_LOGD_STREAM_OUT("Sync", diag.str());
    }
}

// checkAudioAnchor 的结论输出段（原样迁出）。
void AsyncPipeline::logAudioAnchorResult(double anchor_pts, double video_pts,
                                         double landing, double d, bool bad) {
    std::ostringstream av;
    av << std::fixed << std::setprecision(3);
    if (bad) {
        av << "WARN anchor vs landing: anchor=" << anchor_pts
           << "s landing=" << landing << "s delta=" << d << "s start="
           << video_pts << "s";
        MNP_LOGW_STREAM_ERR("Audio", av.str());
    } else {
        av << "anchor ok: anchor=" << anchor_pts
           << "s landing=" << landing << "s start=" << video_pts << "s";
        MNP_LOGI_STREAM_OUT("Audio", av.str());
    }
}

}} // namespace jishi::pipeline
