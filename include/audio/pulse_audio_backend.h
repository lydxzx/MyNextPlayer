#ifndef PULSE_AUDIO_BACKEND_H
#define PULSE_AUDIO_BACKEND_H

// =====================================================================
// PulseAudioBackend：IAudioSystem 的 Linux 原生实现
//
// 定位：Linux 桌面主流音频栈是 PipeWire（新一代）与 PulseAudio，
// libpulse 客户端 API 两者通吃（PipeWire 提供 pipewire-pulse 兼容服务），
// 接 PulseAudio 即覆盖绝大多数桌面。MPV 的 ao_pulse 同此路线。
//
// 异步 API 架构（升级自 pa_simple 阻塞写）：
//   pa_threaded_mainloop —— 官方推荐的内部线程主循环（免去自建事件泵）
//   pa_context           —— 连接服务器；ready 后创建流
//   pa_stream            —— 播放流；**write 回调 = 设备要数据**
// write 回调与 WASAPI 的 GetBuffer→fill→ReleaseBuffer 同构，
// IAudioSystem 的 fill 回调模型零改动。
//
// 异步 API 的核心收益（pa_simple 给不了的）：**显式缓冲属性**——
// tlength/prebuf/minreq 精确控制设备端缓冲，端到端延迟可压到 ~30ms
// （低延迟目标）；另支持 drain/flush 等流级控制。
//
// 仅 Linux 编译；链接 libpulse + libpulse-simple（CMake 已处理）。
// =====================================================================

#ifndef _WIN32

#include "audio/i_audio_system.h"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <condition_variable>
#include <shared_mutex>

struct pa_threaded_mainloop;
struct pa_context;
struct pa_stream;

namespace jishi {
namespace audio {

class PulseAudioBackend : public IAudioSystem {
public:
    PulseAudioBackend();
    ~PulseAudioBackend() override;

    bool open(int sample_rate, int channels, int samples_per_buffer,
              const std::string& device = std::string()) override;
    void close() override;
    bool isOpen() const override;
    void start() override;
    void stop() override;
    void flush() override;
    void setFillCallback(FillFn fn) override { fill_ = std::move(fn); }

    int actualSampleRate() const override;
    int actualChannels() const override;
    int bytesPerSample() const override { return 2; }   // PA_SAMPLE_S16LE
    int latencyMs() const override;
    // 【复审修复】Pulse 原先没有 position/padding ⇒ Linux 音频时钟恒按 delivered
    // 计，比耳朵听到的位置早一个设备缓冲。用 pa_stream_get_latency 给 padding。
    // 实现内部 EMA 平滑（锯齿不进时钟），见 .cpp。
    double outputPaddingSeconds() const override;
    // 【架构抽取】padding 有真实实现（pa_stream_get_latency + EMA）；
    // 设备位置查询（outputPositionSeconds）无，仍走 delivered 字节口径。
    bool supportsPadding() const override { return true; }
    // 【前置】pa_stream_connect_playback 传具名 sink 时若不存在会直接连接失败
    // （由 AudioOutput 回落 SDL 后端），所以"open 成功且请求了具名 sink"就是真在用
    // 那个 sink；只有空串（默认）才算默认设备。
    // 具名请求先过 resolveEndpointIndex() 在**本机 sink 列表**里解析：
    // 解析不到就连默认 sink 并如实报默认，**不再**让连接失败把整个后端降级成 SDL。
    bool usedDefaultDevice() const override;

    // 列举 Pulse 的 sink（id=机器名 alsa_output...；name=服务器给的描述）。
    // 列表与选择必须在同一命名空间：以前 Linux 列表取自 SDL 命名空间而 open 走
    // Pulse，用户照列表选设备＝静默把后端从 pulse 降到 sdl。
    // 未 open 时也能调（内部临时起一条 mainloop+context）。
    std::vector<AudioDeviceInfo> enumerateOutputDevices() override;

