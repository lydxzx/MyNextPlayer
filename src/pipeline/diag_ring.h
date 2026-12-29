// 常开环形自诊断：记录 seek/上屏/音频/门控链路，停摆时落盘 diag_*.log
#pragma once
#include <cstdint>

namespace jishi {
namespace pipeline {
namespace diag {

// 事件码（落盘时按名字输出，一句话定位"断在哪一环"）
enum DiagCode {
    kSeekReq = 1,      // d1=目标(意图) d2=前一次落点 d3=世代
    kSeekLanding = 2,  // d1=请求目标 d2=真实落点 d3=偏差
    kPresent = 3,      // i1=renders i2=backlog d1=上屏pts d2=视频钟 d3=队列深度
    kAudioSample = 4,  // i1=valid<<0|running<<1|devlost<<2|underrun<<3（underrun 仅 note_audio_fill 路径置位） d1=音频钟 d2=锚点 d3=PCM字节
    kGateArm = 5,      // d1=锚点 d2=落点 d3=视频钟
    kGateRelease = 6,  // i1=原因(0=正常 1=看门狗 2=超时 3=重试改锚 4=重试降级)
                       // d1=锚点 d2=落点 d3=锚点−落点
    kGateDiscard = 7,  // i1=1 表示保留了落点后音频 d1=锚点 d2=落点 d3=差值
    kAudioStart = 8,   // d1=锚点
    kAudioStop = 9,    // d1=PCM剩余字节
    kAudioFlush = 10,  // i1=1 表示设备侧也被清空 d1=PCM剩余
    kDeviceLost = 11,  // d1=音频钟
    kDeviceRebuild = 12,
    kVideoDropped = 13,  // i1=丢弃帧数 d1=上屏pts
};

void set_build_head(const char* head);
// 读取当前进程构建 head（未注入时为 "unknown"）；指针指向静态缓冲、无需释放。
const char* build_head();
void record(int code, int i1, int i2, double d1, double d2, double d3);

// 状态快照（供看门狗与落盘判词）
// 【切台/load 窗口】会话未启动（stop 后到下一次 start 前）不是"停摆"：
// 这段可能包含网络打开/demux 初始化数秒，旧看门狗会把切换间隔误报成
// video_stall 并落盘。宿主在 start/stop 边界显式置位。
void set_session_active(bool active);
void set_paused(bool paused);
void set_gate_armed(bool armed);
void note_present(double pts, double clock, int renders, int backlog, int qdepth);
void note_audio(bool valid, bool running, bool dev_lost,
                double clock, double anchor, double pcm_bytes,
                bool underrun = false);
// 【切台音频取证】由音频回调线程按 ~250ms 节流上报：视频停摆时渲染线程
// 不再 note_present，旧实现里音频状态就停在最后一次上屏（pcm=0/valid=1），
// 判词因此只会说"video_no_data"，看不出真正断在音频供数。pcm_progress=true
// 表示本轮确实交付了真实 PCM（静音补偿不算）。
void note_audio_fill(bool valid, bool running, bool dev_lost,
                     double clock, double anchor, double pcm_bytes,
                     bool underrun, bool pcm_progress);

// 手动落盘（reason 见 impl：video_stall / audio_stall / manual）
void dump_now(const char* reason);

}  // namespace diag
}  // namespace pipeline
}  // namespace jishi
