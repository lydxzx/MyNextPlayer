// SeekCoordinator 纯状态迁移的实现体。
// 每个方法对应 async_pipeline.cpp 原内联序列逐字迁移；原行号与语义对照
// 见 OPTIMIZATION_RECORD。clock_gettime 经 mnp_time.h 的
// /FI 强制包含在 MSVC 下映射到 GetTickCount64，与原文件同口径。
#include "pipeline/seek_coordinator.h"
#include "core/config/mnp_env.h"
#include "util/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <functional>
#include <iostream>
#include <string>
#include <thread>

namespace jishi {
namespace pipeline {

namespace seektrace {
static std::atomic<int> g_state{0};            // 0=未初始化 1=关 2=开
static std::atomic<long long> g_origin{0};
static std::atomic<unsigned long> g_render_tid{0};
// 环形日志：不变式触发时把最近 10 条随诊断打印，避免"只见结论不见现场"。
static std::mutex g_ring_mu;
static std::deque<std::string> g_ring;
static constexpr size_t kRingMax = 16;

bool enabled() {
    int s = g_state.load(std::memory_order_relaxed);
    if (s == 0) {
        const char* v = mnp_env("MNP_SEEK_TRACE");
        s = (v && v[0] && v[0] != '0') ? 2 : 1;
        g_state.store(s, std::memory_order_relaxed);
    }
    return s == 2;
}

long long nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    long long origin = g_origin.load(std::memory_order_relaxed);
    if (origin == 0) {
        g_origin.store(ms, std::memory_order_relaxed);
        origin = ms;
    }
    return ms - origin;
}

unsigned long threadId() {
    return (unsigned long)std::hash<std::thread::id>{}(std::this_thread::get_id());
}

void setRenderTid(unsigned long tid) {
    g_render_tid.store(tid, std::memory_order_relaxed);
}

void log(const char* ev, unsigned long long gen, unsigned long long seq,
         const char* extra) {
    if (!enabled()) return;
    const unsigned long tid = threadId();
    const unsigned long rtid = g_render_tid.load(std::memory_order_relaxed);
    // 格式：标签只允许一个方括号前缀（仓库日志契约），事件名点分层。
    MNP_LOGD_ERR("Seek", "trace.%s t_ms=%lld tid=%lu gen=%llu req_seq=%llu "
                         "render_tid=%lu same_render=%d%s%s",
                 ev, nowMs(), tid, gen, seq, rtid,
                 (rtid && tid == rtid) ? 1 : 0,
                 (extra && extra[0]) ? " " : "", (extra && extra[0]) ? extra : "");
    {
        char line[320];
        snprintf(line, sizeof(line),
                 "trace.%s t_ms=%lld tid=%lu gen=%llu req_seq=%llu %s",
                 ev, nowMs(), tid, gen, seq, (extra && extra[0]) ? extra : "");
        std::lock_guard<std::mutex> lk(g_ring_mu);
        g_ring.push_back(line);
        if (g_ring.size() > kRingMax) g_ring.pop_front();
    }
}

void dumpRecent(const char* why, int n) {
    std::lock_guard<std::mutex> lk(g_ring_mu);
    MNP_LOGW_ERR("Seek", "invariant.context why=%s n=%zu", why, g_ring.size());
    const int take = (n <= 0) ? (int)g_ring.size()
                              : std::min<int>(n, (int)g_ring.size());
    // 不变式取证一次性单行输出：多条 trace 合并成一行，避免循环内逐行 printf。
    std::string joined;
    for (int i = 0; i < take; ++i) {
        if (i) joined += " | ";
        joined += g_ring[g_ring.size() - take + i];
    }
    MNP_LOGW_ERR("Seek", "invariant.replay why=%s n=%d %s", why, take,
                 joined.c_str());
}
}  // namespace seektrace

// seek 路径诊断日志开关（MNP_SEEK_LOG=1）。
// 起因：`[Seek] trim decide` 的 std::endl 在 Windows 重定向到文件时，
// 偶发同步写盘 ~95-133ms（实测 94.8/97.5ms），它跑在 demux 线程的
// "首个解码帧"决策点——正是 seek 首帧延迟的关键路径，直接把 p95 抬上去。
// 纯诊断行默认关闭；`[Seek] first frame after seek`（延迟判据行）不受影响。
static bool seekLogEnabled() {
    const char* v = mnp_env("MNP_SEEK_LOG");
    return v && v[0] && v[0] != '0';
}

// gop_degrade 默认关闭。实测两侧都不划算：Windows（NVDEC）判据里的 dec_ms 含
// 排队/传输（4.86~15ms），2ms 阈值误判 56%，300 随机 P95 235→860ms、max 2157；
// Linux 侧 over400 仅 21.18%→18.8%（未达 ≤5%）且 P95 748→1077ms。
// 保留为显式实验开关（MNP_GOP_DEGRADE=1），默认走精确裁剪。
static bool gopDegradeEnabled() {
    const char* v = mnp_env("MNP_GOP_DEGRADE");
    return v && v[0] && v[0] != '0';
}

void SeekCoordinator::resetForLoad() {
    seek_req_pending_.store(false);
    seek_post_ms_.store(0);   // 排队锚点一并复位，否则新播放的第一跳会拿到旧时刻
    taken_post_ms_ = 0;
    last_req_ms_.store(0, std::memory_order_relaxed);   // 新会话无连击静默窗
    seek_intent_time_.store(-1.0, std::memory_order_relaxed);   // 新片子的 seek_by 不该继承上一片意图
    // 上一片的松手结算不带进新片（否则新片首帧后补跳一次旧目标）
    settle_req_pending_.store(false);
    settle_post_seq_.store(0);
    settle_post_ms_.store(0);
    need_settle_.store(false, std::memory_order_relaxed);
    settle_immediate_.store(false, std::memory_order_relaxed);   // 【供数修复】新片不带入残标
    // 【切台复位】上一片的 seek 记账必须整组清空。旧实现只清请求/结算，
    // seek_landing_known_/just_seeked_/seek_anchor_gen_ 等残留会带进
    // 新频道：
    //   · just_seeked_=true ⇒ getCurrentTime() 永远返回上一片的 seek 目标；
    //   · seek_landing_known_=true + 旧 last_seek_landing_sec_ ⇒ 新片首个
    //     音频帧被当成"陈旧门控"反复丢弃（音频 0 字节/门控重试）；
    //   · seek_anchor_gen_!=0 ⇒ 新片首帧把 clock_offset_ 改写成
    //     它的绝对 PTS，进度/时钟基准错位。
    // 这里等价于 pause 很久后 resume 触发的 live smart-seek 复位语义。
    seek_in_flight_.store(false);
    seek_target_time_.store(0.0, std::memory_order_relaxed);
    just_seeked_.store(false, std::memory_order_relaxed);
    seek_anchor_gen_.store(0, std::memory_order_relaxed);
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
    // 代数归零：新会话重新从"未发生 seek"的坐标系开始（冷启动钉帧
    // 判据就是 gen==0；若在这里自增，每换一次台都会把冷启动钉帧永久关掉）。
    seek_gen_.store(0, std::memory_order_acq_rel);
}


// 松手结算：静默窗 120ms（滤掉 X11 自动重复的 Release/KeyPress 对，
// 也避免用户"刚松手又立刻按"时补跳一次）。
static constexpr long long kSettleQuietMs = 120;

// 无补跳结算的宽限从 2000ms 收到 600ms：
// 之后 exact target 会在"落点+音频裁剪"到齐时清零，结算在 120ms 静默窗后
// 就能收口；600ms 只作为"决策确实还在途"的安全网（精确追赶预算上限 700ms
// 之外的极端情形），不再把已松手的会话按 2s 一直当连击。
static constexpr long long kSettleGraceMs = 600;

// 精确目标清零：视频落点已交付 + 音频裁剪已消费，两者到齐即清。
// gen 守卫：只认当前 seek 世代，迟到的旧世代回调一律丢弃（硬约束 2）。
void SeekCoordinator::seekReadyBit(uint64_t gen, unsigned bit, const char* where) {
    if (gen == 0) return;
    std::lock_guard<std::mutex> lk(settle_ready_mu_);
    if (gen != seek_gen_.load(std::memory_order_relaxed)) {
        seektrace::log("trim.ready", gen,
                       diag_consumed_seq_.load(std::memory_order_relaxed),
                       "stale_gen=1");
        return;
    }
    if (settle_ready_gen_.load(std::memory_order_relaxed) != gen) {
        settle_ready_gen_.store(gen, std::memory_order_relaxed);
        settle_ready_mask_.store(0, std::memory_order_relaxed);
    }
    const unsigned prev = settle_ready_mask_.fetch_or(bit, std::memory_order_relaxed);
    const unsigned now = prev | bit;
    char extra[192];
    snprintf(extra, sizeof(extra), "src=%s mask=%u exact=%.3f",
             where, now,
             seek_exact_target_.load(std::memory_order_relaxed));
    seektrace::log("trim.ready", gen,
                   diag_consumed_seq_.load(std::memory_order_relaxed), extra);
    if (now == 3u) {
        seek_exact_target_.store(-1.0, std::memory_order_relaxed);
        seektrace::log("trim.cleared", gen,
                       diag_consumed_seq_.load(std::memory_order_relaxed),
                       "reason=landing_and_audio_acked");
    }
}

void SeekCoordinator::postSettleRequest() {    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    seektrace::log("release.enter",
                   seek_gen_.load(std::memory_order_relaxed),
                   seek_req_seq_.load(std::memory_order_relaxed),
                   "src=keyup");
    settle_post_ms_.store(ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL);
    last_req_ms_.store(settle_post_ms_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);   // 结算也是 seek 请求
    settle_post_seq_.store(seek_req_seq_.load(std::memory_order_relaxed));
    settle_req_count_.fetch_add(1, std::memory_order_relaxed);
    settle_req_pending_.store(true);
    if (seektrace::enabled()) {
        char extra[160];
        snprintf(extra, sizeof(extra), "kind=release target=%.3f quiet_ms=120",
                 seek_intent_time_.load(std::memory_order_relaxed));
        seektrace::log("seek.submit", seek_gen_.load(std::memory_order_relaxed),
                       settle_post_seq_.load(std::memory_order_relaxed), extra);
    }
    seektrace::log("release.exit",
                   seek_gen_.load(std::memory_order_relaxed),
                   settle_post_seq_.load(std::memory_order_relaxed), "");
    notifyRequestWaiters();   // 【控制面】同上，别让结算请求排队等节拍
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
        settle_immediate_.store(false, std::memory_order_relaxed);
        seektrace::log("seek.drop", seek_gen_.load(std::memory_order_relaxed),
                       settle_post_seq_.load(std::memory_order_relaxed),
                       "kind=release reason=superseded");
        return false;
    }
    if (!need_settle_.load(std::memory_order_relaxed)) {
        // 上一次 seek 本身已是精确模式：单发/慢点按不再补跳（避免"多跳一次"）。
        // 若精确决策还在途中（单发点按刚按下就松手），给到宽限期再丢弃；
        // 决策已落地（不再有 exact target / 音频裁剪决策）时**立即**收口：
        // settle_req_pending_ 会被 seekBurstActive() 当成"连击进行中"，留 2s
        // 会让音频门控白等 2s（实测松手恢复 2.5~3.1s），而这一拍根本不会有
        // 结算 seek 来消费它。
        const bool decide_pending =
            seek_audio_decide_pending_.load(std::memory_order_relaxed) ||
            seek_exact_target_.load(std::memory_order_relaxed) >= 0.0;
        if (!decide_pending || now_ms - post_ms > kSettleGraceMs) {
            settle_req_pending_.store(false, std::memory_order_relaxed);
            // 【供数修复】结算被丢弃（宽限到/非 retarget）时同步清立即放行
            // 标志，残标会把下一次非 retarget 结算误判成立即消费。
            settle_immediate_.store(false, std::memory_order_relaxed);
            // 【竞速型】no_need 丢弃=本拍无补跳：连击窗立即收口。
            // audio.start 与 keyup 同毫秒竞速时（上一拍 swap 放行撞上松手），
            // settle/连击窗仍挂会让渲染侧 burst_drop 丢掉**正在播放内容的连续
            // 帧**（T+1..），队列空后 Wait 等音频追帧 = +300ms 帧断档（画面停
            // 在落点、音频独走）。demux 侧自清（无跨线程竞态）；superseded/
            // grace 丢弃不收口（真连击下一拍继续）。
            settle_post_ms_.store(0, std::memory_order_relaxed);
            last_req_ms_.store(0, std::memory_order_relaxed);
            seektrace::log("seek.drop", seek_gen_.load(std::memory_order_relaxed),
                           settle_post_seq_.load(std::memory_order_relaxed),
                           "kind=release reason=no_need");
        } else if (seektrace::enabled()) {
            static long long last_wait_log = 0;
            if (now_ms - last_wait_log > 200) {
                last_wait_log = now_ms;
                char extra[160];
                snprintf(extra, sizeof(extra),
                         "kind=release decide_pending=1 exact=%.1f waited_ms=%lld",
                         seek_exact_target_.load(std::memory_order_relaxed),
                         now_ms - post_ms);
                seektrace::log("settle.wait",
                               seek_gen_.load(std::memory_order_relaxed),
                               settle_post_seq_.load(std::memory_order_relaxed),
                               extra);
            }
        }
        return false;
    }
    *target = seek_intent_time_.load(std::memory_order_relaxed);
    settle_req_pending_.store(false, std::memory_order_relaxed);
    settle_done_count_.fetch_add(1, std::memory_order_relaxed);
    need_settle_.store(false, std::memory_order_relaxed);
    if (seektrace::enabled()) {
        char extra[160];
        snprintf(extra, sizeof(extra), "kind=release target=%.3f waited_ms=%lld",
                 *target, now_ms - post_ms);
        seektrace::log("seek.consume", seek_gen_.load(std::memory_order_relaxed),
                       settle_post_seq_.load(std::memory_order_relaxed), extra);
    }
    return true;
}

