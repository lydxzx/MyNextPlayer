// 【#83】首帧停摆的形状判据（声明与设计动机见 include/pipeline/firstframe_shape.h）
#include "pipeline/firstframe_shape.h"

namespace jishi { namespace pipeline {

bool firstFrameReadyNotConsumed(const FirstFrameShape& s) {
    // 暂停/seek 期间队列本来就会涨，那不是病。把它放在最前面：它否决其它一切证据。
    if (s.paused || s.seeking) return false;

    // 证据一：解码好的帧就排在队列里，而渲染圈（每 1ms 抽一次队）没把它画出来。
    // video_q<0 表示队列本身不存在（没建起来），那属于"没有数据"，不算就绪未消费。
    if (s.video_q > 0) return true;

    // 证据二：包队列顶格（读得上来）且 worker 并不卡在 read 里 —— 说明供血正常，
    // 是下游没人取。反过来，弱网起播的两个特征恰好都不成立：queued<cap、in_read=1。
    if (s.queued_full && !s.in_read) return true;

    return false;
}

}} // namespace jishi::pipeline
