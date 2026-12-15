#ifndef JISHI_PIPELINE_LIVE_START_ALIGN_H
#define JISHI_PIPELINE_LIVE_START_ALIGN_H

#include <cmath>
#include <cstdint>

namespace jishi {
namespace pipeline {

// 直播起播对齐决策（纯函数，单测固化边界）：
// delta = 首个音频帧 PTS - 首帧视频 PTS（同纪元下即内容时间差）
//   |delta| < 50ms      → None（已在容差内，不动）
//   |delta| >= 5s       → EpochMismatch（IPTV 转封装流 A/V 纪元可能差数万秒，
//                          不能按内容时间对齐，保持原有相对对齐；此门控先判）
//   delta < 0           → TrimAudio（音频内容更早 ⇒ 裁掉视频基线之前的 PCM；
//                          不受 2s SkipVideo 上限约束——裁的是"读前"的已解出
//                          PCM，不丢内容；但 |δ|≥5s 已被上面的 EpochMismatch 截走；
//                          队列里没有基线后 PCM 时由调用方回退视频基线等音频）
//   delta > 0, ≤2s      → SkipVideo（音频内容更晚 ⇒ 视频基线后移 delta）
//   delta > 2s          → OutOfRange（音频更晚且超出有界修正范围：SkipVideo
//                          要一次性砍掉数秒画面，不能跟着音频差走）
//
// 【切台 4K】修正窗从 1s 放宽到 2s：实测 4K 频道首个音频帧比首帧视频早
// 0.7~1.03s（TS 转封装把音频读前了一段），旧边界把 1.0~1.03s 判成
// OutOfRange 直接不动 ⇒ 音频内容永久落后画面 ~1s（时钟差接近 0，日志
// 看不出问题，听众却能听出来）。2s 内都属于"起播读前"，可以安全裁掉。
//
// 【直播 4K 读前超 2s】IPTV/HLS 起播窗口首部与首个视频关键帧的间距可达
// 数秒（实测模拟直播源 δ=-4.68s：音频从窗口首包 13.79s 起锚、视频从其后
// 首个关键帧 18.47s 起锚，旧边界判 OutOfRange 不动 ⇒ 音频内容永久落后
// 画面 4.68s 且永不收敛）。δ<0 方向的修正只裁音频前缀、不动画面，与
// δ=-0.14s 的既有用例是同一无损动作，不再设 2s 上限。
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
    if (delta < 0.0) {
        return {LiveStartAlignAction::TrimAudio, delta, magnitude};
    }
    if (magnitude > 2.0) {
        return {LiveStartAlignAction::OutOfRange, delta, magnitude};
    }
    return {LiveStartAlignAction::SkipVideo, delta, magnitude};
}

// 视频基线后移的 PTS 偏移：把 δ 秒换算成 PTS 刻度。
// 时间基非法（tb_sec<=0，对应 time_base_={0,1} 等未知/非法 tb）时返回 false，
// 调用方跳过本次对齐——不能拿 0 或 inf 当除数（av_q2d({0,1})=0，除零得 inf/NaN）。
inline bool videoAlignPtsOffset(double delta_sec, double tb_sec,
                                int64_t* out_offset) {
    if (!out_offset || !(tb_sec > 0.0)) return false;
    *out_offset = (int64_t)std::llround(delta_sec / tb_sec);
    return true;
}

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_LIVE_START_ALIGN_H
