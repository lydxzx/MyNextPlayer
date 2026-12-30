// =====================================================================
// PulseAudioBackend 实现（完整异步 API）
// pa_threaded_mainloop + pa_context + pa_stream；write 回调即供数点。
// =====================================================================

#ifndef _WIN32

#include "audio/pulse_audio_backend.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "audio/audio_device_resolve.h"   // 具名设备解析（与 WASAPI 共用一份规则）

#include <pulse/pulseaudio.h>
#include <pulse/error.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace jishi {
namespace audio {

// ---- sink 列举（Pulse 命名空间的"设备列表"就靠这一段）----
namespace {

struct SinkWalk {
    std::vector<AudioDeviceInfo> list;
    std::string default_name;
    pa_threaded_mainloop* ml = nullptr;
    bool done = false;
};

void sinkInfoCb(pa_context*, const pa_sink_info* i, int eol, void* ud) {
    auto* w = static_cast<SinkWalk*>(ud);
    if (eol) {
        w->done = true;
        pa_threaded_mainloop_signal(w->ml, 0);
        return;
    }
    if (!i || !i->name) return;
    AudioDeviceInfo d;
    d.id = i->name;   // 机器名（alsa_output.pci-...）：connect_playback 认这个
    d.name = (i->description && *i->description) ? i->description : i->name;
    w->list.push_back(std::move(d));
}

// 默认 sink 的名字只能从 server info 拿（这个 libpulse 版本没有
// pa_context_get_default_sink_name()；pa_server_info.default_sink_name 是老 API）。
void serverInfoCb(pa_context*, const pa_server_info* i, void* ud) {
    auto* w = static_cast<SinkWalk*>(ud);
    if (i && i->default_sink_name) w->default_name = i->default_sink_name;
    w->done = true;
    pa_threaded_mainloop_signal(w->ml, 0);
}

// 在一条已 READY 的 context 上跑两次内省：先 server info（默认 sink 名），再列 sink。
// 调用方**不得**持锁（内部自己 lock/wait）：回调跑在 mainloop 线程上，
// done/wait 必须配 lock——这是官方文档的线程模式。
std::vector<AudioDeviceInfo> walkSinks(pa_threaded_mainloop* ml, pa_context* ctx) {
    SinkWalk w;
    w.ml = ml;

    auto runOp = [&](pa_operation* op) {
        if (!op) return;
        // 服务器无响应时不能死等（pa_threaded_mainloop_wait 没有超时，故自设上界）
        int guard = 0;
        while (!w.done && pa_operation_get_state(op) == PA_OPERATION_RUNNING &&
               guard++ < 2000) {
            pa_threaded_mainloop_wait(ml);
        }
        pa_operation_unref(op);
    };

    w.done = false;
    pa_threaded_mainloop_lock(ml);
    runOp(pa_context_get_server_info(ctx, serverInfoCb, &w));
    pa_threaded_mainloop_unlock(ml);

    w.done = false;
    pa_threaded_mainloop_lock(ml);
    runOp(pa_context_get_sink_info_list(ctx, sinkInfoCb, &w));
    pa_threaded_mainloop_unlock(ml);

    if (!w.default_name.empty()) {
        for (auto& d : w.list) d.is_default = (d.id == w.default_name);
    } else if (!w.list.empty()) {
        // 拿不到 server info 时不猜默认：全标 false，宁可少一个星号也不要标错
        MNP_LOGW_ERR("Audio", "pulse.sink_info.unavailable action=skip_default_mark");
    }
    return w.list;
}

}  // namespace

std::vector<AudioDeviceInfo> PulseAudioBackend::enumerateOutputDevices() {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    return enumerateOutputDevicesLocked();
}

std::vector<AudioDeviceInfo> PulseAudioBackend::enumerateOutputDevicesLocked() {
    if (ctx_ && pa_context_get_state(ctx_) == PA_CONTEXT_READY) {
        return walkSinks(mainloop_, ctx_);
    }

    // 未 open 也能列举：临时起一条 mainloop + context（列设备不该要求先播东西）
    pa_threaded_mainloop* ml = pa_threaded_mainloop_new();
    if (!ml) return {};
    std::vector<AudioDeviceInfo> out;
    pa_context* c = pa_context_new(pa_threaded_mainloop_get_api(ml), "MyNextPlayer-probe");
    if (c) {
        if (pa_context_connect(c, nullptr, PA_CONTEXT_NOFLAGS, nullptr) == 0 &&
            pa_threaded_mainloop_start(ml) == 0) {
            int i = 0;
            for (; i < 200; i++) {
                pa_threaded_mainloop_lock(ml);
                pa_context_state_t st = pa_context_get_state(c);
                pa_threaded_mainloop_unlock(ml);
                if (st == PA_CONTEXT_READY || st == PA_CONTEXT_FAILED ||
                    st == PA_CONTEXT_TERMINATED) break;
                pa_msleep(10);
            }
            if (i < 200 && pa_context_get_state(c) == PA_CONTEXT_READY) {
                out = walkSinks(ml, c);
            }
        }
        pa_threaded_mainloop_stop(ml);
        pa_context_disconnect(c);
        pa_context_unref(c);
    }
    pa_threaded_mainloop_free(ml);
    return out;
}

PulseAudioBackend::PulseAudioBackend() = default;

PulseAudioBackend::~PulseAudioBackend() {
    close();
}

// ---- 静态桥：PulseAudio C 回调 -> 成员 ----
void PulseAudioBackend::contextStateCb(pa_context* c, void* userdata) {
    static_cast<PulseAudioBackend*>(userdata)->onContextState(c);
}

void PulseAudioBackend::streamStateCb(pa_stream* s, void* userdata) {
    static_cast<PulseAudioBackend*>(userdata)->onStreamState(s);
}

void PulseAudioBackend::streamWriteCb(pa_stream* s, size_t nbytes, void* userdata) {
    static_cast<PulseAudioBackend*>(userdata)->onStreamWrite(s, nbytes);
}

// ---- open：mainloop -> context -> stream，逐级等待就绪 ----
bool PulseAudioBackend::open(int sample_rate, int channels, int samples_per_buffer,
                             const std::string& device) {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    if (stream_ && !lost_.load(std::memory_order_relaxed)) return true;
    if (stream_) closeLocked();   // 失效的旧流：释放后重建
    lost_.store(false, std::memory_order_relaxed);
    loss_hr_.store(0, std::memory_order_relaxed);

    rate_ = sample_rate;
    channels_ = channels;

    mainloop_ = pa_threaded_mainloop_new();
    if (!mainloop_) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=mainloop_new");
        return false;
    }

