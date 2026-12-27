// 音频门控释放与音频解码线程的决策段
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "pipeline/diag_ring.h"
#include "pipeline/sync_diag.h"
#include "pipeline/sync_windows.h"
#include "util/log.h"

#include <cmath>
#include <cstdio>
#include <ctime>
#include <iostream>

namespace jishi { namespace pipeline {

// landing 与 intent 分离超过该间隔（秒）视为旧 seek 纪元（关键帧模式合法
// 滞后一个 GOP，4K 可到 ~5s；超出只可能是残帧）。看门狗锚点选择与早期
// 放行守卫共用同一口径。
constexpr double kIntentLandingGapS = 5.0;

// 门控释放前置条件：联合起播等待/自锁补 pending/重锚/连击/陈旧门控。
// true = 保持门控（调用方直接返回）。
bool AsyncPipeline::audioGateReleaseBlocked() {
    // 【联合起播】松手后、最终 settle 落点帧尚未呈现前不得启动音频：
    // 否则声音从"中途落点"起播，等精确落点再重锚一次（实测 −85~−772ms，
    // 且中途会先响一段即将被丢弃的内容）。放行由 jointPresentHoldTick 在
    // 落点帧到来时解除，再由成功呈现路径调用本函数。
    if (joint_present_arm_ms_.load(std::memory_order_relaxed) != 0 &&
        !joint_release_pending_.load(std::memory_order_relaxed)) {
        seektrace::log("gate.release.defer",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       "reason=joint");
        return true;
    }
    markStartupFrameReady();
    if (!audio_gate_.present_pending) {
        // 【武装段自锁修复】放行第一段只能由 establishClockBaseline
        // 的武装段分支启动，而它要求 gated 锚已就绪：gated 首块晚于落点帧解出时
        // （音频读前/裁剪节奏），该分支空转、pending 恒 false——此后 gate_cap_hold
        // 每帧调用的"借帧尝试放行"全部在本行空转，武装段挂死；渲染端对超前帧
        // 走 Wait 等到期（武装段钟冻结或起步慢 ⇒ 零 present），空洞一直拖到
        // 下一拍按键/看门狗（demux4 实测 keyup→present 1054ms，主体在此）。
        // 这里补齐第一段：武装段挂着且锚点已就绪时就地启动 pending 段，与
        // establishClockBaseline 同语义（gate 清、pending 置、计时锚定）。
        if (pause_.audio_start_gate_.load(std::memory_order_relaxed) &&
            audio_gate_.first_pts != AV_NOPTS_VALUE) {
            if (!headless_) {
                pause_.audio_start_gate_.store(false, std::memory_order_release);
                audio_gate_.present_pending = true;
                audio_gate_.pending_since_ms.store(mnpUiNowMs(),
                                                   std::memory_order_relaxed);
            }
        } else {
            audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
            return true;
        }
    }
    seektrace::log("gate.release.attempt",
                   seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                   seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                   "");
    // 精确追赶放弃的重锚尚未被音频线程消费时保持门控：否则落点帧已呈现
    // 但 gated 锚点仍停在旧目标 T，present 路径会拿 T 起播造成音画分叉。等音频
    // 线程 flush 重锚（清 gated 锚点）后，由下一次呈现按真实落点放行。
    if (audio_gate_reanchor_req_.load(std::memory_order_relaxed)) {
        return true;
    }
    // executeSeek 在途/请求待消费时不得放行。放行在渲染线程
    // 读 gated 锚点并启动设备，而 demux 线程的 executeSeek 正在改写
    // clock_offset_/门控/锚点——实测连击里放行拿到"上一拍锚点 + 下一拍
    // clock_offset_"的混合态起播（WARN anchor 比基线 −4.1s / 偏离 30s，
    // 音频内容错位）。让位后由新 seek 的落点帧呈现触发下一次放行，锚点/
    // 基线均属同一拍。
    // 连击静默：连击节奏（50~120ms/拍）下两拍之间
    // pending/in_flight 都会短暂为 false，仅看这两项会让音频在长按中途
    // 反复起停，而视频供数被逐拍 trim 解码挤压 ⇒ 渐进式落后。
    // 这里按"最后一次请求时刻"判仍在连击（250ms 内）：长按全程音频静音，
    // 松手后落点呈现即放行；单发点按的音频起步最多延迟 250ms。
    // 播放态"只上屏落点帧"用同一判据，音画同时恢复，不会出现视频先跑。
    // 【松手即恢复】最近事件是松手结算且之后没有新 seek 时，不等 120ms
    // 收口窗：松手后的下一次呈现就放行音频，与首帧送显对齐（拖动静音负责
    // 遮住收口窗内的旧音频）。连击时 settleLatest 为假，仍按原窗口让路。
    if (seekBurstActive()) {
        seektrace::log("gate.release.defer",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                       "reason=burst");
        return true;
    }
    // 陈旧门控先处理：它会用 dropBefore 裁掉落点前的前缀、把门控
    // 锚点换成保留队首（落点后第一块 PCM）。迟到补偿必须按这个真正会播出的
    // 锚点计算——旧顺序先按陈旧锚点算（|差|>0.75 永远跳过补偿）再整队清空，
    // 于是重建后的首帧已在落点后 0.2~0.7s，起播 WARN delta=0.456s。
    // 没有保留音频时保持门控，等真正属于落点的下一帧再释放。
    if (discardStaleAudioGate("present") &&
        audio_gate_.first_pts == AV_NOPTS_VALUE) {
        return true;
    }
    return false;
}

// 直播起播：队内 PCM 全早于视频基线时裁掉前缀并重布防。
// true = 已延后（调用方直接返回）。
bool AsyncPipeline::deferLiveAudioToVideoBaseline() {
        // 直播起播：源封装里音频段首常比首个视频关键帧早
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
                    audio_gate_.first_pts = AV_NOPTS_VALUE;
                    first_audio_pts_ = AV_NOPTS_VALUE;
                    audio_gate_.first_audio_ms = 0;
                    pause_.audio_start_gate_ = true;
                    audio_gate_.present_pending = false;
                    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
                    struct timespec ts15;
                    clock_gettime(CLOCK_MONOTONIC, &ts15);
                    audio_gate_.arm_ms.store(
                        ts15.tv_sec * 1000LL + ts15.tv_nsec / 1000000LL,
                        std::memory_order_relaxed);
                    MNP_LOGI_OUT("Sync",
                                 "live audio start deferred to first video frame "
                                 "(baseline=%.3fs prefix dropped)", baseline15);
                    return true;   // 等第一块 ≥baseline 的 PCM 后由下一次呈现放行
                }
            }
        }
    return false;
}

