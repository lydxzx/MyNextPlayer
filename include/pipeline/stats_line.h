#ifndef JISHI_PIPELINE_STATS_LINE_H
#define JISHI_PIPELINE_STATS_LINE_H

// 顶栏统计行（i 键）文本组装：纯函数、无副作用，单独成头以便单元测试钉格式。
//
// 字段来源与 state 诊断键一一对应：
//   FPS    ← 500ms 实际上屏帧率窗口（stats_fps_）
//   DEC    ← 解码平均耗时（avgDecodeMs）
//   Mbps   ← 容器码率（>0.01 才显示，缺省不占位）
//   [tag]  ← 解码路径短标签（path_tag.h）
//   渲染后端 ← render_backend.h 规范名（gl/d3d11/vk/sw）
//   DROP   ← 实例生命周期累计同步丢帧（droppedFrames，不随窗口/换台复位）
//   SYNC   ← 最近一次同步调度余量 video_time - audio_time（毫秒，带符号）
//   GPU    ← GPU 视频 pass 实测耗时；<0（无 timer / 非有限）显示 n/a
//   CAUSE  ← 自动卡顿归因 token；none/空不显示，避免健康状态 HUD 杂讯

#include <cmath>
#include <cstdio>
#include <string>

namespace jishi { namespace pipeline {

struct StatsLineInput {
    double fps = 0.0;
    double dec_ms = 0.0;
    double bitrate_mbps = 0.0;
    const char* path_tag = "";
    const char* render_backend = "";
    long long drops = 0;
    double sync_diff_ms = 0.0;
    double gpu_pass_ms = -1.0;
    const char* stall_cause = "";
};

inline std::string formatStatsLine(const StatsLineInput& in) {
    const double fps = std::isfinite(in.fps) ? in.fps : 0.0;
    const double dec = std::isfinite(in.dec_ms) ? in.dec_ms : 0.0;
    const double br = std::isfinite(in.bitrate_mbps) ? in.bitrate_mbps : 0.0;
    const double sd = std::isfinite(in.sync_diff_ms) ? in.sync_diff_ms : -1.0;
    const double gpu = std::isfinite(in.gpu_pass_ms) ? in.gpu_pass_ms : -1.0;
    const char* tag = (in.path_tag && *in.path_tag) ? in.path_tag : "?";
    const char* rb = (in.render_backend && *in.render_backend) ? in.render_backend : "?";

    char head[96];
    if (br > 0.01) {
        std::snprintf(head, sizeof(head), "FPS %.1f DEC %.1fms %.1fMbps [%s]",
                      fps, dec, br, tag);
    } else {
        std::snprintf(head, sizeof(head), "FPS %.1f DEC %.1fms [%s]", fps, dec, tag);
    }

    char gpu_txt[24];
    if (gpu < 0.0) {
        std::snprintf(gpu_txt, sizeof(gpu_txt), "n/a");
    } else {
        std::snprintf(gpu_txt, sizeof(gpu_txt), "%.1fms", gpu);
    }

    char tail[160];
    std::snprintf(tail, sizeof(tail), " %s DROP %lld SYNC %+.1fms GPU %s",
                  rb, in.drops, sd, gpu_txt);
    std::string out = std::string(head) + tail;
    if (in.stall_cause && *in.stall_cause) {
        bool legal = true;
        for (const char* p = in.stall_cause; *p; ++p) {
            const char c = *p;
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+';
            if (!ok) {
                legal = false;
                break;
            }
        }
        const char* cause = legal ? in.stall_cause : "unknown";
        if (std::string(cause) != "none") {
            out += " CAUSE ";
            out += cause;
        }
    }
    return out;
}

}}  // namespace jishi::pipeline

#endif  // JISHI_PIPELINE_STATS_LINE_H