    ctx_ = pa_context_new(pa_threaded_mainloop_get_api(mainloop_), "MyNextPlayer");
    if (!ctx_) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=context_new");
        closeLocked();
        return false;
    }
    pa_context_set_state_callback(ctx_, contextStateCb, this);

    if (pa_context_connect(ctx_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=context_connect err=%s",
                     pa_strerror(pa_context_errno(ctx_)));
        closeLocked();
        return false;
    }
    if (pa_threaded_mainloop_start(mainloop_) < 0) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=mainloop_start");
        closeLocked();   // mainloop_started_ 仍为 false：close 只 free、不 stop
        return false;
    }
    mainloop_started_ = true;

    pa_context_state_t cs = PA_CONTEXT_UNCONNECTED;
    for (int i = 0; i < 200; i++) {
        pa_threaded_mainloop_lock(mainloop_);
        cs = pa_context_get_state(ctx_);
        pa_threaded_mainloop_unlock(mainloop_);
        if (cs == PA_CONTEXT_READY || cs == PA_CONTEXT_FAILED ||
            cs == PA_CONTEXT_TERMINATED) break;
        pa_msleep(10);
    }
    if (cs != PA_CONTEXT_READY) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=context_ready state=%d err=%s",
                     (int)cs, pa_strerror(pa_context_errno(ctx_)));
        closeLocked();
        return false;
    }

    return createStream(sample_rate, channels, device);
}

