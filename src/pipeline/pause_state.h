#ifndef PIPELINE_PAUSE_STATE_H
#define PIPELINE_PAUSE_STATE_H

#include <atomic>
#include <chrono>

#include "render/subtitle_renderer.h"  // OsdStaticType（暂停兜底重绘的脏检查快照）

namespace jishi {
namespace pipeline {

// =====================================================================
// 【修改394b·蓝图 §18.13 阶段 2b】从 AsyncPipeline 集中的暂停/恢复状态族
//（paused_* / eof_during_pause_ / audio_start_gate_ / paused_clock_epoch_）。
// 唯一归属点 = 本结构；类型与 memory_order 原样随搬（388 轮已原子化的字段
// 保持原子，不做增改），写点位置与线程拓扑零变化。
//
// 线程边界（388 口径，"别退回去"的同步语义在此一并成文）：
//   ① 跨线程原子——控制/渲染/demux/音频解码多线程写点：
//     paused_、paused_rendered_once_、eof_during_pause_、audio_start_gate_、
//     paused_seek_decode_one_、paused_seek_frame_pending_
//   ② 渲染线程私有——handlePausedState 兜底重绘的脏检查快照：
//     paused_last_w_/h_、paused_last_render_、paused_last_osd_type_、
//     paused_bar_drawn_
//   ③ pause()/resume() 编排线程的私有快照（388 判定：渲染线程私有，
//     含 EOF 分支与暂停态 seek 落点两处旁路写点，保持裸字段口径）：
//     pause_wall_start_、paused_media_time_、paused_audio_elapsed_、
//     paused_audio_elapsed_valid_、paused_clock_epoch_
// =====================================================================
struct PlaybackPauseState {
    // ===== ① 跨线程原子 =====
    std::atomic<bool> paused_{false};
    // 【#47 第一步】暂停渲染的门控：只在"有变化或到兜底节拍"时才做全量合成+swap。
    // paused_rendered_once_ 在每次进入暂停处清零（pause()/EOF 暂停/seek 期暂停）。
    // 【修改388】渲染线程读写、demux 线程 executeSeek 也清零 ⇒ 跨线程裸 bool 改原子。
    std::atomic<bool> paused_rendered_once_{false};
    // 【修改307】暂停态 seek：两个标志分工——
    //   paused_seek_decode_one_  demux 门控放行一轮，落点帧解码入队后清零；
    //   paused_seek_frame_pending_ 落点帧待暂停路径弹出显示，显示/帧步进后清零。
    // 不能合并成一个：demux 入队即清会让"待显示"信号消失（首版实测画面不动）。
    std::atomic<bool> paused_seek_decode_one_{false};
    std::atomic<bool> paused_seek_frame_pending_{false};
    // 【修改388】渲染线程读写、demux 线程 seek 消费时清零 ⇒ 跨线程裸 bool 改原子。
    std::atomic<bool> eof_during_pause_{false};
    // 【音画同步】音频随首帧启动门控：音频时钟与音频输出统一推迟到
    // 第一个视频帧渲染时启动（内容同时起步，消除启动期音画偏斜）。
    // 音频解码线程在门控期间只往环形缓冲写（不时钟、不播放）；
    // 首帧渲染 / 视频超时 / seek 后 三者之一释放门控。
    // 【修改388】音频解码线程读、渲染/demux 线程写 ⇒ 跨线程裸 bool 改原子。
    std::atomic<bool> audio_start_gate_{true};  // 门控激活中（初始启动）

    // ===== ② 渲染线程私有（handlePausedState 兜底重绘脏检查） =====
    int paused_last_w_ = -1;
    int paused_last_h_ = -1;
    std::chrono::steady_clock::time_point paused_last_render_{};
    // 常驻暂停图标不算内容变化：只按 OSD 类型变化 + 位图脏来判定
    jishi::render::SubtitleRenderer::OsdStaticType paused_last_osd_type_ =
        jishi::render::SubtitleRenderer::OsdStaticType::OSD_NONE;
    bool paused_bar_drawn_ = false;       // 【修改339】暂停路径上一圈是否画了条

    // ===== ③ pause()/resume() 编排线程私有快照（388 判定：渲染线程私有） =====
    std::chrono::steady_clock::time_point pause_wall_start_{};
    // 暂停冻结的绝对媒体位置。getCurrentTime() 在暂停态直接读它（跨线程：
    // IPC/控制/渲染都会查位置），所以必须是原子——否则暂停中进度条会退回
    // 墙钟回退口径自己往前走（门禁实测 4s 漂 +3.9s）。
    std::atomic<double> paused_media_time_{0.0};
    // 【暂停/恢复统一语义】暂停时冻结的"设备已播秒"（audioClockSeconds 口径），
    // 恢复时据此重建音频锚点；clock_epoch_（仍属 AsyncPipeline）在
    // seek/变速/换轨/重开时递增，纪元变化说明暂停期间的时钟基准已作废，
    // 不能再按旧冻结值恢复。
    double paused_audio_elapsed_ = 0.0;
    bool paused_audio_elapsed_valid_ = false;
    // 暂停时刻的 clock_epoch_ 快照：恢复路径读比较（acquire）。
    // 388 判定为渲染线程私有快照，保持普通字段。
    uint64_t paused_clock_epoch_ = 0;
};

}} // namespace jishi::pipeline

#endif // PIPELINE_PAUSE_STATE_H
