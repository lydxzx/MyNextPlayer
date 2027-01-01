// ControlBarHost 的 tick 实现——原 AsyncPipeline::tickControlBar
// 逐字迁移（只改归属，不改逻辑）：pipeline 输入经 Host 注入，取值点与
// 调用时序不变。线程归属不变：tick 只被渲染线程调。
#include "ui/control_bar_host.h"

#include "util/log.h"   // MNP_LOGD_STREAM_OUT

namespace jishi {
namespace ui {

// 原 async_pipeline.cpp 的 mnpUiNowMs 同款（文件内静态，单调毫秒）
static long long hostNowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

bool ControlBarHost::tick(Host& host, bool paused, double cur, double dur,
                          bool periodic) {
    {
        int dw = 0, dh = 0;
        host.getDrawableSize(&dw, &dh);
        control_bar_.setPixelViewport(dw, dh);
    }
    const long long ui_now = hostNowMs();
    // 消费 seek() 投递的控制栏通知（渲染线程独占段，可安全摸
    // control_bar_）：续期显示（show 默认续 3s）+ 目标先行——缩略条与时间
    // 文本立刻跳到 seek 目标（drawBar 的 pending 路径），seek 落地后由
    // update() 的收敛判据（|pos-pending|<0.6）切回真实位置。
    if (seek_notify_.exchange(false, std::memory_order_acquire)) {
        control_bar_.show(ui_now);
        control_bar_.noteSeekTarget(
            seek_notify_target_.load(std::memory_order_relaxed), ui_now);
    }
    if (ui_now - track_push_ms_ >= 250) {
        track_push_ms_ = ui_now;
        jishi::ui::ControlBarTracks t;
        const size_t sub_n = host.subtitleTrackCount();
        t.subtitles.reserve(sub_n);
        for (size_t i = 0; i < sub_n; ++i) {
            t.subtitles.push_back(host.subtitleTrackName(i));
        }
        t.active_subtitle = host.activeSubtitleIndex();
        const int aud_n = host.audioTrackCount();
        if (aud_n > 0) t.audios.reserve((size_t)aud_n);
        for (int i = 0; i < aud_n; ++i) {
            t.audios.push_back(host.audioTrackName(i));
        }
        t.active_audio = host.currentAudioTrack();
        t.speed = host.speed();
        control_bar_.setTracks(t);
        // 右键菜单自定义项（与轨道快照同 250ms 节流推送；内部仅在变化时重排）
        control_bar_.setCustomMenuLabels(host.customMenuLabels());
    }
    // 播放列表快照（宿主媒体层提供；内核不持有列表）
    if (host.hasPlaylistSource() && ui_now - playlist_push_ms_ >= 250) {
        playlist_push_ms_ = ui_now;
        std::vector<std::string> titles;
        int cur_pl = -1;
        jishi::ui::ControlBarPlaylist pl;
        if (host.playlistSource(&titles, &cur_pl)) {
            pl.titles = std::move(titles);
            pl.current = cur_pl;
        }
        control_bar_.setPlaylist(pl);
    }
    if (preview_was_dragging_ && !control_bar_.dragging()) {
        seek_preview_.clear();
        control_bar_.clearPreview();
    }
    preview_was_dragging_ = control_bar_.dragging();
    if (control_bar_.dragging()) {
        jishi::ui::PreviewImage img;
        if (seek_preview_.fetch(&img)) {
            MNP_LOGD_STREAM_OUT("Seek", "delivered " << img.width << "x"
                             << img.height << " t=" << img.time);
            control_bar_.setPreview(img.rgba.data(), img.width, img.height,
                                    img.time);
        }
    }
    const bool bar_visible = control_bar_.update(
        host.rendererWidth(), host.rendererHeight(),
        paused, cur, dur, host.volume(), ui_now, periodic);
    visible_.store(bar_visible, std::memory_order_relaxed);   // 测试/诊断快照
    disp_time_.store(control_bar_.displayTime(),
                     std::memory_order_relaxed);   // 长按跟手性观测
    return bar_visible;
}

}} // namespace jishi::ui