// ---- 创建播放流（context 已就绪）----
bool PulseAudioBackend::createStream(int sample_rate, int channels,
                                     const std::string& device) {
    rate_ = sample_rate;
    channels_ = channels;

    pa_sample_spec spec{};
    spec.format   = PA_SAMPLE_S16LE;
    spec.rate     = static_cast<uint32_t>(sample_rate);
    spec.channels = static_cast<uint8_t>(channels);

    stream_ = pa_stream_new(ctx_, "playback", &spec, nullptr);
    if (!stream_) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=stream_new");
        closeLocked();
        return false;
    }
    pa_stream_set_state_callback(stream_, streamStateCb, this);
    pa_stream_set_write_callback(stream_, streamWriteCb, this);

    // 缓冲属性：tlength 目标缓冲（默认 40ms，低延迟 15ms）；其余交给 PA 推导
    pa_buffer_attr attr{};
    attr.maxlength = static_cast<uint32_t>(-1);
    attr.prebuf    = static_cast<uint32_t>(-1);
    attr.minreq    = static_cast<uint32_t>(-1);
    attr.fragsize  = static_cast<uint32_t>(-1);
    {
        const char* ll = mnp_env("MNP_LOWLAT");
        const double target_ms = (ll && strcmp(ll, "1") == 0) ? 15.0 : 40.0;
        const uint32_t frame_bytes = static_cast<uint32_t>(channels * 2);
        uint32_t tlen = static_cast<uint32_t>(sample_rate / 1000.0 * target_ms) * frame_bytes;
        attr.tlength = tlen < 1024 ? 1024 : tlen;
    }

    // 具名请求先在**本机 sink 列表**里解析（规则与 WASAPI 同一份纯函数：
    // id 全等优先，再友好名全等取第一个；刻意不做子串/前缀匹配）。
    // 解析不到就连默认 sink——**不能**把原始串直接丢给 pa_stream_connect_playback：
    // 那会连接失败→close→上层回落 SDL，用户只是选了个不存在的设备，
    // 却把整个后端从 pulse 换成 sdl（显式缓冲/低延迟控制一起没了），
    // 而 SDL 那边这个名字通常还真能用（它自己就有一条 "PulseAudio" 设备）。
    std::string sink_name;
    const char* dev = nullptr;
    if (!device.empty()) {
        std::vector<AudioDeviceInfo> sinks = enumerateOutputDevicesLocked();
        const int idx = resolveEndpointIndex(sinks, device);
        if (idx >= 0) {
            sink_name = sinks[idx].id;
            dev = sink_name.c_str();
        } else if (sinks.empty()) {
            // 列表都拿不到（服务器不配合/极老版本）：保持旧行为透传，失败由上层兜底
            MNP_LOGW_ERR("Audio", "pulse.sink_list.empty device=%s action=passthrough",
                         device.c_str());
            sink_name = device;
            dev = sink_name.c_str();
        } else {
            MNP_LOGW_ERR("Audio", "pulse.sink.unmatched device=%s sinks=%zu action=default_sink",
                         device.c_str(), sinks.size());
        }
    }
    if (pa_stream_connect_playback(stream_, dev, &attr,
                                   static_cast<pa_stream_flags>(
                                       PA_STREAM_ADJUST_LATENCY |
                                       PA_STREAM_INTERPOLATE_TIMING),
                                   nullptr, nullptr) < 0) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=stream_connect err=%s",
                     pa_strerror(pa_context_errno(ctx_)));
        closeLocked();
        return false;
    }

    pa_stream_state_t ss = PA_STREAM_UNCONNECTED;
    for (int i = 0; i < 200; i++) {
        pa_threaded_mainloop_lock(mainloop_);
        ss = pa_stream_get_state(stream_);
        pa_threaded_mainloop_unlock(mainloop_);
        if (ss == PA_STREAM_READY || ss == PA_STREAM_FAILED ||
            ss == PA_STREAM_TERMINATED) break;
        pa_msleep(10);
    }
    if (ss != PA_STREAM_READY) {
        MNP_LOGE_ERR("Audio", "pulse.open.failed step=stream_ready state=%d", (int)ss);
        closeLocked();
        return false;
    }

    {
        pa_threaded_mainloop_lock(mainloop_);
        const pa_buffer_attr* actual = pa_stream_get_buffer_attr(stream_);
        if (actual && actual->tlength > 0) {
            latency_ms_ = static_cast<int>(
                (static_cast<double>(actual->tlength) /
                 static_cast<double>(sample_rate * channels * 2)) * 1000.0);
        }
        pa_threaded_mainloop_unlock(mainloop_);
    }

    // dev 非空＝请求的名字在本机 sink 列表里解析成功并且真的连上了它；
    // 解析失败（或空请求）走默认 sink → usedDefaultDevice() 为真，上层据此如实清名。
    device_requested_named_ = (dev != nullptr);

    // 【Pulse 空闲挂起修复】常驻一条静音保活流，把 sink 钉在 running：
    // sink 空闲 5s 会被 module-suspend-on-idle 挂起，之后主流的 cork(0)+trigger
    // 永远不回调（实测：cork 2s/6s 恢复 5~16ms；cork 10s 后 6s 内 0 次；
    // 重建 context 在挂起的服务器上还要卡在 AUTHORIZING/CREATING 数秒）。
    // 保活流一直有数据 ⇒ sink 永不空闲，主流暂停/seek 的 cork/uncork 语义
    // 完全不变。失败只退回旧行为，不影响主流程。
    createKeepaliveStream(dev);

    MNP_LOGD_ERR("Audio", "opened(async): %d Hz, %dch, tlength~%dms, device=%s",
                 rate_, channels_, latency_ms_, dev ? dev : "(default)");
    return true;
}

