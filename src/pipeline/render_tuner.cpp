// =====================================================================
// 渲染调优域的实现——从 async_pipeline.cpp
// 逐字迁移（只改归属，不改逻辑）：副作用经 Host 回宿主（AsyncPipeline 纯转发），
// 线程归属与调用时序不变。注释随代码块整体迁移，未删改。
// =====================================================================
#include "pipeline/render_tuner.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

#include "core/config/mnp_env.h"
#include "util/log.h"   // MNP_LOGD_OUT / envOn

namespace jishi {
namespace pipeline {

// ===================================================================
// 自适应降分辨率：渲染瓶颈检测 + 滞回切换
// 判定基准：avg_render_ms（DecodePredictor 实测） vs 内容帧间隔
// （视频流 avg_frame_rate，缺省 24fps=41.7ms）。
//   render-bound：avg_render > interval × 1.15，连续 2 次（≈8s）→ 半分辨率
//   recovered  ：avg_render < interval × 0.75，连续 2 次 → 切回原生
// 【W-⑫】介入不是终点：介入后必须**当场量出收益**，否则就是白糊一档画质。
// 量法 = **交错 A/B**（半/原生交替 3 轮，各 48 帧，比两组窗口中位数的中位数）。
// ⚠ avg_render / render_ms 的口径是**整圈成本**（render_start → swap 后
// render_end），不是 [REND-TIMING] 里的 render= 那一段（视频 pass）。整圈里
// swap（present/VSync）占大头：本机 WSL(d3d12) 12.7~13.8ms、Windows(Intel HD630)
// 10.5~16.4ms，而 present 按**窗口尺寸**计、上传按**源帧尺寸**计，
// 两者都不受 render_scale 影响 ⇒ 收益前提本机未证，只能靠自证闭环当场判。
// 【为什么不是"介入前一次 vs 介入后一次"】Windows 实测每帧总耗时有 ~40 帧尺度的
// 双峰摆动（9ms ↔ 16.6ms，VSync/队列节奏，与 render_scale 无关），单窗口对比会
// 把摆动读成收益：同一台机器上一次报"改善 −78.7%"、强制 A/B 却是 16.0 vs 16.3ms。
// ⇒ 交替采样，让两种档位落在**同一段分布**上。
// ===================================================================

// 【W-⑫】自证参数：窗口 48 帧（≈0.8~1.2s），交替 6 个窗口（半/原各 3）
static const size_t kDownscaleWindow = 48;
static const int kDownscaleEvalWindows = 6;
// 门槛 10%：同机同档抖动实测就有 ±4%（WSL 5 轮 −1.6%~+4.3%），低于这个量级的"收益"不可信
static const double kDownscaleMinGain = 0.10;
// 介入门槛：可缩的那段（视频 pass 的 GPU 实测耗时）至少要占内容帧预算的 70%。
// 阈值是**测出来的**——120fps 片源（帧预算 8.33ms）、1920x1080 窗口、强制两态交替两轮，
// 用 MNP_FILL_BURN 制造不同强度的填充主导：
//   视频 pass 4.1ms ⇒ 实际只省 6.5%（低于自证的 10% 门槛 ⇒ 不该介入）
//   视频 pass 6.1ms ⇒ 省 10.6%、8.2ms ⇒ 15.5%、10.2ms ⇒ 15.9%（都该介入）
//   6.1/8.33=0.73、4.1/8.33=0.49 ⇒ 0.7 正好落在两档之间；不烧机时该段实测仅 0.3ms，
//   永不介入（这正是 W-⑫ 要的：别用画质去换省不到的东西）。
// 该量 <=0 时（<0 = 后端不提供计时能力，0 = 样本未回，日志里分别读作 NA 与
// 0.0ms）⇒ **退回旧口径**（整圈超预算就介入，交给
// 自证 A/B 判收益），能力门控＋可回退，不因"测不到"而永不介入。
static const double kDownscalePassShareMin = 0.70;

// 渲染耗时分布是重尾的（偶发掉帧、字幕/OSD 位图上传），均值会被个别尖峰拖走；
// 中位数才代表"这台机器、这个档位此刻的稳态成本"。
static double windowMedian(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// 【W-⑫】交错 A/B 的推进器：每渲染一帧调用一次（与采样点同线程，无锁）。
void RenderTuner::noteRenderSample(Host& host, double render_ms) {
    // 【W-⑫】给自证闭环喂稳态窗口：只保留最近 kDownscaleWindow 帧
    if (render_samples_.size() >= kDownscaleWindow) {
        render_samples_.erase(render_samples_.begin());
    }
    render_samples_.push_back(render_ms);
    stepDownscaleEval(host);   // 窗口满了就记账并翻档（不在评估期时立即返回）
}

// 【W-⑫】交错 A/B 的推进器（原 AsyncPipeline::stepDownscaleEval 逐字迁移）：
void RenderTuner::stepDownscaleEval(Host& host) {
    if (!downscale_eval_active_ || render_samples_.size() < kDownscaleWindow) {
        return;
    }
    const double med = windowMedian(render_samples_);
    const bool was_half = (host.renderScale() == 2);
    (was_half ? eval_half_ : eval_native_).push_back(med);
    render_samples_.clear();
    MNP_LOGD_STREAM_OUT("Pipeline", "downscale.eval window="
              << (kDownscaleEvalWindows - downscale_eval_windows_left_ + 1)
              << "/" << kDownscaleEvalWindows << " arm=" << (was_half ? "half" : "native")
              << " med_ms=" << med);

    if (--downscale_eval_windows_left_ > 0) {
        host.setRenderScale(was_half ? 0 : 2);
        return;
    }
    downscale_eval_active_ = false;
    const double half_med = windowMedian(eval_half_);
    const double nat_med = windowMedian(eval_native_);
    const double gain = nat_med > 0.0 ? (nat_med - half_med) / nat_med : 0.0;
    eval_half_.clear();
    eval_native_.clear();
    if (gain < kDownscaleMinGain) {
        host.setRenderScale(0);
        downscale_proven_useless_ = true;
        downscale_recover_count_ = 0;
        host.showOsd("降分辨率无收益：已退回原生分辨率", 2500, 1);
        MNP_LOGI_STREAM_OUT("Pipeline", "downscale.eval result=no_gain rounds="
                  << (kDownscaleEvalWindows / 2) << " native_med_ms=" << nat_med
                  << " half_med_ms=" << half_med << " gain_pct=" << gain * 100.0
                  << " state=restore_native_no_more_retry");
    } else {
        host.setRenderScale(2);
        MNP_LOGI_STREAM_OUT("Pipeline", "downscale.eval result=effective rounds="
                  << (kDownscaleEvalWindows / 2) << " native_med_ms=" << nat_med
                  << " half_med_ms=" << half_med << " gain_pct=" << gain * 100.0
                  << " state=keep_half");
    }
}

void RenderTuner::tuneRenderScale(Host& host) {
    // 后端没有真实实现（D3D11/Vulkan 的空槽）⇒ 关掉自适应，
    // 不能出现"OSD 说降分辨率、画面仍是原生"的假动作。
    if (!host.renderScaleSupported()) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MNP_LOGD_OUT("Renderer", "render.scale_unsupported action=adaptive_disabled"
                         " note=no_fake_half_resolution");
        }
        return;
    }
    // 自证 A/B 进行中：由 stepDownscaleEval() 推进，这里不重复决策（否则会跟翻转打架）
    if (downscale_eval_active_) {
        return;
    }
    double interval_ms = 41.7;  // 缺省 24fps
    const double fps_interval = host.videoFpsIntervalMs();
    if (fps_interval > 0.0) {
        interval_ms = fps_interval;
    }
    const double avg_render = host.avgRenderMs();
    if (avg_render <= 0.0) {
        return;  // 尚无渲染样本
    }

