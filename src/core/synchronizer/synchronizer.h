#ifndef SYNCHRONIZER_H
#define SYNCHRONIZER_H

// SDL_GetTicks → std::chrono steady_clock（毫秒，语义等价）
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

        double getSyncTime();

    private:
        static int64_t nowMs() {
            return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
        // 要求已持 clock_mutex_：返回当前相对已播秒数（暂停态恒返回冻结值）
        double relativeClockLocked(int64_t now_ms) const;

        mutable std::mutex clock_mutex_;
        int64_t anchor_wall_ms_ = 0;     // 墙钟基准时刻：此刻相对钟等于 base_rel_sec_（0=未启动）
        double base_rel_sec_ = 0.0;      // 墙钟基准时刻对应的相对已播秒数
        double audio_start_pts_ = 0.0;   // 锚点对应的媒体原始 PTS（秒）
        double paused_rel_sec_ = 0.0;    // 暂停时刻冻结的相对已播秒数
        bool audio_started_ = false;     // 音频锚点是否已建立
        bool paused_ = false;            // 暂停标志：仅由 pause()/resume() 改变
    };
}}
#endif
