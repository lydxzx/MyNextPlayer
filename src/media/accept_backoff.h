#ifndef MNP_MEDIA_ACCEPT_BACKOFF_H
#define MNP_MEDIA_ACCEPT_BACKOFF_H

// accept 连续失败的退避时长（毫秒）：1ms 起步，2^n 指数退避，封顶 100ms。
// 纯函数、无状态，可被逻辑单测直接包含；返回值恒在 [1,100]。

namespace mnp_media {

inline int acceptBackoffMs(int consecutiveFailures) {
    int n = consecutiveFailures < 0 ? 0 : consecutiveFailures;
    int step = 1 << (n < 7 ? n : 7);
    return step > 100 ? 100 : step;
}

}  // namespace mnp_media

#endif  // MNP_MEDIA_ACCEPT_BACKOFF_H
