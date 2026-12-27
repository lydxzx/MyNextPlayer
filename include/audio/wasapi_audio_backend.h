#ifndef WASAPI_AUDIO_BACKEND_H
#define WASAPI_AUDIO_BACKEND_H

// =====================================================================
// WasapiAudioBackend：IAudioSystem 的 Windows 原生实现
//
// 与 SDL 后端的关键差异（决定了本类的结构）：
//   SDL     = **推送模型**：SDL 音频线程回调我们 → 填 buffer
//   WASAPI  = **拉取模型**：我们主动 GetBuffer → 填 → ReleaseBuffer
// 为保持 IAudioSystem 的 fill 回调语义不变（AudioOutput 无需感知），
// 本类**内部起一条渲染线程**：等待 IAudioClient 事件 → GetBuffer → 调 fill
// → ReleaseBuffer。对 AudioOutput 而言仍是"设备要数据时调 fill"。
//
// 一期只做**共享模式**（SHARED）+ 事件驱动（EVENTCALLBACK）：
//   - 独占模式（EXCLUSIVE）会让其他程序静音，且切换设备/格式需重建，
// 收益（位深/采样率直通）有限 → 按 Q 项约定留作后续开关
//   - 共享模式下用 AUTOCONVERTPCM 让 WASAPI 自动做格式转换（我们的
//     48kHz/16bit/立体声与设备混音格式不一致时仍可工作）
// =====================================================================

#ifdef _WIN32

#include "audio/i_audio_system.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace jishi {
namespace audio {

class WasapiAudioBackend : public IAudioSystem {
public:
    WasapiAudioBackend();
    ~WasapiAudioBackend() override;

    bool open(int sample_rate, int channels, int samples_per_buffer,
              const std::string& device = std::string()) override;
    void close() override;
    bool isOpen() const override { return initialized_ && !lost_.load(std::memory_order_relaxed); }
    // 端点失效（拔设备/换默认端点/设备被禁用）：渲染线程失败即置位；
    // 上层据此回退墙钟并提示，不再拿失效设备当时钟。
    bool deviceLost() const override { return lost_.load(std::memory_order_relaxed); }
    unsigned long deviceLossHr() const override { return loss_hr_.load(std::memory_order_relaxed); }
    void start() override;
    void stop() override;
    void flush() override;
    void setFillCallback(FillFn fn) override { fill_ = std::move(fn); }

    int actualSampleRate() const override {
        return actual_rate_.load(std::memory_order_relaxed);
    }
    int actualChannels() const override {
        return actual_channels_.load(std::memory_order_relaxed);
    }
    int bytesPerSample() const override {
        return bytes_per_sample_.load(std::memory_order_relaxed);
    }
    int latencyMs() const override;
    // 设备里还没播出去的那一段（EMA 平滑后的 padding，秒）
    double outputPaddingSeconds() const override { return pad_ema_.load(std::memory_order_relaxed); }
    // IAudioClock2 设备播放位置 + QPC 插值；拿不到 -1
    double outputPositionSeconds() const override;
    // 【架构抽取】padding/位置查询族有真实实现（IAudioClock2 + EMA padding）
    bool supportsPadding() const override { return true; }
    // 按 endpoint id / 友好名选择渲染端点
    std::vector<AudioDeviceInfo> enumerateOutputDevices() override;
    bool usedDefaultDevice() const override {
        return used_default_.load(std::memory_order_relaxed);
    }
    // 【复检·端点自愈】取走默认端点变化通知（IMMNotificationClient 回写）
    bool takeDefaultDeviceChanged() override;

    const char* name() const override { return "wasapi"; }

    // 测试取证：已持有资源句柄与 COM 初始化计数快照（只读，零产品行为影响）。
    // 失败回收后四枚句柄应为 false、com_init_count 归 0。
    void wasapiForTest(bool* enumerator, bool* device, bool* client,
                       bool* event, int* com_init_count) const;

private:
    void renderLoop();          // 拉取循环（内部线程）
    void shutdownRenderThread();
    void markDeviceLost(unsigned long hr, const char* what);

    // 具体类型在 .cpp 内持有（避免头文件引入 Windows COM 头污染全局）
    struct Impl;
    Impl* impl_ = nullptr;

