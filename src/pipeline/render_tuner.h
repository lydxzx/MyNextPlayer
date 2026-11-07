#ifndef PIPELINE_RENDER_TUNER_H
#define PIPELINE_RENDER_TUNER_H

#include <atomic>
#include <string>
#include <vector>

#include "core/predict/DecodePredictor.h"   // PerformanceLevel（tuneDecode 的档位映射）

namespace jishi {
namespace pipeline {

// =====================================================================
// 【修改393a·蓝图 §18.13 阶段 1a】从 AsyncPipeline 拆出的渲染调优域：
//   · P4.1 自适应降分辨率（渲染瓶颈检测 + 滞回 + 交错 A/B 自证闭环）
//   · P2.3 解码调度调优（性能等级驱动队列深度 + 弱机跳 loop filter）
// 线程归属与调用时序不变：noteRenderSample/noteVideoPassMs 每帧、
// tuneDecode 每 120 帧，全部渲染线程（与原实现同点同频）；
// 副作用（改渲染档位/OSD/队列容量/解码器滤波）经 Host 接口回宿主，
// 宿主实现即原 AsyncPipeline 成员的纯转发——取值点与读取时机一字不变。
// =====================================================================
class RenderTuner {
public:
    struct Host {
        virtual ~Host() = default;
        // 渲染档位（P4.1）
        virtual bool renderScaleSupported() = 0;
        virtual int  renderScale() = 0;                 // 0=原生 2=半分辨率
        virtual void setRenderScale(int divisor) = 0;
        // 输入（P4.1/P2.3）
        virtual double videoFpsIntervalMs() = 0;        // 内容帧间隔；<=0 时本类按 24fps 缺省
        virtual double avgRenderMs() = 0;               // DecodePredictor 实测整圈均值
        virtual double avgDecodeMs() = 0;
        virtual jishi::core::DecodePredictor::PerformanceLevel performanceLevel() = 0;
        // OSD（P4.1 的三处档位提示）
        virtual void showOsd(const std::string& text, int duration_ms, int position) = 0;
        // P2.3 前置（原 !lowlat_ && predictor && queue && !live 的合并；两处
        // 早退语义相同，合并不改变行为）
        virtual bool tuningAllowed() = 0;
        // P2.3 队列容量（max 是跨线程字段，仍留宿主；apply 含 target 记账与变更日志）
        virtual size_t queueCapacityMax() = 0;
        virtual void applyQueueCapacity(size_t target) = 0;
        // P2.3 弱机降级
        virtual bool hwDecoding() = 0;
        virtual void setSkipLoopFilterNonRef(bool on) = 0;
    };

    RenderTuner() = default;

    // 每帧：GPU 视频 pass 实测耗时快照（原 renderFrameFromQueue 的 store 点）
    void noteVideoPassMs(double ms) {
        video_pass_ms_.store(ms, std::memory_order_relaxed);
    }
    double gpuVideoPassMs() const {
        return video_pass_ms_.load(std::memory_order_relaxed);
    }

    // 每帧：渲染耗时样本入窗（原 recordRenderCost 的采样点；满窗推进由
    // stepDownscaleEval 的原节奏驱动——每帧尝试一次，不在评估期立即返回）
    void noteRenderSample(Host& host, double render_ms);

    // 每 120 帧：P2.3 + P4.1 调优入口（原 tuneDecodeScheduling 主体）
    void tuneDecode(Host& host);

private:
    void tuneRenderScale(Host& host);    // 原 AsyncPipeline::tuneRenderScale
    void stepDownscaleEval(Host& host);   // 原 AsyncPipeline::stepDownscaleEval（窗口满时推进/翻档）

    // 【W-⑫】自证参数与滞回状态（原 async_pipeline.cpp/h 逐字迁移；本类只被
    // 渲染线程触达 ⇒ 无锁，与原实现相同）
    std::atomic<double> video_pass_ms_{0.0};   // GPU 视频 pass 实测（presentGpu 同线程读）
    std::vector<double> render_samples_;       // 当前窗口样本，窗口结束清空
    std::vector<double> eval_half_;           // 各"半分辨率窗口"的中位数
    std::vector<double> eval_native_;         // 各"原生窗口"的中位数
    bool downscale_eval_active_ = false;       // 自证 A/B 进行中
    int  downscale_eval_windows_left_ = 0;     // 剩余窗口数
    bool downscale_proven_useless_ = false;   // 本会话已证实无收益 → 不再尝试
    bool downscale_useless_logged_ = false;   // 锁住后只说明一次
    bool downscale_pass_short_logged_ = false;// 【R2】"可缩段不够"也只说明一次
    int  downscale_bound_count_ = 0;          // 【P4.1】渲染瓶颈连续计数（滞回防抖）
    int  downscale_recover_count_ = 0;        // 【P4.1】渲染恢复连续计数
};

// 诊断开关快照（原 async_pipeline.cpp 匿名命名空间版本逐字迁移；一次性读取，
// 运行期改 env 从来不是契约——每个门禁/测试都是新进程）
struct RenderDiag {
    bool syncdbg = false;           // MNP_SYNCDBG：同步状态 + 耗时分解打印
    bool downscale_env_set = false; // MNP_DOWNSCALE：强制档位 ⇒ 关掉 auto 自适应
};
const RenderDiag& renderDiag();

}} // namespace jishi::pipeline

#endif // PIPELINE_RENDER_TUNER_H
