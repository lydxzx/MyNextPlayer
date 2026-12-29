#ifndef MNP_PIPELINE_PRESENT_COUNT_H
#define MNP_PIPELINE_PRESENT_COUNT_H

// 呈现记账的唯一口径。
//
// 背景：`Renderer::render()` 以前返回 void，渲染失败只静默 return；
// 渲染循环随后无条件 `rendered_frames_++`。于是"整场一帧都没上屏"时，
// 计数仍为正 ⇒ 会话结束的"0 帧呈现"判据被静默绕过，进程 rc=0 正常收场。
//
// 这里把口径抽成纯函数，一是让生产代码与判据共用同一句话，二是让反证能在
// 单测里构造"渲染失败但计数成功"的旧行为 —— 那种实现下本文件的用例必须判负。

namespace jishi { namespace pipeline {

// 这一帧是否计入"呈现帧数"：只有渲染器回报真的上屏才允许。
inline bool countsAsPresented(bool render_ok) {
    return render_ok;
}

// 本场会话的呈现帧数：rendered_frames_ 是实例生命周期累计值（跨曲不复位），
// 0 帧判据必须减去本场 start() 时记录的基线，避免上一曲有帧时漏报下一曲 0 帧。
inline long long sessionPresentedFrames(long long total_frames, long long session_baseline) {
    return total_frames > session_baseline ? total_frames - session_baseline : 0;
}

// 会话结束的"0 帧呈现"判据：有视频流、非无头，且一帧都没真正呈现。
inline bool zeroPresentationVerdict(bool headless, int video_stream_index,
                                    long long presented_frames) {
    return !headless && video_stream_index >= 0 && presented_frames == 0;
}

}}

#endif
