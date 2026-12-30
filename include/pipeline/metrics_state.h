#ifndef JISHI_PIPELINE_METRICS_STATE_H
#define JISHI_PIPELINE_METRICS_STATE_H

// 结构化运行指标的单一实现（IPC state / 播放诊断仪 / 嵌入式 mnp_render_query_state 共用）。
//
// 口径：
//   · 数值全部经 finite / 负零归一后再格式化，保证 metrics_json 永远是合法 JSON
//     （NaN/Inf 不会漏成 nan/inf 字面量）；
//   · 诊断键名集中在 kDiagnosticStateKeys，各处直接复用，避免键表漂移；
//   · renderedFrames/droppedFrames 是管线实例生命周期累计值：load/换台/stop 不清零，
//     需要单场数据时应取窗口前后差值；
//   · sync_diff_ms 表示最近一次有效同步判定的 video_time - audio_time（毫秒）；
//     首帧前/纯音频/无有效 PTS 时可能为 0.000，不代表已经对齐。

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "common/i_pipeline.h"

namespace jishi { namespace pipeline {

inline constexpr const char* kDiagnosticStateKeys[] = {
    "renders", "drops", "sync_diff_ms", "queue",
    "fps", "decode_ms", "render_ms", "gpu_pass_ms",
    "decode_backend", "render_backend", "stall_cause", "metrics_json",
};

inline bool isDiagnosticStateKey(const char* key) {
    if (!key) return false;
    for (const char* k : kDiagnosticStateKeys) {
        if (std::strcmp(key, k) == 0) return true;
    }
    return false;
}

// 统一固定小数格式：非有限值回落 fallback；" -0.000 " 归一为正零。
inline std::string formatMetricFixed(double value, double fallback, int precision) {
    double v = std::isfinite(value) ? value : fallback;
    if (v == 0.0) v = 0.0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.*f", precision, v);
    std::string s(buf);
    if (!s.empty() && s[0] == '-') {
        bool all_zero = true;
        for (size_t i = 1; i < s.size(); ++i) {
            if (s[i] != '0' && s[i] != '.') {
                all_zero = false;
                break;
            }
        }
        if (all_zero) s.erase(0, 1);
    }
    return s;
}

inline std::string jsonEscapeMetric(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char esc[7];
                    std::snprintf(esc, sizeof(esc), "\\u%04x", c);
                    out += esc;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

// 完整 metrics_json；paused/eof 由调用方从宿主控制面传入。
inline std::string formatMetricsJson(IPipeline& p, int paused, int eof) {
    std::string out;
    out.reserve(320);
    out += "{\"renders\":";
    out += std::to_string(p.renderedFrames());
    out += ",\"drops\":";
    out += std::to_string(p.droppedFrames());
    out += ",\"fps\":";
    out += formatMetricFixed(p.statsFps(), 0.0, 2);
    out += ",\"queue\":";
    out += std::to_string(p.videoQueueDepth());
    out += ",\"sync_diff_ms\":";
    out += formatMetricFixed(p.lastSyncDiff() * 1000.0, 0.0, 3);
    out += ",\"decode_ms\":";
    out += formatMetricFixed(p.avgDecodeMs(), 0.0, 3);
    out += ",\"render_ms\":";
    out += formatMetricFixed(p.avgRenderMs(), 0.0, 3);
    out += ",\"gpu_pass_ms\":";
    out += formatMetricFixed(p.gpuVideoPassMs(), -1.0, 3);
    out += ",\"decode_backend\":\"";
    out += jsonEscapeMetric(p.decodeBackendName());
    out += "\",\"render_backend\":\"";
    out += jsonEscapeMetric(p.renderBackendName());
    out += "\",\"stall_cause\":\"";
    out += jsonEscapeMetric(p.stallCauseName());
    out += "\",\"width\":";
    out += std::to_string(p.getVideoWidth());
    out += ",\"height\":";
    out += std::to_string(p.getVideoHeight());
    out += ",\"paused\":";
    out += (paused ? "1" : "0");
    out += ",\"eof\":";
    out += (eof ? "1" : "0");
    out += "}";
    return out;
}

// 查询一个只读诊断键；命中返回 true 并写入 out，未知键返回 false。
// 注意：avgDecodeMs/avgRenderMs 沿用 RenderTuner::Host 的非 const 接口，故 p 为非 const。
inline bool queryDiagnosticState(IPipeline& p, const char* key, int paused, int eof,
                                 std::string* out) {
    if (!key || !out) return false;
    if (std::strcmp(key, "renders") == 0) {
        *out = std::to_string(p.renderedFrames());
    } else if (std::strcmp(key, "drops") == 0) {
        *out = std::to_string(p.droppedFrames());
    } else if (std::strcmp(key, "sync_diff_ms") == 0) {
        *out = formatMetricFixed(p.lastSyncDiff() * 1000.0, 0.0, 3);
    } else if (std::strcmp(key, "queue") == 0) {
        *out = std::to_string(p.videoQueueDepth());
    } else if (std::strcmp(key, "fps") == 0) {
        *out = formatMetricFixed(p.statsFps(), 0.0, 2);
    } else if (std::strcmp(key, "decode_ms") == 0) {
        *out = formatMetricFixed(p.avgDecodeMs(), 0.0, 3);
    } else if (std::strcmp(key, "render_ms") == 0) {
        *out = formatMetricFixed(p.avgRenderMs(), 0.0, 3);
    } else if (std::strcmp(key, "gpu_pass_ms") == 0) {
        *out = formatMetricFixed(p.gpuVideoPassMs(), -1.0, 3);
    } else if (std::strcmp(key, "decode_backend") == 0) {
        *out = p.decodeBackendName();
    } else if (std::strcmp(key, "render_backend") == 0) {
        *out = p.renderBackendName();
    } else if (std::strcmp(key, "stall_cause") == 0) {
        *out = p.stallCauseName();
    } else if (std::strcmp(key, "metrics_json") == 0) {
        *out = formatMetricsJson(p, paused, eof);
    } else {
        return false;
    }
    return true;
}

}}  // namespace jishi::pipeline

#endif  // JISHI_PIPELINE_METRICS_STATE_H