// 渲染主循环驱动实现。
// 主体是 AsyncPipeline::start() 原 L936–L1284 的 `while (running_)` 块，逐支逐句
// 搬入（只加 `o_.` 成员前缀，不改条件、不改顺序、不改注释里的事实描述）。
#include "pipeline/render_loop_driver.h"

#include "pipeline/async_pipeline.h"
#include "pipeline/firstframe_shape.h"   // 首帧停摆的形状判据（纯函数）
#include "pipeline/seek_coordinator.h"
#include "pipeline/metrics_state.h"       // 诊断键单一清单（与 queryState 共用）
#include "core/config/mnp_env.h"
#include "control/mnp_control.h"
#include "control/player_controller.h"
#include "core/plugin/plugin_manager.h"
#include "platform/mnp_event.h"
#include "render/render_backend.h"       // 后端判定（FFWD 行里的 d3d/gl）
#include "util/log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <string>
#include <thread>
#include <utility>

namespace jishi { namespace pipeline {

// 与控制栏宿主同款单调毫秒（原 async_pipeline.cpp 的 mnpUiNowMs：文件内静态）。
static long long uiNowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

// 播放态队列空窗的 OSD 重绘宽限：刚上屏过说明只是帧间空窗，下一帧通常在一个
// 帧周期内到达并自带控制栏合成；此窗口内不再单独整屏重绘。120ms 覆盖到约 8fps，
// 更低帧率（真正的供数停滞）才走 renderOsdOnce 兜底，保证 UI 不冻结。
static constexpr long long kOsdRepaintGraceMs = 120;

// =====================================================================
// C6 —— 两个入口，各自只对应一个原调用点
// =====================================================================

// 控制栏统一 tick（每圈必经，自节流）。
// 长按连发 seek 期间队列每 ~70ms 被 clear、音频门控又让
// 落点帧停在 applySyncPolicy 的等待里 ⇒ renderFrameFromQueue 尾部的 tick/draw 与
// is_seeking_ 分支双双不可达（实测显示值冻结在首个目标，松手才跳终值）。tick 挂到
// 主循环本圈保证通知及时消费；位图脏时用 renderOsdOnce 合成上屏（重画上一帧+控制栏，
// 389b 已补绘制），≥33ms 节流与按键重复率同量级。淡入淡出也由这里驱动（队列空转圈时
// 不冻结）。
void RenderLoopDriver::tickUiMain() {
    // 【全屏光标自动隐藏】每圈收敛一次（内部幂等去重，同值零开销）。放在
    // 控制栏 tick 前：读到的是上一圈的可见性快照，滞后一圈（~16ms）无影响。
    o_.updateCursorVisibility();
    if (o_.renderer_ready_ && !o_.headless_ && !o_.lowlat_passthrough_) {
        bar_.tickControlBar(o_.pause_.paused_.load(std::memory_order_relaxed),
                          services_.getCurrentTime(), services_.getDuration(), true);
        if (o_.control_host_.bar().dirty()) {
            // 本圈紧接着 就会渲染视频帧，而视频帧本身会合成控制栏并清脏；
            // 这里再整屏重画一次属于重复上屏（4K 下等于每 33ms 多一次全屏
            // GPU pass + swap，鼠标移动时尤其明显）。只有本圈确定不会出视频帧
            // （暂停/seek，或播放态但已持续无帧超过宽限期）才单独重画上一帧补 UI。
            const bool frame_coming =
                !o_.pause_.paused_.load(std::memory_order_relaxed) &&
                !o_.is_seeking_ &&
                o_.video_queue_ && o_.video_queue_->size() > 0;
            const long long now_ms = uiNowMs();
            // 播放态队列瞬时为空不等于"没有帧"：刚上屏过的帧间空窗里，下一帧
            // 到达后会自带控制栏合成。此处再整屏重绘一次（重画上一帧 + OSD +
            // swap）在 4K 饥饿时会把供数窗口拉长，因此只对持续无帧超过宽限期的
            // 情况兜底；暂停/seek 不受影响（保持原有即时重绘）。
            const bool playing =
                !o_.pause_.paused_.load(std::memory_order_relaxed) && !o_.is_seeking_;
            const long long last_present =
                o_.last_present_wall_ms_.load(std::memory_order_relaxed);
            const bool inter_frame_gap =
                playing && last_present > 0 && now_ms - last_present < kOsdRepaintGraceMs;
            if (!frame_coming && !inter_frame_gap &&
                now_ms - bar_osd_once_ms_ >= 33) {
                bar_osd_once_ms_ = now_ms;
                overlay_.renderOsdOnce();
            }
        }
    }
}

// 原 tickControlBar(true, getCurrentTime(), getDuration(), false) 的唯一调用点
// （handlePausedState）：periodic=false 只在 dirty 时重画，保持"暂停不空转渲染"。
// 返回值 = 控制栏可见性（调用方据此决定是否 drawProgress 那条位图）。
bool RenderLoopDriver::pumpPaused() {
    return bar_.tickControlBar(true, services_.getCurrentTime(), services_.getDuration(), false);
}

// =====================================================================
// 端点自愈（原 AsyncPipeline::maybeRecoverAudioDevice，逐句搬入；
// 渲染线程调用、showOsd 限渲染线程的限制不变）
// ---------------------------------------------------------------------
// 恢复动作：原位重开音频后端并桥接时钟（不 seek、不清解码器/队列纪元），
// 由 AsyncPipeline::reopenAudioDeviceInPlace() 收口，VOD 与直播通用；
// 暂停态与门控未放行态只重建后端，延后到恢复/门控放行时启动。
// 退避：1.5s → 3 → 6 → 12 → 24 → 30s 封顶；恢复成功即清零（下次从头快速重试）。
// =====================================================================
void RenderLoopDriver::maybeRecoverAudioDevice(const char* reason) {
    const long long now_ms = uiNowMs();
    if (now_ms < audio_recover_next_ms_) return;   // 退避窗口未到
    if (audio_recover_since_ms_ == 0) audio_recover_since_ms_ = now_ms;
    const long long elapsed_ms = now_ms - audio_recover_since_ms_;

    // 系统里还有没有设备可开：必须用**静态**枚举——重开彻底失败后 backend_
    // 已被 reset() 置空，走实例转发会恒拿空列表，自愈会永久卡死在这里。
    if (AudioOutput::listDevicesDetailed().empty()) {
        const double wait_s = std::min(30.0, 1.5 * (1 << std::min(audio_recover_backoff_, 4)));
        audio_recover_backoff_ = std::min(audio_recover_backoff_ + 1, 5);
        audio_recover_next_ms_ = now_ms + (long long)(wait_s * 1000.0);
        MNP_LOGW_ERR("Pipeline",
                     "audio.recover state=wait reason=no_output_device "
                     "elapsed_ms=%lld retry_s=%.1f",
                     elapsed_ms, wait_s);
        return;
    }

    MNP_LOGI_OUT("Pipeline", "audio.recover state=begin reason=%s elapsed_ms=%lld",
                 reason ? reason : "device_lost", elapsed_ms);
    overlay_.showOsd("正在恢复音频设备…", 2000, 1);

    const auto r = o_.reopenAudioDeviceInPlace();
    if (r.ok) {
        MNP_LOGI_OUT("Pipeline",
                     "audio.recover state=ok mode=%s clock_bridged=%d "
                     "pos_s=%.3f elapsed_ms=%lld",
                     r.deferred ? "deferred" : "in_place",
                     r.clock_bridged ? 1 : 0, r.pos_s,
                     now_ms - audio_recover_since_ms_);
        audio_recover_backoff_ = 0;
        audio_recover_next_ms_ = 0;
        audio_recover_since_ms_ = 0;
        return;
    }

    // 重开失败：按退避续试（直播/VOD 同一口径，不看时长）。
    const double wait_s = std::min(30.0, 1.5 * (1 << std::min(audio_recover_backoff_, 4)));
    audio_recover_backoff_ = std::min(audio_recover_backoff_ + 1, 5);
    audio_recover_next_ms_ = now_ms + (long long)(wait_s * 1000.0);
    MNP_LOGW_ERR("Pipeline",
                 "audio.recover state=retry reason=open_failed "
                 "elapsed_ms=%lld retry_s=%.1f",
                 now_ms - audio_recover_since_ms_, wait_s);
}

// =====================================================================
// 主循环（各段 + 圈尾）
// =====================================================================
LoopOutcome RenderLoopDriver::run() {
    // 【兜底】延迟显示窗口的时限基准（首帧迟迟不来时仍要让窗口出现）
    render_loop_start_ = std::chrono::steady_clock::now();
    // 首帧停滞自证的两个采样点计数（每次会话从零起）
    ff_diag_stage_ = 0;
    // "就绪未消费"必须在**两次采样上都成立**才许声明停摆
    ff_ready_at_first_ = false;
    // 音频端点丢失/恢复调度按会话复位（原 start() L918–L920）
    audio_loss_reported_ = false;
    audio_recover_next_ms_ = 0;
    audio_recover_backoff_ = 0;
    audio_recover_since_ms_ = 0;
    // / 的 static 局部量改为会话成员（此处复位/重读）。
    // 这两个都是门禁诊断钩子；单会话行为与 static 版本一致（MNP_STALL_FAKE_MS
    // 只停一次、MNP_CTL_CMD 只注入一次），不再跨会话带状态。
    fake_stall_ms_ = 0;
    if (const char* s = mnp_env("MNP_STALL_FAKE_MS")) fake_stall_ms_ = atoi(s);
    fake_stall_done_ = false;
    ctl_inject_t0_ms_ = 0;
    ctl_inject_done_ = false;
    // 【反证钩子 MNP_FF_DIAG_HANG】置任意值 ⇒ 渲染圈**不消费**视频帧
    const bool ff_hang = (mnp_env("MNP_FF_DIAG_HANG") != nullptr);

    while (o_.running_) {
        // A01在调用任何 GPU 接口之前取走后端故障：D3D11 的 Present 失败
        // （设备移除/TDR/重置）此前被丢弃 ⇒ 画面静默冻结、音频照走。现在明确终止，
        // 由 main 打 [ERROR] 并以非零码退出；故障原因取走后只报一次。
        {
            std::string why;
            if (view_.takeRenderFault(why)) {
                o_.render_fault_reason_ = why;
                MNP_LOGE_ERR("ERROR", "渲染设备已丢失：%s ⇒ 停止本次播放（不静默冻结）",
                        why.c_str());
                return LoopOutcome::RenderFault;
            }
        }
        // A02测试钩子：人为让渲染主循环停住（门禁验证看门狗会说话+写 dump）
        if (fake_stall_ms_ > 0) {
            if (!fake_stall_done_) {
                fake_stall_done_ = true;
                MNP_LOGI_ERR("Pipeline", "fake.render_stall ms=%d source=test_hook",
                             fake_stall_ms_);
                std::this_thread::sleep_for(std::chrono::milliseconds(fake_stall_ms_));
            }
        }
        // 渲染心跳
        ++render_heartbeat_;
        // 音频欠载日志由本线程输出（音频回调只写原子快照，不写日志）
        o_.audio_output_.pumpDiagnosticsLogs();
        // 0. 插件 TICK + 遥测导出（内部 1s 节流）
        services_.tickPlugins();

        // 0-ipc. 跨进程控制通道：非阻塞驱动（未启用时零开销）
        // 【渲染 API】头less 模式同样导出实时状态（Qt 同进程直读快照 map）
        if (o_.ipc_.running() || o_.headless_) {
            o_.ipc_.tick();

            // 【Qt】实时状态导出（500ms 节流）：mnp_ctl_get_state 读的是
            // 宿主写入的快照 map——不导出的话前端轮询 pos/paused/volume 恒为
            // "ERR unknown"。key 集与 controller_->queryState 一致。
            {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                if (ipc_state_ms_ == 0 || now - ipc_state_ms_ >= 500) {
                    ipc_state_ms_ = now;
                    // 【嵌入式前端·窗口自适应】width/height 供 Qt 前端按视频
                    // 宽高比设定窗口（键集与 PlayerController::queryState 同步）
                    static const char* kStateKeys[] = {"pos", "dur", "volume",
                                                       "speed", "paused", "eof",
                                                       "audio_device",
                                                       "width", "height",
                                                       "track_list", "audio_delay",
                                                       "sub_delay", "playlist"};
                    for (const char* k : kStateKeys) {
                        std::string v = o_.controller_->queryState(k);
                        if (!v.empty()) {
                            mnp_ctl_set_state(mnp_ctl_default(), k, v.c_str());
                        }
                    }
                    for (const char* k : jishi::pipeline::kDiagnosticStateKeys) {
                        std::string v = o_.controller_->queryState(k);
                        if (!v.empty()) {
                            mnp_ctl_set_state(mnp_ctl_default(), k, v.c_str());
                        }
                    }
                    // 【乱序长按验收】MNP_OBS=1 时同一节拍落一行只读快照
                    o_.acceptanceTick();
                }
            }
        }

        // 0-sync. 【音画同步独立指标】MNP_AVSYNC_TRACE=1 时每 100ms 采样一次
        // av.drift（默认关：函数内首行即返回，零开销）。
        o_.avSyncTick();
        // 【拖动静音】拖动/连击窗结束后恢复 PCM 增益（无拖动时首行返回）
        o_.scrubAudioTick();

        // 0-press. 【缺陷修复】seek 键压测注入（门禁用）：模拟用户连续敲击
        // 左右键，走真实 handleInput → controller::seek → 请求化 → demuxLoop
        // 消费路径（跨平台，不依赖 xdotool）
        const int stress_left = seek_stress_count_.load(std::memory_order_relaxed);
        if (stress_left > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            if (seek_stress_start_ms_ == 0) {
                seek_stress_start_ms_ = now;  // 首帧稳定期计时起点
            }
            if (now - seek_stress_start_ms_ > 5000 &&
                now - seek_stress_last_ms_ > 80) {
                seek_stress_last_ms_ = now;
                // 原 SDL_PushEvent(SDL_KEYDOWN) → 注入队列
                jishi::platform::MnpEvent ev;
                ev.type = jishi::platform::MnpEventType::KeyDown;
                ev.key = (stress_left % 2)
                             ? jishi::platform::MnpKey::Left
                             : jishi::platform::MnpKey::Right;
                {
                    std::lock_guard<std::mutex> lk(o_.injected_mu_);
                    o_.injected_events_.push_back(ev);
                }
                seek_stress_count_.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        // 0-ctl. 控制命令注入钩子：MNP_CTL_CMD="seek 30;volume 80"
        // （同进程验证"命令入队→主循环 pump→执行"链路；正常播放勿设）
        // MNP_CTL_DELAY_MS=<毫秒>：延迟注入（等待 IO worker 进入慢读后再请求，
        // 用于验证 的在途读中断）。主循环执行 → 无帧渲染时也能注入。
        {
            const char* cmds = mnp_env("MNP_CTL_CMD");
            if (!cmds) {
                ctl_inject_done_ = true;
            }
            if (!ctl_inject_done_) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                long long now = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                if (ctl_inject_t0_ms_ == 0) {
                    ctl_inject_t0_ms_ = now;
                }
                const char* d = mnp_env("MNP_CTL_DELAY_MS");
                long long delay = d ? atoll(d) : 0;
                if (now - ctl_inject_t0_ms_ >= delay) {
                    ctl_inject_done_ = true;
                    std::string all(cmds);
                    size_t pos = 0;
                    while (pos < all.size()) {
                        size_t sep = all.find(';', pos);
                        std::string one = all.substr(
                            pos, (sep == std::string::npos ? all.size() : sep) - pos);
                        if (mnp_ctl_command(mnp_ctl_default(), one.c_str()) == 0) {
                            MNP_LOGI_OUT("IPC", "ctl.injected cmd=%s", one.c_str());
                        } else {
                            MNP_LOGW_ERR("IPC", "ctl.rejected cmd=%s", one.c_str());
                        }
                        if (sep == std::string::npos) break;
                        pos = sep + 1;
                    }
                }
            }
        }

        // 0a. 【缺陷修复】SEEK 完成事件：demuxLoop 执行完 seek 后置标志，
        // 此处（渲染线程）广播插件事件（on_event 契约 = 渲染线程回调）
        if (o_.seek_coord_.seek_done_flag_.exchange(0)) {   // 随迁
            observer_.onSeekCompleted(o_.seek_coord_.seek_done_target_.load());
        }

        // 0b. 网络无进展看门狗（内部 1s 节流，仅网络源生效）
        services_.networkWatchdogTick();

        // 0c. 【冷启动对齐·渲染 API】headless：等宿主真正呈现首帧后再放行音频
        services_.maybeReleaseHeadlessAudioGate();

        // A05音频端点丢失：回退墙钟 + 一次 OSD，并自动恢复。
        // 放在渲染线程：showOsd 只能在这里调；音频渲染线程只置位/记录 HRESULT。
        if (o_.audio_output_.deviceLost()) {
            if (!audio_loss_reported_) {
                audio_loss_reported_ = true;
                MNP_LOGE_ERR("ERROR", "音频端点丢失（hr=0x%08lx）⇒ 回退墙钟、无声继续\n",
                                o_.audio_output_.deviceLossHr());
                // 直播源 seek 语义不成立（见 maybeRecoverAudioDevice），提示走人工
                if (services_.getDuration() > 0.0) {
                    overlay_.showOsd("音频设备丢失，尝试自动恢复…", 4000, 1);
                } else {
                    overlay_.showOsd("音频设备丢失，请重新选择音频设备", 4000, 1);
                }
            }
            // 默认端点变化通知若同时挂起：取走丢弃——恢复重开后端时必然落到
            // （新）默认端点，恢复成功后再迁一次是重复动作。
            o_.audio_output_.takeDefaultDeviceChanged();
            maybeRecoverAudioDevice("device_lost");
        } else {
            audio_loss_reported_ = false;
            // 【复检·端点自愈】续试：重开彻底失败会 reset 掉后端（backend_ 置空），
            // deviceLost() 从此恒 false——只靠它触发，"无设备可开"场景会永久哑火。
            // backoff>0 且设备未开 = 上一轮恢复没成功，继续按退避续试。
            if (audio_recover_backoff_ > 0 && !o_.audio_output_.isOpen()) {
                maybeRecoverAudioDevice("device_lost");
            } else if (o_.audio_output_.isOpen()) {
                audio_recover_backoff_ = 0;   // 设备健康：清退避，下次丢失从头快速重试
                audio_recover_since_ms_ = 0;
                // 默认端点变化 + 正跟随默认 ⇒ 原位迁移到新端点（保持时钟与队列连续）。
                // 具名选中的设备不迁（用户指定优先）；通知取走即消费，不积压。
                if (o_.audio_output_.takeDefaultDeviceChanged() &&
                        o_.audio_output_.usedDefaultDevice()) {
                    MNP_LOGI_OUT("Pipeline",
                                 "audio.endpoint_migrate state=trigger "
                                 "reason=default_endpoint_change");
                    audio_recover_next_ms_ = 0;   // 健康路径迁移：立即执行
                    audio_recover_backoff_ = 0;
                    audio_recover_since_ms_ = 0;
                    maybeRecoverAudioDevice("default_endpoint_change");
                }
            }
        }

        // 1. 处理事件
        if (services_.handleEvents()) {
            // 用户主动退出（ESC/关窗）：公开标志由 start() 按 LoopOutcome 落地
            return LoopOutcome::UserQuit;
        }

        // 2. 立即渲染请求（atomic exchange：一次消费并清除，不丢请求）
        if (immediate_render_requested_.exchange(false, std::memory_order_relaxed)) {
            overlay_.renderOsdOnce();
            continue;
        }

        // 2.5 控制栏统一 tick（每圈必经，自节流；见 tickUiMain 注释）
        tickUiMain();

        // A08b【联合起播】松手结算在途：本圈照常弹帧但不上屏（保留当前
        // 画面），等最终落点帧到达后由呈现路径"先放行音频、再送显"。
        // 长按期间伪 KeyUp 的布防会被随后的 KeyDown 作废（见 seekSettle）。
        o_.jointPresentHoldTick();

        // 3. Seek 中
        if (o_.is_seeking_) {
            // 【拖动跟手】连击/拖动期间即使在 executeSeek 中也把落点帧放出去：
            // 否则两次 seek 之间的可渲染窗口只有几毫秒，整段拖动画面停在旧
            // 位置（实测 2s 无画）。此分支只会拿到落点帧——非落点帧在
            // renderFrameFromQueue 的拖动期分支里就被丢弃。
            if (o_.seekBurstActive()) {
                o_.renderFrameFromQueue();
            }
            services_.handleSeekingState();
            continue;
        }

        // 4. 暂停中
        if (o_.pause_.paused_) {
            services_.handlePausedState();
            continue;
        }

        // 5. 渲染帧
        // 【Qt 起播】headless：宿主第一次真正呈现之前不让媒体推进。
        // 先允许存下本纪元第一帧（宿主有东西可画），存下后停在这里，直到
        // presented_seq_ 越过门控基线（宿主画完首帧 → 门控释放、媒体钟起步）。
        // 没有这条：UI 构建 1~2s 期间视频按墙钟跑到 2s，音频又被 300ms 兜底
        // 提前放行 ⇒ 用户听到"先声后画"，首画从 2s 处开始。10s 兜底（音频线程）
        // 会置 headless_gate_timeout_，宿主彻底不画时退回旧行为。
        if (o_.headless_ && o_.audio_stream_index_ >= 0 && o_.audio_queue_ &&
            !o_.headless_gate_timeout_.load(std::memory_order_relaxed) &&
            o_.display_seq_.load(std::memory_order_relaxed) >
                o_.gate_arm_seq_.load(std::memory_order_relaxed) &&
            o_.presented_seq_.load(std::memory_order_acquire) <=
                o_.gate_arm_seq_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        // 渲染帧
        const long long rendered_before = o_.renderedFrames();
        if (!ff_hang && o_.renderFrameFromQueue()) {
            if (o_.renderedFrames() > rendered_before) {
                o_.first_frame_rendered_ = true;   // 只有真实计入呈现帧后才关闭首帧诊断
            }
            continue;
        }

        // 6. 队列空，检查 EOF
        // 【片尾策略·seek 到片尾】seek 落在片尾附近时
        // reached_eof_by_seek_ 会阻止 handleEof 立即终结（要留时间显示末帧）。
        // 但等到位置真的到片尾、队列也空了，语义就等同于自然 EOF；此时若
        // 不放行，时钟会越过片长而状态仍是"播放中"（按钮错误、重播不可达）。
        if (o_.headless_ && !o_.pause_.paused_ && !o_.is_seeking_ &&
            !o_.seek_coord_.seek_req_pending_.load() &&
            !o_.seek_coord_.seek_in_flight_.load() &&
            services_.getDuration() > 0 &&
            services_.getCurrentTime() >= services_.getDuration() - 0.05 &&
            o_.video_queue_ && o_.video_queue_->size() == 0) {
            o_.eof_reached_ = true;
            o_.seek_coord_.just_seeked_to_eof_.store(false, std::memory_order_relaxed);
            o_.seek_coord_.reached_eof_by_seek_.store(false, std::memory_order_relaxed);
        }
        // 自然 EOF
        if (services_.handleEof()) {
            if (o_.headless_) {
                // 【嵌入式 keep-open】停在最后一帧但保留线程：
                // 宿主（Qt）在自然 EOF 后仍能 seek/从头重播；原生播放器
                // 维持"自然 EOF 即退出"的既有语义（verify_eof_teardown 约束）。
                o_.pause_.paused_ = true;
                o_.pause_.paused_rendered_once_ = false;
                o_.pause_.pause_wall_start_ = std::chrono::steady_clock::now();
                o_.pause_.paused_media_time_ = services_.getDuration();
                if (o_.audio_queue_) {
                    o_.audio_output_.stop();
                }
                // 【片尾策略归内核】控制器状态同步为 PAUSED：宿主读 paused=1，
                // 直接按"播放"即可走 PlayerController::play() 的从头重播分支，
                // 前端不再自己判断 EOF/发 pause。
                o_.controller_->setState(jishi::control::PlaybackState::PAUSED);
                observer_.onHeadlessEofPaused(services_.getDuration());
                MNP_LOGI_STREAM_OUT("Pipeline", "headless keep-open: paused at EOF");
                continue;
            }
            return LoopOutcome::NaturalEof;
        }

        // 7. 队列空但无 EOF，短暂等待解码线程产生数据
        // 【兜底】无视频流/解码持续失败等异常路径下首帧永不到来——超过时限
        // 就让窗口出现，宁可显示一帧空白也不能"双击没反应"
        if (view_.windowDeferred() &&
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - render_loop_start_).count() > 4000.0) {
            MNP_LOGW_STREAM_ERR("Pipeline", "firstframe.timeout action=reveal_window");
            view_.revealWindow();
        }
        // 首帧迟迟不来时，自己说清"卡在哪一段"。
        // 为什么必须有它：本会话唯一一次停摆只留下"10 秒一行不出"——产品侧的阶段打点
        // 其实早就存在，但那是诊断开关（-Startup），没开就没有现场，归因白丢一次。
        // **画不出画面的时候必须自己说话**（同一条教训的第四次落地）。
        // 阈值 3000/8000ms：3000 的根据是实测最坏的**正常** 4K 硬解冷启动
        // first_swapped≈2125ms（留了近一倍余量 ⇒ 慢而健康的启动不会开口）；
        // 取两次是因为"卡住"与"越来越慢但还在走"只有两个采样点才分得开。
        // 为什么要有 `video_stream_index_ >= 0`：纯音频文件永远没有视频帧，那两行会
        // 在每次播放都说一句假话（"首帧未到"）——没有视频流就不是停滞。
        if (!o_.first_frame_rendered_ && o_.video_stream_index_ >= 0 &&
            ff_diag_stage_ < 2) {
            const double waited = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - render_loop_start_).count();
            if (waited >= (ff_diag_stage_ == 0 ? 3000.0 : 8000.0)) {
                const auto io = o_.io_worker_->snapshot();   // 只读：不消费 stall，也不碰包
                const long long vq_now =
                    o_.video_queue_ ? (long long)o_.video_queue_->size() : -1;
                // 本体抽到 firstframe_shape.cpp（纯函数，单元测试可钉死）。
                // 为什么要把这个形状**打出来**：不声明也是一种结论，看不见就等于没证据——
                // 门禁/单测要能证明"弱网起播确实被认成 starved 而不是被误杀"。
                const bool ready_not_consumed = firstFrameReadyNotConsumed(
                    {vq_now, io.queued_full, io.in_read, o_.pause_.paused_, o_.is_seeking_});
                if (ff_diag_stage_ == 0) ff_ready_at_first_ = ready_not_consumed;
                MNP_LOGW_STREAM_ERR("Pipeline", "firstframe.wait waited_ms=" << (long long)waited
                          << " shape=" << (ready_not_consumed ? "ready" : "starved")
                          << " video_q=" << vq_now
                          << " audio_pkt_q="
                          << (o_.audio_packet_queue_ ? (long long)o_.audio_packet_queue_->size() : -1)
                          << " iow=" << (o_.io_worker_active_ ? 1 : 0)
                          << " io{running=" << io.running << ",in_read=" << io.in_read
                          << ",parked=" << io.parked << ",abandoned=" << io.abandoned
                          << ",queued=" << io.queued
                          << (io.queued_full ? "(full)" : "") << "}");
                ff_diag_stage_++;
                // 第二次采样（8s）⇒ 判定停摆，结束本会话并请求调用方换后端重开。
                // 为什么非要等第二次：一行只能说明"慢"，两行才能说明"不动"——把处置建在
                // 一个采样点上，就是在给"慢启动"做一次无谓的后端切换。
                // 这里原来还要求 `renderBackendIsD3D11()`（GL 没有"更保守的下一级
                // GPU 后端"可退，所以不敢处置）。那个限制现在由形状判据代替：GL 首会话
                // 一旦"就绪不消费"照样处置（默认路径退 gl、钉卡或已退过就停住报错 rc=1），
                // 而弱网/HLS 起播（starved）在任何后端都不被误杀——判据换成了病因本身，
                // 不再靠"等了 8 秒"这个既包括病态也包括慢速的墙上时钟。
                if (ff_diag_stage_ >= 2 && ready_not_consumed && ff_ready_at_first_) {
                    const bool d3d = jishi::render::renderBackendIsD3D11();
                    // 判据串 "首帧看门狗：<backend>" 被 bench/verify_firstframe_watchdog.sh
                    // 按 stdout 计数，文案与流不能改。
                    MNP_LOGI_STREAM_OUT("Pipeline", "首帧看门狗：" << (d3d ? "d3d11" : "gl")
                              << " 首帧 8s 未到且帧已就绪未消费 ⇒ 结束本会话"
                              << (o_.ffwd_retry_used_
                                      ? "（已是回退后的会话：不再换后端，交给调用方收口）"
                                      : "（调用方负责说明后果，这里不自作主张换后端）"));
                    o_.running_ = false;   // 与 EOF/退出同样语义：让 demux/音频线程一起收尾
                    return LoopOutcome::FirstFrameStalled;
                }
            }
        }
        // 圈尾
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // running_ 被外部置 false（stop/stopPlayback/信号收尾/其它会话）：正常收尾
    return LoopOutcome::ExternalStop;
}

}} // namespace jishi::pipeline
