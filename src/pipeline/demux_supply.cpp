// demux 供数：音频包入队/让位（自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "pipeline/seek_coordinator.h"
#include "core/config/mnp_env.h"
#include "pipeline/startup_probe.h"
#include "pipeline/sync_diag.h"
#include "util/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>

namespace jishi { namespace pipeline {

// demuxLoop 的音频包入队段（原样搬出）：门控挂起期让位、满队列背压。
// 返回 true = 本包已被丢弃/消费，调用方应 continue；false = 已入队，
// 由调用方在循环尾统一 unref。
bool AsyncPipeline::enqueueAudioPacketFromDemux(AVPacket* pkt) {
    if (!audio_packet_queue_) return false;

                // 【门控挂起期音频包让位】门控未放行期间设备不消费，PCM 环
                // （~5s）被解码线程填满后 pushBlocking 背压（pushWaiting）→
                // 音频解码线程停摆 → 音频包队列（50 深）填满 → demux 每包阻塞
                // 2s（安全阀丢最旧），夹在音频包之间的视频包被拖着走 ⇒
                // video_no_data ~2s、起播后画面等音频钟数秒。
                // 让位覆盖两段：武装段（audio_start_gate_）与"已放行、设备尚未
                // start"的 pending 段（audio_gate_.present_pending，被 burst
                // 250ms/ 1s 推迟）。pending 段以前不在让位窗口内，正是这条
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
                    return true;
                }
                // 【复审修复】满时背压等待，不再静默丢最旧包；停止/seek/flush 立即放弃
                // 等统一裁剪决策期间同样立即放弃：播放态 settle 的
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
                           // 【seek 取证】请求已投递但尚未被本线程消费时，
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
                return false;
}

void AsyncPipeline::accountDemuxAbr(double read_ms) {
    double worker_slow_ms =
        io_worker_active_ ? io_worker_->drainStallMs() : 0.0;
    if (hls_active_ && abr_enabled_) {
        // 【架构债抽取】窗口累计/结算委托 net_（时间用单调时钟毫秒）
        if (io_worker_active_) {
            net_.abrAddSlowMs(worker_slow_ms);
        }
        const long long now_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        const double feed_ms = io_worker_active_ ? 0.0 : read_ms;
        double stall_ratio = 0.0;
        if (net_.abrAccumulate(feed_ms, now_ms, &stall_ratio)) {
            abrTick(stall_ratio);
        }
    }
}

void AsyncPipeline::demuxPaceSleep(std::chrono::steady_clock::time_point decode_end,
                                   std::chrono::steady_clock::time_point& pace_mark,
                                   double frame_interval_ms) {
    // 速率节制：控制解码速度不超过实时帧率
    // 【解冻结-3】步进节流必须按播放倍速缩放。固定 33.3ms(=30fps) 在 1x 下
    // 只是"别抢跑渲染端"，但 2x 需要 48fps 供帧；固定值把供数钉在 30fps，
    // 音频包同样被限流 ⇒ WSOLA 每回调都 starved ⇒ 欠载不解除 ⇒ 音频时钟冻结
    // （实测 4K 2x：demux 1.33x 上限、pcm 恒 0、rel 恒 0.06）。倍速由 setSpeed
    // 的原子值直接读（speed_ 本身即 atomic，镜像已删）。
    // 【解冻结-4】节流按"距上次节流点的墙钟"算，而不是只减本拍解码耗时：
    // demux 一拍只读一个包（视频或音频），音频拍的耗时落在两个视频拍之间，
    // 只减 decode_ms 会漏掉它 ⇒ 0.5x 下 15×66.6ms 就吃满 1s，音频包预算为负，
    // 实测 PCM 每回调都欠载（GL 路径 1x 窗口只剩 15 帧/3s）。
    const double loop_ms =
        std::chrono::duration<double, std::milli>(decode_end - pace_mark).count();
    pace_mark = decode_end;
    const double pace_speed = std::max(0.25, std::min(4.0,
        speed_.load(std::memory_order_relaxed)));
    double sleep_ms = frame_interval_ms / pace_speed - loop_ms;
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
        // 【seek 取证】整块睡（最长 66ms）会把 seek 请求的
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
}

// 直播视频包 DTS 步长超阈值：清暂存 + flush 解码器 + 重新武装关键帧门。
static constexpr double kLivePtsResyncGapS = 2.0;

void AsyncPipeline::handleLiveVideoPtsResync(AVPacket* pkt,
                                             std::deque<AVPacket*>& v_pending) {
    // 【直播 PTS 断续重同步】包级 DTS 步长超阈值 = 时间轴断了：直播源
    // 侧 re-baseline（实测 +19/+30s）与长暂停后恢复追直播沿（实测
    // +49s）都只落在音频/时钟层处置，视频解码器从未重同步——孤儿 GOP
    // 的 "Could not find ref with POC" 错误解码实测 ~65ms/帧（健康
    // 0.1ms，约 700 倍），demux 单线程被它占满后音频包读不出来，
    // 音视频双双断供（fps 7~15、欠载风暴），只能靠换台自救。此处
    // flush 解码器 + 重新武装关键帧门（同切台路径）：首个关键帧起解，
    // dec_ms 回落，供数恢复。阈值 2.0s 在慢速噪声（HLS 分段重叠
    // ±1.02s，渲染侧已能廉价处置）之上、实测破坏性跳变（8~49s）之下。
    // 基线随每包更新；触发包也更新（门跳过期间的包不再重复触发）。
    const int64_t dts_ref =
        pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    if (is_live_stream_ && av_q2d(time_base_) > 0.0 &&
        dts_ref != AV_NOPTS_VALUE) {
        if (demux_last_video_dts_ != AV_NOPTS_VALUE) {
            const double gap_s = (double)(dts_ref - demux_last_video_dts_) *
                                 av_q2d(time_base_);
            if (std::fabs(gap_s) > kLivePtsResyncGapS) {
                const size_t vpend_n = v_pending.size();
                for (AVPacket* p : v_pending) {
                    if (p) av_packet_free(&p);
                }
                v_pending.clear();
                video_decoder_.flush();   // 与 decode 同线程（demux），直接调用安全
                video_wait_key_ = true;
                video_wait_key_start_ms_ = 0;
                video_skip_pkts_ = 0;
                MNP_LOGW_STREAM_ERR("Demuxer", "video.pts_resync gap_s="
                                    << gap_s << " vpend=" << vpend_n
                                    << " action=flush+wait_key");
                demux_last_video_dts_ = AV_NOPTS_VALUE;
                return;
            }
        }
        demux_last_video_dts_ = dts_ref;
    }
}

// 切台/重同步后的关键帧门：非关键帧且未超时则丢弃本包。
// 返回 true = 已 unref，调用方直接 continue；false = 可继续解码。
bool AsyncPipeline::videoKeyframeGateSkip(AVPacket* pkt) {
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
            return true;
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
    return false;
}

// 严格码流顺序：新包先压回队尾，取最老暂存包送解码。
static constexpr size_t kVPendingCap = 64;

void AsyncPipeline::restoreStreamOrderBeforeDecode(AVPacket*& pkt,
                                                    std::deque<AVPacket*>& v_pending,
                                                    bool have_pkt) {
    // 【严格码流顺序】队列有空位且暂存非空时，手上若是刚读到的新包，
    // 必须先解暂存里最老的包：直接把新包送解码会让解码器收到乱序码流
    // （HEVC 参考链断裂、静默丢帧）。新包压回队尾，送解码顺序恒等于
    // 码流顺序。只在"即将解码、暂存不会再次入队"时重排（队列有空位，
    // 下方暂存分支不会命中）；clone 失败时保持原顺序，宁可一次乱序
    // 也不丢包。
    if (!have_pkt && !v_pending.empty() && video_queue_ &&
        video_queue_->size() < video_queue_->capacity()) {
        AVPacket* oldest = v_pending.front();
        AVPacket* cloned = av_packet_clone(pkt);
        if (cloned) {
            v_pending.pop_front();
            v_pending.push_back(cloned);
            av_packet_unref(pkt);
            av_packet_move_ref(pkt, oldest);
            av_packet_free(&oldest);
        }
    }
}

// 视频队列满且音频活跃：按序暂存；暂存满则等待，超时丢弃并记账。
// 返回 true = 本包已消费（调用方 continue）；false = 可继续解码。
bool AsyncPipeline::stashVideoPacketIfQueueFull(AVPacket* pkt,
                                                std::deque<AVPacket*>& v_pending) {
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
                return true;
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
                return true;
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
            return true;
        }
    }
    return false;
}