    bool render_bound = avg_render > interval_ms * 1.15;
    bool recovered = avg_render < interval_ms * 0.75;

    // "症状"之外还要求"病根可缩"：视频 pass 的 GPU 实测耗时（gpums）至少要占
    // 内容帧预算的 70% 才值得降分辨率。本机不烧机时实测：整圈 23ms、gpums **0.3ms**
    // ⇒ 缩到头也只能省 0.15ms，旧口径却照样介入（再用 5~7s 自证发现白糊）。
    // gpums<=0 说明"能力缺失"或"样本还没回来"（两者在日志里分别是 NA 与
    // 0.000ms，但这里的处置本来就该一样）：此时**不把它当条件**，
    // 退回旧口径交给自证 A/B 兜底，绝不因"测不到"而永不介入。
    const double pass_ms = video_pass_ms_.load(std::memory_order_relaxed);
    const bool shrinkable = (pass_ms <= 0.0) ||
                            (pass_ms >= interval_ms * kDownscalePassShareMin);

    if (render_bound && host.renderScale() == 0) {
        if (++downscale_bound_count_ >= 2) {
            downscale_bound_count_ = 0;
            if (!shrinkable) {
                if (!downscale_pass_short_logged_) {
                    downscale_pass_short_logged_ = true;
                    MNP_LOGD_STREAM_OUT("Pipeline", "downscale.skip reason=pass_not_shrinkable"
                              << " avg_ms=" << avg_render << " pass_ms=" << pass_ms
                              << " interval_ms=" << interval_ms
                              << " state=no_intervention");
                }
            } else if (downscale_proven_useless_) {
                // 本机已经量过"降分辨率不省"（见 stepDownscaleEval 的交错 A/B），
                // 不再反复糊画质。只在日志里说明一次，避免每 4-5s 刷一条。
                if (!downscale_useless_logged_) {
                    downscale_useless_logged_ = true;
                    MNP_LOGI_STREAM_OUT("Pipeline", "downscale.skip reason=proven_useless"
                              << " state=keep_native");
                }
            } else if (render_samples_.size() < kDownscaleWindow) {
                // 稳态样本还不够（刚开播/seek/暂停过）→ 这一轮不介入：
                // 否则第一个评估窗口会采到热身帧，把非稳态成本记进"半"那一组
                MNP_LOGD_STREAM_OUT("Pipeline", "downscale.skip reason=samples_insufficient"
                          << " samples=" << render_samples_.size() << "/" << kDownscaleWindow
                          << " state=keep_native");
            } else {
                render_samples_.clear();
                eval_half_.clear();
                eval_native_.clear();
                host.setRenderScale(2);
                downscale_eval_active_ = true;
                downscale_eval_windows_left_ = kDownscaleEvalWindows;
                host.showOsd("渲染瓶颈：降分辨率保同步", 2500, 1);
                MNP_LOGI_STREAM_OUT("Pipeline", "downscale.engage avg_ms=" << avg_render
                          << " budget_ms=" << interval_ms * 1.15
                          << " state=half_res eval=" << kDownscaleEvalWindows
                          << "x" << kDownscaleWindow);
            }
        }
    } else {
        downscale_bound_count_ = 0;
    }

