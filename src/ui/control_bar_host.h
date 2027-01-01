#ifndef UI_CONTROL_BAR_HOST_H
#define UI_CONTROL_BAR_HOST_H

#include <atomic>
#include <string>
#include <vector>

#include "ui/control_bar.h"    // ControlBar / ControlBarTracks / ControlBarPlaylist
#include "ui/seek_preview.h"   // SeekPreview / PreviewImage

namespace jishi {
namespace ui {

// =====================================================================
// 控制栏的宿主职责收口——从 AsyncPipeline
// 拆出的 ControlBarHost：
//   · 持有 ControlBar + SeekPreview（原 pipeline 成员 control_bar_/seek_preview_）
//   · 389 的请求化通知通道（noteSeekRequested 任意线程置标记 → 渲染线程
//     tick 消费：show 续期 + noteSeekTarget 目标先行）——语义逐字保留
//   · tick（原 tickControlBar 主体）：轨道/列表 250ms 节流喂料、拖动预览
//     投递、显隐淡入淡出、可见性/显示时间快照
//   · 会话复位（load/换台时的清预览与节流重置）
// 线程归属与调用时序不变：tick 仍在主循环每圈 / renderFrameFromQueue 尾部 /
// handlePausedState 三个原调用点（渲染线程）；事件命中测试与动作执行分发
// 仍留在 pipeline 的 handleEvents（动作是 pipeline 子系统职责）。
// 管线输入经 Host 接口注入（AsyncPipeline 纯转发，取值点不变）。
// =====================================================================
class ControlBarHost {
public:
    struct Host {
        virtual ~Host() = default;
        // 渲染几何（tick 与 handleEvents 的 setPixelViewport 同源）
        virtual void getDrawableSize(int* w, int* h) = 0;
        virtual int  rendererWidth() = 0;
        virtual int  rendererHeight() = 0;
        virtual int  volume() = 0;
        // 轨道快照（tick 内 250ms 节流采集）
        virtual size_t subtitleTrackCount() = 0;
        virtual std::string subtitleTrackName(size_t i) = 0;
        virtual int  activeSubtitleIndex() = 0;
        virtual int  audioTrackCount() = 0;
        virtual std::string audioTrackName(int i) = 0;
        virtual int  currentAudioTrack() = 0;
        virtual double speed() = 0;
        // 播放列表快照（宿主媒体层提供；内核不持有列表）
        virtual bool hasPlaylistSource() = 0;
        virtual bool playlistSource(std::vector<std::string>* titles, int* cur) = 0;
        // 右键菜单自定义项标签（input.conf MENU；默认空=仅默认菜单）
        virtual std::vector<std::string> customMenuLabels() { return {}; }
    };

    ControlBarHost() = default;

    // pipeline 侧访问（事件命中测试 / setPixelViewport / 绘制位图 / 预览请求）
    ControlBar& bar() { return control_bar_; }
    SeekPreview& preview() { return seek_preview_; }

    // ---- 389 的请求化通知通道（seek() 任意线程调用）----
    // 只置原子标记；渲染线程 tick 消费（show + noteSeekTarget 目标先行）。
    void noteSeekRequested(double target_pts) {
        seek_notify_target_.store(target_pts, std::memory_order_relaxed);
        seek_notify_.store(true, std::memory_order_release);
    }
    void resetSeekNotify() {
        seek_notify_.store(false, std::memory_order_relaxed);   // load/换台不带上一片的通知
    }

    // ---- 测试/诊断观测器（pipeline 公有 getter 转发）----
    bool visible() const { return visible_.load(std::memory_order_relaxed); }
    double displayTime() const { return disp_time_.load(std::memory_order_relaxed); }

    // ---- 会话复位（load/换台：新片清预览、节流窗口重开）----
    void sessionReset() {
        control_bar_.clearPreview();
        // 换源兜底：上一场若留有未正常松手的拖动/滚动条拖拽态，不带进新片。
        control_bar_.resetInteraction();
        // 清掉上一片残留的 seek 目标先行态与列表面板局部高亮。
        control_bar_.resetSessionUi();
        preview_was_dragging_ = false;
        track_push_ms_ = 0;
        playlist_push_ms_ = 0;
    }

    // 原 AsyncPipeline::tickControlBar 主体（逐字迁移；渲染线程三个原调用点）
    bool tick(Host& host, bool paused, double cur, double dur, bool periodic);

private:
    ControlBar control_bar_;
    SeekPreview seek_preview_;

    // 389 通知通道 + 快照
    std::atomic<bool>   seek_notify_{false};
    std::atomic<double> seek_notify_target_{0.0};
    std::atomic<bool>   visible_{false};
    std::atomic<double> disp_time_{0.0};

    // tick 节流（渲染线程私有）
    long long track_push_ms_ = 0;      // 原 control_track_push_ms_
    long long playlist_push_ms_ = 0;   // 原 playlist_push_ms_
    bool preview_was_dragging_ = false; // 原 preview_was_dragging_
};

}} // namespace jishi::ui

#endif // UI_CONTROL_BAR_HOST_H