bool PulseAudioBackend::createKeepaliveStream(const char* sink) {
    if (keepalive_) return true;
    if (!ctx_ || !mainloop_) return false;
    pa_sample_spec spec{};
    spec.format   = PA_SAMPLE_S16LE;
    spec.rate     = static_cast<uint32_t>(rate_ > 0 ? rate_ : 48000);
    spec.channels = static_cast<uint8_t>(channels_ > 0 ? channels_ : 2);
    keepalive_ = pa_stream_new(ctx_, "MyNextPlayer keepalive", &spec, nullptr);
    if (!keepalive_) {
        MNP_LOGW_ERR("Audio", "pulse.keepalive.failed step=stream_new");
        return false;
    }
    pa_stream_set_write_callback(keepalive_, keepaliveWriteCb, this);
    pa_buffer_attr attr{};
    attr.maxlength = static_cast<uint32_t>(-1);
    attr.prebuf    = 0;   // 不等待预缓冲，连上即 running
    attr.minreq    = static_cast<uint32_t>(-1);
    attr.fragsize  = static_cast<uint32_t>(-1);
    attr.tlength   = static_cast<uint32_t>(spec.rate / 1000 * 200) *
                     static_cast<uint32_t>(spec.channels) * 2;   // ~200ms
    if (pa_stream_connect_playback(keepalive_, sink, &attr, PA_STREAM_NOFLAGS,
                                   nullptr, nullptr) < 0) {
        MNP_LOGW_ERR("Audio", "pulse.keepalive.failed step=stream_connect err=%s",
                     pa_strerror(pa_context_errno(ctx_)));
        pa_stream_unref(keepalive_);
        keepalive_ = nullptr;
        return false;
    }
    for (int i = 0; i < 100; i++) {
        pa_threaded_mainloop_lock(mainloop_);
        pa_stream_state_t st = pa_stream_get_state(keepalive_);
        pa_threaded_mainloop_unlock(mainloop_);
        if (st == PA_STREAM_READY) {
            pa_threaded_mainloop_lock(mainloop_);
            pa_stream_trigger(keepalive_, nullptr, nullptr);
            pa_threaded_mainloop_unlock(mainloop_);
            MNP_LOGD_ERR("Audio", "keepalive stream up (sink=%s)",
                         sink ? sink : "(default)");
            return true;
        }
        if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) break;
        pa_msleep(10);
    }
    pa_threaded_mainloop_lock(mainloop_);
    pa_stream_disconnect(keepalive_);
    pa_stream_unref(keepalive_);
    keepalive_ = nullptr;
    pa_threaded_mainloop_unlock(mainloop_);
    MNP_LOGW_ERR("Audio", "pulse.keepalive.not_ready action=disabled");
    return false;
}