    FillFn fill_;
    std::atomic<bool> used_default_{true};   // 实际打开的是不是默认端点
    // 渲染线程的**生命周期**串行化。原来 stop() 里是"先 joinable() 再 join()"，
    // 两步不原子：EOF 路径（play 线程）与 stopPlayback（控制/主线程）会同时进
    // shutdownRenderThread，先到的 join 成功并 CloseHandle，后到的拿着失效句柄
    // `_Thrd_join` 失败 ⇒ MSVC 的 `std::thread::join()` 抛 `errc::no_such_process`
    // ⇒ 无人接 → terminate → abort → 0xC0000409（实测栈：WasapiAudioBackend::stop →
    // AudioOutput::stop → AsyncPipeline::start）。
    // 用 recursive 是因为 stop() 会调 shutdownRenderThread()（同一把锁嵌套）。
    std::recursive_mutex thread_mu_;
    // 保护 impl_->clock/clock2/render/client 接口指针的使用与释放：
    // outputPositionSeconds 可在任意查询线程调用，close 在控制线程释放接口。
    // 锁内只做指针读取/AddRef 或 Release，不持锁调外部阻塞 COM 方法。
    mutable std::mutex com_mu_;
    std::thread render_thread_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> running_{false};
    // 端点失效状态：失败 HRESULT 与"已经报过一次"由渲染线程写，
    // 上层只读；open() 成功时清零（重开设备可恢复）。
    std::atomic<bool> lost_{false};
    std::atomic<unsigned long> loss_hr_{0};
    // 测试钩子 fake_default 注入用标志（真实 IMMNotificationClient 回写已改为
    // DefaultDeviceNotify 内部自持，由 takeDefaultDeviceChanged 统一汇总读取）。
    std::atomic<bool> default_changed_{false};
    std::atomic<int> actual_rate_{0};
    std::atomic<int> actual_channels_{0};
    std::atomic<int> bytes_per_sample_{2};
    std::atomic<int> samples_per_buffer_{0};
    std::atomic<double> pad_ema_{0.0};   // 平滑后的设备内未播出秒数
    // 位置秒数换算分母：设备混音格式采样率（GetMixFormat 的 nSamplesPerSec）。
    // IAudioClock2::GetDevicePosition 返回设备引擎采样帧位置，在 48k 混音设备上
    // 无论流请求 48k/44.1k/32k 每秒都走 48000 帧；不能用请求流采样率（会快 8.8%/50%），
    // 也不能盲目用 GetFrequency（部分驱动返回流字节率如 176400 而非采样帧率）。
    std::atomic<unsigned long long> position_rate_{0};
    // IAudioClock::GetPosition 的换算分母必须与 IAudioClock::GetFrequency 配套
    // （微软文档：GetPosition 单位只保证与 GetFrequency 兼容，部分驱动按字节率计）。
    // 仅当 c2(GetDevicePosition) 不可用/失败、回退到 c1(GetPosition) 时使用。
    std::atomic<unsigned long long> clock_freq_{0};
    // MNP_FAKE_AUDIO_LOST 测试钩子计数（原为函数级 static：重开设备后
    // 计数不重置、多实例共享；改实例成员，每个设备会话独立，仅渲染线程读写）
    int fake_loss_count_ = 0;
    // 默认端点变化注入：MNP_FAKE_DEFAULT_DEV_CHANGE=1 时在
    // 第 30 个缓冲置 default_changed_，用来验证"默认端点变化 → 立即迁移"路径。
    // 计数用进程级 atomic（见 cpp）：只触发一次，避免迁移重开后再次触发成死循环。
    // Reset 并发窗口注入：MNP_FAKE_RESET_NOT_STOPPED=1 时
    // 首次 Reset 返回 AUDCLNT_E_NOT_STOPPED(0x88890005)，走 Stop→Reset 兜底。
    // 仅 flush() 线程读写（thread_mu_ 内），无需原子。
    bool fake_reset_done_ = false;
};

}  // namespace audio
}  // namespace jishi

#endif  // _WIN32
#endif  // WASAPI_AUDIO_BACKEND_H
