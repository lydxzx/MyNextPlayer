// executeSeek 的执行分段（自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "core/config/mnp_env.h"
#include "pipeline/diag_ring.h"
#include "pipeline/seek_coordinator.h"
#include "pipeline/sync_diag.h"
#include "util/log.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <thread>

namespace jishi { namespace pipeline {

// 目标与刚入队落点重合（<0.25s）时直接收口；true = 已处置。
bool AsyncPipeline::trySkipRedundantSettle(double target_pts, bool settle) {
    // 【供数修复·冗余跳消除】所见即所得结算（settle.retarget_shown）把结算目标
    // 改写为当前上屏位置后，settle 消费要等"改写后的裁剪段解到该目标"（decide_
    // pending 宽限）——SW 4K 裁剪段 29 帧解码 631ms。裁剪完成、落点入队的同一
    // 拍 settle 被消费，若仍走完整 executeSeek，flush 会把刚解完的落点扔掉、
    // 从关键帧把同一段再裁一遍（demux7 实测 keyup 后 settle.wait 775ms + 二次
    // 裁剪整段白跑）。目标与刚入队的落点重合（<0.25s）时直接收口：不换坐标系、
    // 不 bumpGen，in_flight 照尾部语义复位。暂停态豁免（K→T 替换依赖
    // 精确裁剪）。
    if (settle && !pause_.paused_.load()) {
        const double landing =
            last_seek_landing_sec_.load(std::memory_order_relaxed);
        if (landing > 0.0 && std::fabs(target_pts - landing) < 0.25) {
            if (!seek_coord_.seek_req_pending_.load()) {
                seek_coord_.seek_in_flight_.store(false);
            }
            seek_coord_.noteSeekDone(target_pts);
            return true;
        }
    }

    return false;
}

// seek 布防段（暂停两段显示/裁剪决策/门控武装/取证）。返回本拍是否暂停态。
bool AsyncPipeline::prepareSeekExecution(double target_pts, bool settle) {
    bool was_paused = pause_.paused_.load();
    pause_.paused_ = true;
    pause_.paused_rendered_once_ = false;   // seek 期间的暂停同样要重画一帧
    // 布防前快照"上一拍落点是否已交付"：下面 can_trim 的 landing_unsettled 必须
    // 用快照。若读本拍刚置位的值，暂停态每次 seek 都会自判"未收口"⇒ can_trim
    // 恒为 0， 的 K/T 两段显示永远不触发（ISSUE-007 实测 24/24 例 can_trim=0）。
    const bool prev_landing_pending =
        pause_.paused_seek_frame_pending_.load(std::memory_order_relaxed);
    // 暂停态 seek：落点帧待解码入队（demux 门控放行一轮）
    if (was_paused) {
        pause_.paused_seek_frame_pending_.store(true);
        pause_.paused_seek_decode_one_.store(true);
        // 记下"本拍落点帧尚未被暂停路径弹出"的基准：暂停态没有
        // 渲染循环推进，demux 的消费节流要等这个计数前进（或 500ms 兜底）。
        paused_shown_at_exec_ = paused_seek_shown_.load(std::memory_order_relaxed);
    }

    is_seeking_ = true;

    // 清空视频队列（只保留未上屏的最新落点：连击时给渲染端留一帧可画，
    // 否则"落点入队→下一拍 executeSeek"短于一次渲染轮询就会被整段清掉）。
    // 保留的落点可能属于上一拍：显示它无害（就是上一拍的位置），它的时钟
    // 影响由渲染侧世代守卫拦掉——不消费锚定令牌、不建基线、不改绝对锚。
    video_queue_->clearKeepingLatestLanding();
    // 缓冲终点失效（旧位置数据对 seek 后无意义，等待新帧重新填充）
    demux_buffered_pts_.store(AV_NOPTS_VALUE);

    // 音视频统一裁剪决策必须在 demuxer_.seek() **之前**布防：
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
    // 连击判定改攒拍计数：单发=1 → exact 精确落点；连击 >=2 →
    // keyframe 快速跟手。松手结算强制精确（预算 60s）。
    if (settle) {
        budget_ms = 60.0 * 1000.0;
    }
    const bool in_burst = !settle && (seek_coord_.last_consume_arrivals_ >= 2);
    // 暂停态上一拍落点尚未交付（K 已显示、T 还在解码）时，本拍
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
    // 暂停态精确 seek：允许把首个解码帧 K 先送显（不等 K→T 解码），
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
    // 【直播守卫】// 的标记在直播路径布防即检查（只观测）。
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

    return was_paused;
}

// seek 收尾段（设备/解码器清场、门控重新武装、时钟/EOF 记账）。
void AsyncPipeline::finishSeekExecution(double target_pts, bool was_paused) {
    // 【seek 音频断裂】停掉输出并丢弃设备侧未播样本：片尾暂停后
    // seek，设备/队列里的结尾音频此前会先播出来（用户实测）。之后由下方
    // pause_.audio_start_gate_ 在 seek 后首个视频帧呈现时重新启动。
    audio_output_.flushDevice();
    audio_output_.invalidateAudioClock();
    last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】seek 新纪元起点

    // 刷新解码器（audio_decoder_.flush 请求化，audioDecodeLoop 消费执行）
    // keep_last_frame=true：保留 last_video_frame_——389b 的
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
    // 记录门控武装时刻：钉帧上限/诊断用它判断"门控已持续多久"。
    audio_gate_.armed_since_ms.store(pause_.audio_start_gate_ ? mnpUiNowMs() : 0,
                               std::memory_order_relaxed);
    audio_gate_.first_pts = AV_NOPTS_VALUE;
    audio_gate_.first_audio_ms = 0;
    audio_gate_.delay_since_ms.store(0, std::memory_order_relaxed);
    audio_gate_.arm_ms.store(0, std::memory_order_relaxed);   // 重新武装计时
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
    seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);   // 随迁
    seek_coord_.just_seeked_to_eof_.store(true, std::memory_order_relaxed);

