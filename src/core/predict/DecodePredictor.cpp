#include "DecodePredictor.h"
#include <cmath>
#include <algorithm>

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/time.h>
}

namespace jishi {
namespace core {

DecodePredictor::DecodePredictor() 
    : frame_interval_ms_(1000.0 / 30.0) {
    // 初始化
}

void DecodePredictor::setTargetFps(double fps) {
    if (!(fps > 0.0) || !std::isfinite(fps)) return;   // 拒绝 0/负/NaN/inf 目标帧率
    std::lock_guard<std::mutex> lock(mutex_);
    target_fps_ = fps;
    frame_interval_ms_ = 1000.0 / fps;
}

void DecodePredictor::recordDecodeTime(double time_ms, int frame_count) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (frame_count < 1) frame_count = 1;
    frames_decoded_.fetch_add(frame_count);

    // 按批次摊销为每帧耗时（EWMA 平滑）
    double per_frame_ms = time_ms / frame_count;
    if (avg_decode_time_ms_ == 0) {
        avg_decode_time_ms_ = per_frame_ms;
    } else {
        avg_decode_time_ms_ = DECODE_ALPHA * per_frame_ms + (1 - DECODE_ALPHA) * avg_decode_time_ms_;
    }
}

void DecodePredictor::recordDecodeWindow(double busy_ms, int frames) {
    if (frames <= 0 || busy_ms <= 0) {
        return;  // 窗口内无产出或无忙碌：无可计量信息
    }
    std::lock_guard<std::mutex> lock(mutex_);

    frames_decoded_.fetch_add(frames);
    double per_frame_ms = busy_ms / frames;
    if (avg_decode_time_ms_ == 0) {
        avg_decode_time_ms_ = per_frame_ms;
    } else {
        avg_decode_time_ms_ = DECODE_ALPHA * per_frame_ms + (1 - DECODE_ALPHA) * avg_decode_time_ms_;
    }
}

void DecodePredictor::recordFramePts(int64_t pts, double time_base) {
    if (pts == AV_NOPTS_VALUE) {
        return;
    }
    
    std::lock_guard<std::mutex> lock(mutex_);
    
    double current_time = av_gettime_relative() / 1000000.0;  // 转换为秒
    
    // 计算帧间隔；PTS 跳变/回退/非正时基或解码停顿超 2s 时清空旧窗基线，
    // 防止跨跳变前后的墙钟样本混在同一窗口把 actual_fps_ 拉到接近 0。
    if (last_pts_ != AV_NOPTS_VALUE && last_pts_time_ > 0) {
        double pts_interval = (pts - last_pts_) * time_base;  // PTS间隔（秒）
        if (!(time_base > 0.0) || !(pts_interval > 0.0 && pts_interval < 1.0) ||
            current_time - last_pts_time_ > 2.0) {
            pts_history_.clear();
            pts_time_history_.clear();
            actual_fps_ = 0.0;
        }
        if (time_base > 0.0 && pts_interval > 0 && pts_interval < 1.0 &&
            current_time - last_pts_time_ <= 2.0) {  // 正常间隔入窗
            // 记录到历史
            pts_history_.push_back(pts);
            pts_time_history_.push_back(current_time);
            
            // 保持历史大小
            while (pts_history_.size() > PTS_HISTORY_SIZE) {
                pts_history_.pop_front();
                pts_time_history_.pop_front();
            }
            
            // 计算实际帧率
            if (pts_history_.size() >= 2) {
                double total_time = pts_time_history_.back() - pts_time_history_.front();
                int frame_count = pts_history_.size() - 1;
                if (total_time > 0 && frame_count > 0) {
                    actual_fps_ = frame_count / total_time;
                }
            }
        }
    }
    
    last_pts_ = pts;
    last_pts_time_ = current_time;
}

void DecodePredictor::recordRenderTime(double time_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    // 使用EWMA平滑
    if (avg_render_time_ms_ == 0) {
        avg_render_time_ms_ = time_ms;
    } else {
        avg_render_time_ms_ = RENDER_ALPHA * time_ms + (1 - RENDER_ALPHA) * avg_render_time_ms_;
    }
}

double DecodePredictor::calculateTheoreticalMaxFpsLocked() const {
    if (avg_decode_time_ms_ <= 0) {
        return target_fps_;  // 未知，返回目标帧率
    }
    
    // 理论最大帧率 = 1000 / 平均解码时间
    double decode_fps = 1000.0 / avg_decode_time_ms_;
    
    // 考虑渲染时间
    double render_fps = 1000.0;
    if (avg_render_time_ms_ > 0) {
        render_fps = 1000.0 / avg_render_time_ms_;
    }
    
    // 取两者的最小值（瓶颈）
    return std::min(decode_fps, render_fps);
}

double DecodePredictor::getAvgDecodeTime() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return avg_decode_time_ms_;
}

