#ifndef SYNCHRONIZER_H
#define SYNCHRONIZER_H

// 【蓝图 K 项】SDL_GetTicks → std::chrono steady_clock（毫秒，语义等价）
#include <chrono>
#include <cstdint>
#include <mutex>

namespace jishi { namespace core {
    class Synchronizer {
    public:
        Synchronizer();

        // 音频时钟管理
    void resetAudioClock();  // 重置音频时钟（SEEK 时调用）
    void resetAudioStartPts();  // 重置音频起始PTS（智能Seek时调用）
    void setAudioStartPts(double pts);  // 设置音频开始的 PTS 值（媒体原始PTS）
        double getAudioClock() const;  // 获取音频时钟（从0开始的相对时间）
        double getMediaTime(double relative_time) const;  // 将相对时间转换为媒体PTS
        bool isAudioStarted() const;  // 音频时钟锚点是否已建立

        // 暂停/恢复支持
        void pause();   // 暂停时调用
        void resume();  // 恢复时调用

        // 视频同步
        void updateClock(double pts);
        double getSyncTime();

    private:
        static uint64_t nowMs() {
            return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
        mutable std::mutex clock_mutex_;  // 保护音频时钟（mutable 允许在 const 方法中加锁）
        uint64_t audio_start_time_ = 0;  // 音频开始播放的系统时间（steady ms）
        double audio_start_pts_ = 0.0;  // 音频开始时的媒体原始 PTS 值
        bool audio_started_ = false;   // 音频是否已经开始

        // 暂停状态
        bool paused_ = false;
        uint64_t pause_time_ = 0;  // 暂停时刻的系统时间
        double pause_audio_clock_ = 0.0;  // 暂停时刻的音频时钟
    };
}}
#endif