void SeekCoordinator::noteVideoLandingDelivered(uint64_t gen) {
    seekReadyBit(gen, 1u, "video_landing");
}

void SeekCoordinator::noteAudioTrimAcked(uint64_t gen) {
    seekReadyBit(gen, 2u, "audio_trim");
}

void SeekCoordinator::postRequest(double target_pts, bool keyframes_only) {
    // 连击合并：pending 未消费时新请求直接覆盖（最新意图优先，不丢操作）。
    seek_req_keyframes_.store(keyframes_only, std::memory_order_relaxed);
    seek_target_time_.store(target_pts, std::memory_order_relaxed);
    // 用户请求意图（不随 keyframe 落点回写）：seekBy 的相对基准。
    seek_intent_time_.store(target_pts, std::memory_order_relaxed);
    just_seeked_.store(true, std::memory_order_relaxed);
    // 【取证】排队时长锚点：请求投递时刻。连击合并时**以最早那次计时**
    // （用户等的是第一次按键，不是最后一次）。消费点在 demuxLoop，那里打印。
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long post_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    last_req_ms_.store(post_ms, std::memory_order_relaxed);   // 连击静默窗锚点
    // 请求合并与在途标记在锁内成对更新：先写目标与 in_flight，最后发布 pending。
    // 与消费端（takePendingRequest 同锁取走 pending）互斥，避免读后清窗口把新
    // 请求抹掉；in_flight 先于 pending 可见，避免收尾端误清后又被置回 true。
    {
        std::lock_guard<std::mutex> lk(seek_req_mu_);
        seek_req_target_.store(target_pts);
        seek_req_seq_.fetch_add(1, std::memory_order_relaxed);   // 攒拍计数
        seek_in_flight_.store(true, std::memory_order_relaxed);
        if (!seek_req_pending_.load(std::memory_order_relaxed)) {
            seek_post_ms_.store(post_ms);
        }
        seek_req_pending_.store(true, std::memory_order_release);
    }
    if (seektrace::enabled()) {
        char extra[160];
        snprintf(extra, sizeof(extra), "kind=throttle target=%.3f intent=%.3f mode=%s",
                 target_pts, seek_intent_time_.load(std::memory_order_relaxed),
                 keyframes_only ? "keyframes" : "exact");
        seektrace::log("seek.submit", seek_gen_.load(std::memory_order_relaxed),
                       seek_req_seq_.load(std::memory_order_relaxed), extra);
    }
    // 【控制面】唤醒 demux 线程的等拍睡眠：请求不再被 10ms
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
    // 无锁快路径：pending=false 时不要碰 seek_req_mu_。消费端（demux 轮询/单测）
    // 空转时不参与锁竞争，避免给投递线程增加无谓的锁交接。
    if (!seek_req_pending_.load(std::memory_order_acquire)) {
        return false;
    }
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lk(seek_req_mu_);
        if (!seek_req_pending_.load(std::memory_order_acquire)) {
            return false;
        }
        *target = seek_req_target_.load(std::memory_order_relaxed);
        seq = seek_req_seq_.load(std::memory_order_relaxed);
        // 随本次 pending 一起在锁内取走最早投递时刻：锁外再 exchange 会把
        // 本拍消费后、取时刻前新投递请求的 seek_post_ms_ 误算到旧请求上。
        taken_post_ms_ = seek_post_ms_.exchange(0, std::memory_order_relaxed);
        seek_req_pending_.store(false, std::memory_order_release);
    }
    // 攒拍计数：本次消费对应"自上次消费以来的投递数"。
    // demux 线程单线程触达（seek_consumed_seq_），无需原子。
    last_consume_arrivals_ = seq - seek_consumed_seq_;
    seek_consumed_seq_ = seq;
    // 【取证】跨线程快照（仅供诊断打印读取）
    diag_consumed_seq_.store(seek_consumed_seq_, std::memory_order_relaxed);
    diag_last_arrivals_.store(last_consume_arrivals_, std::memory_order_relaxed);
    if (seektrace::enabled()) {
        char extra[160];
        snprintf(extra, sizeof(extra), "kind=throttle target=%.3f arrivals=%llu",
                 *target, (unsigned long long)last_consume_arrivals_);
        seektrace::log("seek.consume", seek_gen_.load(std::memory_order_relaxed),
                       seq, extra);
    }
    return true;
}

