// 【修改394a·蓝图 §18.13 阶段 2a】SeekCoordinator 纯状态迁移的实现体。
// 每个方法对应 async_pipeline.cpp 原内联序列逐字迁移；原行号与语义对照
// 见 OPTIMIZATION_RECORD.md 修改394a。clock_gettime 经 mnp_time.h 的
// /FI 强制包含在 MSVC 下映射到 GetTickCount64，与原文件同口径。
#include "pipeline/seek_coordinator.h"
#include "core/config/mnp_env.h"

#include <chrono>
#include <cmath>
#include <ctime>
#include <iostream>

namespace jishi {
namespace pipeline {

// 【修改423b】seek 路径诊断日志开关（MNP_SEEK_LOG=1）。
// 起因：`[Seek] trim decide` 的 std::endl 在 Windows 重定向到文件时，
// 偶发同步写盘 ~95-133ms（实测 94.8/97.5ms），它跑在 demux 线程的
// "首个解码帧"决策点——正是 seek 首帧延迟的关键路径，直接把 p95 抬上去。
// 纯诊断行默认关闭；`[Seek] first frame after seek`（延迟判据行）不受影响。
static bool seekLogEnabled() {
    const char* v = mnp_env("MNP_SEEK_LOG");
    return v && v[0] && v[0] != '0';
}

void SeekCoordinator::resetForLoad() {
    seek_req_pending_.store(false);
    seek_post_ms_.store(0);   // 【R4】排队锚点一并复位，否则新播放的第一跳会拿到旧时刻
    last_req_ms_.store(0, std::memory_order_relaxed);   // 【A12】新会话无连击静默窗
    seek_intent_time_.store(-1.0, std::memory_order_relaxed);   // 新片子的 seek_by 不该继承上一片意图
    // 【修改398】上一片的松手结算不带进新片（否则新片首帧后补跳一次旧目标）
    settle_req_pending_.store(false);
    settle_post_seq_.store(0);
    settle_post_ms_.store(0);
    need_settle_ = false;
    // 【切台复位】上一片的 seek 记账必须整组清空。旧实现只清请求/结算，
    // seek_landing_known_/just_seeked_/seek_anchor_pending_ 等残留会带进
    // 新频道：
    //   · just_seeked_=true ⇒ getCurrentTime() 永远返回上一片的 seek 目标；
    //   · seek_landing_known_=true + 旧 last_seek_landing_sec_ ⇒ 新片首个
    //     音频帧被当成"陈旧门控"反复丢弃（音频 0 字节/门控重试）；
    //   · seek_anchor_pending_=true ⇒ 新片首帧把 clock_offset_ 改写成
    //     它的绝对 PTS，进度/时钟基准错位。
    // 这里等价于 pause 很久后 resume 触发的 live smart-seek 复位语义。
    seek_in_flight_.store(false);
    seek_target_time_.store(0.0, std::memory_order_relaxed);
    just_seeked_.store(false, std::memory_order_relaxed);
    seek_anchor_pending_.store(false, std::memory_order_relaxed);
    seek_landing_known_.store(false, std::memory_order_relaxed);
    seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
    seek_trim_deadline_ms_.store(0, std::memory_order_relaxed);
    seek_trim_decide_pending_.store(false, std::memory_order_relaxed);
    seek_exact_target_.store(-1.0, std::memory_order_relaxed);
    seek_audio_decide_pending_.store(false, std::memory_order_relaxed);
    seek_audio_decide_deadline_ms_.store(0, std::memory_order_relaxed);
    seek_audio_gate_retries_.store(0, std::memory_order_relaxed);
    just_seeked_to_eof_.store(false, std::memory_order_relaxed);
    reached_eof_by_seek_.store(false, std::memory_order_relaxed);
    // 代数归零：新会话重新从"未发生 seek"的坐标系开始（F6 冷启动钉帧
    // 判据就是 gen==0；若在这里自增，每换一次台都会把冷启动钉帧永久关掉）。
    seek_gen_.store(0, std::memory_order_acq_rel);
}


// 【修改398】松手结算：静默窗 120ms（滤掉 X11 自动重复的 Release/KeyPress 对，
// 也避免用户"刚松手又立刻按"时补跳一次）；宽限 2000ms——单发点按若精确 seek
// 还在途中（trim 决策尚未落地），到宽限期仍没有 need_settle 就静默丢弃。
static constexpr long long kSettleQuietMs = 120;
static constexpr long long kSettleGraceMs = 2000;

void SeekCoordinator::postSettleRequest() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    settle_post_ms_.store(ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL);
    last_req_ms_.store(settle_post_ms_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);   // 【A12】结算也是 seek 请求
    settle_post_seq_.store(seek_req_seq_.load(std::memory_order_relaxed));
    settle_req_count_.fetch_add(1, std::memory_order_relaxed);
    settle_req_pending_.store(true);
    notifyRequestWaiters();   // 【2026-11-06 控制面】同上，别让结算请求排队等节拍
}

bool SeekCoordinator::takeSettleRequest(double* target, long long now_ms) {
    if (!settle_req_pending_.load(std::memory_order_relaxed)) {
        return false;
    }
    const long long post_ms = settle_post_ms_.load(std::memory_order_relaxed);
    if (now_ms - post_ms < kSettleQuietMs) {
        return false;   // 静默窗未过：先让（可能的）自动重复/连续按键暴露出来
    }
    if (seek_req_seq_.load(std::memory_order_relaxed) !=
        settle_post_seq_.load(std::memory_order_relaxed)) {
        // 松手之后又有新的 KeyDown 投递：这不是最终松手（X11 自动重复的
        // KeyRelease 中途出现，或用户又按了一下）⇒ 丢弃本次结算。
        settle_req_pending_.store(false, std::memory_order_relaxed);
        return false;
    }
    if (!need_settle_) {
        // 上一次 seek 本身已是精确模式：单发/慢点按不再补跳（避免"多跳一次"）。
        // 若精确决策还在途中（单发点按刚按下就松手），给到宽限期再丢弃。
        if (now_ms - post_ms > kSettleGraceMs) {
            settle_req_pending_.store(false, std::memory_order_relaxed);
        }
        return false;
    }
    *target = seek_intent_time_.load(std::memory_order_relaxed);
    settle_req_pending_.store(false, std::memory_order_relaxed);
    settle_done_count_.fetch_add(1, std::memory_order_relaxed);
    need_settle_ = false;
    return true;
}

void SeekCoordinator::postRequest(double target_pts) {
    // 连击合并：pending 未消费时新请求直接覆盖（最新意图优先，不丢操作）。
    // 注意顺序契约：req_target 先写、pending 最后置——demux 只在 pending
    // 为真后读目标，调用方（seek()）已在本次调用前完成队列 clear。
    seek_req_target_.store(target_pts);
    seek_target_time_.store(target_pts, std::memory_order_relaxed);
    // 用户请求意图（不随 keyframe 落点回写）：seekBy 的相对基准。
    seek_intent_time_.store(target_pts, std::memory_order_relaxed);
    just_seeked_.store(true, std::memory_order_relaxed);
    // 【R4 取证】排队时长锚点：请求投递时刻。连击合并时**以最早那次计时**
    // （用户等的是第一次按键，不是最后一次）。消费点在 demuxLoop，那里打印。
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long post_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    last_req_ms_.store(post_ms, std::memory_order_relaxed);   // 【A12】连击静默窗锚点
    seek_req_seq_.fetch_add(1, std::memory_order_relaxed);   // 【修改397】攒拍计数（连击判据）
    if (!seek_req_pending_.exchange(true)) {
        seek_post_ms_.store(post_ms);
    }
    seek_in_flight_.store(true);
    // 【2026-11-06 控制面】唤醒 demux 线程的等拍睡眠：请求不再被 10ms
    // 节拍睡眠晾在门外（实测 19/20 次请求正好落在 throttle 睡眠里）。
    notifyRequestWaiters();
}

void SeekCoordinator::notifyRequestWaiters() {
    // 持 wait_mu_ 再 notify：与 sleepUnlessPending 的"谓词检查→入睡"
    // 之间不会有丢失唤醒窗口（投递方不持有该锁，纯唤醒）。
    std::lock_guard<std::mutex> lk(wait_mu_);
    wait_cv_.notify_all();
}

void SeekCoordinator::sleepUnlessPending(int ms) {
    std::unique_lock<std::mutex> lk(wait_mu_);
    // 谓词为真（有请求待消费）立即返回；否则最多睡 ms 毫秒，稳态时长不变。
    wait_cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] {
        return seek_req_pending_.load(std::memory_order_relaxed) ||
               settle_req_pending_.load(std::memory_order_relaxed);
    });
}

