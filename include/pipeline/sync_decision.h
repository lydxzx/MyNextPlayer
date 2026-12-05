#ifndef MNP_PIPELINE_SYNC_DECISION_H
#define MNP_PIPELINE_SYNC_DECISION_H

// =====================================================================
// 音画同步的纯决策片段（自 AsyncPipeline::applySyncPolicy 抽出）。
//
// 输入全部是值、无成员访问、无副作用：同输入恒同输出，可在无管线实例
// 下单测（tests/test_sync_decision.cpp）。applySyncPolicy 负责采集输入并
// 执行决策的副作用（等待/丢帧/压回），**判定口径以本头文件为准**——
// 改阈值先改这里并同步单测。
// =====================================================================

#include "pipeline/frame_scheduler.h"

namespace jishi { namespace pipeline { namespace sync {

// 音频钟"停走"判定（欠载自锁判据之一）。仅对带音频流的片子生效：
// 纯视频走墙钟，本来就该推进，不得误判（2026-10-27 的"暂停变速跳 +8.8s"
// 正是墙钟口径被污染所致，本判定与该口径解耦）。
// 判据：钟无效 / 设备欠载 / 单帧步长≈0（欠载态时钟几乎不动）/ 队列前导
// diff>2.5s（"时钟停走、画面在往前推"的自锁特征）。阈值 2.5 而非 1.0：
// 4K 直播起播瞬间音画内容差合法地可达 ~2s（见 alignLiveAudioStart），
// 真正的冻结由前两条判据先命中。
inline bool audioClockStalled(bool has_audio_stream, bool clock_valid,
                              bool underrun, double clock_step, double diff) {
    return has_audio_stream &&
           (!clock_valid || underrun || clock_step < 0.001 || diff > 2.5);
}

// 音频钟"无效→有效"过渡窗口（<300ms）的钳制：恢复瞬间若按差值判
// "视频落后"，会连丢数帧去追一个根本不存在的内容差（实测 BatchDrop
// -2.0s 丢 5 帧）。窗口内把负差值按 0 处理：只呈现、不追赶。
// 仅本地文件生效（硬约束：直播路径不动，直播起播对齐由专门路径负责）。
inline FrameScheduler::Action clampRecentAudioClock(
        FrameScheduler::Action cls, bool is_live_stream, bool has_audio_stream,
        bool audio_clock_just_valid, double diff) {
    if (!is_live_stream && has_audio_stream && audio_clock_just_valid &&
        diff < 0.0) {
        return FrameScheduler::Action::Present;
    }
    return cls;
}

}}}  // namespace jishi::pipeline::sync

#endif  // MNP_PIPELINE_SYNC_DECISION_H
