#ifndef MNP_PIPELINE_SEEK_CLAMP_H
#define MNP_PIPELINE_SEEK_CLAMP_H

// seek 目标夹取（纯函数，可单元测试）。
//
// AsyncPipeline::seek() / seekBy() 旧写法：
//   target_pts = clamp(target_pts, 0.0, duration - EPSILON);   // EPSILON = 0.1
//   const double t = std::min(std::max(base + delta, 0.0), duration - EPSILON);
// duration 已知 >0 但 < EPSILON（不足 100ms 的片段：单帧 GIF/极短音效等）时，
// 上界 duration - EPSILON 为负：clamp(x, 0, 负) / min(max(x,0), 负) 的结果
// 是**负数** ⇒ 向 demuxer 投递负时间戳、OSD/计时显示负秒。
// 正确语义：上界不低于 0（极短片段唯一合法落点就是 0）。

static inline double mnpSeekClampTarget(double target, double duration, double epsilon) {
    const double upper = (duration > epsilon) ? (duration - epsilon) : 0.0;
    if (target < 0.0) target = 0.0;
    if (target > upper) target = upper;
    return target;
}

#endif  // MNP_PIPELINE_SEEK_CLAMP_H