void SeekCoordinator::clearInFlightIfNoPending() {
    std::lock_guard<std::mutex> lk(seek_req_mu_);
    if (!seek_req_pending_.load(std::memory_order_acquire)) {
        seek_in_flight_.store(false, std::memory_order_release);
    }
}

long long SeekCoordinator::takeQueuedPostMs() {
    const long long ms = taken_post_ms_;
    taken_post_ms_ = 0;
    return ms;
}

void SeekCoordinator::bumpGen() {
    // seek 代数递增：渲染线程的等待循环据此立即逃逸旧坐标系。
    seek_gen_.fetch_add(1, std::memory_order_relaxed);
}

void SeekCoordinator::rollbackOnSeekFailure() {
    // 撤销 seek() 里预置的显示意图：落点没换成功，进度条必须回到真实位置
    just_seeked_.store(false, std::memory_order_relaxed);
    seek_anchor_gen_.store(0, std::memory_order_relaxed);
    cancelTrimToKeyframe();
}

void SeekCoordinator::cancelTrimToKeyframe() {
    seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
    seek_trim_decide_pending_.store(false, std::memory_order_relaxed);
    seek_exact_target_.store(-1.0, std::memory_order_relaxed);
    seek_audio_decide_pending_.store(false, std::memory_order_release);
    // 取消裁剪：本拍不再需要"双方到齐"记账
    settle_ready_gen_.store(0, std::memory_order_relaxed);
    settle_ready_mask_.store(0, std::memory_order_relaxed);
}