    const char* name() const override { return "pulse"; }
    // 端点失效（context/stream 失败、写入失败）：上层回退墙钟 + OSD。
    bool deviceLost() const override { return lost_.load(std::memory_order_relaxed); }
    unsigned long deviceLossHr() const override { return loss_hr_.load(std::memory_order_relaxed); }

private:
    // 静态桥：PulseAudio C 回调 → 成员函数（userdata 传 this）
    static void contextStateCb(pa_context* c, void* userdata);
    static void streamStateCb(pa_stream* s, void* userdata);
    static void streamWriteCb(pa_stream* s, size_t nbytes, void* userdata);

    void onContextState(pa_context* c);
    void onStreamState(pa_stream* s);
    void onStreamWrite(pa_stream* s, size_t nbytes);
    void markDeviceLost(unsigned long hr, const char* what);
    bool createStream(int sample_rate, int channels, const std::string& device);
    // 调用方必须已持 api_mu_（open/createStream 错误回收内部调用，避免自锁）。
    void closeLocked();
    // 调用方必须已持 api_mu_（createStream 内部解析具名 sink 时复用）。
    std::vector<AudioDeviceInfo> enumerateOutputDevicesLocked();
    // 【Pulse 空闲挂起修复】sink 空闲 5s 会被 module-suspend-on-idle
    // 挂起，此后再 cork(0)+trigger 永远不回调（实测：cork 2s/6s 正常，cork 10s
    // 后 6s 内 0 次；重建 context/流在挂起的服务器上还要卡数秒）。这里常驻
    // 一条**静音 keepalive 流**把 sink 钉在 running：主流暂停/seek 的 cork/uncork
    // 语义完全不变，恢复零等待。仅在 Linux/Pulse 后端存在。
    static void keepaliveWriteCb(pa_stream* s, size_t nbytes, void* userdata);
    bool createKeepaliveStream(const char* sink);

    // 外部接口/析构与 close() 的互斥保护：写操作持独占锁保住指针生命周期，
    // 只读查询持共享锁并发；libpulse 回调线程只持 mainloop 锁并只使用回调参数，
    // 绝不在回调里获取 api_mu_。
    // outputPaddingSeconds 是每帧高频查询：持共享锁快照 stream_/mainloop_ 并登记
    // 在途读者后即释放 api_mu_，再取 mainloop 锁查询 padding（不持 api_mu_ 等
    // mainloop 回调，否则 0.5x/seek 时渲染/demux/主三线程会一起堵在 api_mu_ 上）；
    // closeLocked 持独占锁等待在途读者归零后再释放设备，保证无 UAF。
    mutable std::shared_mutex api_mu_;
    mutable std::mutex readers_mu_;
    mutable std::condition_variable readers_cv_;
    mutable int padding_readers_ = 0;
    pa_threaded_mainloop* mainloop_ = nullptr;
    // pa_threaded_mainloop_start() 是否成功：未启动的 loop 只能 free、不能 stop
    // （libpulse 对未 start 调 stop 的行为随版本而异，不能把清理路径压在它上面）。
    bool mainloop_started_ = false;
    bool device_requested_named_ = false;   // open 时传入了具名 sink
    pa_context*  ctx_     = nullptr;
    pa_stream*   stream_  = nullptr;
    pa_stream*   keepalive_ = nullptr;      // 静音保活流（防 sink 空闲挂起）
    FillFn fill_;
    std::atomic<bool> running_{false};
    std::atomic<bool> lost_{false};
    std::atomic<unsigned long> loss_hr_{0};
    // padding EMA（mutable：outputPaddingSeconds 是 const，渲染线程取时钟
    // 时调用；写侧做 CAS 更新，读侧原子取——锯齿不进时钟）
    mutable std::atomic<double> pad_ema_{0.0};
    int rate_ = 0;
    int channels_ = 0;
    int latency_ms_ = 0;
};

}  // namespace audio
}  // namespace jishi

#endif  // !_WIN32
#endif  // PULSE_AUDIO_BACKEND_H
