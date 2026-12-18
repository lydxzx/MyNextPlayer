#ifndef MNP_PIPELINE_LIVE_PAUSE_POLICY_H
#define MNP_PIPELINE_LIVE_PAUSE_POLICY_H

// 直播长暂停恢复判据（纯函数，可单元测试）。
//
// resumePlayback 里旧实现的写法是：
//   pause_duration = duration_cast<chrono::seconds>(now - pause_start).count();
//   if (is_live_stream_ && pause_duration > SEEK_THRESHOLD) resetForLiveSmartSeek();
// duration_cast<seconds> 对时长做整秒**截断**：暂停 5.9s → 5 秒，5 > 5.0 为假
// ⇒ 5.0~5.999s 的暂停不会被当作"长暂停"，恢复时不走 resetForLiveSmartSeek
// （清场 + 对齐到直播沿），实际门槛被抬到 6.0s，比 SEEK_THRESHOLD(5.0s) 晚最多 1s。
// 这里改为毫秒精度直接比较秒阈值，边界严格等于 SEEK_THRESHOLD。

static inline bool mnpLivePauseNeedsSmartSeek(long long pause_ms, double threshold_sec) {
    return (double)pause_ms / 1000.0 > threshold_sec;
}

#endif  // MNP_PIPELINE_LIVE_PAUSE_POLICY_H