void PulseAudioBackend::keepaliveWriteCb(pa_stream* s, size_t nbytes, void* userdata) {
    (void)userdata;
    void* buf = nullptr;
    size_t writable = nbytes;
    if (pa_stream_begin_write(s, &buf, &writable) < 0 || !buf) return;
    memset(buf, 0, writable);
    pa_stream_write(s, buf, writable, nullptr, 0, PA_SEEK_RELATIVE);
}

// ---- 状态回调实现（就绪由 open 轮询；这里只报异常）----
void PulseAudioBackend::markDeviceLost(unsigned long hr, const char* what) {
    bool expected = false;
    if (lost_.compare_exchange_strong(expected, true)) {
        loss_hr_.store(hr, std::memory_order_relaxed);
        running_ = false;
        // CAS 守卫保证每次失效只打一条（同状态去重）；原因 what/hr 单列不合并。
        MNP_LOGE_ERR("Audio", "pulse.device.lost what=%s hr=0x%08lx action=fallback_wallclock",
                     what, hr);
    }
}

void PulseAudioBackend::onContextState(pa_context* c) {
    const pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_FAILED) {
        // 服务/端点失效：置故障，让管线回退墙钟并提示。
        // TERMINATED 是 close() 的正常收尾，不能当成故障（否则退出时误报）。
        markDeviceLost((unsigned long)pa_context_errno(c), "context");
    } else if (st == PA_CONTEXT_TERMINATED) {
        MNP_LOGD_ERR("Audio", "pulse.context.terminated");
    }
}

void PulseAudioBackend::onStreamState(pa_stream* s) {
    const pa_stream_state_t st = pa_stream_get_state(s);
    if (st == PA_STREAM_FAILED) {
        // 回调运行在 mainloop 线程且持有 mainloop 锁；禁止获取 api_mu_（锁序
        // 固定 api_mu_ → mainloop）。只用回调参数 s 取所属 context，避免读
        // 可能被 close() 并发清空的 ctx_。
        pa_context* c = pa_stream_get_context(s);
        markDeviceLost((unsigned long)(c ? pa_context_errno(c) : 0), "stream");
    } else if (st == PA_STREAM_TERMINATED) {
        MNP_LOGD_ERR("Audio", "pulse.stream.terminated");
    }
}