bool SeekCoordinator::takePendingRequest(double* target) {
    if (!seek_req_pending_.load()) {
        return false;
    }
    *target = seek_req_target_.load();
    // 【修改397】攒拍计数：本次消费对应"自上次消费以来的投递数"。
    // demux 线程单线程触达（seek_consumed_seq_），无需原子。
    const uint64_t seq = seek_req_seq_.load(std::memory_order_relaxed);
    last_consume_arrivals_ = seq - seek_consumed_seq_;
    seek_consumed_seq_ = seq;
    // 【A 取证】跨线程快照（仅供诊断打印读取）
    diag_consumed_seq_.store(seek_consumed_seq_, std::memory_order_relaxed);
    diag_last_arrivals_.store(last_consume_arrivals_, std::memory_order_relaxed);
    seek_req_pending_.store(false);
    return true;
}

long long SeekCoordinator::takeQueuedPostMs() {
    return seek_post_ms_.exchange(0);
}

void SeekCoordinator::bumpGen() {
    // 【修改52】seek 代数递增：渲染线程的等待循环据此立即逃逸旧坐标系。
    seek_gen_.fetch_add(1, std::memory_order_relaxed);
}

void SeekCoordinator::rollbackOnSeekFailure() {
    // 撤销 seek() 里预置的显示意图：落点没换成功，进度条必须回到真实位置
    just_seeked_.store(false, std::memory_order_relaxed);
    seek_anchor_pending_.store(false, std::memory_order_relaxed);
    cancelTrimToKeyframe();
}