void SeekCoordinator::armTrimRegion(double target_pts, bool can_trim,
                                    double budget_ms, double frame_dur,
                                    bool keyframes_only) {
    // 新一拍 seek：清零"双方到齐"记账，只认本世代的后续回调。
    settle_ready_gen_.store(0, std::memory_order_relaxed);
    settle_ready_mask_.store(0, std::memory_order_relaxed);
    // 关键帧模式（连击）的落点必然落后于累积目标：记下"松手需补跳"。
    // 精确模式先按不需要补跳处理；若首个解码帧现场判定追不上，由
    // decideTrimBudget 重新置位。
    // 【MNP_REL_SEEK/MNP_DRAG_PREVIEW】用户显式选择关键帧模式时不补跳——
    // 否则松手仍会再发一次精确 seek，把省下的 K→T 成本原样加回来（同型）。
    need_settle_.store(!can_trim && !keyframes_only, std::memory_order_relaxed);
    seek_trim_video_until_.store(can_trim ? target_pts : -1.0,
                                 std::memory_order_relaxed);
    seek_trim_decide_pending_.store(can_trim, std::memory_order_relaxed);
    seek_trim_budget_ms_.store(budget_ms, std::memory_order_relaxed);
    seek_trim_frame_dur_.store(frame_dur, std::memory_order_relaxed);
    seek_exact_target_.store(-1.0, std::memory_order_relaxed);
}