// 门控放行后的设备起播与记账。
void AsyncPipeline::startAudioOutputAndRebase() {
    audio_output_.start();
    // Windows Start 会跳过设备缓冲；起播后必须按当前位置重锚，避免把跳变算成已播时间。
    audio_output_.resumeAudioClockAfterPause(0.0);
}

void AsyncPipeline::requestAudioGateReleaseAfterPresent() {
    pause_.audio_start_gate_.store(false, std::memory_order_release);
    if (!audio_gate_.present_pending.exchange(true, std::memory_order_relaxed)) {
        audio_gate_.pending_since_ms.store(mnpUiNowMs(), std::memory_order_relaxed);
    }
}

void AsyncPipeline::startAudioAtAnchor(double anchor_pts, double start_video_rel,
                                       double landing) {
        // 直播起播按视频基线对齐内容； 未接管的情形（队里已有
        // 基线之后的 PCM）走原有 trim / skip 对齐。
        alignLiveAudioStart(anchor_pts);
        // checkAudioAnchor 比较的是"绝对内容时间"：这里取本会话基线
        // （门控放行后可能已后移），不能再用 getCurrentTime() 的相对秒。
        double start_video = start_video_rel;
        if (first_video_pts_ != AV_NOPTS_VALUE) {
            const double tb = av_q2d(time_base_);
            if (tb > 0.0) start_video = (double)first_video_pts_ * tb;
        }
        audio_gate_.present_pending = false;
        audio_gate_.armed_since_ms.store(0, std::memory_order_relaxed);
        mnpStartupProbeTick("audio_gate_released");   // 【启动分段计时】首帧呈现后放行音频
        synchronizer_.setAudioStartPts(anchor_pts);
        audio_gate_.first_pts = AV_NOPTS_VALUE;
        // 先锚定时钟再启动设备：旧顺序 start→anchor 之间回调会读到
        // 上一位置的旧锚点，起播瞬态实测 -0.8s（丢帧后才收敛）。
        audio_output_.anchorAudioClock(anchor_pts);
        // 【拖动静音】门控起播=音频可听起点：恢复增益（连击窗内仍保持静音）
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
            startAudioOutputAndRebase();
            seektrace::log("audio.start.end",
                           seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                           "");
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
        // 放行即复位看门狗计时：后续 / 重武装时预算从零重算，
        // 否则旧 arm 时间戳会让看门狗在重武装后立即抢跑（实测覆盖掉刚锚定
        // 的正确锚点，二次 start 用陈旧 landing 重锚 → 锚点偏离 295s）。
        audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
        checkAudioAnchor(anchor_pts, start_video, "present");
        MNP_LOGD_OUT("Audio", "Audio output started after first frame present");
        jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 0, 0,
                                      anchor_pts, landing, start_video);
        jishi::pipeline::diag::set_gate_armed(false);
}

