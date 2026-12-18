#ifndef MNP_PIPELINE_LIVE_DURATION_POLICY_H
#define MNP_PIPELINE_LIVE_DURATION_POLICY_H

#include <stdint.h>

// 时长相关的纯函数判据（可单元测试）。
//
// detectLiveStream 旧实现：`double duration = fmt_ctx->duration / AV_TIME_BASE;`
// —— 左值 int64_t、右值 AV_TIME_BASE 是 int 宏 1000000，做的是**整数除法**，
// 不足 1 秒的片段被截成 0，命中 `duration <= 0` ⇒ 误判为直播流
// （is_live_stream_=true：断线重连/直播长暂停清场/直播 seek 策略全走错路）。
// getDuration() 同文件另处写的是 `sess->duration / (double)AV_TIME_BASE`，此处漏了 cast。

static inline double mnpDurationSecondsFromAv(int64_t av_duration) {
    return (double)av_duration / 1000000.0;
}

// 时长未知/非法（<=0，含 AV_NOPTS_VALUE）或超过 24 小时 ⇒ 判为直播。
static inline bool mnpDurationSuggestsLive(int64_t av_duration) {
    const double duration = mnpDurationSecondsFromAv(av_duration);
    return duration <= 0.0 || duration > 86400.0;
}

#endif  // MNP_PIPELINE_LIVE_DURATION_POLICY_H