void SeekCoordinator::cancelTrimToKeyframe() {
    seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
    seek_trim_decide_pending_.store(false, std::memory_order_relaxed);
    seek_exact_target_.store(-1.0, std::memory_order_relaxed);
    seek_audio_decide_pending_.store(false, std::memory_order_release);
}

void SeekCoordinator::armTrimRegion(double target_pts, bool can_trim,
                                    double budget_ms, double frame_dur) {
    // 【修改398】关键帧模式（连击）的落点必然落后于累积目标：记下"松手需补跳"。
    // 精确模式先按不需要补跳处理；若首个解码帧现场判定追不上，由
    // decideTrimBudget 重新置位。
    need_settle_ = !can_trim;
    seek_trim_video_until_.store(can_trim ? target_pts : -1.0,
                                 std::memory_order_relaxed);
    seek_trim_decide_pending_.store(can_trim, std::memory_order_relaxed);
    seek_trim_budget_ms_.store(budget_ms, std::memory_order_relaxed);
    seek_trim_frame_dur_.store(frame_dur, std::memory_order_relaxed);
    seek_exact_target_.store(-1.0, std::memory_order_relaxed);
}

void SeekCoordinator::armAudioDecideAndDeadline(bool can_trim,
                                                double budget_ms) {
    // 【修改317】音频裁剪必须等视频首个解码帧的统一决策：精确模式（keep）
    // 才裁到 T；关键帧模式（不裁）音频就不能裁——否则视频落 K、音频从 T
    // 开始，反向错开一个 GOP（这正是修改316 首版"两端都不同步"的主因之一）。
    seek_audio_decide_pending_.store(can_trim, std::memory_order_relaxed);
    seek_audio_gate_retries_ = 0;
    seek_landing_known_.store(false, std::memory_order_relaxed);
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        seek_audio_decide_deadline_ms_.store(
            can_trim ? ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL + 1000 : 0,
            std::memory_order_relaxed);
    }
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
        // 追赶的墙钟上限：估算失准时（比如 DEC 样本偏乐观）不无限期追，
        // 到点就把当前帧当落点（音频由 audioAnchorAtSeekLanding 对齐到
        // 同一落点）
        seek_trim_deadline_ms_.store(can_trim ? now + (long long)budget_ms + 200 : 0,
                                     std::memory_order_relaxed);
    }
    seek_anchor_pending_.store(true, std::memory_order_relaxed);
}

