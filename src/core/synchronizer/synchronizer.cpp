#include "synchronizer.h"
#include <cmath>

namespace jishi { namespace core {

Synchronizer::Synchronizer() {
}

void Synchronizer::resetAudioClock() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    // 重置音频时钟（SEEK 时调用）
    audio_start_time_ = nowMs();
    audio_start_pts_ = 0.0;
    audio_started_ = false;
    paused_ = false;
    pause_time_ = 0;
    pause_audio_clock_ = 0.0;
}

void Synchronizer::resetAudioStartPts() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    // 重置音频起始PTS（智能Seek时调用）
    // 允许在下次音频帧到达时重新设置
    audio_started_ = false;
    audio_start_pts_ = 0.0;
    // 【关键修复】必须重置audio_start_time_，否则getAudioClock()会继续使用旧的时间
    audio_start_time_ = 0;
}

void Synchronizer::setAudioStartPts(double pts) {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    // 只有第一次设置才生效
    if (!audio_started_) {
        audio_start_time_ = nowMs();
        audio_start_pts_ = pts;
        audio_started_ = true;
    }
}

double Synchronizer::getAudioClock() const {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    // 【冷启动对齐】音频未真正启动（setAudioStartPts 未调用）时时钟冻结在 0：
    // resetAudioClock 会置 audio_start_time_=now，若不检查 started_，墙钟从
    // start() 起就流逝——4K 冷启动首帧呈现期间（~1.4s 初始化）时钟先行，
    // 首个同步检查即误判 "video behind audio by 1.45s" 并丢帧
    if (!audio_started_ || audio_start_time_ == 0) {
        return 0.0;
    }
    
    // 如果处于暂停状态，返回暂停时刻的音频时钟
    if (paused_) {
        return pause_audio_clock_;
    }
    
    // 音频时钟从 0 开始，只计算经过的时间
    uint64_t current_time = nowMs();
    double elapsed_time = (current_time - audio_start_time_) / 1000.0;
    return elapsed_time;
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
    if (!paused_ && audio_start_time_ != 0) {
        paused_ = true;
        pause_time_ = nowMs();
        // 记录暂停时刻的音频时钟（从 0 开始）
        double elapsed_time = (pause_time_ - audio_start_time_) / 1000.0;
        pause_audio_clock_ = elapsed_time;
    }
}

void Synchronizer::resume() {
    std::lock_guard<std::mutex> lock(clock_mutex_);
    if (paused_) {
        paused_ = false;
        // 调整 audio_start_time_，使音频时钟连续
        uint64_t now = nowMs();
        uint64_t pause_duration = now - pause_time_;
        audio_start_time_ += pause_duration;
    }
}

void Synchronizer::updateClock(double pts) {
    // 可以在这里实现更复杂的时钟更新逻辑
    // 例如根据实际音频 PTS 校准时钟
}

double Synchronizer::getSyncTime() {
    return getAudioClock();
}

}}
