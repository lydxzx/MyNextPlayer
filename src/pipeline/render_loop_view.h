#ifndef PIPELINE_RENDER_LOOP_VIEW_H
#define PIPELINE_RENDER_LOOP_VIEW_H

#include <string>

namespace jishi { namespace pipeline {

// =====================================================================
// 【修改404·蓝图 §18.13 阶段 3c-2】渲染主循环的观测接口
//
// 循环对渲染设备的**观测**（不取帧、不绘制）收成可注入的接口：
// A01 的故障取走、A15/S2 的窗口延迟显示判定与揭示。宿主（AsyncPipeline）
// 实现为 renderer_ 的纯转发，循环因此不再直接持 renderer_ 的句柄。
//
// 语义冻结：
//   · A01 仍是每圈第一个语句，且仍是"本圈第一个触达渲染设备的动作"
//    （takeRenderFault 只读故障状态，任何 GPU 调用都在其后）。
//   · windowDeferred 的 S2 判据（4000ms 时限）与 revealWindow 的时机不变。
//   · 三个方法都只在渲染线程调用（与改造前一致）。
// =====================================================================
class IRenderLoopView {
public:
    virtual ~IRenderLoopView() = default;

    // A01：取走后端故障原因；true = 设备已丢失（本次会话终止）。
    virtual bool takeRenderFault(std::string& why) = 0;

    // A15/S2：窗口是否仍处于"延迟显示"（等首帧）。
    virtual bool windowDeferred() const = 0;

    // A15/S2：超时兜底——提前显示窗口（宁可显示一帧空白也不能没反应）。
    virtual void revealWindow() = 0;
};

}} // namespace jishi::pipeline

#endif // PIPELINE_RENDER_LOOP_VIEW_H