void SeekCoordinator::noteExecuteTarget(double target_pts) {
    seek_target_time_.store(target_pts, std::memory_order_relaxed);
    // 用户请求意图（不随 keyframe 落点回写）：seekBy 的相对基准。
    seek_intent_time_.store(target_pts, std::memory_order_relaxed);
    just_seeked_.store(true, std::memory_order_relaxed);
    // 【P2.4】记录 seek 请求时刻（首帧渲染时计算端到端延迟）
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    seek_request_ms_ = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void SeekCoordinator::noteSeekDone(double target_pts) {
    seek_done_target_.store(target_pts);
    seek_done_flag_.store(1);
}

bool SeekCoordinator::takeTrimDecidePending() {
    return seek_trim_decide_pending_.exchange(false, std::memory_order_relaxed);
}

bool SeekCoordinator::decideTrimBudget(double keyframe_sec, double trim_target,
                                       double avg_decode_ms) {
    // 【修改316】首个解码帧 = 关键帧落点 K：现场估算追赶成本再决定。
    const double fd = seek_trim_frame_dur_.load(std::memory_order_relaxed);
    const double gap = trim_target - keyframe_sec;
    // 无 DEC 样本用 15ms 保守值：软解 4K（WSL 实测 66~101ms/帧）不会按
    // 乐观估计去硬追一个 GOP
    const double dec_ms = (avg_decode_ms > 0.0) ? avg_decode_ms : 15.0;
    const double frames = (gap > 0.0 && fd > 0.0) ? gap / fd : 0.0;
    const double cost_ms = frames * dec_ms;
    const double budget_ms = seek_trim_budget_ms_.load(std::memory_order_relaxed);
    const bool keep = gap > fd * 1.2 && frames <= 1200.0 && cost_ms <= budget_ms;
    // 【修改423b】诊断行默认关闭：std::endl 偶发 100ms 同步写盘，不能放在
    // 首帧延迟关键路径上（MNP_SEEK_LOG=1 才打印）。
    if (seekLogEnabled()) {
        std::cout << "[Seek] trim decide K=" << keyframe_sec
                  << "s target=" << trim_target << "s gap=" << gap
                  << "s frames≈" << (long long)(frames + 0.5)
                  << " dec≈" << dec_ms << "ms cost≈"
                  << (long long)(cost_ms + 0.5)
                  << "ms budget=" << (long long)budget_ms
                  << "ms -> " << (keep ? "exact" : "keyframe")
                  << std::endl;
    }
    if (!keep) {
        seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
        // 【修改398】精确模式现场取消且真实落后（gap 超过 1.2 帧）：本次落点是
        // 关键帧 K ≠ 目标 T ⇒ 松手时要补一次精确 seek。gap 本身很小（≤1.2 帧）
        // 时落点与目标在同一帧量级，不算偏离，不补跳。
        if (gap > fd * 1.2) {
            need_settle_ = true;
        }
    }
    return keep;
}

void SeekCoordinator::settleAudioDecide(double trim_value) {
    // 音视频同一次决策：只有精确模式才裁音频到 T。
    // 顺序：先写精确标记，再 release 清 pending——音频线程 acquire
    // 看到 false 时这些写已可见（audio_decoder_.setTrimUntil 已由调用方
    // 在本调用之前完成）。
    seek_exact_target_.store(trim_value, std::memory_order_relaxed);
    seek_audio_decide_pending_.store(false, std::memory_order_release);
    // 【修改423b】同上：诊断行默认关闭（它在首个落点帧之前，仍属关键路径）
    if (seekLogEnabled()) {
        std::cout << "[Seek] audio trim " << trim_value << "s "
                  << (trim_value >= 0.0 ? "(exact)" : "(keyframe)")
                  << std::endl;
    }
}

}} // namespace jishi::pipeline