// 音轨切换请求（解码器重建必须在本线程）。
void AsyncPipeline::applyAudioSwitchRequest() {
        // 音轨切换请求：解码器重建也必须在本线程执行（同上原因）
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
                    MNP_LOGE_STREAM_ERR("Audio", "audio switch decoder init failed: stream="
                                        << sw);
                }
            }
        }
}

// 无音轨会话：释放旧 AudioDecoder（幂等），清队列与门控/输出状态。
// 有音频线程时由音频线程调用；起播本来就没有音频线程时由 demux 线程直接调用。
void AsyncPipeline::teardownAudioDecoderForNoTrack() {
    audio_decoder_.close();
    if (!audio_queue_) audio_queue_ = std::make_unique<AudioFrameQueue>();
    audio_queue_->clear();
    audio_output_.stop();
    audio_output_.invalidateAudioClock();
    // 无音轨/音频重建失败后干净复位同步器，避免后续点播/无音轨媒体时间沿用旧锚点。
    synchronizer_.resetAudioClock();
    audio_decoder_.setTrimUntil(-1.0);
    display_tempo_.store(1.0, std::memory_order_relaxed);
    pause_.audio_start_gate_ = false;
    first_audio_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
    audio_gate_.first_pts.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
    audio_gate_.first_audio_ms.store(0, std::memory_order_relaxed);
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
}

