#include "pipeline/frame_scheduler.h"

namespace jishi {
namespace pipeline {

bool FrameScheduler::evalJump(double video_time, double clock, bool live) {
    const double diff = video_time - clock;
    // 原实现语义：仅直播流 + diff 持续超阈值才重锚定（本地文件 diff>3 是
    // 渲染节拍发散，动基线会引发丢帧风暴 → 周期性黑屏，见【黑屏修复】注释）
    if (live && diff > cfg_.pts_jump_s) {
        if (++jump_frames_ >= cfg_.pts_jump_frames) {
            jump_frames_ = 0;
            return true;
        }
    } else {
        jump_frames_ = 0;
    }
    return false;
}

FrameScheduler::Action FrameScheduler::classify(double diff) const {
    // 视频超前：等到期再渲染，绝不跳帧（发散修复：跳过会让 diff 永不收敛）
    if (diff > cfg_.ahead_wait_s) return Action::Wait;
    // 小幅超前：精确延迟（上限 max_delay_ms）
    if (diff > cfg_.min_delay_s) return Action::Delay;
    // 深度落后：批量追平（丢到时钟位置）
    if (diff < -cfg_.batch_drop_s) return Action::BatchDrop;
    // 落后超容差：丢当前帧（渲染赤字自适应：渲染多慢丢多少，D 钳制在容差内）
    if (diff < -cfg_.drop_tolerance_s) return Action::DropOne;
    return Action::Present;
}

double FrameScheduler::delayMsFor(double diff, const Config& cfg) {
    double ms = diff * 1000.0;
    if (ms > cfg.max_delay_ms) ms = cfg.max_delay_ms;
    if (ms < 0.0) ms = 0.0;
    return ms;
}

bool FrameScheduler::StatsWindow::onFrame(long long now_ms, double* fps_out) {
    if (start_ms_ == 0) {
        start_ms_ = now_ms;  // 首帧只建基线不计入窗口帧数（与后续窗同口径）
        count_ = 0;
        return false;
    }
    ++count_;
    const long long dt = now_ms - start_ms_;
    if (dt < (long long)window_ms_) {
        return false;
    }
    if (fps_out) {
        *fps_out = count_ * 1000.0 / (double)dt;
    }
    count_ = 0;
    start_ms_ = now_ms;
    return true;
}

}  // namespace pipeline
}  // namespace jishi
