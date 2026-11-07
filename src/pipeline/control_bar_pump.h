#ifndef CONTROL_BAR_PUMP_H
#define CONTROL_BAR_PUMP_H

// =====================================================================
// 【修改413】IControlBarPump —— 渲染主循环对内置控制栏的唯一 tick 入口
//
// 与 3c 同一模式：纯新增接口，AsyncPipeline 实现（override 仍是原私有成员，
// 实参与时机不变），RenderLoopDriver 只经接口调用。
//
// 台面约束：**不得绕过 389b 的 33ms 位图节流**——periodic=true 只由
// RenderLoopDriver::tickUiMain() 每圈调一次（A08），periodic=false 只由
// pumpPaused() 按需调（暂停/单帧路径）。
//
// 线程归属不变：只在渲染线程（start() 所在线程）调用，无锁、无等待。
// =====================================================================

namespace jishi { namespace pipeline {

class IControlBarPump {
public:
    virtual ~IControlBarPump() = default;

    // 定尺/轨道快照/预览/显隐的统一 tick；返回控制栏是否可见。
    virtual bool tickControlBar(bool paused, double cur, double dur, bool periodic) = 0;
};

}} // namespace jishi::pipeline

#endif // CONTROL_BAR_PUMP_H