    double duration = getDuration();
    constexpr double EOF_THRESHOLD = 1.0;
    if (target_pts >= duration - EOF_THRESHOLD) {
        seek_coord_.reached_eof_by_seek_.store(true, std::memory_order_relaxed);
    } else {
        seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);
    }

    seek_coord_.noteExecuteTarget(target_pts);   // 原 2288-2300（意图三连写 + 请求时刻）收进
    // 【修复】绝对媒体位置锚 = seek 目标（时钟从落点重新计时）；真正的落点
    // 由本世代落点帧经 adoptSeekLandingClock 校正，或由首个上屏帧兜底校正。
    clock_offset_.store(target_pts, std::memory_order_relaxed);
    clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // seek ⇒ 旧冻结秒作废（暂停中 seek 后恢复不得回拽）

    synchronizer_.resetAudioClock();

    // 把墙钟原点重锚到"seek 后第一帧"：
    // flush() 在 seek 前已清过原点，但 seek 要等 IO worker 停车/reopen 才执行，
    // 这段窗口里若有帧 present，渲染线程会把原点设成 seek 前的帧。原点只会在
    // 为 0 时被设置，不在这里再清一次，seek 后的相对时钟就会带着 seek 前的
    // 秒数。有音频流时 mediaClock 走设备/同步器，不读这个原点，清零无副作用。
    // 注：强制 abandon 用例的 5s 级 `video behind audio` 已判定为**旧会话脏包
    // 投递**（代次守卫 + 每连接 Input 已挡），不是本行修复的；反证撤掉本行
    // 时该用例仍同纪元。这里保留是因为它闭合的是上面这个真实的 present 窗口。
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 原子化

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
    // 节流状态：本次执行等待落点帧产出（500ms 兜底由消费点强制）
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

    // SEEK 插件事件延后到渲染线程广播（on_event 契约=渲染线程回调）
    seek_coord_.noteSeekDone(target_pts);   // done_target/flag 记账收进
}

// flush() 的队列清空段（原 flush 段原样迁出）。
void AsyncPipeline::clearQueuesForFlush(bool keep_last_frame) {
    // 【连击落点】seek 路径（keep_last_frame=true）不能整段清空：只保留
    // 尚未上屏的最新落点帧。render 线程在两次 executeSeek 之间可能只有
    // 几毫秒可运行（seek 分支 10ms 轮询），整段 clear 会把每拍落点都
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
    if (!keep_last_frame) {   // seek 路径保留：renderOsdOnce 的底图
        std::lock_guard<std::mutex> lk(last_frame_mu_);
        if (last_video_frame_) {
            video_queue_->releaseFrame(last_video_frame_);
            last_video_frame_ = nullptr;
        }
    }
}

// flush() 的时钟/基线复位段（原 flush 段原样迁出）。
void AsyncPipeline::resetFlushClockState() {
    first_audio_pts_ = AV_NOPTS_VALUE;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 配对偏移随会话失效
    sync_pair_ms_.store(0, std::memory_order_relaxed);
    video_baseline_has_audio_ = false;
    video_wait_audio_frames_ = 0;
    // 【音画同步】seek 后门控不再适用（音频输出已在播放），按既有行为重锚
    pause_.audio_start_gate_ = false;
    audio_gate_.first_pts = AV_NOPTS_VALUE;
    synchronizer_.resetAudioStartPts();
    // 【修复】flush = 完全时钟重锚：墙钟原点一并复位（无音频流路径此前
    // 保留旧原点 → seek 后媒体时间继续从旧原点累计）。绝对位置由调用方
    // 经 clock_offset_ 恢复（seek=target / setSpeed=当前值 / 换轨重连=0）
    demux_wall_origin_ms_.store(0, std::memory_order_relaxed);   // 原子化
}

