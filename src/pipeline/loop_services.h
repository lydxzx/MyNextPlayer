#ifndef LOOP_SERVICES_H
#define LOOP_SERVICES_H

// =====================================================================
// 【修改412】ILoopServices —— 渲染主循环所需的"管线公共服务"
//
// 与 3c 的 ILoopObserver / IRenderLoopView 同一模式：**纯新增接口**，
// 由 AsyncPipeline 实现（override 仍是原来的私有成员函数，实参、调用点、
// 时机一字不变），RenderLoopDriver 只持有引用、经接口调用。
//
// 边界（本接口只收"每圈都要用到的服务"，不碰状态字段）：
//   · 事件/状态机入口：handleEvents / handleSeekingState / handlePausedState /
//     handleEof
//   · 周期服务：tickPlugins / networkWatchdogTick / maybeReleaseHeadlessAudioGate
//   · 动作与查询：seek / getCurrentTime / getDuration
//
// 线程归属不变：实现方与调用方都只在渲染线程（start() 所在线程）执行；
// 接口本身不引入任何锁、等待或跨线程投递。
// =====================================================================

#include <string>

namespace jishi { namespace pipeline {

class ILoopServices {
public:
    virtual ~ILoopServices() = default;

    // ---- 事件与状态机（原 AsyncPipeline 私有成员，经 friend 直调）----
    virtual bool handleEvents() = 0;
    virtual void handleSeekingState() = 0;
    virtual void handlePausedState() = 0;
    virtual bool handleEof() = 0;

    // ---- 周期服务 ----
    virtual void tickPlugins() = 0;
    virtual void networkWatchdogTick() = 0;
    virtual void maybeReleaseHeadlessAudioGate() = 0;
    // 【乱序长按验收 2026-11-06】MNP_OBS=1 时每 500ms 打一行 [OBS] 快照：
    // 位置/暂停态/音频钟有效性/溢丢包/已呈现帧/上屏 pts/音画偏差。
    // 默认关（环境变量未开时函数立即返回），不参与决策、不改变任何播放语义。
    virtual void acceptanceTick() = 0;
    // 【音画同步独立指标】MNP_AVSYNC_TRACE=1 时每 100ms 一行 [Sync] av.drift
    // （上屏帧 PTS − 音频当前播放位置）。默认关，不参与决策。
    virtual void avSyncTick() = 0;
    // 【S1 拖动静音】渲染循环每圈调用：拖动结束（连击窗失效）后恢复 PCM 增益；
    // 只做原子读+一次增益目标写，默认无拖动时零开销。
    virtual void scrubAudioTick() = 0;

    // ---- 动作与查询 ----
    virtual void seek(double timestamp) = 0;
    virtual double getCurrentTime() const = 0;
    virtual double getDuration() const = 0;
};

}} // namespace jishi::pipeline

#endif // LOOP_SERVICES_H
