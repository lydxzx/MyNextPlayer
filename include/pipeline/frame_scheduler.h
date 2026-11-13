#ifndef JISHI_PIPELINE_FRAME_SCHEDULER_H
#define JISHI_PIPELINE_FRAME_SCHEDULER_H

// 【架构债抽取② 2026-10-17】帧调度决策器——renderFrameFromQueue 中的纯逻辑部分。
//
// 背景：renderFrameFromQueue 484 行是上帝类中最大的方法，混合了四类职责：
//   音画同步帧决策 / 渲染合成（字幕/OSD/进度条/频谱）/ 状态机杂务 / 统计聚合。
// 本次只抽**纯判定**（与 NetworkResilience 同套路：时间/时钟由调用方注入，
// 零 IO、零 FFmpeg/SDL 依赖）；等待循环、SDL_Delay、合成与 swap 留在管线。
//
// 抽取的三块判定（阈值与语义逐条对齐原实现，只是可测了）：
//   ① evalJump：直播流 PTS 持续跳变 → 重锚定基线（连续 ≥5 帧才触发，防误判）
//   ② classify(diff)：超前 → Wait（>0.1s，给渲染留提前量）/ 精确 Delay（≤100ms）；
//      落后 → 逐帧丢（>50ms 容差）/ 批量追平（>0.5s 深度落后）；其余 Present
//   ③ StatsWindow：实测渲染 FPS（500ms 滑窗，帧计数含被丢帧——与原实现一致）
//
// 【修改52/4K 赤字修复】语义警示（改动前必读，这两个修复都死在丢帧阈值上）：
//   - 视频超前绝不能"丢帧跳过"——必须等时钟追上，否则 diff 以产帧速率净增永不收敛
//   - 落后容差 50ms 是渲染赤字的自适应丢帧率锚点：渲染慢于实时时逐帧丢把
//     D 钳制在 [-50ms, +100ms]；改大 = 音画失步回归，改小 = 丢帧风暴

#include <cstdint>

namespace jishi {
namespace pipeline {

class FrameScheduler {
public:
    static constexpr int64_t kNoPts = INT64_MIN;

    struct Config {
        double ahead_wait_s = 0.1;          // 超前等待阈值（渲染提前量）
        double min_delay_s = 0.001;         // 精确延迟下限（更小视为已到期）
        double max_delay_ms = 100.0;        // 单次精确延迟上限
        double batch_drop_s = 0.5;          // 深度落后：批量追平阈值
        double drop_tolerance_s = 0.05;     // 落后容差（落后即丢）
        int batch_drop_cap = 90;            // 批量丢弃安全上限（≈3.75s@24fps）
        double pts_jump_s = 3.0;            // 直播 PTS 跳变判定（diff > 3s）
        int pts_jump_frames = 5;            // 持续跳变帧数（防单帧毛刺误判）
        // 【A14】相邻上屏帧的媒体时间步长异常阈值：正常 0.02~0.04s（25/50fps），
        // HLS 分段/ts2hls 重封装的 PTS 不连续实测单帧跳 4.5s。
        double pts_step_jump_s = 1.0;
    };

    enum class Action {
        Present,     // 到期，直接渲染
        Wait,        // 视频超前 > ahead_wait_s：等时钟追上（调用方持轮询循环）
        Delay,       // 小幅超前：精确延迟 delay_ms 后渲染
        DropOne,     // 落后超容差：丢当前帧
        BatchDrop,   // 深度落后：批量丢到时钟位置（用 batchDropReached 判停）
    };

    // 双构造而非"默认实参 Config()"：GCC 要求嵌套类的默认成员初始化在
    // 外围类完整之后才可用于默认实参（同 NetworkResilience 修改61 的坑）
    FrameScheduler() : cfg_() {}
    explicit FrameScheduler(const Config& cfg) : cfg_(cfg) {}

    const Config& config() const { return cfg_; }

    // ── ① 直播 PTS 跳变（有状态：持续帧计数）─────────────────────
    // 返回 true = 应重锚定：first_video_pts = frame_pts - (int64)(clock/time_base)，
    // 并丢弃当前帧。非直播或 diff 未超阈值时自动清零计数。
    // 【调用契约】仅在 frame_pts/first_video_pts 均有效时调用（与原实现一致）。
    bool evalJump(double video_time, double clock, bool live);
    void resetJump() { jump_frames_ = 0; }
    int jumpFrames() const { return jump_frames_; }

    // 【A14】直播 PTS 不连续的单帧判据（纯函数，单测固化）：相邻上屏帧的
    // 媒体时间步长超阈值即时间轴断了。与 evalJump 的分工：本判据在**计算
    // diff 之前**就地重锚并丢本帧，避免那几帧带着 4.5s 的错位上屏；
    // evalJump 仍负责"时钟侧渐进发散"的兜底（连续 5 帧）。
    static bool isPtsStepDiscontinuity(int64_t prev_pts, int64_t cur_pts,
                                       double time_base, const Config& cfg) {
        if (prev_pts == kNoPts || cur_pts == kNoPts || !(time_base > 0.0)) {
            return false;
        }
        const double step = static_cast<double>(cur_pts - prev_pts) * time_base;
        return step > cfg.pts_step_jump_s || step < -cfg.pts_step_jump_s;
    }

    // ── ② 帧分类（无状态纯函数）──────────────────────────────────
    // diff = video_time - clock。判停语义见 batchDropReached。
    Action classify(double diff) const;
    static double delayMsFor(double diff, const Config& cfg);  // Delay 用

    // 批量丢帧判停：已丢帧的媒体时间追上时钟 → 立即停手（杜绝过冲，
    // 10-bit mkv 失步修复的核心语义：以时钟为对齐目标而非估算帧数）
    static bool batchDropReached(double dropped_media_time, double clock) {
        return dropped_media_time >= clock;
    }

    // ── ③ FPS 统计窗（500ms；时间注入）──────────────────────────
    // 每个进入渲染判定的帧调用一次（含其后被丢的帧——与原实现一致）。
    // 窗口满返回 true 并输出 fps；首帧只建基线。
    class StatsWindow {
    public:
        explicit StatsWindow(double window_ms = 500.0) : window_ms_(window_ms) {}
        bool onFrame(long long now_ms, double* fps_out);
        void reset() { count_ = 0; start_ms_ = 0; }
        int count() const { return count_; }
    private:
        double window_ms_;
        int count_ = 0;
        long long start_ms_ = 0;
    };

    // ── ④ 进度条缓冲终点（纯函数）────────────────────────────────
    // （任务C 已随底部进度条移除）

private:
    Config cfg_;
    int jump_frames_ = 0;
};

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_FRAME_SCHEDULER_H
