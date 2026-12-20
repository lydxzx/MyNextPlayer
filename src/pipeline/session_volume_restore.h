#ifndef JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H
#define JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H

// 续播音量（配置 volume=N）恢复口径（纯逻辑，可单测）。
//
// 音量整条链路的数值域统一是 0..150（>100 为软件增益 boost；见
// PlayerController::setVolume / CommandBus "volume" 校验 / AudioOutput::setVolume /
// mnp_player_set_volume）。恢复路径曾经写成 `vol <= 100` 并把值直接下发
// AsyncPipeline::setVolume，结果：
//   1) 落盘的 101..150 被判为非法，静默回落默认 100；
//   2) 绕过 PlayerController 的 volume_ 镜像（控制栏与 queryState("volume")
//      读的镜像），恢复后画面显示 100% 而设备实际输出是保存值。
// 本头把「取值判定 + 经控制器镜像恢复」收在一起，生产与测试共用同一份口径。

namespace jishi {
namespace pipeline {

// 配置值 → 可恢复音量；越界/缺失（-1）返回 -1 表示不恢复。
inline int restoreSessionVolume(int saved) {
    return (saved >= 0 && saved <= 150) ? saved : -1;
}

// controller 为 PlayerController*（需有 restoreVolume）；为空时才直接下发管线。
template <typename Controller, typename Pipeline>
inline bool applyRestoredSessionVolume(int saved, Controller* controller, Pipeline& pipeline) {
    const int v = restoreSessionVolume(saved);
    if (v < 0) return false;
    if (controller) {
        controller->restoreVolume(v);
    } else {
        pipeline.setVolume(v);
    }
    return true;
}

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H