// ---- write 回调：设备要数据 -> fill() -> 交还（与 WASAPI GetBuffer 同构）----
void PulseAudioBackend::onStreamWrite(pa_stream* s, size_t nbytes) {
    // 【真机修复】**不按 running_ 门控**：PA 在 cork 状态下也会调用 write
    // 回调（#1 实测），此时若直接 return 不填数据，PA 会一直等下去——
    // 之后 cork(0)+trigger 也不再触发新一轮（实测 write cb 只有 #1）。
    // 正确语义：**被叫就填**；是否消费由 PA 的 cork 决定（cork=1 时 PA
    // 不会调用本回调），running_ 只作状态记录。
    static int s_write_calls = 0;
    // 【日志规则】write 回调约 94 次/秒，逐条打印会刷屏；按规则只报首次 +
    // 每 30s 一条摘要（带 suppressed）。这是 debug 取证，正常 info 级别不可见。
    static int s_write_suppressed = 0;
    static auto s_write_last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (++s_write_calls <= 3) {
        MNP_LOGD_ERR("Audio", "audio.write_cb state=begin n=%d nbytes=%zu running=%d",
                     s_write_calls, nbytes, (int)running_);
    } else if (now - s_write_last >= std::chrono::seconds(30)) {
        MNP_LOGD_ERR("Audio",
                     "audio.write_cb state=summary calls=%d suppressed=%d "
                     "nbytes=%zu running=%d",
                     s_write_calls, s_write_suppressed, nbytes, (int)running_);
        s_write_last = now;
        s_write_suppressed = 0;
    } else {
        ++s_write_suppressed;
    }

    void* buf = nullptr;
    size_t writable = nbytes;
    if (pa_stream_begin_write(s, &buf, &writable) < 0 || !buf) return;

    const int len = static_cast<int>(writable);
    // 测试钩子：第 30 次 write 伪造端点失效（不需要真拔设备）。
    // 每次 write 实时读取（旧实现首次读到 0 就永久缓存 0，
    // 进程中途注入环境的单测无法生效；门禁本来就是进程启动时设置，语义不变）。
    const bool fake_lost = [] {
        const char* e = mnp_env("MNP_FAKE_AUDIO_LOST");
        return e && e[0] && e[0] != '0';
    }();
    static int fake_n = 0;
    if (fake_lost && !lost_.load(std::memory_order_relaxed) && ++fake_n == 30) {
        MNP_LOGD_ERR("Audio", "pulse.fake.device_invalidated test=1");
        markDeviceLost(0x88890004UL, "fake");
    }
    if (lost_.load(std::memory_order_relaxed)) {
        // 端点已失效：不再从队列取声音（避免继续播放旧位置），填静音等上层处置。
        memset(buf, 0, static_cast<size_t>(len));
    } else if (fill_) {
        const int filled = fill_(static_cast<uint8_t*>(buf), len);
        if (filled < len) {
            memset(static_cast<uint8_t*>(buf) + filled, 0,
                   static_cast<size_t>(len - filled));
        }
    } else {
        memset(buf, 0, static_cast<size_t>(len));
    }
    // 交还这段数据；offset=-1 = 顺序追加
    if (pa_stream_write(s, buf, static_cast<size_t>(len), nullptr,
                        static_cast<int64_t>(0), PA_SEEK_RELATIVE) < 0) {
        pa_context* c = pa_stream_get_context(s);
        markDeviceLost((unsigned long)(c ? pa_context_errno(c) : 0), "write");
    }
    // 请求 timing 更新：pa_stream_get_latency 需要 timing info，而
    // libpulse 不主动周期推送（实测恒返回 -PA_ERR_NODATA，padding 校正
    // 完全失效）。写入回调本来就在 mainloop 线程，顺路请求一次（开销≈
    // 一次 RTT 的 control 消息，与写频率同量级）。mpv ao_pulse 同款做法。
    pa_stream_update_timing_info(s, nullptr, nullptr);
}

