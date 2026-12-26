#ifndef JISHI_PIPELINE_NETWORK_RESILIENCE_H
#define JISHI_PIPELINE_NETWORK_RESILIENCE_H

// 【架构债首个组件抽取】网络韧性控制器——纯决策，零 IO。
//
// 背景：AsyncPipeline 是 ~2940 行的上帝类，其中网络韧性簇（重连预算 / 读失败
// 节流 / 无进展看门狗 / ABR 窗口结算）约 300 行**完全无法单测**——判定逻辑与
// demuxer、解码器、SDL OSD、IO worker 交错在一起。hls_abr / dash_abr 两个纯
// 逻辑模块有单测，但**驱动它们的决策状态机没有**。
//
// 本组件只做决策，不碰任何 IO：
//   · 输入：读成功/失败、缓冲终点 PTS、单调时钟、慢读耗时
//   · 输出：Action 枚举 + 预算状态
//   · 执行（reopen / 切档 / OSD / 起停 worker）仍由 AsyncPipeline 负责
//
// 所有时间由调用方注入（now_ms），内部不读时钟 —— 单测可完全确定性驱动。
//
// 行为与原实现逐条对齐（阈值/语义不变，只是搬出来 + 可测）：
//   · 读失败计数达 fail_threshold(400×5ms≈2s) → Reconnect；读成功清零
//   · 假 EOF（网络源未播完）→ forceFailureThreshold() 直达阈值
//   · 重连预算 max_attempts(5)：真实 open 尝试才计数；TCP 预探测失败不计数
//   · 看门狗：1s tick，缓冲终点无变化累计 ≥10s → StallBegin；恢复 → StallEnd
//   · ABR：5s 窗口累计慢读（>100ms 部分），窗口满输出 stall_ratio 供 hls_abr 决策

#include <cstdint>
#include <limits>

namespace jishi {
namespace pipeline {

class NetworkResilience {
public:
    // 缓冲终点未知（AV_NOPTS_VALUE 在调用方映射为 kNoPts，避免引入 FFmpeg 头）
    static constexpr int64_t kNoPts = std::numeric_limits<int64_t>::min();

    struct Config {
        int max_attempts = 5;             // 重连预算（真实 open 尝试次数）
        int fail_threshold = 400;         // 连续读失败次数（每轮 5ms → ≈2s）
        int watchdog_period_ms = 1000;    // 看门狗 tick 周期
        int stall_threshold_s = 10;       // 无进展判定阈值（秒）
        double abr_window_ms = 5000.0;    // ABR 结算窗口
        double slow_read_threshold_ms = 100.0;  // 单次读超过此值记慢读
    };

    // 决策动作（调用方据此执行 IO）
    enum class Action {
        None,        // 无动作
        Reconnect,   // 读失败达阈值 → 应触发重连
        StallBegin,  // 网络断供达阈值 → 提示"等待恢复"
        StallEnd,    // 断供后恢复 → 提示"网络恢复"
    };

    // 两个构造函数而非"默认实参 Config()"：GCC 要求嵌套类的默认成员初始化
    // 在外围类完整之后才可用于默认实参（否则报 default member initializer
    // required before the end of its enclosing class）。
    NetworkResilience() : cfg_() {}
    explicit NetworkResilience(const Config& cfg) : cfg_(cfg) {}

    const Config& config() const { return cfg_; }

    // ── 读结果反馈 ──────────────────────────────────────────────
    // network_source=false（本地文件）永不触发 Reconnect。
    // 返回 Action::Reconnect 表示已达阈值（内部计数自动清零）。
    Action onReadFailure(bool network_source);
    void onReadSuccess();

    // 假 EOF 直达阈值（下一轮触发重连）；本地文件调用无效（见 onReadFailure）
    void forceFailureThreshold() { read_fail_count_ = cfg_.fail_threshold; }
    int readFailCount() const { return read_fail_count_; }

    // ── 重连预算 ────────────────────────────────────────────────
    int attempts() const { return attempts_; }
    bool budgetExhausted() const { return attempts_ >= cfg_.max_attempts; }
    bool isFirstAttempt() const { return attempts_ == 0; }  // 用于"只捕获一次续播位置"
    void noteAttemptStarted() { ++attempts_; }              // 仅真实 open 尝试调用
    void noteAttemptSucceeded() { attempts_ = 0; }
    void resetForLoad();

    // ── 无进展看门狗 ─────────────────────────────────────────────
    // buf_pts = 当前 demux 缓冲终点（kNoPts = 无信息：视为重建期，无进展毫秒计时
    // 清零、不算断供；若此前已处于 stalled 状态，保持 stalled 直至缓冲重新推进并
    // 发出 StallEnd）。内部按 watchdog_period_ms 节流，累计按实际毫秒间隔计，
    // 任意 watchdog_period_ms 配置下阈值与 stallSeconds() 都是真实秒数。
    Action watchdogTick(int64_t buf_pts, long long now_ms);
    bool isStalled() const { return stalled_; }
    int stallSeconds() const { return (int)(stall_ms_ / 1000); }
    void resetWatchdog();

    // ── ABR 5s 窗口 ─────────────────────────────────────────────
    // 累计慢读耗时；窗口满时返回 true 并通过 stall_ratio_out 输出
    // (慢读累计 / 窗口时长)。首窗只建基线不结算（与原实现一致）。
    bool abrAccumulate(double read_ms, long long now_ms, double* stall_ratio_out);
    // 直接累加已计好的慢读时长（IoWorker 侧计量路径）
    void abrAddSlowMs(double slow_ms) { abr_slow_ms_ += slow_ms; }
    void resetAbrWindow();
    double abrWindowStartMs() const { return abr_window_start_ms_; }

private:
    Config cfg_;

    // 读失败节流
    int read_fail_count_ = 0;

    // 重连预算
    int attempts_ = 0;

    // 看门狗
    long long watchdog_last_ms_ = 0;
    int64_t watchdog_last_pts_ = kNoPts;
    long long stall_ms_ = 0;
    bool stalled_ = false;

    // ABR 窗口
    double abr_slow_ms_ = 0.0;
    long long abr_window_start_ms_ = 0;   // 0 = 未建基线
};

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_NETWORK_RESILIENCE_H
