#include "pipeline/network_resilience.h"

namespace jishi {
namespace pipeline {

NetworkResilience::Action NetworkResilience::onReadFailure(bool network_source) {
    if (!network_source) {
        return Action::None;  // 本地文件不做重连（原实现语义）
    }
    if (++read_fail_count_ >= cfg_.fail_threshold) {
        read_fail_count_ = 0;
        return Action::Reconnect;
    }
    return Action::None;
}

void NetworkResilience::onReadSuccess() {
    read_fail_count_ = 0;
}

void NetworkResilience::resetForLoad() {
    read_fail_count_ = 0;
    attempts_ = 0;
    resetWatchdog();
    resetAbrWindow();
}

NetworkResilience::Action NetworkResilience::watchdogTick(int64_t buf_pts,
                                                          long long now_ms) {
    // 节流：未到 tick 周期直接返回（首 tick 时 watchdog_last_ms_=0 立即通过）
    if (watchdog_last_ms_ != 0 &&
        now_ms - watchdog_last_ms_ < cfg_.watchdog_period_ms) {
        return Action::None;
    }
    const long long dt_ms = (watchdog_last_ms_ > 0 && now_ms > watchdog_last_ms_)
                                ? (now_ms - watchdog_last_ms_)
                                : (long long)cfg_.watchdog_period_ms;
    watchdog_last_ms_ = now_ms;

    if (buf_pts == kNoPts) {
        // seek/重建期缓冲终点未重建：不算断供（无进展时长清零，已 stalled 标记
        // 保留到缓冲重新推进时再发 StallEnd）。
        stall_ms_ = 0;
        watchdog_last_pts_ = buf_pts;
        return Action::None;
    }

    if (buf_pts != watchdog_last_pts_) {
        stall_ms_ = 0;
        watchdog_last_pts_ = buf_pts;
        if (stalled_) {
            stalled_ = false;
            return Action::StallEnd;
        }
        return Action::None;
    }

    stall_ms_ += dt_ms;
    if (stall_ms_ >= (long long)cfg_.stall_threshold_s * 1000 && !stalled_) {
        stalled_ = true;
        return Action::StallBegin;
    }
    return Action::None;
}

void NetworkResilience::resetWatchdog() {
    watchdog_last_ms_ = 0;
    watchdog_last_pts_ = kNoPts;
    stall_ms_ = 0;
    stalled_ = false;
}

bool NetworkResilience::abrAccumulate(double read_ms, long long now_ms,
                                      double* stall_ratio_out) {
    if (read_ms > cfg_.slow_read_threshold_ms) {
        abr_slow_ms_ += read_ms - cfg_.slow_read_threshold_ms;
    }
    if (abr_window_start_ms_ == 0) {
        abr_window_start_ms_ = now_ms;  // 首窗只建基线（切档耗时不计入下窗）
        return false;
    }
    const double window_ms = (double)(now_ms - abr_window_start_ms_);
    if (window_ms < cfg_.abr_window_ms) {
        return false;
    }
    if (stall_ratio_out) {
        *stall_ratio_out = (window_ms > 0.0) ? (abr_slow_ms_ / window_ms) : 0.0;
    }
    abr_window_start_ms_ = now_ms;
    abr_slow_ms_ = 0.0;
    return true;
}

void NetworkResilience::resetAbrWindow() {
    abr_window_start_ms_ = 0;
    abr_slow_ms_ = 0.0;
}

}  // namespace pipeline
}  // namespace jishi