// ---- start/stop：cork（暂停设备取数，不断流不重建）----
void PulseAudioBackend::start() {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    if (!stream_ || running_ || lost_.load(std::memory_order_relaxed)) return;
    pa_threaded_mainloop_lock(mainloop_);
    pa_stream_cork(stream_, 0, nullptr, nullptr);
    // 【真机修复】cork(0) 后**必须 trigger**：PA 不会自动重新请求数据
    // （实测只触发过一次 write 回调，之后 uncork 也不再来）——pa_stream_trigger
    // 立即产生一次写请求，把流拉活（mpv ao_pulse 同款做法）
    pa_stream_trigger(stream_, nullptr, nullptr);
    pa_stream_state_t st = pa_stream_get_state(stream_);
    int corked = pa_stream_is_corked(stream_);
    pa_threaded_mainloop_unlock(mainloop_);
    MNP_LOGD_ERR("Audio", "start(): cork(0)+trigger done, state=%d corked=%d",
                 (int)st, corked);
    running_ = true;
}

void PulseAudioBackend::stop() {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    if (!stream_ || !running_) return;
    running_ = false;
    pa_threaded_mainloop_lock(mainloop_);
    // 【暂停/恢复统一语义】暂停只 cork、不 flush：flush 会丢掉已排队尚未播出
    // 的样本，恢复时只能从更早的位置重新取数（实测前跳 0.11~0.21s），
    // 与 Windows "Stop 保留缓冲"语义不一致。cork 保留队列，恢复后原样续播。
    // seek 的丢弃语义由 flushDevice() 单独调用，不受影响。
    pa_stream_cork(stream_, 1, nullptr, nullptr);
    pa_threaded_mainloop_unlock(mainloop_);
}

void PulseAudioBackend::flush() {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    if (!stream_ || !mainloop_) return;
    // stop() 在已停（running_=false）时会早退而不 flush；seek 需要无条件
    // 丢弃流里排队未播的数据，所以单独再 flush 一次（重复调用无副作用）。
    pa_threaded_mainloop_lock(mainloop_);
    pa_stream_flush(stream_, nullptr, nullptr);
    pa_threaded_mainloop_unlock(mainloop_);
}

void PulseAudioBackend::close() {
    std::unique_lock<std::shared_mutex> lk(api_mu_);
    closeLocked();
}

void PulseAudioBackend::closeLocked() {
    // 等所有在途 outputPaddingSeconds 读者用完快照指针，再释放 mainloop/stream；
    // 读者登记后已释放 api_mu_，故不会与这里的独占锁形成互等。
    {
        std::unique_lock<std::mutex> rlk(readers_mu_);
        readers_cv_.wait(rlk, [this] { return padding_readers_ == 0; });
    }
    if (mainloop_) {
        if (mainloop_started_) {
            pa_threaded_mainloop_lock(mainloop_);
            if (stream_) {
                pa_stream_disconnect(stream_);
                pa_stream_unref(stream_);
                stream_ = nullptr;
            }
            if (keepalive_) {
                pa_stream_disconnect(keepalive_);
                pa_stream_unref(keepalive_);
                keepalive_ = nullptr;
            }
            if (ctx_) {
                pa_context_disconnect(ctx_);
                pa_context_unref(ctx_);
                ctx_ = nullptr;
            }
            pa_threaded_mainloop_unlock(mainloop_);
            pa_threaded_mainloop_stop(mainloop_);
        } else {
            // 未启动的 loop 不能 stop（部分版本会断言/等条件变量）。此路径上
            // 不可能有 stream（stream 只在 context READY 后创建，而 READY 依赖
            // loop 已启动）；context 可能已创建但未连上，只做 unref 回收。
            if (ctx_) {
                pa_context_unref(ctx_);
                ctx_ = nullptr;
            }
        }
        pa_threaded_mainloop_free(mainloop_);
        mainloop_ = nullptr;
    }
    mainloop_started_ = false;
    running_ = false;
    rate_ = 0;
    channels_ = 0;
    latency_ms_ = 0;
}