// 追赶段跳过非参考帧时，距落点保留全解码的余量（秒）。
static constexpr double kTrimSkipMarginSec = 0.25;

// 视频解码/精确 trim/落点入队/节拍。返回 true = 本包已消费（调用方 continue）。
bool AsyncPipeline::decodeAndEnqueueVideoPacket(AVPacket* pkt, double& decode_busy_ms,
                                                int& decode_frames,
                                                std::chrono::steady_clock::time_point& pace_mark,
                                                double frame_interval_ms) {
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

    // 延迟软解回退期间解码器内部暂存包超软水位时上游稍作节流（包留在上游有界队列，
    // 不丢包也不无限堆进解码器 pending_pkts_），让回退重试尽快追上。
    if (video_decoder_.decodeBackpressured()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    AVFrame* frame = video_decoder_.decode(pkt);
    const double dec_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - decode_start).count();
    decode_busy_ms += dec_ms;
    if (seek_prof_enabled_ && seek_prof_armed_) {
        // 把"解出帧"与"被 skip_frame 丢弃的包"分开计时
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
        return true;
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
        // 精确 seek：解码但丢弃目标前的帧（不出画、不占队列）。
        // `continue` 前必须 unref 包；丢弃不清 pause_.paused_seek_decode_one_，
        // 暂停态 seek 会一直读到落点帧为止（门控在 push 才收口）。
        // 暂停态首个解码帧 K 例外：不丢弃，落到下面正常入队先上屏，
        // 后续帧继续按 trim 丢弃直到 T。
        bool pause_k_frame = false;
        double pause_k_sec = -1.0;
        {
            const double trim_v =
                seek_coord_.seek_trim_video_until_.load(std::memory_order_relaxed);
            if (trim_v >= 0.0 && frame->pts != AV_NOPTS_VALUE) {
                const double fsec = frame->pts * av_q2d(time_base_);
                // 首个解码帧 = 关键帧落点 K：现场估算追赶成本再决定
                // 决策核心（fd/gap/cost/keep 公式 + trim decide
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
                        // 【测试钩子】MNP_TEST_TRIM_DELAY_MS：每个被丢弃的追赶帧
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
                            // 到点放弃追赶，当前帧当落点。旧实现只告警不放弃：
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
                            MNP_LOGI_STREAM_OUT("Seek", "exact trim deadline reached, land at "
                                      << fsec << "s (target " << trim_v
                                      << "s), audio re-align from landing");
                            // 不 continue：当前帧作为落点帧继续入队/呈现。
                        } else if (pause_.paused_.load(std::memory_order_relaxed) &&
                                   pause_k_deliver_.exchange(false, std::memory_order_relaxed)) {
                            // 暂停态首帧 K：先送显（不等 K→T 解码）。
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
                            return true;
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
        // 隔行源自动检测 + blend 去隔行（MNP_DEINT=0 关闭）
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
            audioGateHolding() && audio_gate_.first_pts != AV_NOPTS_VALUE;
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
            // 低延迟模式预取 lead 收窄到 0.3s（默认 0.8s）
            double DEMUX_LEAD = lowlat_ ? 0.3 : 0.8;

            // DEMUX_LEAD 与队列容量对齐（根治 P 项遗留④）
            // 许可领先量 0.8s 在 4K(24fps) 下 = 19.2 帧，而
            // VideoFrameQueue 容量仅 8 帧（0.33s）——允许领先的量是
            // 队列能装下的 2.4 倍，队列长期满态，此前只能靠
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
                if (frame_dur <= 0.0 && stats_fps_.load(std::memory_order_relaxed) > 1.0) {
                    frame_dur = 1.0 / stats_fps_.load(std::memory_order_relaxed);   // 回退：实测渲染帧率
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
                    audio_gate_.first_pts != AV_NOPTS_VALUE) {
                    return audio_gate_.first_pts;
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
                // 【seek 时延】可立即消费的请求投递后放手：本循环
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
                // 【控制面】等拍睡眠可被请求投递打断：稳态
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
        // 缓冲终点跟踪（进度条缓冲段）
        demux_buffered_pts_.store(frame->pts);
        if (ffDiagStarved()) {
            av_frame_free(&frame);   // 所有权在这里断掉：不推队列 ⇒ 消费侧永远没东西可画
        } else {
            // 真正的"首帧解码完成"在这里（不在 establishClockBaseline，那里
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
            // 暂停态 K 先上屏：本帧是普通帧（不占落点世代），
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
                    // 视频落点已交付；与音频裁剪确认一起决定清零
                    // exact target（两者到齐后不再有任何一方需要它）。
                    if (seek_coord_.seek_exact_target_.load(
                            std::memory_order_relaxed) >= 0.0) {
                        seek_coord_.noteVideoLandingDelivered(seek_landing_gen_);
                    }
                    checkSeekInvariants("landing_enqueue");
                    // T 已入队：若暂停路径上已经显示了同世代的 K，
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
            // K 不是落点帧：不能解除落点节流、也不能收口暂停解码门控
            //（否则 demux 停在 K，永远解不到 T）。
            if (!pause_k_frame) {
                seek_landing_out_ = true;   // 落点帧已产出：放行下一拍消费（节流解除）
                // 暂停态 seek 的落点帧已入队：收口本轮放行，
                // 恢复暂停等待（此后由暂停路径弹帧显示）
                if (pause_.paused_.load() && pause_.paused_seek_decode_one_.load()) {
                    pause_.paused_seek_decode_one_.store(false);
                }
            }
        }
    }

    demuxPaceSleep(std::chrono::steady_clock::now(), pace_mark, frame_interval_ms);
    return false;
}

// demux 线程内执行一次 seek 的公共收尾（原 demuxLoop 内 lambda 原样迁出）。
void AsyncPipeline::runSeekOnDemuxThread(double t, bool settle) {
    // 【片尾重播竞态】seek 一旦被受理，旧 EOF 状态立即失效。
    // 从消费请求到 executeSeek 真正清 EOF 之间还有 IO worker 停车
    //（实测 11~16ms）窗口；渲染循环若在此刻看到 eof+空队列，会先走
    // 自然 EOF 把管线收掉，重播落在 0 却保持暂停。
    eof_reached_ = false;
    pause_.eof_during_pause_ = false;
    seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);   // 随迁
    seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);
    // seek 前与 IO worker 停车握手（中断并丢弃在途读）：
    // 握手成功 → worker 挂起，本线程安全执行 av_seek_frame。
    // 握手超时（lavf 内建重试路径不查 interrupt）→ 抛弃 worker，
    // 交给 重连链 reopen（新上下文 + 新 worker）。
    // MNP_IO_PARK_MS 只给门禁复现 abandon 分支用（默认 2000，
    // 产品行为不变）：慢读时 park 常落在 1.96s 附近，用 30ms 可确定性地超时（见门禁注释）。
    int park_ms = 2000;
    if (const char* pm = mnp_env("MNP_IO_PARK_MS")) {
        const int v = atoi(pm);
        if (v > 0) park_ms = v;
    }
    // 【控制面取证】consume->aseek 内部分项：停车握手 vs 其余
    if (seek_prof_enabled_) {
        demux_phase_.store(kDemuxPhaseSeekExec, std::memory_order_relaxed);
        seek_prof_.park0_us.store(seekProfNowUs());
    }
    if (io_worker_active_ && !io_worker_->pauseForSeek(park_ms)) {
        MNP_LOGW_STREAM_ERR("IoWorker", "park timeout -> abandon worker, reopen");
        io_worker_->abandon();
        io_worker_active_ = false;
        io_worker_ = std::make_shared<jishi::pipeline::IoWorker>();
        // 【竞态修复】被 abandon 的旧 worker 仍可能握着旧 Input 做阻塞读。
        // 必须先解除旧会话发布：否则 reconnect 未真正换会话时，后面的
        // executeSeek/resume 会与旧 worker 并发操作同一个 AVFormatContext。
        const auto old_session = demuxer_.currentInput();
        demuxer_.close();
        reconnectLiveStream();
        const auto new_session = demuxer_.currentInput();
        const bool new_session_ready =
            demuxer_.hasInput() && new_session && new_session != old_session;
        // 一旦走到 abandon 分支，旧 worker 已不可用；重连失败时旧会话已 close，
        // 重连成功时 onReconnectSucceeded 可能已立即启动新 worker，但新会话尚未
        // 经过本轮停车握手。两种情况都不能落入下方 executeSeek：旧会话可能被
        // 残留读线程使用，新会话未经停车直接 seek 会与读并发。本拍按失败/延期
        // 收口，回滚本次 seek 状态；重连成功的新会话保持正常播放，等待下一次
        // 带完整停车握手的 seek。
        (void)new_session_ready;
        const bool was_paused = pause_.paused_.load(std::memory_order_relaxed);
        is_seeking_ = false;
        pause_.paused_ = was_paused;
        seek_coord_.rollbackOnSeekFailure();
        audio_decoder_.setTrimUntil(-1.0);
        seek_coord_.clearInFlightIfNoPending();
        return;
    }
    if (seek_prof_enabled_) {
        seek_prof_.park1_us.store(seekProfNowUs());
    }
    // pauseForSeek() 为打断在途 av_read_frame 把 input_->abort 置了 true，
    // 而 resumeAfterSeek() 只在 executeSeek 返回后才清它。若不先解除该标志，
    // seek 内部的 interrupt_callback 会恒返回 1：对 DASH 这类 read_seek 需重开
    // 网络分段的格式，dash_seek/reopen_demux_for_component 的每次 IO 都立即被
    // 打断，在内部重试循环里死循环（HTTP 无新请求、纯 CPU 自旋），demux 线程
    // 永不返回，quit 时主线程 join 永久卡住。worker 此时仍 parked（不会并发
    // 读），解除 abort 只影响 seek 自身的 IO。若退出/close 在 seek 期间到来，
    // close() 会置 open_abort 打断，仍能中止阻塞 IO。
    demuxer_.requestAbort(false);
    executeSeek(t, settle);
    if (io_worker_active_) {
        io_worker_->resumeAfterSeek();
    }
}

// 解码吞吐窗口结算（每 2s，原 demuxLoop 段原样迁出）。
void AsyncPipeline::settleDecodeWindow(double& decode_busy_ms, int& decode_frames,
                                        std::chrono::steady_clock::time_point& window_start) {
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
// EOF/断连分类（原 handleEofOrFailure 段原样迁出）。
void AsyncPipeline::classifyEofOrNetworkFailure(int read_ret) {
    // 记录本轮连续读失败起点（断流总时长从这一拍算起）
    if (first_read_fail_ms_ == 0) {
        first_read_fail_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // 【修复】只有真正的 EOF 才置位 eof_reached_；瞬时 IO 错误（drvfs 抖动等）
    // 仅记录重试，否则 eof_reached_ 被永久置位 → 队列耗尽后误判播放结束
    // 网络源假 EOF 防护：lavf hls 在内建重试耗尽后把 IO 失败
    // （断连/拒绝，日志 "Failed to open segment"）转成 AVERROR_EOF 上抛，
    // 并非真播放结束。直播源无真 EOF 一律按断连处理；VOD 以播放位置
    // 达时长-1.5s 佐证真结束，未达即按断连立即重连（续播回断点）。
    // 仅对已打开的上下文判定：重连失败后 ctx 为空且 last_read_ret_
    // 残留 EOF，若走捷径会让 5 次重连预算秒级耗尽 → 落回 2s 节流计数
    if (demuxer_.hasInput() &&
        read_ret == AVERROR_EOF) {
        bool fake_eof = is_network_source_;
        if (fake_eof && !is_live_stream_) {
            double pos = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
            double dur = getDuration();
            fake_eof = !(dur > 0 && pos >= dur - 1.5);
        }
        if (fake_eof) {
            // 【架构债抽取】直达重连阈值（判定迁入 net_）
            net_.forceFailureThreshold();
        } else {
            eof_reached_ = true;
            // 落点在 EOF 附近：一次放行收口，避免暂停态
            // 下 demux 对 EOF 空转
            pause_.paused_seek_frame_pending_.store(false);
            pause_.paused_seek_decode_one_.store(false);
        }
    }

}

// 读失败达到阈值后的重连（原样迁出）。
void AsyncPipeline::maybeReconnectAfterReadFailure() {
    // 网络韧性：网络源连续读失败达阈值（2s）→ 重连
    // 【架构债抽取】节流判定委托 net_.onReadFailure()
    if (net_.onReadFailure(is_network_source_) ==
        jishi::pipeline::NetworkResilience::Action::Reconnect) {
        // 每轮断线只捕获一次断线位置（后续尝试的 flush 会
        // 清零墙钟原点，重复捕获会读到 0）
        if (net_.isFirstAttempt()) {
            reconnect_resume_pos_ = clock_offset_.load(std::memory_order_relaxed) + mediaClock();
        }
        reconnectLiveStream();
    }

}

// demux 包分发（原 demuxLoop 段原样迁出）。true=本包已消费，调用方 continue。
bool AsyncPipeline::dispatchDemuxPacket(AVPacket* pkt, std::deque<AVPacket*>& v_pending,
                                        bool have_pkt, double& decode_busy_ms,
                                        int& decode_frames,
                                        std::chrono::steady_clock::time_point& pace_mark,
                                        double frame_interval_ms) {
    if (pkt->stream_index == video_stream_index_) {
        restoreStreamOrderBeforeDecode(pkt, v_pending, have_pkt);
        if (videoKeyframeGateSkip(pkt)) return true;
        // 25fps 下 64 个暂存包已跨 2.56s；新包必须先经暂存/背压，不能直接参与 DTS 步长判定。
        if (stashVideoPacketIfQueueFull(pkt, v_pending)) return true;
        handleLiveVideoPtsResync(pkt, v_pending);
        if (decodeAndEnqueueVideoPacket(pkt, decode_busy_ms, decode_frames,
                                        pace_mark, frame_interval_ms)) return true;
    } else if (pkt->stream_index == audio_stream_index_) {
        if (enqueueAudioPacketFromDemux(pkt)) return true;
    } else if (bitmap_sub_stream_ >= 0 && pkt->stream_index == bitmap_sub_stream_) {
        // 内嵌位图字幕（PGS/VobSub）：demux 线程内直接解码成 RGBA 事件入时间轴
        handleBitmapSubtitlePacket(pkt);
        return true;
    }
    return false;
}

// demuxLoop 的取包段（原 demuxLoop 段原样迁出）。false=本拍读失败已处置。
bool AsyncPipeline::fetchDemuxPacket(AVPacket* pkt, std::deque<AVPacket*>& v_pending,
                                     bool* have_pkt) {
    *have_pkt = false;
    // 视频队列有空位时优先消费暂存包（严格按码流顺序），否则继续读包。
    if (!v_pending.empty() && video_queue_ &&
        video_queue_->size() < video_queue_->capacity()) {
        AVPacket* front = v_pending.front();
        v_pending.pop_front();
        av_packet_move_ref(pkt, front);
        av_packet_free(&front);
        *have_pkt = true;
    }
    DemuxReadResult rd{};
    rd.ok = true;
    if (!*have_pkt) {
        rd = pumpPacket(pkt);
    }
    if (!rd.ok) {
        handleEofOrFailure(rd.worker_timeout, rd.last_ret);
        return false;
    }
    net_.onReadSuccess();
    first_read_fail_ms_ = 0;   // 连续失败链结束

    // ABR：慢读累计（超 100ms 部分记入阻塞）+ 5s 窗口结算切档
    // IoWorker 启用时慢读计量在 worker 线程侧（pop 等待
    // ≤50ms 反映不了真实网络阻塞， 曾使信号断裂）；直读路径沿用
    // 本线程 read_ms 计量。无条件抽取防非 HLS 场景累积。
    accountDemuxAbr(rd.read_ms);
    return true;
}

}} // namespace jishi::pipeline
