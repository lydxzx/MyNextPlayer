#ifndef JISHI_PIPELINE_STALL_ATTRIBUTION_H
#define JISHI_PIPELINE_STALL_ATTRIBUTION_H

// 卡顿来源自动归因（纯函数，无副作用）。
//
// 输入是最近一帧窗口/丢帧时刻的指标快照；当 drops>0 时按以下优先级给出
// 可稳定输出的 token（可直接写进 state / metrics_json / IPC diag）：
//   paused / eof  : 暂停或播完，不算卡顿
//   none          : 本实例尚未发生同步策略丢帧
//   gpu/render/decode : 对应耗时超过帧预算 85%，且为三者中的主瓶颈
//   starved       : 解码/渲染未超预算，但视频队列为空（供数不足）
//   sync          : 有丢帧但未观察到上述瓶颈（同步调度追赶音频导致的丢帧）
//
// 说明：这是诊断仪的分层归因，不替代逐帧 trace；阈值取内容帧间隔的 85%
// 以容忍正常抖动（30fps≈33.3ms → ~28.3ms）。

#include <cmath>

namespace jishi { namespace pipeline {

enum class StallCause : int {
    None = 0,
    Paused,
    Eof,
    Decode,
    Render,
    Gpu,
    Starved,
    Sync,
};

inline const char* stallCauseToken(StallCause cause) {
    switch (cause) {
        case StallCause::None:    return "none";
        case StallCause::Paused:  return "paused";
        case StallCause::Eof:     return "eof";
        case StallCause::Decode:  return "decode";
        case StallCause::Render:  return "render";
        case StallCause::Gpu:     return "gpu";
        case StallCause::Starved: return "starved";
        case StallCause::Sync:    return "sync";
    }
    return "sync";
}

struct StallAttributionInput {
    bool paused = false;
    bool eof = false;
    long long drops = 0;
    // 内容帧间隔（毫秒）；<=1 或非有限时按 33.333ms（30fps）兜底。
    double frame_interval_ms = 0.0;
    double decode_ms = 0.0;
    double render_ms = 0.0;
    // GPU 视频 pass 三态口径：<0 无 timer 能力，按 0 参与比较。
    double gpu_pass_ms = -1.0;
    int queue = 0;
    double sync_diff_ms = 0.0;
};

inline StallCause attributeStall(const StallAttributionInput& in) {
    if (in.paused) return StallCause::Paused;
    if (in.eof) return StallCause::Eof;
    if (in.drops <= 0) return StallCause::None;

    double interval = (std::isfinite(in.frame_interval_ms) &&
                       in.frame_interval_ms > 1.0 && in.frame_interval_ms < 1000.0)
                          ? in.frame_interval_ms
                          : 33.333;
    auto non_negative = [](double v) {
        return (std::isfinite(v) && v > 0.0) ? v : 0.0;
    };
    const double dec = non_negative(in.decode_ms);
    const double ren = non_negative(in.render_ms);
    const double gpu = (std::isfinite(in.gpu_pass_ms) && in.gpu_pass_ms > 0.0)
                           ? in.gpu_pass_ms
                           : 0.0;
    const double threshold = interval * 0.85;

    if (gpu >= threshold && gpu >= ren && gpu >= dec) return StallCause::Gpu;
    if (ren >= threshold && ren >= dec) return StallCause::Render;
    if (dec >= threshold) return StallCause::Decode;
    if (in.queue <= 0) return StallCause::Starved;
    return StallCause::Sync;
}

}}  // namespace jishi::pipeline

#endif  // JISHI_PIPELINE_STALL_ATTRIBUTION_H