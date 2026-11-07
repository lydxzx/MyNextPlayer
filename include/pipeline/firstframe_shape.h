#ifndef JISHI_PIPELINE_FIRSTFRAME_SHAPE_H
#define JISHI_PIPELINE_FIRSTFRAME_SHAPE_H

// 【#83】首帧停摆的"形状"判据，单独成 TU 的唯一理由：让它可以被单元测试钉死。
//
// 背景：看门狗原来的条件是"等了 8s 还没有首帧"，再加一句 `renderBackendIsD3D11()`。
// 两个问题都是真的：
//   · 墙上时钟不区分病与慢——弱网/HLS 起播本来就可能 8s 不出帧，那是"还没有数据"，
//     不是"有数据不画"；按时间定罪会误杀合法场景。
//   · 正因为怕误杀，处置才被限制在 d3d11 上，于是**回退到 GL 之后**（GL 首会话）
//     真停摆反而没人收口（#81/#83 那条边界）。
// 换成形状判据后两件事同时解决：只有"数据已就绪却没被消费"才声明停摆，
// 于是可以安全地扩展到所有后端与第一次会话。
//
// 纯函数 + 无副作用：不读环境变量、不碰任何全局状态，输入就是那行 [FIRSTFRAME]
// 已经打印过的量——判据与日志读的是同一个事实，不会出现"日志说 A、代码判 B"。

namespace jishi { namespace pipeline {

struct FirstFrameShape {
    long long video_q = -1;    // 解码后等待渲染的帧数（-1 = 队列不存在）
    bool queued_full = false;  // IO worker 的包队列顶格（读得上来）
    bool in_read = false;      // worker 正卡在 av_read_frame 里（= 在等网络/磁盘）
    bool paused = false;
    bool seeking = false;
};

// true ⇒ 有东西可画却没画出来（停摆）。
// false ⇒ 还在等数据，或者本来就不该画（暂停/seek 中）。
bool firstFrameReadyNotConsumed(const FirstFrameShape& s);

}} // namespace jishi::pipeline

#endif  // JISHI_PIPELINE_FIRSTFRAME_SHAPE_H