// seek() 的拖动静音起点（原 seek 段原样迁出）。
void AsyncPipeline::beginScrubMuteForSeek() {
    // 【拖动静音】拖动/seek 请求一发出就把 PCM 交付增益淡出（30ms 斜坡），
    // 松手连击窗结束或音频门控起播时由 endScrubMute 恢复；只改增益，不动音量。
    audio_output_.setScrubMute(true);
    if (!scrub_mute_on_.exchange(true, std::memory_order_relaxed) &&
        seektrace::enabled()) {
        seektrace::log("audio.scrub_begin",
                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                       seek_coord_.seek_req_seq_.load(std::memory_order_relaxed), "");
    }
}

// seek() 的队列清理决策（原 seek 段原样迁出）。
void AsyncPipeline::clearQueueUnlessLandingForSeek() {
    // 【暂停拖动跟手】暂停态已有一帧落点帧入队、尚未被暂停路径弹出时，**不能**
    // clear：连发拖动时上一拍的落点帧往往正好卡在"入队 → 下一圈 handlePausedState
    // 弹出"之间，这里的 clear 会把它丢掉 ⇒ paused_seek_shown_ 不前进 ⇒ demux 的
    // 消费节流等满 500ms 兜底才执行下一拍，实测画面只有 ~2 帧/秒且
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
}

// seek() 的控制栏请求通知（原 seek 段原样迁出）。
void AsyncPipeline::notifySeekToControlBar(double target_pts) {
    // 控制栏通知（请求化）：键盘/IPC 的 seek 原先只投
    // demux 请求，ControlBar 的 show()/noteSeekTarget() 只有鼠标路径会调
    //（MouseMove 续期、拖动写 pending 目标）⇒ 方向键 seek 时控制栏 hold 到期
    // 淡出、缩略条/时间停在旧值，而控制栏隐藏后底部 进度条（互斥绘制、
    // 每帧走）接管——"控制栏消失、按钮不跟手、只剩进度条在动"三现象同根于此。
    // seek() 可能来自非渲染线程（测试主线程等），ControlBar 非线程安全 ⇒
    // 这里只置原子标记，渲染线程 tickControlBar 消费。鼠标拖动路径此前已在
    // handleEvent 里调过 noteSeekTarget，这里再投递一次同值，消费端幂等无害。
    control_host_.noteSeekRequested(target_pts);   // 请求化通道迁 ControlBarHost（任意线程置标记）
}

// handleSeekRequest 的 pending 请求消费段（原样迁出）。true=已执行一跳。
bool AsyncPipeline::consumePendingSeekRequest(
    const std::function<void(double, bool)>& runSeekOnDemuxThread) {
    // pending 判定/取目标/清 pending 收进 takePendingRequest
    //（读序不变：load 判定 → 读目标 → 清 pending）
    double t = 0.0;
    if (seek_coord_.takePendingRequest(&t)) {
        if (seek_prof_enabled_) {
            // 【控制面取证】归因：请求被看见前，本线程停在哪个阻塞点
            seek_prof_.req_phase.store(demux_phase_.load(std::memory_order_relaxed));
            seek_prof_.consume_ms.store(seekProfNowUs());   // demux 线程收到请求
        }
        // 【取证】请求投递 → demux 循环真正能执行 av_seek_frame 的**排队时长**。
        // 这一个数就是 IO worker 的全部意义：直读路径必须等在途 av_read_frame 返回
        // （网络源可达 rw_timeout 量级），worker 路径先与读线程做停车握手。
        // 不含解码与重新取流——那些混在"[Seek] first frame"里，分不出是谁的成本。
        const long long post_ms = seek_coord_.takeQueuedPostMs();   // 随迁
        if (post_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const long long waited = (ts.tv_sec * 1000 + ts.tv_nsec / 1000000) - post_ms;
            MNP_LOGD_STREAM_OUT("Demuxer", "demux.seek_queued wait_ms=" << waited
                      << " io_worker=" << (io_worker_active_ ? "on" : "off"));
        }
        runSeekOnDemuxThread(t, /*settle=*/false);
        return true;
    }   // takePendingRequest
    return false;
}

// handleSeekRequest 的松手结算消费段（原样迁出）。true=已执行结算。
bool AsyncPipeline::consumeSettleRequest(
    const std::function<void(double, bool)>& runSeekOnDemuxThread) {
    // 松手结算消费：keyup 之后补一次精确 seek 到累积目标。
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
        // 暂停态结算同样等上一拍落点帧被弹出，避免结算的 clear
        // 把用户还没看到的最后一拍丢掉（500ms 兜底照旧）。
        if (ready && pause_.paused_.load() &&
            now_settle - seek_exec_ms_ < 500) {
            ready = paused_seek_shown_.load(std::memory_order_relaxed) >
                    paused_shown_at_exec_;
            // 暂停态两段显示：K 已上屏不等于落点已到位。结算会再执行一次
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
                MNP_LOGI_STREAM_OUT("Seek", "settle.execute target=" << std::fixed
                          << std::setprecision(3) << t_settle);
                // 【直播守卫】 的结算消费点（只观测）。
                checkLiveSeekPollution("settle.consume");
                runSeekOnDemuxThread(t_settle, /*settle=*/true);
                return true;
            }
        }
    }
    return false;
}

}} // namespace jishi::pipeline