double DecodePredictor::getAvgRenderTime() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return avg_render_time_ms_;
}

double DecodePredictor::getActualFps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return actual_fps_;
}

double DecodePredictor::getLatency() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latency_ms_ / 1000.0;
}

double DecodePredictor::getPredictedFps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return predictedFpsLocked();
}

double DecodePredictor::speedRatioLocked() const {
    double predicted = predictedFpsLocked();
    if (target_fps_ <= 0) {
        return 1.0;
    }
    return predicted / target_fps_;
}

double DecodePredictor::getSpeedRatio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return speedRatioLocked();
}

bool DecodePredictor::isPerformanceInsufficient() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return speedRatioLocked() < 0.95;  // 预测帧率低于目标的95% ⇒ 性能不足
}

void DecodePredictor::updateLatency(double latency_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    latency_ms_ = latency_ms;
}

double DecodePredictor::predictedLatencyLocked() const {
    if (!(target_fps_ > 0.0) || !std::isfinite(target_fps_)) return latency_ms_;
    // 预测延迟 = 当前延迟 + (目标帧间隔 - 实际帧间隔)
    double predicted_frame_interval = 1000.0 / target_fps_;
    double actual_frame_interval = actual_fps_ > 0 ? 1000.0 / actual_fps_ : predicted_frame_interval;
    
    // 如果实际帧率低于目标，延迟会增加
    if (actual_frame_interval > predicted_frame_interval) {
        double additional_latency = actual_frame_interval - predicted_frame_interval;
        return latency_ms_ + additional_latency;
    }
    
    return latency_ms_;
}

double DecodePredictor::getPredictedLatency() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return predictedLatencyLocked();
}

DecodePredictor::PerformanceLevel DecodePredictor::performanceLevelLocked() const {
    double ratio = speedRatioLocked();
    
    if (ratio >= 1.5) {
        return PerformanceLevel::EXCELLENT;
    } else if (ratio >= 1.0) {
        return PerformanceLevel::GOOD;
    } else if (ratio >= 0.8) {
        return PerformanceLevel::MARGINAL;
    } else if (ratio >= 0.5) {
        return PerformanceLevel::POOR;
    } else {
        return PerformanceLevel::CRITICAL;
    }
}

DecodePredictor::PerformanceLevel DecodePredictor::getPerformanceLevel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return performanceLevelLocked();
}

void DecodePredictor::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    
    avg_decode_time_ms_ = 0;
    avg_render_time_ms_ = 0;
    actual_fps_ = 0;
    last_pts_ = AV_NOPTS_VALUE;
    last_pts_time_ = 0;
    pts_history_.clear();
    pts_time_history_.clear();
    latency_ms_ = 0;
    frames_decoded_.store(0);
}

DecodePredictor::Stats DecodePredictor::getStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats stats;
    stats.target_fps = target_fps_;
    stats.predicted_fps = predictedFpsLocked();
    stats.actual_fps = actual_fps_;
    stats.speed_ratio = speedRatioLocked();
    stats.avg_decode_time_ms = avg_decode_time_ms_;
    stats.avg_render_time_ms = avg_render_time_ms_;
    stats.latency_ms = latency_ms_;
    stats.frames_decoded = frames_decoded_.load();
    stats.level = performanceLevelLocked();
    return stats;
}

}}