void SeekCoordinator::armAudioDecideAndDeadline(bool can_trim,
                                                double budget_ms,
                                                uint64_t gen) {
    // 音频裁剪必须等视频首个解码帧的统一决策：精确模式（keep）
    // 才裁到 T；关键帧模式（不裁）音频就不能裁——否则视频落 K、音频从 T
    // 开始，反向错开一个 GOP（这正是首版"两端都不同步"的主因之一）。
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
    // 布防即写下世代令牌：只有带同一 gen 的落点帧能把它 CAS 置 0 并锚定。
    // 单槽 bool 会被上一代帧在 demuxer_.seek() 期间抢先消费，本拍落点再无锚定。
    seek_anchor_gen_.store(gen, std::memory_order_release);
}

void SeekCoordinator::noteExecuteTarget(double target_pts) {
    seek_target_time_.store(target_pts, std::memory_order_relaxed);
    // 用户请求意图（不随 keyframe 落点回写）：seekBy 的相对基准。
    seek_intent_time_.store(target_pts, std::memory_order_relaxed);
    just_seeked_.store(true, std::memory_order_relaxed);
    // 记录 seek 请求时刻（首帧渲染时计算端到端延迟）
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
                                       double avg_decode_ms, bool paused) {
    // 首个解码帧 = 关键帧落点 K：现场估算追赶成本再决定。
    const double fd = seek_trim_frame_dur_.load(std::memory_order_relaxed);
    const double gap = trim_target - keyframe_sec;
    // 无 DEC 样本用 15ms 保守值：软解 4K（WSL 实测 66~101ms/帧）不会按
    // 乐观估计去硬追一个 GOP
    const double dec_ms = (avg_decode_ms > 0.0) ? avg_decode_ms : 15.0;
    const double frames = (gap > 0.0 && fd > 0.0) ? gap / fd : 0.0;
    const double cost_ms = frames * dec_ms;
    const double budget_ms = seek_trim_budget_ms_.load(std::memory_order_relaxed);
    // K 落点退化（实验开关，默认关）：目标距关键帧 > GOP 的 1/4
    // （本仓 4K 片 GOP≈5s ⇒ 1.25s）且单帧解码成本 > 2ms 时直接用 K 落点。
    // 默认关的原因见 gopDegradeEnabled()：判据把排队/传输算进 dec_ms，Windows
    // 误判 56% 且 P95 235→860ms；Linux 收益也不达标。**不置 need_settle_**：
    // 松手结算若再补一次精确 seek，会把 K→T 的解码成本原样加回来（实测
    // P50 159→537ms）。暂停态豁免： 的"K 先上屏 + T 替换"依赖精确裁剪。
    const bool gop_degrade =
        gopDegradeEnabled() && !paused && gap > 1.25 && dec_ms > 2.0;
    const bool keep = !gop_degrade && gap > fd * 1.2 &&
                      frames <= 1200.0 && cost_ms <= budget_ms;
    // 诊断行默认关闭：std::endl 偶发 100ms 同步写盘，不能放在
    // 首帧延迟关键路径上（MNP_SEEK_LOG=1 才打印）。
    if (seekLogEnabled()) {
        MNP_LOGD_STREAM_OUT("Seek", "trim decide K=" << keyframe_sec
                  << "s target=" << trim_target << "s gap=" << gap
                  << "s frames≈" << (long long)(frames + 0.5)
                  << " dec≈" << dec_ms << "ms cost≈"
                  << (long long)(cost_ms + 0.5)
                  << "ms budget=" << (long long)budget_ms
                  << (gop_degrade ? " gop_degrade" : "")
                  << " -> " << (keep ? "exact" : "keyframe"));
    }
    if (gop_degrade && seektrace::enabled()) {
        char extra[160];
        snprintf(extra, sizeof(extra),
                 "gap_s=%.3f dec_ms=%.2f frames=%lld land_at=%.3f",
                 gap, dec_ms, (long long)(frames + 0.5), keyframe_sec);
        seektrace::log("trim.gop_degrade",
                       seek_gen_.load(std::memory_order_relaxed),
                       seek_req_seq_.load(std::memory_order_relaxed), extra);
        // 用户看到的是 K：意图基准回写到 K（进度条诚实、seekBy 相对基准正确），
        // 不再停在从未到达的 T。
        seek_intent_time_.store(keyframe_sec, std::memory_order_relaxed);
    }
    if (!keep) {
        seek_trim_video_until_.store(-1.0, std::memory_order_relaxed);
        // 精确模式现场取消且真实落后（gap 超过 1.2 帧）：本次落点是
        // 关键帧 K ≠ 目标 T ⇒ 松手时要补一次精确 seek。gap 本身很小（≤1.2 帧）
        // 时落点与目标在同一帧量级，不算偏离，不补跳。
        // gop_degrade 不补跳（见上）。
        if (gap > fd * 1.2 && !gop_degrade) {
            need_settle_.store(true, std::memory_order_relaxed);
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
    // 同上：诊断行默认关闭（它在首个落点帧之前，仍属关键路径）
    if (seekLogEnabled()) {
        MNP_LOGD_STREAM_OUT("Seek", "audio trim " << trim_value << "s "
                  << (trim_value >= 0.0 ? "(exact)" : "(keyframe)"));
    }
}

}} // namespace jishi::pipeline
