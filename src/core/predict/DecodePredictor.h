#ifndef DECODE_PREDICTOR_H
#define DECODE_PREDICTOR_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>

extern "C" {
#include <libavutil/avutil.h>
}

namespace jishi {
namespace core {

/**
 * 解码性能预测器
 * 
 * 功能：
 * - 使用EWMA（指数加权移动平均）预测解码性能
 * - 估算视频播放是否会有卡顿
 * - 提供性能指标用于帧丢弃决策
 * 
 * 使用方式：
 * - 每解码一帧后调用 recordDecodeTime()
 * - 每渲染一帧后调用 recordRenderTime()
 * - 调用 getPredictedFps() 获取预测帧率
 * - 调用 getSpeedRatio() 获取速度比（预测fps/目标fps）
 */
class DecodePredictor {
public:
    DecodePredictor();
    ~DecodePredictor() = default;
    
    /**
     * 设置目标帧率
     * @param fps 目标帧率
     */
    void setTargetFps(double fps);
    
    /**
     * 记录解码一批帧的耗时（按帧数摊销为每帧耗时）
     * 【P2.3】收干式驱动下一次 decode() 可能收出多帧（帧线程异步产出），
     * 成本必须按批摊销，否则积压返回的廉价调用会稀释 EWMA
     * @param time_ms 本批次总耗时（毫秒）
     * @param frame_count 本批次收到的帧数
     */
    void recordDecodeTime(double time_ms, int frame_count = 1);

    /**
     * 【P2.3】窗口化解码吞吐计量（推荐入口）
     * 帧线程解码的真实成本发生在线程池而非 receive 调用，按调用计量会被
     * 积压返回稀释。窗口法直接测"解码线程忙碌时间/产出帧数"：
     * 每帧摊销成本 = busy_ms / frames，即解码器饱和时的可持续帧率倒数。
     * @param busy_ms 窗口内解码调用累计忙碌时间（毫秒）
     * @param frames 窗口内产出的帧数
     */
    void recordDecodeWindow(double busy_ms, int frames);
    
    /**
     * 记录一帧的PTS（用于计算实际帧率）
     * @param pts 帧的显示时间戳
     * @param time_base 时间基
     */
    void recordFramePts(int64_t pts, double time_base);
    
    /**
     * 记录渲染一帧的耗时
     * @param time_ms 耗时（毫秒）
     */
    void recordRenderTime(double time_ms);
    
    /**
     * 获取预测的帧率
     * 基于解码性能预测的可持续帧率
     */
    double getPredictedFps() const;
    
    /**
     * 获取速度比
     * @return 预测帧率 / 目标帧率
     *         > 1.0: 解码能力足够
     *         < 1.0: 解码能力不足，可能卡顿
     */
    double getSpeedRatio() const;
    
    /**
     * 获取平均解码耗时（毫秒）
     */
    double getAvgDecodeTime() const;
    
    /**
     * 获取平均渲染耗时（毫秒）
     */
    double getAvgRenderTime() const;
    
    /**
     * 获取实际帧率（基于PTS计算）
     */
    double getActualFps() const;
    
    /**
     * 是否检测到性能不足
     * @return true=性能不足，可能需要启用帧丢弃
     */
    bool isPerformanceInsufficient() const;
    
    /**
     * 获取当前延迟（秒）
     * 正数=视频超前，负数=视频落后
     */
    double getLatency() const;
    
    /**
     * 更新延迟
     * @param latency_ms 延迟（毫秒）
     */
    void updateLatency(double latency_ms);
    
    /**
     * 获取预测延迟（秒）
     */
    double getPredictedLatency() const;
    
    /**
     * 重置统计
     */
    void reset();
    
    /**
     * 性能等级
     */
    enum class PerformanceLevel {
        EXCELLENT,   // 远超需求
        GOOD,        // 满足需求
        MARGINAL,    // 勉强满足
        POOR,        // 不足，需要帧丢弃
        CRITICAL     // 严重不足
    };
    
    /**
     * 获取当前性能等级
     */
    PerformanceLevel getPerformanceLevel() const;
    
    /**
     * 获取诊断信息
     */
    struct Stats {
        double target_fps;
        double predicted_fps;
        double actual_fps;
        double speed_ratio;
        double avg_decode_time_ms;
        double avg_render_time_ms;
        double latency_ms;
        int frames_decoded;
        PerformanceLevel level;
    };
    
    Stats getStats() const;

private:
    // 配置
    double target_fps_ = 30.0;
    double frame_interval_ms_;  // 每帧目标间隔（毫秒）
    
    // 解码统计（使用EWMA平滑）
    double avg_decode_time_ms_ = 0;
    double avg_render_time_ms_ = 0;
    
    // EWMA平滑系数
    static constexpr double DECODE_ALPHA = 0.3;
    static constexpr double RENDER_ALPHA = 0.3;
    
    // 实际帧率计算
    double actual_fps_ = 0;
    int64_t last_pts_ = AV_NOPTS_VALUE;
    double last_pts_time_ = 0;
    std::deque<int64_t> pts_history_;
    std::deque<double> pts_time_history_;
    static constexpr size_t PTS_HISTORY_SIZE = 30;
    
    // 延迟
    double latency_ms_ = 0;
    
    // 帧计数
    std::atomic<int> frames_decoded_{0};
    
    // 线程安全
    mutable std::mutex mutex_;
    
    // ── 以下 *Locked 辅助函数要求调用方已持有 mutex_ ──
    // 【修改419】读侧原来直接裸读这些普通字段（EWMA/历史/延迟），与写侧
    // （recordDecodeWindow/recordFramePts 都持锁）构成数据竞争（TSan
    // DecodePredictor.cpp:51）。这些字段是一组需要一致性快照的复合状态，
    // 不适合逐字段 atomic，统一改为持锁读取。
    double calculateTheoreticalMaxFpsLocked() const;
    double predictedFpsLocked() const { return calculateTheoreticalMaxFpsLocked(); }
    double speedRatioLocked() const;
    double predictedLatencyLocked() const;
    PerformanceLevel performanceLevelLocked() const;
};

}}

#endif // DECODE_PREDICTOR_H
