#ifndef OVERLAY_COMPOSER_H
#define OVERLAY_COMPOSER_H

// =====================================================================
// 【修改413】IOverlayComposer —— 渲染循环的覆盖层（OSD/提示）合成入口
//
// 与 3c 同一模式：纯新增接口，AsyncPipeline 实现（override 仍是原私有/公开
// 成员，实参与时机不变），RenderLoopDriver 只经接口调用。
//
// 线程归属不变：showOsd/renderOsdOnce 本来就只允许渲染线程调用（内部状态与
// 渲染设备绑定），接口不引入锁、等待或跨线程投递。
// =====================================================================

#include <string>

namespace jishi { namespace pipeline {

class IOverlayComposer {
public:
    virtual ~IOverlayComposer() = default;

    // 重画上一帧 + 当前覆盖层（控制栏位图脏时由 tickUiMain 触发，≥33ms 节流）。
    virtual void renderOsdOnce() = 0;

    // 顶部/中部提示条（与 PlayerController 的公开 showOsd 语义一致）。
    virtual void showOsd(const std::string& text, int duration_ms = 2000,
                         int position = 0) = 0;
};

}} // namespace jishi::pipeline

#endif // OVERLAY_COMPOSER_H