// reopen/ABR 后音频解码器重建：必须在音频解码线程执行并回报握手结果。
void AsyncPipeline::applyAudioReinitRequest() {
    int stream = -1;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lk(audio_reinit_mu_);
        if (!audio_reinit_pending_) return;
        audio_reinit_pending_ = false;
        stream = audio_reinit_stream_;
        seq = audio_reinit_req_seq_;
    }
    bool ok = false;
    if (running_.load(std::memory_order_relaxed)) {
        if (stream == kAudioReinitNoTrack) {
            teardownAudioDecoderForNoTrack();
            ok = true;
        } else if (stream >= 0) {
            jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
            AVFormatContext* fmt = sess.fmt;
            // 保留设备输出采样率：换源不重开设备，新轨由 swr 重采样到该率
            audio_decoder_.setOutputRate(audio_out_rate_);
            if (fmt && audio_decoder_.init(stream, fmt)) {
                ok = true;
                display_tempo_.store(audio_decoder_.appliedTempo(),
                                     std::memory_order_relaxed);
                if (audio_queue_) {
                    audio_queue_->clear();
                }
                audio_decoder_.setTrimUntil(-1.0);
                pause_.audio_start_gate_ = (audio_queue_ != nullptr);
                first_audio_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
                audio_gate_.first_pts.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
                audio_gate_.first_audio_ms.store(0, std::memory_order_relaxed);
                audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
                audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
                MNP_LOGD_STREAM_OUT("Audio", "reopen decoder applied stream=" << stream
                                    << " out_rate=" << audio_out_rate_);
            } else {
                MNP_LOGE_STREAM_ERR("Audio", "reopen decoder init failed: stream=" << stream);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(audio_reinit_mu_);
        if (seq >= audio_reinit_done_seq_) {
            audio_reinit_done_seq_ = seq;
            audio_reinit_ok_ = ok;
        }
    }
    audio_reinit_cv_.notify_all();
}

// 首个音频帧：门控记录锚点，或非门控路径对齐并起播。
// true = 陈旧帧已请求 flush，调用方 unref + continue。
bool AsyncPipeline::handleFirstAudioFrame(double audio_pts) {
            if (first_audio_pts_ == AV_NOPTS_VALUE) {
                first_audio_pts_ = audio_pts;
                if (pause_.audio_start_gate_) {
                    // 【音画同步】门控期间：只记录首个音频 PTS，等首帧视频
                    // （或 3s 超时）再统一启动时钟与输出，保证内容同时起步
                    audio_gate_.first_pts = audio_pts;
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    audio_gate_.first_audio_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                } else {
                    // 落点已锚定时：只有**落后于落点**（上一位置残帧）或**离谱
                    // 超前**（纪元错位）才算陈旧；落点后 0.75~3s 的读前属正常
                    // 产出（同 discardStaleAudioGate 的口径）。
                    if (seek_coord_.seek_landing_known_.load(std::memory_order_relaxed)) {
                        const double ref = audioGateLandingRef();
                        const double d = audio_pts - ref;
                        const bool stale = gate_ref_fix_ ?
                            (d < -sync_window::kStaleAnchorToleranceS ||
                             d > sync_window::kStaleAnchorAheadS)
                            : (std::fabs(d) > sync_window::kStaleAnchorToleranceS);
                        if (stale) {
                            MNP_LOGW_STREAM_ERR("Audio", "stale first audio (pts=" << audio_pts
                                                << "s landing=" << ref
                                                << "s) -> dropped");
                            if (audio_queue_) {
                                audio_queue_->clear();
                            }
                            audio_flush_req_.store(true, std::memory_order_relaxed);
                            first_audio_pts_ = AV_NOPTS_VALUE;
                            pause_.audio_start_gate_ = true;
                            gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                                                std::memory_order_relaxed);
                            return true;
                        }
                    }
                    double anchor_pts = audio_pts;
                    alignLiveAudioStart(anchor_pts);   // 无门控路径同样对齐
                    synchronizer_.setAudioStartPts(anchor_pts);
                    // 先锚定时钟再启动设备：旧顺序下 start 后到 anchor
                    // 之间设备已消费数据，回调读到上一位置的旧锚点（实测 -0.8s 抖动）。
                    audio_output_.anchorAudioClock(anchor_pts);
                    if (audio_queue_) {
                        startAudioOutputAndRebase();
                    }
                    compensateAudioStartClock(anchor_pts);
                    checkAudioAnchor(anchor_pts, videoContentClock(), "audio-nongate");
                    // 纯音频文件没有视频落点：首个音频帧就是本拍落点，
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
    return false;
}

// 门控超时释放；true = 包已消费，调用方 unref + continue。
bool AsyncPipeline::handleAudioGateTimeout() {
        if (pause_.audio_start_gate_ && audio_gate_.first_pts != AV_NOPTS_VALUE) {
            // seek 在途/待消费或连击静默窗内，超时兜底
            // 让位：连击期间 last_seek_landing_sec_ 停在几拍之前的旧落点
            // （让位后落点帧尚未呈现/采纳），此时超时路径拿它做 stale
            // 判定与 retry-limit 降级，会把音频锚到旧落点（实测音频落后
            // 视频钟 80s）。让位后由新 seek 的落点帧呈现（present 路径，
            // 参考同拍）放行。
            if (seekQuietWindowActive()) {
                audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
                return true;
            }
            // 精确追赶仍在途（视频还在解码丢弃 K→T）时超时兜底不放行：
            // 音频抢跑冻结画面正是用户失步症状。让位等落点帧呈现（present 路径）
            // 或追赶到点放弃后的重锚。 已把追赶钉在预算内，此处兜底防长尾。
            if (seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed) >= 0.0) {
                audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
                return true;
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
                headless_ ? sync_window::kGateHeadlessTimeoutMs
                          : (exact_pending ? sync_window::kGateExactPendingMs
                                           : sync_window::kGateReleaseTimeoutMs);
            if (now_ms - audio_gate_.first_audio_ms > gate_timeout_ms) {
                if (discardStaleAudioGate("timeout")) {
                    return true;
                }
                pause_.audio_start_gate_ = false;
                // headless：兜底触发时同时放行视频推进（宿主一直不呈现，退回旧行为）
                headless_gate_timeout_.store(true, std::memory_order_relaxed);
                double anchor_pts = audio_gate_.first_pts;
                alignLiveAudioStart(anchor_pts);   // 同门控释放路径
                synchronizer_.setAudioStartPts(anchor_pts);
                audio_gate_.first_pts = AV_NOPTS_VALUE;
                // 先锚定时钟再启动设备（同上）。
                audio_output_.anchorAudioClock(anchor_pts);
                if (audio_queue_) {
                    startAudioOutputAndRebase();
                }
                compensateAudioStartClock(anchor_pts);
                checkAudioAnchor(anchor_pts, videoContentClock(), "audio-timeout");
                MNP_LOGW_STREAM_ERR("Audio", "Audio start gate timed out ("
                                    << gate_timeout_ms << "ms), audio started");
                jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 2, 0,
                                              anchor_pts, audioGateLandingRef(),
                                              getCurrentTime());
                jishi::pipeline::diag::set_gate_armed(false);
            }
        }
    return false;
}

// 重试上限后的降级：锚到最近落点音频，或清队后锚回落点。
void AsyncPipeline::adoptNearestLandedAudioOrDegrade(double landing) {
        const double stale_anchor = audio_gate_.first_pts;
        double cand = AV_NOPTS_VALUE;
        const bool has_cand =
            audio_queue_ && audio_queue_->dropBefore(landing, &cand) &&
            cand >= landing &&
            (cand - landing) <= sync_window::kStaleAnchorToleranceS;
        struct timespec cts;
        clock_gettime(CLOCK_MONOTONIC, &cts);
        const long long now_ms =
            (long long)cts.tv_sec * 1000 + cts.tv_nsec / 1000000;
        if (has_cand) {
            first_audio_pts_ = cand;
            audio_gate_.first_pts = cand;
            audio_gate_.first_audio_ms = now_ms;
            diag::record(diag::kGateRelease, 3, 0, cand, landing, cand - landing);
            MNP_LOGW_STREAM_ERR("Audio", "retry limit -> adopt nearest landed audio "
                                "anchor=" << cand << "s landing=" << landing
                                << "s (stale " << stale_anchor
                                << "s dev=" << (stale_anchor - landing)
                                << "s) -> dev=" << (cand - landing) << "s");
        } else {
            if (audio_queue_) {
                audio_queue_->clear();
            }
            audio_flush_req_.store(true, std::memory_order_relaxed);
            first_audio_pts_ = landing;
            audio_gate_.first_pts = landing;
            audio_gate_.first_audio_ms = now_ms;
            diag::record(diag::kGateRelease, 4, 0, landing, landing,
                         stale_anchor - landing);
            MNP_LOGW_STREAM_ERR("Audio", "retry limit -> no landed audio, degrade "
                                "anchor=landing=" << landing << "s (stale "
                                << stale_anchor << "s dev=" << (stale_anchor - landing)
                                << "s) re-align from landing");
        }
}

// 有更新的 seek 在途：放弃本次放行并清陈旧锚点。true = 调用方直接返回。
bool AsyncPipeline::abandonGateForPendingSeek() {
    // "期间又发生 seek"改为真实的在途判定。旧判据比较
    // seek_target_time_ 与落点，但关键帧模式下两者几乎必然不等（落点 K 落后
    // 目标 T 一个 GOP 以内）⇒ 单发与连击的每一次陈旧判定都被作废，陈旧锚点
    // 畅通放行（实测 anchor 比落点超前 3.5~5.7s，起播即音画不同步）。真正需要
    // 让位的只有"更新的 seek 请求在途"：它的 executeSeek 会 flush 并重新布防，
    // 这里放弃本次放行并清掉陈旧锚点/首帧标记，解码线程从当前位置重新记录。
    // intent 分离判据已前移到 delta 计算之前（见上方），此处保持
    // 原有的 pending/in-flight 在途判定。
    if (seek_coord_.seek_req_pending_.load() ||
        seek_coord_.seek_in_flight_.load()) {
        first_audio_pts_ = AV_NOPTS_VALUE;
        audio_gate_.first_pts = AV_NOPTS_VALUE;
        audio_gate_.first_audio_ms = 0;
        audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
        audio_gate_.arm_ms.store(0, std::memory_order_relaxed);   // 重武装重置看门狗预算
        pause_.audio_start_gate_ = true;
        gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        return true;   // 调用方等下一次呈现（新 seek 的落点帧）
    }

    return false;
}

// 陈旧门控收尾：保留落点后音频或清队重布防。
void AsyncPipeline::applyStaleGateDiscard(double landing, bool kept,
                                          double kept_pts, const char* where) {
    if (kept) {
        MNP_LOGW_STREAM_ERR("Audio", "stale gate discarded: anchor="
                            << audio_gate_.first_pts << "s landing=" << landing << "s ("
                            << where << ") -> drop prefix, keep landed audio front="
                            << kept_pts << "s");
        diag::record(diag::kGateDiscard, 1, 0, audio_gate_.first_pts,
                     landing, audio_gate_.first_pts - landing);
    } else {
        MNP_LOGW_STREAM_ERR("Audio", "stale gate discarded: anchor="
                            << audio_gate_.first_pts << "s landing=" << landing << "s ("
                            << where << ") -> no landed audio, rearm");
        diag::record(diag::kGateDiscard, 0, 0, audio_gate_.first_pts,
                     landing, audio_gate_.first_pts - landing);
    }
    audio_flush_req_.store(true, std::memory_order_relaxed);
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    pause_.audio_start_gate_ = true;
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    if (kept) {
        // 队首就是落点后第一块可播 PCM：锚点/首音频帧都用它。
        // first_audio_pts_ 非 NOPTS 还让解码线程不再改写 audio_gate_.first_pts
        //（否则锚点会被"更晚解出的帧"覆盖，等于回到旧缺陷）。
        first_audio_pts_ = kept_pts;
        audio_gate_.first_pts = kept_pts;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        audio_gate_.first_audio_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    } else {
        if (audio_queue_) {
            audio_queue_->clear();
        }
        first_audio_pts_ = AV_NOPTS_VALUE;
        audio_gate_.first_pts = AV_NOPTS_VALUE;
        audio_gate_.first_audio_ms = 0;
    }
}

// 看门狗强制放行的锚点选择（真实落点/保留队首/门控锚点）。
double AsyncPipeline::selectWatchdogAnchor(double landing) {
    // 与 discardStaleAudioGate 同一保护：landing 属旧 seek 纪元
    // （|intent−landing|>5s，超出合法 GOP 滞后）而门控锚点已对准 intent 时，
    // 锚点选门控值而非陈旧 landing 的保留队首（实测覆盖好锚点 → 偏离 295s）。
    const double intent_w =
        seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    const bool a17_anchor_guard =
        intent_w > 0.0 &&
        std::fabs(intent_w - landing) > kIntentLandingGapS &&
        audio_gate_.first_pts != AV_NOPTS_VALUE &&
        std::fabs(audio_gate_.first_pts - intent_w) <=
            sync_window::kStaleAnchorToleranceS;
    double kept = AV_NOPTS_VALUE;
    double anchor = AV_NOPTS_VALUE;
    if (a17_anchor_guard) {
        // landing 属旧 seek 纪元而门控锚点已对准 intent：锚门控值。
        // 必须先于 landing 基准的 dropBefore 判定，否则保留队首又是旧纪元音频。
        anchor = audio_gate_.first_pts;
    } else if (audio_queue_->dropBefore(landing, &kept) && kept != AV_NOPTS_VALUE &&
               kept >= landing &&
               (kept - landing) <= sync_window::kStaleAnchorToleranceS) {
        // 落点之后确实有已解出的 PCM：锚到保留队首（绝不播落点前的内容）。
        // 与 discardStaleAudioGate 同窗口：保留队首落在落点
        // 后 0.75s 之外（解码读前过头/旧位置残帧）不能当锚点，否则音频内容
        // 超前画面起播（实测超前方差 3.5~5.7s）。
        anchor = kept;
    } else if (audio_gate_.first_pts != AV_NOPTS_VALUE &&
               (landing <= 0.0 || audio_gate_.first_pts >= landing - 0.05)) {
        anchor = audio_gate_.first_pts;
    } else {
        // 没有落在基线之后的 PCM：清掉旧前缀并把解码器裁到基线，按基线锚定
        // 先让设备跑起来（静音欠载），等基线后的 PCM 到达自然接上。
        // 【切台】旧实现会把落后基线 ~1s 的 gated 锚点直接起播，内容永久
        // 落后画面；这里宁可短暂静音也不用旧内容。
        audio_queue_->clear();
        if (landing > 0.0) audio_decoder_.setTrimUntil(landing);
        anchor = (landing > 0.0) ? landing
                                 : audio_gate_.first_pts.load(std::memory_order_relaxed);
    }

    return anchor;
}

// 看门狗起播与失败重武装。false = 调用方直接返回。
bool AsyncPipeline::startWatchdogAudio(double anchor, double landing,
                                       long long now, long long arm) {
    audio_gate_.present_pending = false;
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    audio_gate_.first_pts = AV_NOPTS_VALUE;
    synchronizer_.setAudioStartPts(anchor);
    audio_output_.anchorAudioClock(anchor);   // 先锚后启：避免回调读到旧锚点
    startAudioOutputAndRebase();
    // 看门狗强制放行也必须走同一补偿，绝不能把媒体钟落成 0。
    compensateAudioStartClock(anchor);
    if (!audio_output_.isOpen()) {
        // 端点失效/重建失败：把门控重新武装，1.5s 后重试——否则一次
        // 重建失败会让音频永久无声（而这正是原始现场"再也起不来"的形态）。
        pause_.audio_start_gate_.store(true, std::memory_order_release);
        audio_gate_.arm_ms.store(now, std::memory_order_relaxed);
        MNP_LOGW_STREAM_ERR("Audio", "gate.watchdog_start_failed action=rearm retry_ms="
                  << sync_window::kGateWatchdogForceMs);
        return false;
    }
    checkAudioAnchor(anchor, videoContentClock(), "watchdog");
    MNP_LOGW_STREAM_ERR("Audio", "gate watchdog forced start at " << anchor
                        << "s (armed " << (now - arm) << "ms, landing " << landing << "s)");
    jishi::pipeline::diag::record(jishi::pipeline::diag::kGateRelease, 1, 0,
                                  anchor, landing, (double)(now - arm));

    return true;
}

// 音频解码线程顶部：消费 flush 请求与精确追赶的重锚请求。
void AsyncPipeline::applyAudioFlushRequest() {
    if (audio_flush_req_.exchange(false)) {
        audio_decoder_.flush();
        // 精确追赶放弃后的重锚：清掉旧目标 T 的门控锚点，让音频从新落点
        // 重解时重新记录 gated 锚点（与落点帧呈现的 present 重锚同拍），并重新
        // 武装门控等落点帧呈现，绝不拿旧目标 T 的残留 PCM 起播。
        if (audio_gate_reanchor_req_.exchange(false)) {
            audio_gate_.first_pts.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
            first_audio_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
            audio_gate_.first_audio_ms.store(0, std::memory_order_relaxed);
            pause_.audio_start_gate_ = true;
        }
    }
}

// 精确裁剪确认：第一块 >= 目标的 PCM 已产出（原 audioDecodeLoop 段）。
void AsyncPipeline::noteAudioTrimAck(double audio_pts) {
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
// discardStaleAudioGate 的 早期放行守卫（原样迁出）。true=按当前锚点放行。
bool AsyncPipeline::audioGateEarlyReleaseMatched(double landing) {
    // 纯早期放行守卫（只防错误重锚，绝不延迟放行）：
    // 长按 cross-trip 实测（seed 2024，1.mkv）：松手 settle 已被 demux 消费
    // （pending/in-flight 假、 的 gen 同手势不变），本函数被上一拍 hop 的
    // 落点帧 present 触发，拿着旧 landing(606.073) 走重裁路径，把**已经对准
    // intent 的好锚点(432s)**替换成旧落点音频(606.08s) → 音频内容领先画面
    // 174.5s、播放钟冻结。intent 不随落点回写（见 seek_coordinator.h）。
    // 判据：landing 与 intent 分离超过 5s（关键帧模式合法滞后一个 GOP，
    // 4K 可到 ~5s；超出只可能是旧 seek 纪元）而门控锚点已≈intent（≤0.75，
    // 新位置的解码产出）⇒ 本次重裁的一切 landing 基准都不可信，直接以当前
    // 锚点放行。锚点也没对准 intent 时不动（维持既有路径，由 /重试上限
    // 兜底）——此前版本的"让位重武装"分支会把放行拖到新落点解码完成，
    // 4K10 上 2~5s，触发 audio-invalid/no-recovery 回归，已删除。
    const double intent_now =
        seek_coord_.seek_intent_time_.load(std::memory_order_relaxed);
    if (intent_now > 0.0 &&
        std::fabs(intent_now - landing) > kIntentLandingGapS &&
        audio_gate_.first_pts != AV_NOPTS_VALUE &&
        std::fabs(audio_gate_.first_pts - intent_now) <=
            sync_window::kStaleAnchorToleranceS) {
        MNP_LOGD_STREAM_OUT("Audio",
                            "stale-gate skip: landing stale (" << landing
                            << "s) but anchor matches intent (" << intent_now
                            << "s) -> release as-is");
        return true;
    }
    return false;
}

// discardStaleAudioGate 的重试上限降级（原样迁出）。true=已降级处置。
bool AsyncPipeline::degradeAudioGateOnRetryLimit(double landing) {
    // 重试上限不再"带着陈旧锚点硬放行"（旧行为实测锚点比
    // 落点早 0.85~0.94s：起播即带固定偏差，画面靠丢帧追）。改为在候选音频里
    // 挑**离真实落点最近**的一帧当锚：dropBefore 只保留 PTS >= 落点的块，队首
    // 就是最接近落点、可以合法播出的 PCM（保留窗口与正常路径一致 ≤0.75s）。
    // 确实没有可用落点音频时明确降级：清掉旧前缀、锚点回落到落点本身并请求
    // 解码器从落点重解（设备按"落点 + 欠载静音"推进）——绝不拿落点前的音频开播。
    if (seek_coord_.seek_audio_gate_retries_ >= 2) {
        adoptNearestLandedAudioOrDegrade(landing);
        return true;
    }
    return false;
}

// switchAudioTrack 的轨号校验（原样迁出）。
bool AsyncPipeline::resolveAudioTrackSwitch(int index, int* new_stream) {
    const int count = demuxer_.getAudioTrackCount();
    if (count < 2 || !audio_queue_) {
        showOsd("无其他音轨", 1500, 1);
        return false;
    }
    if (index < 0 || index >= count) return false;
    *new_stream = demuxer_.getAudioTrackStreamIndex(index);
    if (*new_stream < 0) {
        showOsd("切换失败", 1500, 1);
        return false;
    }
    return true;
}

// switchAudioTrack 的重锚（seek 或 flush 回退，原样迁出）。
void AsyncPipeline::reanchorAudioTrackSwitch() {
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
        audio_gate_.first_pts = AV_NOPTS_VALUE;
        audio_gate_.first_audio_ms = 0;
        gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        headless_gate_timeout_.store(false, std::memory_order_relaxed);
    }

}

// 音频解码循环的等待门（seek 决策/暂停/seek 中，原样迁出）。
bool AsyncPipeline::audioLoopShouldWait() {
        // 等视频端给出"是否精确裁剪"的统一决策（约一帧解码时间）
        if (!awaitAudioSeekDecision()) {
            // 【seek 取证】原 5ms 轮询在 seek 里就是一段白等
            // （实测 aseek->flush / flush->firstdec 各出现 5~7ms 台阶）。
            // 决策落定由视频端置位，这里 1ms 粒度足够，且只在 seek 期间生效。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }

        // 如果在 seek 或 pause 中，等待
        if (is_seeking_ || pause_.paused_) {
            // seek 期间音频线程要尽快看到门控解除（原 10ms 台阶）；暂停态
            // 没有时限要求，保持 10ms 以免空转耗 CPU。
            const int gate_ms = is_seeking_.load() ? 2 : 10;
            std::this_thread::sleep_for(std::chrono::milliseconds(gate_ms));
            return true;
        }

    return false;
}

// 音频解码循环的取包（原样迁出）。false=本拍无包可解。
bool AsyncPipeline::popAudioPacketForDecode(AVPacket* pkt) {
        // 从音频包队列读取
        if (!audio_packet_queue_ || !audio_packet_queue_->pop(pkt, 100)) {
            return false;
        }
        // 切换瞬间的在途旧流包：不可交给新解码器（会解出垃圾）
        if (pkt->stream_index != audio_stream_index_.load()) {
            av_packet_unref(pkt);
            return false;
        }

    return true;
}

// 门控放行的迟到锚点等待（原样迁出）。true=保持 pending 等下一次呈现。
bool AsyncPipeline::audioGateLeadWaitPending(double anchor, double landing) {
    if (!pause_.paused_.load(std::memory_order_relaxed) &&
        !pause_.audio_start_gate_.load(std::memory_order_relaxed) &&
        anchor != AV_NOPTS_VALUE && landing > 0.0) {
        const double video_now = getCurrentTime();
        // 提前放行补偿：旧判据用 anchor−请求目标 决定是否等，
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
                long long since = audio_gate_.delay_since_ms.load(std::memory_order_relaxed);
                if (since == 0) {
                    since = now_ms;
                    audio_gate_.delay_since_ms.store(since, std::memory_order_relaxed);
                    MNP_LOGI_STREAM_OUT("Audio", "audio start delayed ~"
                                        << (long long)((anchor - video_now) * 1000)
                                        << "ms (anchor ahead of video)");
                }
                if (now_ms - since < sync_window::kGateLeadWaitCapMs) {
                    return true;  // 保持 pending，下一次呈现再试
                }
            }
        }
    }

    return false;
}

