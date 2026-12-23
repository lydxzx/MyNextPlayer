#ifndef JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H
#define JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H

// 续播音量（配置 volume=N）恢复口径（纯逻辑，可单测）。
//
// 音量是全局运行时选项（同 mpv：换台/切源保持当前音量，不回落启动时配置值）。
// 音量整条链路的数值域统一是 0..150（>100 为软件增益 boost；见
// PlayerController::setVolume / CommandBus "volume" 校验 / AudioOutput::setVolume /
// mnp_player_set_volume）。恢复路径曾经写成 `vol <= 100` 并把值直接下发
// AsyncPipeline::setVolume，结果：
//   1) 落盘的 101..150 被判为非法，静默回落默认 100；
//   2) 绕过 PlayerController 的 volume_ 镜像（控制栏与 queryState("volume")
//      读的镜像），恢复后画面显示 100% 而设备实际输出是保存值。
// 本头把「取值判定 + 经控制器镜像恢复」收在一起，生产与测试共用同一份口径。
//
// 恢复来源是 ConfigManager 内存表的 "volume"：用户调音量时
// AsyncPipeline::setVolume 已把最新值写进内存配置（落盘在会话收尾统一做），
// 因此换台时读到的就是"当前音量"；这里不依赖 cfg.isLoaded()——启动时没有
// 配置文件、但本次会话内调过音量时，内存表里同样有最新值可恢复。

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

// 每场会话开始时（AsyncPipeline::applySessionSettings）从内存配置恢复当前音量。
// 无记录（getInt 缺省 -1）→ 不恢复，管线保持现值（首次启动即默认 100）。
template <typename Config, typename Controller, typename Pipeline>
inline bool applySessionVolumeFromConfig(Config& cfg, Controller* controller, Pipeline& pipeline) {
    return applyRestoredSessionVolume(cfg.getInt("volume", -1), controller, pipeline);
}

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_SESSION_VOLUME_RESTORE_H