    if (recovered && host.renderScale() == 2) {
        if (++downscale_recover_count_ >= 2) {
            downscale_recover_count_ = 0;
            downscale_eval_active_ = false;   // 已因"恢复"退出，别再补一次收益判定
            host.setRenderScale(0);
            host.showOsd("渲染恢复：原生分辨率", 2500, 1);
            MNP_LOGI_STREAM_OUT("Pipeline", "downscale.recover avg_ms=" << avg_render
                      << " budget_ms=" << interval_ms * 0.75
                      << " state=native");
        }
    } else {
        downscale_recover_count_ = 0;
    }
}

// ===================================================================
// 解码调度调优：性能等级驱动队列预取深度 + 弱机跳 loop filter
// 由渲染循环每 120 帧调用一次（约 4-5s），避免频繁抖动：
// - EXCELLENT（解码远超实时）→ 小队列（4）：低内存、低延迟
// - GOOD → 8；MARGINAL → 12；POOR/CRITICAL → 20：深预取 riding out 慢解码
// - POOR/CRITICAL 且软解 → skip_loop_filter=NONREF 提速
// - 直播流不调（demux 速率天然=实时，深预取无意义且增延迟）
// ===================================================================
void RenderTuner::tuneDecode(Host& host) {
    if (!host.tuningAllowed()) {
        return;
    }

    // 自适应降分辨率（仅自动模式；MNP_DOWNSCALE=0/1 在 GL 层强制）
    if (!mnp_env("MNP_DOWNSCALE")) {
        tuneRenderScale(host);
    }

    auto level = host.performanceLevel();
    size_t target;
    switch (level) {
        case jishi::core::DecodePredictor::PerformanceLevel::EXCELLENT:
            target = 6;
            break;
        case jishi::core::DecodePredictor::PerformanceLevel::GOOD:
            target = 8;
            break;
        case jishi::core::DecodePredictor::PerformanceLevel::MARGINAL:
            target = 12;
            break;
        default:  // POOR / CRITICAL
            target = 20;
            break;
    }
    // NVDEC 4K 的 DPB 竞争约束：容量不得超过初始上限
    if (target > host.queueCapacityMax()) {
        target = host.queueCapacityMax();
    }
    // 变更判定/记账/日志在宿主的 applyQueueCapacity 里（原 if 块整体迁移）
    host.applyQueueCapacity(target);

    // 弱机降级：解码是瓶颈（解码耗时 > 渲染耗时）且性能 MARGINAL 及以下时，
    // 软解跳非参考帧环路滤波提速（渲染瓶颈时跳滤波无益，只白损失画质）
    double avg_decode_ms = host.avgDecodeMs();
    double avg_render_ms = host.avgRenderMs();
    bool decode_bound = (avg_decode_ms > avg_render_ms);
    bool weak = (level != jishi::core::DecodePredictor::PerformanceLevel::EXCELLENT &&
                 level != jishi::core::DecodePredictor::PerformanceLevel::GOOD);
    if (weak && decode_bound && !host.hwDecoding()) {
        host.setSkipLoopFilterNonRef(true);
    }
}

const RenderDiag& renderDiag() {
    static const RenderDiag d = [] {
        RenderDiag x;
        x.syncdbg = jishi::log::envOn("MNP_SYNCDBG");
        x.downscale_env_set = (mnp_env("MNP_DOWNSCALE") != nullptr);
        return x;
    }();
    return d;
}

}} // namespace jishi::pipeline
