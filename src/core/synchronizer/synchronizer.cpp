#include "synchronizer.h"
#include <cmath>

namespace jishi { namespace core {

Synchronizer::Synchronizer() {
}

double Synchronizer::relativeClockLocked(int64_t now_ms) const {
    if (paused_) {
        return paused_rel_sec_ > 0.0 ? paused_rel_sec_ : 0.0;
    }
    if (!audio_started_ || anchor_wall_ms_ <= 0) {
        return 0.0;
    }
    // 有符号差值：即便系统时钟或外部调时出现异常偏移也不会无符号回绕成天量值。
    const int64_t delta_ms = now_ms - anchor_wall_ms_;
    const double s = base_rel_sec_ + (delta_ms > 0 ? (double)delta_ms / 1000.0 : 0.0);
    return s > 0.0 ? s : 0.0;
}

void Synchronizer::resetAudioClock() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    audio_start_pts_ = 0.0;
    anchor_wall_ms_ = 0;
    base_rel_sec_ = 0.0;
    paused_rel_sec_ = 0.0;
    audio_started_ = false;
    // paused_ 保持原状：重置时钟不等于恢复播放。
}

void Synchronizer::resetAudioStartPts() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    audio_started_ = false;
    audio_start_pts_ = 0.0;
    anchor_wall_ms_ = 0;
    base_rel_sec_ = 0.0;
    paused_rel_sec_ = 0.0;
}

void Synchronizer::setAudioStartPts(double pts) {
    if (!std::isfinite(pts)) return;
    std::lock_guard<std::mutex> lock(clock_mutex_);
    if (audio_started_) return;   // 只有第一次设置才生效，重复调用不冲掉已建锚点
    audio_start_pts_ = pts;
    audio_started_ = true;
    base_rel_sec_ = 0.0;
    paused_rel_sec_ = 0.0;
    // 暂停期间只登记锚点、不启动时钟；等 resume() 以当前墙钟建立基准。
    anchor_wall_ms_ = paused_ ? 0 : nowMs();
}

double Synchronizer::getAudioClock() const {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    return relativeClockLocked(nowMs());
}

double Synchronizer::getMediaTime(double relative_time) const {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    return audio_start_pts_ + relative_time;
}

bool Synchronizer::isAudioStarted() const {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    return audio_started_;
}

void Synchronizer::pause() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    if (paused_) return;   // 幂等：重复暂停不覆盖已冻结的相对秒数
    paused_rel_sec_ = relativeClockLocked(nowMs());
    paused_ = true;
}

void Synchronizer::resume() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    if (!paused_) return;
    const int64_t now = nowMs();
    paused_ = false;
    if (audio_started_) {
        // 从暂停冻结的相对秒数继续推进：以当前时刻为新墙钟基准，绝不偏移到未来。
        anchor_wall_ms_ = now;
        base_rel_sec_ = paused_rel_sec_;
    } else {
        anchor_wall_ms_ = 0;
        base_rel_sec_ = 0.0;
        paused_rel_sec_ = 0.0;
    }
}

double Synchronizer::getSyncTime() {
    return getAudioClock();
}

}}
