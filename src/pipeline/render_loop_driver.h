#ifndef RENDER_LOOP_DRIVER_H
#define RENDER_LOOP_DRIVER_H

#include <atomic>
#include <chrono>

#include "pipeline/loop_observer.h"
#include "pipeline/render_loop_view.h"
#include "pipeline/loop_services.h"
#include "pipeline/control_bar_pump.h"   // 控制栏 tick
#include "pipeline/overlay_composer.h"   // 覆盖层合成

namespace jishi { namespace pipeline {

class AsyncPipeline;

// 主循环退出原因：原来散在各 break 处的隐式语义，收敛成一个
// 返回值，由 start() 尾按值落地既有公开标志（getter 语义一字不变）。
enum class LoopOutcome {
    ExternalStop,       // running_ 被外部置 false（stop/stopPlayback/信号收尾）
    UserQuit,           // 用户主动退出（ESC/关窗）
    RenderFault,        // 渲染设备丢失
    FirstFrameStalled,  // 首帧停摆（首帧看门狗）
    NaturalEof          // 自然播完（headless keep-open 走 continue 不到这里）
};

// =====================================================================
// 渲染主循环驱动
//
// 把 AsyncPipeline::start() 里的 `while (running_) { ... }` 整段（十七支
// + 圈尾 1ms 睡眠）搬到这里，start() 不再持有任何循环分支（"两个循环主人"就此消失）。
//
// 语义冻结：只搬体不搬意——逐支保持原顺序与条件，三处硬约束原文不动：
// · 渲染设备故障检查先于任何 GPU 调用（takeRenderFault 必须是本圈第一个动
//     renderer_ 的语句）；
// · 控制栏 tick 早于 (seek)/(pause)；
// · / 的 headless seq 门控顺序（先卡门控、再取帧）。
//
// C6 拆法（禁止驱动内重复 tick——389b 的 33ms 位图节流不得失效）：
// · tickUiMain() periodic=true，只由主循环每圈调一次（原位置）；
//   · pumpPaused()  periodic=false，只由暂停/单帧路径按需调（原
//     tickControlBar(..., false) 的调用点），返回控制栏是否可见。
//
// 线程归属不变：本类所有成员函数只被渲染线程（start() 所在线程）调用。
// =====================================================================
class RenderLoopDriver {
public:
    // 宿主注入的对外通知接口（AsyncPipeline 实现，回调仍在
    // 渲染线程）；驱动自身不再直接触碰插件总线。
    // 渲染设备观测接口（故障取走 / 窗口延迟与揭示）。
    // 渲染循环公共服务接口（事件/状态机/周期服务/时钟查询）：只经接口
    // 调用，实参与时机与原 friend 直调一字不变。
    // 控制栏 tick（两入口）与覆盖层合成（OSD 就绪即合成）接口。
    RenderLoopDriver(AsyncPipeline& o, ILoopObserver& observer, IRenderLoopView& view,
                     ILoopServices& services, IControlBarPump& bar,
                     IOverlayComposer& overlay)
        : o_(o), observer_(observer), view_(view), services_(services),
          bar_(bar), overlay_(overlay) {}

    // 主循环本体（原 start() 的 while 块）。返回值 = 原 break 语义（见 LoopOutcome）：
    // 用户退出 / 渲染设备故障 / 首帧停摆 / 自然 EOF / 外部停止由 start() 的收尾段
    // 按值统一处理（公开 getter 语义不变）。
    LoopOutcome run();

    // 主循环每圈一次的 UI tick（控制栏 tick + 位图脏时 ≥33ms 合成上屏）。
    void tickUiMain();

    // 暂停/单帧路径的按需 tick（原 tickControlBar(true, cur, dur, false)）。
    // 返回控制栏是否可见——handlePausedState 用它决定是否绘制控制栏位图。
    bool pumpPaused();

    // 立即渲染请求：任意线程 post，渲染线程本圈消费并清除。
    // AsyncPipeline::requestImmediateRender() 只转发到这里（外部入口与语义不变）。
    void requestImmediateRender() {
        immediate_render_requested_.store(true, std::memory_order_relaxed);
    }

    // seek 键压测注入（宿主线程写，渲染循环读）：同样只转发。
    void setSeekStress(int n) {
        seek_stress_count_.store(n, std::memory_order_relaxed);
    }

