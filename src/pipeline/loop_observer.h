#ifndef PIPELINE_LOOP_OBSERVER_H
#define PIPELINE_LOOP_OBSERVER_H

namespace jishi { namespace pipeline {

// =====================================================================
// 【修改403·蓝图 §18.13 阶段 3c-1】渲染主循环的对外通知接口
//
// 目的：把"循环向内触达管线私有状态"的最后一类——插件事件广播——收成一个
// 可注入的片接口。驱动只声明"发生了什么"，由宿主（AsyncPipeline）决定怎么
// 转成插件事件，循环本体不再直接摸 controller_/插件总线。
//
// 契约冻结（与改造前一字不差）：
//   · 回调都在**渲染线程**上发生（on_event 的既有契约 = 渲染线程回调）；
//   · 参数就是改造前 dispatchPluginEvent 的实参（seek 落点 / 片长）；
//   · 调用时机与顺序不变：onSeekCompleted 仍在 0a 原位置（每圈一次 exchange
//     取走后），onHeadlessEofPaused 仍在 A14 headless keep-open 分支内、
//     controller_->setState(PAUSED) 之后。
// =====================================================================
class ILoopObserver {
public:
    virtual ~ILoopObserver() = default;

    // 0a. SEEK 完成事件（demux 线程置 seek_done_flag_，渲染线程广播）
    virtual void onSeekCompleted(double target_sec) = 0;

    // A14. headless 自然 EOF keep-open：PAUSE 事件（参数为片长）。
    // 控制器状态同步（setState(PAUSED)）仍由循环在调用本接口之前完成。
    virtual void onHeadlessEofPaused(double duration_sec) = 0;
};

}} // namespace jishi::pipeline

#endif // PIPELINE_LOOP_OBSERVER_H