// 冷启动门控释放帧钉基线（原样迁出）。
void AsyncPipeline::pinBaselineToGateReleaseFrame(double anchor_pts) {
        // 冷启动基线钉帧（开关 MNP_F6_PIN_RELEASE，默认开）：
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
                audio_gate_.presenting_frame_pts.load(std::memory_order_relaxed);
            if (rel_pts != AV_NOPTS_VALUE) {
                first_video_pts_ = rel_pts;
                video_baseline_has_audio_ = true;
                video_wait_audio_frames_ = 0;
                anchor_wait_started_ = false;
                MNP_LOGD_STREAM_OUT("Sync",
                                    "baseline pinned to gate-release frame pts="
                                    << rel_pts << " anchor=" << anchor_pts);
            }
        }

}

// 音轨索引选择（原样迁出）。
void AsyncPipeline::selectAudioStreamIndexFrom(AVFormatContext* fmt_ctx) {
    // 换台重入：上一部片子的音轨索引不能带进新容器（实测 720p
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

}

// 无音轨源的设备/队列摘除（原样迁出）。true=无音轨已处置。
bool AsyncPipeline::teardownAudioForMissingTrack() {
    if (audio_stream_index_ >= 0) return false;
    // 换到无音频源：设备不重开，但要停播并摘掉旧队列——
    // 旧 AudioFrameQueue 随后会被替换/析构，解码器与输出不能还指着它。
    audio_output_.stop();
    audio_output_.invalidateAudioClock();
    audio_decoder_.setQueue(nullptr);
    audio_output_.setQueue(nullptr);
    audio_queue_.reset();
    return true;
}

// 音频队列接线与输出初始化（原样迁出）。
void AsyncPipeline::initAudioQueueAndOutput() {
    audio_queue_ = std::make_unique<AudioFrameQueue>();
    audio_decoder_.setQueue(audio_queue_.get());
    // 【音频背压】队列满时解码线程等待消费，绝不丢 PCM；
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
        MNP_LOGW_ERR("Audio", "output.init_failed reason=no_device_or_busy "
                              "action=mute_only video_continues=1");
    }

}

}} // namespace jishi::pipeline