// 【复审修复】设备端缓冲时长：delivered - padding = 耳朵正在听的位置。
// 旧实现没覆写 ⇒ 基类返回 0，Linux 音频时钟恒超前一个 tlength（~40ms）。
// 加 EMA 平滑：pa_stream_get_latency 的读数随每个写入
// 周期在 0..tlength 之间锯齿（i_audio_system.h 契约要求实现方自己平滑，
// "锯齿直接进时钟会让调度器拿着一抖一抖的差值做决定"）。α=0.25 下残差
// 约 ±0.05×tlength（tlength~200ms 时 ±10ms，低于唇音同步感知阈值 45ms），
// 收敛时间 ~4 个采样点。这也是 paddingAware 时钟能在 Linux 默认开启的
// 前提（AudioOutput 的 MNP_AUDIO_CLOCK_PADDING）。
double PulseAudioBackend::outputPaddingSeconds() const {
    pa_stream* stream = nullptr;
    pa_threaded_mainloop* mainloop = nullptr;
    {
        std::shared_lock<std::shared_mutex> lk(api_mu_);
        if (!stream_ || !mainloop_ || lost_.load(std::memory_order_relaxed)) {
            return 0.0;
        }
        stream = stream_;
        mainloop = mainloop_;
        std::lock_guard<std::mutex> rlk(readers_mu_);
        ++padding_readers_;
    }
    // 已释放 api_mu_：这里等 mainloop 回调结束不会堵住其它时钟查询线程；
    // closeLocked 在独占锁下等 padding_readers_ 归零，快照指针在此期间有效。
    const auto release_reader = [this] {
        std::lock_guard<std::mutex> rlk(readers_mu_);
        if (--padding_readers_ == 0) readers_cv_.notify_all();
    };
    pa_threaded_mainloop_lock(mainloop);
    pa_usec_t usec = 0;
    int neg = 0;
    const int rc = pa_stream_get_latency(stream, &usec, &neg);
    pa_threaded_mainloop_unlock(mainloop);
    release_reader();
    if (rc != 0 || neg) {
        // 【取证】padms 恒 0 的现场：读数失败原因取证（默认关，MNP_SYNCDBG=1）
        static std::atomic<int> s_pad_diag{0};
        const char* dbg = mnp_env("MNP_SYNCDBG");
        if (dbg && dbg[0] == '1' && s_pad_diag.fetch_add(1) < 5) {
            MNP_LOGD_ERR("Audio", "pulse.pad.read_failed rc=%d neg=%d usec=%u ema=%.3f",
                         rc, neg, (unsigned)usec,
                         pad_ema_.load(std::memory_order_relaxed));
        }
        return pad_ema_.load(std::memory_order_relaxed);   // 读数失败沿用平滑值
    }
    const double sample = static_cast<double>(usec) / 1000000.0;
    // EMA：跨线程读（渲染线程取时钟）与这里写（音频/取数线程）并发 ⇒ 原子。
    double prev = pad_ema_.load(std::memory_order_relaxed);
    double next;
    do {
        prev = pad_ema_.load(std::memory_order_relaxed);
        next = prev + (sample - prev) * 0.25;
    } while (!pad_ema_.compare_exchange_weak(prev, next,
                                             std::memory_order_relaxed));
    return next;
}

bool PulseAudioBackend::isOpen() const {
    std::shared_lock<std::shared_mutex> lk(api_mu_);
    return stream_ != nullptr && !lost_.load(std::memory_order_relaxed);
}

int PulseAudioBackend::actualSampleRate() const {
    std::shared_lock<std::shared_mutex> lk(api_mu_);
    return rate_;
}

int PulseAudioBackend::actualChannels() const {
    std::shared_lock<std::shared_mutex> lk(api_mu_);
    return channels_;
}

int PulseAudioBackend::latencyMs() const {
    std::shared_lock<std::shared_mutex> lk(api_mu_);
    return latency_ms_;
}

bool PulseAudioBackend::usedDefaultDevice() const {
    std::shared_lock<std::shared_mutex> lk(api_mu_);
    return !device_requested_named_;
}

}  // namespace audio
}  // namespace jishi

#endif  // !_WIN32
