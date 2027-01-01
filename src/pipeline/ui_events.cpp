// 渲染线程 UI 事件：控制条命中/动作分发与外部命令排空
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "control/mnp_control.h"        // C ABI 命令泵
#include "core/config/mnp_env.h"
#include "core/plugin/plugin_manager.h" // popCommand 需完整类型
#include "pipeline/sync_diag.h"

#include <cstdlib>
#include <cstring>

// 控制命令文本上限（mnp_ctl_pump 缓冲区大小，与 async_pipeline.cpp 同源）。
#define MNP_CTL_CMD_MAX 256

namespace jishi { namespace pipeline {

// 与 async_pipeline.cpp 同源：MNP_DRAG_PREVIEW=keyframes。
static bool seekEnvEquals(const char* name, const char* value) {
    const char* v = mnp_env(name);
    return v && strcmp(v, value) == 0;
}
static bool dragPreviewKeyframes() { return seekEnvEquals("MNP_DRAG_PREVIEW", "keyframes"); }

// 控制条命中与动作分发。返回 true = 事件已消费（*quit 表示需要退出）。
bool AsyncPipeline::handleControlBarEvent(const jishi::platform::MnpEvent& event,
                                          bool* quit) {
    *quit = false;
    // 【U1 防御】controller_ 是 unique_ptr（构造即创建、随管线析构），正常路径
    // 不会为空；UI 生命周期长于播放器的异常时序下，空指针静默跳过全部动作，
    // 不执行动作、不返回错误码，调用方分支不变。
    if (!controller_) return false;
        // 控制条先做命中测试：点在条上就消费，避免同时触发底层行为
        {
            jishi::ui::ControlBarAction act;
            // 鼠标坐标换算：事件坐标是窗口逻辑像素，控制条按渲染
            // （=drawable 物理像素）布局；Win32/X11 两者相同，SDL HiDPI 不同。
            jishi::platform::MnpEvent ui_ev = event;
            int dw = 0, dh = 0;
            renderer_.getDrawableSize(&dw, &dh);
            control_host_.bar().setPixelViewport(dw, dh);   // UI 按物理像素定尺
            const int lw = window_logical_w_ > 0 ? window_logical_w_ : dw;
            const int lh = window_logical_h_ > 0 ? window_logical_h_ : dh;
            if (lw > 0 && lh > 0 &&
                (lw != renderer_.getWidth() || lh != renderer_.getHeight())) {
                ui_ev.mouse_x = event.mouse_x * (float)renderer_.getWidth() / (float)lw;
                ui_ev.mouse_y = event.mouse_y * (float)renderer_.getHeight() / (float)lh;
            }
            if (control_host_.bar().handleEvent(
                    ui_ev, renderer_.getWidth(), renderer_.getHeight(),
                    pause_.paused_.load(std::memory_order_relaxed), getCurrentTime(),
                    getDuration(),
                    controller_ ? controller_->getVolume() : 100,
                    mnpUiNowMs(), &act)) {
                switch (act.type) {
                    case jishi::ui::ControlBarAction::TogglePlay:
                        if (pause_.paused_.load(std::memory_order_relaxed)) {
                            controller_->play();
                        } else {
                            controller_->pause();
                        }
                        break;
                    case jishi::ui::ControlBarAction::Seek:
                        // 【MNP_DRAG_PREVIEW=keyframes】拖动中只给关键帧预览（mpv 的
                        // --seekbarkeyframes）；松手/点击仍 exact（默认行为不变）。
                        seek_mode_keyframes_.store(
                            control_host_.bar().dragging() && dragPreviewKeyframes(),
                            std::memory_order_relaxed);
                        controller_->seek(act.value);
                        if (control_host_.bar().dragging()) {
                            control_host_.preview().request(act.value);   // 目标变 ⇒ 预览跟上
                        }
                        break;
                    case jishi::ui::ControlBarAction::SetVolume:
                        controller_->setVolume((int)(act.value + 0.5));
                        break;
                    case jishi::ui::ControlBarAction::ToggleFullscreen:
                        toggleFullscreen();
                        break;
                    // 二期按钮：截图/倍速/音轨/字幕
                    case jishi::ui::ControlBarAction::Screenshot:
                        requestScreenshot();
                        break;
                    case jishi::ui::ControlBarAction::SetSpeed:
                        setSpeed(act.value);
                        break;
                    case jishi::ui::ControlBarAction::SetAudioTrack:
                        switchAudioTrack(act.index);
                        break;
                    case jishi::ui::ControlBarAction::SetSubtitleTrack:
                        // 统一字幕轨表：文本轨 + 外挂 VobSub 虚拟轨（末尾）
                        switchSubtitle(act.index);
                        if (act.index < 0) {
                            showOsd("字幕: 关闭", 1200, 1);
                        } else {
                            const std::string sub_name = getSubtitleTrackName(act.index);
                            if (!sub_name.empty()) {
                                showOsd("字幕: " + sub_name, 1500, 1);
                            }
                        }
                        break;
                    // 上一/下一频道（媒体边界：交给宿主/媒体层）
                    case jishi::ui::ControlBarAction::PrevMedia:
                        controller_->mediaNav(-1);
                        break;
                    case jishi::ui::ControlBarAction::NextMedia:
                        controller_->mediaNav(1);
                        break;
                    case jishi::ui::ControlBarAction::SelectPlaylist:
                        if (playlist_select_) playlist_select_(act.index);
                        break;
                    // 右键上下文菜单动作
                    case jishi::ui::ControlBarAction::ToggleSubtitle:
                        toggleSubtitle(!subtitlesVisible());
                        break;
                    case jishi::ui::ControlBarAction::NextSubtitle:
                        nextSubtitleTrack();
                        break;
                    case jishi::ui::ControlBarAction::NextAudio:
                        switchAudioTrack();
                        break;
                    case jishi::ui::ControlBarAction::AbLoop:
                        toggleAbLoop();
                        break;
                    case jishi::ui::ControlBarAction::DiagExport:
                        if (controller_) controller_->exportDiagnosticReport();
                        break;
                    case jishi::ui::ControlBarAction::CustomMenu:
                        // input.conf MENU 自定义项：index = 自定义菜单项下标
                        if (controller_) controller_->runCustomMenuItem(act.index);
                        break;
                    default:
                        break;
                }
                if (controller_->shouldQuit()) {
                    *quit = true;
                    return true;
                }
                return true;
            }
        }

    return false;
}

// 插件命令 + C ABI 控制命令排空。true = 需要退出渲染循环。
bool AsyncPipeline::drainExternalCommands() {
    // 【U1 防御】同 handleControlBarEvent：controller_ 为空时静默跳过命令，
    // 不执行动作；返回 false（不请求退出），调用方分支不变。
    if (!controller_) return false;
    // 插件命令（原 SDL 自定义事件 → 内部队列；
    // 仍在渲染线程执行 controller 命令，时序契约不变）
    if (plugins_) {
        while (char* cmd = plugins_->popCommand()) {
            controller_->executeCommandText(cmd);
            free(cmd);
            if (controller_->shouldQuit()) {
                return true;
            }
        }
    }

    // 外部控制接口：取出 C ABI 命令队列中的命令并执行
    // （Python/Qt/IPC 通过 mnp_ctl_command 投递；此处在主循环消费，线程安全）
    {
        char cmd[MNP_CTL_CMD_MAX];
        while (mnp_ctl_pump(mnp_ctl_default(), cmd, sizeof(cmd)) > 0) {
            controller_->executeCommandText(cmd);
            if (controller_->shouldQuit()) {
                return true;
            }
        }
    }

    return false;
}

}} // namespace jishi::pipeline