    // 渲染心跳（每圈自增）。唯一写点在本类 ⇒ 归属驱动；
    // 停摆看门狗跨线程只读，故仍保留原子读接口（语义与原来一字不变）。
    unsigned long long heartbeat() const {
        return render_heartbeat_.load(std::memory_order_relaxed);
    }

private:
    // 音频端点自愈调度：只有 run() 调用 ⇒ 随三字段整套迁入。
    // 退避调度与日志/OSD：设备重开与时钟桥接收口在 AsyncPipeline::reopenAudioDeviceInPlace()。
    // reason 取确定原因串（device_lost / default_endpoint_change），供结构化日志输出。
    void maybeRecoverAudioDevice(const char* reason = "device_lost");

    AsyncPipeline& o_;
    ILoopObserver& observer_;   // 对外通知（插件事件两处）
    IRenderLoopView& view_;     // 渲染设备观测（三处）
    ILoopServices& services_;   // 循环公共服务（事件/状态机/周期/时钟）
    IControlBarPump& bar_;      // 控制栏 tick（两入口）
    IOverlayComposer& overlay_; // 覆盖层合成（OSD 上屏）

    // 原 start() 内局部量，按会话（=每次 run()）重置：
    // render_loop_start_ ← 原 L909 初始化（首帧停滞/ 兜底的时限基准）
    //   ff_diag_stage_      ← 原 L919（首帧停滞自证的两个采样点计数）
    //   ff_ready_at_first_  ← 原 L923（#83 "就绪未消费"两次采样判据）
    std::chrono::steady_clock::time_point render_loop_start_{};
    int ff_diag_stage_ = 0;
    bool ff_ready_at_first_ = false;

    // 两个纯渲染线程私有的节流时刻，随循环一起迁入（原
    // AsyncPipeline 成员，只有本类读写）：
    //   bar_osd_once_ms_ ← 389b 控制栏 OSD 合成节流（≥33ms），tickUiMain 用；
    // ipc_state_ms_ ← /Qt 实时状态导出节流（500ms），run() 0-ipc 段用。
    long long bar_osd_once_ms_ = 0;
    long long ipc_state_ms_ = 0;

    // 音频端点丢失/恢复调度（原 AsyncPipeline 成员，只有
    // run() 与本类 maybeRecoverAudioDevice 读写 ⇒ 纯渲染线程私有）：
    // audio_loss_reported_ ← 端点丢失已报过一次（每会话复位）
    //   audio_recover_next_ms_ ← 下次允许尝试的 MONOTONIC 时刻（0=立即）
    //   audio_recover_backoff_ ← 连续失败计数（1.5s×2^n，30s 封顶，健康即清零）
    bool audio_loss_reported_ = false;
    long long audio_recover_next_ms_ = 0;
    int audio_recover_backoff_ = 0;
    long long audio_recover_since_ms_ = 0;  // 本轮失败恢复起始时刻（elapsed_ms 用，0=无在途恢复）

    // 立即渲染请求（原 AsyncPipeline 裸 bool，主线程写/渲染线程
    // 读+清 ⇒ 真竞争）：atomic 后迁入，渲染线程用 exchange(false) 一次消费。
    std::atomic<bool> immediate_render_requested_{false};

    // seek 键压测（原 AsyncPipeline 裸 int 族）：
    //   count 跨线程写（宿主 setSeekStress）⇒ atomic；
    //   last/start 只在 run() 内读写 ⇒ 随迁为普通成员（无需原子）。
    std::atomic<int> seek_stress_count_{0};
    long long seek_stress_last_ms_ = 0;
    long long seek_stress_start_ms_ = 0;

    // 渲染心跳（原 AsyncPipeline 成员，唯一写点 = 本类 ）。
    // 看门狗线程经 heartbeat() 只读，故保持 atomic。
    std::atomic<unsigned long long> render_heartbeat_{0};

    // 原 / 的函数内 static（进程/线程全局）改为会话成员，
    // run() 头部复位。用途：
    //   fake_stall_ms_/fake_stall_done_ ← MNP_STALL_FAKE_MS 测试钩子（每会话最多停一次）
    //   ctl_inject_t0_ms_/ctl_inject_done_ ← MNP_CTL_CMD 注入时刻/完成位
    // 单会话（全部门禁脚本的用法）行为与原来一致；不再跨会话带状态。
    int fake_stall_ms_ = 0;
    bool fake_stall_done_ = false;
    long long ctl_inject_t0_ms_ = 0;
    bool ctl_inject_done_ = false;
};

}} // namespace jishi::pipeline

#endif // RENDER_LOOP_DRIVER_H
