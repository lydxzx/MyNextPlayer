#ifndef JISHI_PIPELINE_LIVE_START_ALIGN_H
#define JISHI_PIPELINE_LIVE_START_ALIGN_H

#include <cmath>

namespace jishi {
namespace pipeline {

// 直播起播对齐决策（纯函数，单测固化边界）：
// delta = 首个音频帧 PTS - 首帧视频 PTS（同纪元下即内容时间差）
//   |delta| < 50ms      → None（已在容差内，不动）
//   delta < 0           → TrimAudio（音频内容更早 ⇒ 裁掉视频基线之前的 PCM）
//   delta > 0           → SkipVideo（音频内容更晚 ⇒ 视频基线后移 delta）
//   1s < |delta| < 5s   → OutOfRange（超出有界修正范围，不动；避免一次砍掉数秒）
//   |delta| >= 5s       → EpochMismatch（IPTV 转封装流 A/V 纪元可能差数万秒，
//                          不能按内容时间对齐，保持原有相对对齐）
enum class LiveStartAlignAction { None, TrimAudio, SkipVideo, OutOfRange, EpochMismatch };

struct LiveStartAlignDecision {
    LiveStartAlignAction action;
    double delta;       // anchor - baseline，保留符号
    double magnitude;
};

inline LiveStartAlignDecision decideLiveStartAlign(double anchor_pts,
                                                   double video_baseline_sec) {
    const double delta = anchor_pts - video_baseline_sec;
    const double magnitude = std::fabs(delta);
    // NaN / 小差都归 None（!(m >= x) 同时挡住 NaN）
    if (!(magnitude >= 0.05)) {
        return {LiveStartAlignAction::None, delta, magnitude};
    }
    if (!(magnitude < 5.0)) {
        return {LiveStartAlignAction::EpochMismatch, delta, magnitude};
    }
    if (magnitude > 1.0) {
        return {LiveStartAlignAction::OutOfRange, delta, magnitude};
    }
    return {delta < 0.0 ? LiveStartAlignAction::TrimAudio
                        : LiveStartAlignAction::SkipVideo,
            delta, magnitude};
}

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_LIVE_START_ALIGN_H
