// =====================================================================
// WasapiAudioBackend 实现（Windows 原生音频）
// 共享模式 + 事件驱动；内部渲染线程把 WASAPI 的"拉取模型"适配成
// IAudioSystem 统一的 fill 回调语义。
// =====================================================================

#ifdef _WIN32

#include "audio/wasapi_audio_backend.h"
#include "core/audio/wasapi_devices.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "util/thread_factory.h"
#include "audio/audio_device_resolve.h"   // 端点匹配规则（纯函数，可单测）

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// WASAPI 的 CLSID/IID 由 SDK 提供（mmdeviceapi.h / audioclient.h）
#ifndef MNP_SAFE_RELEASE
#define MNP_SAFE_RELEASE(p) do { if (p) { (p)->Release(); (p) = nullptr; } } while (0)
#endif

namespace jishi {
namespace audio {

struct WasapiAudioBackend::Impl {
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice*           device     = nullptr;
    IAudioClient*        client     = nullptr;
    IAudioRenderClient*  render     = nullptr;
    IAudioClock*         clock      = nullptr;   // 设备播放位置
    IAudioClock2*        clock2     = nullptr;   // sample 级设备位置（Win8+）
    IMMNotificationClient* notify = nullptr;
    HANDLE               event      = nullptr;      // 缓冲就绪事件
    std::atomic<UINT32>  buffer_frames{0};         // 设备缓冲（帧）；查询线程可并发读
    DWORD                com_init_tid = 0;          // 首次成功 Init 所在线程（COM 套间是每线程状态）
    int                  com_init_count = 0;        // 本对象自己成功 Init 的次数

    // COM 套间记账（Impl 成员：Impl 是 private 嵌套类型，文件级函数无权命名）。
    // 只认"本对象自己成功 Init 的次数 + init 所在线程"。RPC_E_CHANGED_MODE 的
    // 语义是"线程已被别的组件以其他模式初始化、本次**没有增加引用计数**"——
    // 把它记进来，close() 就会 CoUninitialize 减掉宿主（SDL 的 STA）的计数，
    // 把套间拆掉；因此一律不计、不 Uninit。
    void comRefInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            if (com_init_count == 0) com_init_tid = ::GetCurrentThreadId();
            ++com_init_count;
        }
    }

    // 只在当初 init 的线程上按实际次数配对释放。跨线程 CoUninitialize 减的
    // 是别人的计数（或直接无效）：跳过并保留记账，让泄漏可见，而不是静默
    // 拆掉宿主套间。本后端约定 open/close 同线程。
    void comRefUninit() {
        if (com_init_count <= 0) return;
        DWORD tid = ::GetCurrentThreadId();
        // 测试钩子：MNP_FAKE_COM_CROSS_THREAD=1 模拟 close() 落在别的线程，
        // 复现"跨线程减计数"告警路径（验证告警本身，不减真计数）。
        if (const char* s = mnp_env("MNP_FAKE_COM_CROSS_THREAD"); s && s[0] && s[0] != '0') {
            tid += 1;
        }
        if (tid != com_init_tid) {
            MNP_LOGW_ERR("Audio", "wasapi.com.uninit_cross_thread tid=%lu init_tid=%lu "
                         "count=%d action=skip_uninit",
                         (unsigned long)tid, (unsigned long)com_init_tid,
                         com_init_count);
            return;
        }
        for (int i = 0; i < com_init_count; ++i) CoUninitialize();
        com_init_count = 0;
        com_init_tid = 0;
    }
};

WasapiAudioBackend::WasapiAudioBackend() : impl_(new Impl()) {}

WasapiAudioBackend::~WasapiAudioBackend() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool WasapiAudioBackend::open(int sample_rate, int channels, int samples_per_buffer,
                              const std::string& device) {
    if (initialized_) return true;
    // 新设备对象从干净状态开始；失效状态只由渲染线程置位。
    lost_.store(false, std::memory_order_relaxed);
    loss_hr_.store(0, std::memory_order_relaxed);

    impl_->comRefInit();

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&impl_->enumerator));
    if (FAILED(hr) || !impl_->enumerator) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=com_create hr=0x%08lx",
                     (unsigned long)hr);
        close();   // 已 CoInitialize：必须配对 CoUninitialize
        return false;
    }

    // 具名端点解析（以前这里是 (void)device 静默忽略，等于对上撒谎）。
    // 匹配规则集中在 jishi::audio::resolveEndpointIndex()（纯函数，合成列表单测覆盖）：
    // id 不分大小写全等优先，其次友好名全等取第一个，都不中则回退默认端点。
    //
    // 【不直接拿请求串喂 GetDevice】先前它先当 id 试一次，风险是"任意字符串"能命中
    // **非活动 / 非渲染**的端点（例如把麦克风 id 传进来也会 Activate 成功），
    // 声音就静默跑到错设备上。现在一律只在**自己枚举出来的活动渲染端点**里取 id，
    // 匹配不到就明确回退默认并打日志。
    bool resolved = false;
    if (!device.empty()) {
        const auto devs = enumerateOutputDevices();
        const int idx = resolveEndpointIndex(devs, device);
        if (idx >= 0) {
            const std::wstring did = wasapiUtf8ToWide(devs[idx].id);
            if (SUCCEEDED(impl_->enumerator->GetDevice(did.c_str(), &impl_->device)) &&
                impl_->device) {
                resolved = true;
                MNP_LOGD_ERR("Audio", "wasapi.endpoint.resolved idx=%d name=%s id=%s",
                             idx, devs[idx].name.c_str(), devs[idx].id.c_str());
            }
        }
        if (!resolved) {
            MNP_LOGW_ERR("Audio", "wasapi.endpoint.unmatched device=%s action=fallback_default",
                         device.c_str());
        }
    }

    if (!resolved) {
        hr = impl_->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &impl_->device);
        if (FAILED(hr) || !impl_->device) {
            MNP_LOGE_ERR("Audio", "wasapi.open.failed step=default_endpoint hr=0x%08lx",
                         (unsigned long)hr);
            close();   // enumerator 已持有：逐项释放，避免端点自愈轮次累积
            return false;
        }
    }
    used_default_.store(!resolved, std::memory_order_relaxed);

    // 测试钩子：MNP_FAKE_ACTIVATE_FAIL=1 强制 Activate 失败，用于验证
    // "enumerator/device 已持有、client 未创建"这条失败路径的资源回收。
    static const bool fake_activate_fail = [] {
        const char* s = mnp_env("MNP_FAKE_ACTIVATE_FAIL");
        return s && s[0] && s[0] != '0';
    }();
    if (fake_activate_fail) {
        hr = E_FAIL;
        impl_->client = nullptr;
    } else {
        hr = impl_->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(&impl_->client));
    }
    if (FAILED(hr) || !impl_->client) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=activate hr=0x%08lx",
                     (unsigned long)hr);
        close();   // device/enumerator 已持有：逐项释放
        return false;
    }

    // 期望格式：48kHz / 16-bit PCM / N 声道。
    // AUTOCONVERTPCM + SRC_DEFAULT_QUALITY：与设备混音格式不一致时
    // 由 WASAPI 自动转换（共享模式下没有这个标志则 Initialize 会失败）。
    WAVEFORMATEX fmt{};
    fmt.wFormatTag      = WAVE_FORMAT_PCM;
    fmt.nChannels       = static_cast<WORD>(channels);
    fmt.nSamplesPerSec  = static_cast<DWORD>(sample_rate);
    fmt.wBitsPerSample  = 16;
    fmt.nBlockAlign     = static_cast<WORD>(fmt.nChannels * fmt.wBitsPerSample / 8);
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
    fmt.cbSize          = 0;

    DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                         AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    // 缓冲时长：按请求的 samples_per_buffer（帧）换算 REFERENCE_TIME（100ns）。
    // 【复审修复】旧实现恒传 0/0 ⇒ MNP_LOWLAT=512 在 Windows 完全无效，
    // 日志里的 req 只是自报。请求过短时 Initialize 可能失败，回退默认。
    REFERENCE_TIME hns_buf = 0;
    if (samples_per_buffer > 0 && sample_rate > 0) {
        hns_buf = (REFERENCE_TIME)((double)samples_per_buffer * 10000000.0 /
                                   (double)sample_rate);
    }
    // 测试钩子：伪造 Initialize 失败（默认关），不走真实 IAudioClient。
    if (const char* fi = mnp_env("MNP_FAKE_WASAPI_INIT_FAIL"); fi && fi[0] && fi[0] != '0') {
        hr = E_FAIL;
    } else {
        hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                       hns_buf, 0, &fmt, nullptr);
        if (FAILED(hr) && hns_buf > 0) {
            MNP_LOGW_ERR("Audio", "wasapi.init.retry hns_buf=%lld hr=0x%08lx action=default_buffer",
                         (long long)hns_buf, (unsigned long)hr);
            hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                           0, 0, &fmt, nullptr);
        }
    }
    if (FAILED(hr)) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=initialize hr=0x%08lx action=fallback_sdl",
                     (unsigned long)hr);
        close();   // client/device/enumerator 均需释放
        return false;
    }

    impl_->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // 测试钩子：伪造事件句柄创建失败（默认关）。
    if (const char* fe = mnp_env("MNP_FAKE_WASAPI_EVENT_FAIL"); fe && fe[0] && fe[0] != '0') {
        if (impl_->event) CloseHandle(impl_->event);
        impl_->event = nullptr;
    }
    if (!impl_->event) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=create_event");
        close();
        return false;
    }
    // 测试钩子：伪造 SetEventHandle 失败（默认关）。
    if (const char* fs = mnp_env("MNP_FAKE_WASAPI_EVENTHANDLE_FAIL"); fs && fs[0] && fs[0] != '0') {
        hr = E_FAIL;
    } else {
        hr = impl_->client->SetEventHandle(impl_->event);
    }
    if (FAILED(hr)) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=set_event_handle hr=0x%08lx",
                     (unsigned long)hr);
        close();   // 事件句柄也由 close 统一回收
        return false;
    }

    UINT32 buffer_frames = 0;
    hr = impl_->client->GetBufferSize(&buffer_frames);
    if (FAILED(hr)) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=get_buffer_size hr=0x%08lx",
                     (unsigned long)hr);
        close();
        return false;
    }
    impl_->buffer_frames.store(buffer_frames, std::memory_order_relaxed);

    hr = impl_->client->GetService(__uuidof(IAudioRenderClient),
                                   reinterpret_cast<void**>(&impl_->render));
    if (FAILED(hr) || !impl_->render) {
        MNP_LOGE_ERR("Audio", "wasapi.open.failed step=get_service iface=render hr=0x%08lx",
                     (unsigned long)hr);
        close();
        return false;
    }

    // 设备播放位置（耳朵正在听第几秒）。拿不到不影响播放：
    // AudioOutput 会退回 delivered 口径（旧行为）。优先 IAudioClock2（sample 级），
    // 老系统/驱动只有 IAudioClock 时用它（可能按缓冲周期跳）。
    hr = impl_->client->GetService(__uuidof(IAudioClock),
                                   reinterpret_cast<void**>(&impl_->clock));
    if (SUCCEEDED(hr) && impl_->clock) {
        if (FAILED(impl_->clock->QueryInterface(__uuidof(IAudioClock2),
                                                reinterpret_cast<void**>(&impl_->clock2)))) {
            impl_->clock2 = nullptr;
        }
    } else {
        impl_->clock = nullptr;
        impl_->clock2 = nullptr;
        MNP_LOGW_ERR("Audio", "wasapi.audio_clock.unavailable fallback=delivered");
    }

    // IAudioClock::GetPosition 的固件换算分母：只用于 c1 降级分支。
    clock_freq_.store(0, std::memory_order_relaxed);
    if (impl_->clock) {
        UINT64 freq = 0;
        if (SUCCEEDED(impl_->clock->GetFrequency(&freq)) && freq > 0) {
            clock_freq_.store(static_cast<unsigned long long>(freq),
                              std::memory_order_relaxed);
        }
    }

    // 位置时钟分母取设备混音采样率：优先 Initialize 后回读的 MixFormat；
    // 位置计数按引擎采样帧步进（48k 混音设备上恒 48000/s），与流请求采样率解耦。
    position_rate_.store(static_cast<unsigned long long>(
                             sample_rate > 0 ? sample_rate : 1),
                         std::memory_order_relaxed);
    if (impl_->client) {
        WAVEFORMATEX* mix_fmt = nullptr;
        if (SUCCEEDED(impl_->client->GetMixFormat(&mix_fmt)) && mix_fmt) {
            if (mix_fmt->nSamplesPerSec > 0) {
                position_rate_.store(
                    static_cast<unsigned long long>(mix_fmt->nSamplesPerSec),
                    std::memory_order_relaxed);
            }
            CoTaskMemFree(mix_fmt);
        }
    }

    actual_rate_.store(sample_rate, std::memory_order_relaxed);
    actual_channels_.store(channels, std::memory_order_relaxed);
    bytes_per_sample_.store(2, std::memory_order_relaxed);  // 16-bit PCM（见上方 fmt）
    samples_per_buffer_.store(samples_per_buffer > 0 ? samples_per_buffer
                                                      : static_cast<int>(buffer_frames),
                              std::memory_order_relaxed);
    initialized_.store(true, std::memory_order_release);

    // 【复检·端点自愈】注册默认端点变化监听（失败不致命：管线层还有
    // deviceLost 轮询 + 指数退避恢复兜底，这里只是"立即感知"的加速器）
    // 重复 open 防护：先反注册并释放旧监听。正常链路是 close→open
    // 配对不会走到；但若 open 未配对 close，直接 new 会覆盖旧指针——旧 COM 对象
    // 泄漏、enumerator 仍持旧指针，之后 close() 的 Unregister 再也够不到新对象。
    {
        std::lock_guard<std::mutex> lk(com_mu_);
        if (impl_->notify) {
            unregisterDefaultDeviceNotify(impl_->enumerator, impl_->notify);
            impl_->notify->Release();
            impl_->notify = nullptr;
        }
        impl_->notify = createDefaultDeviceNotify();
        hr = registerDefaultDeviceNotify(impl_->enumerator, impl_->notify);
        if (FAILED(hr)) {
            impl_->notify->Release();
            impl_->notify = nullptr;
        }
    }
    if (FAILED(hr)) {
        MNP_LOGW_ERR("Audio", "wasapi.notify.register_failed hr=0x%08lx fallback=polling",
                     (unsigned long)hr);
    }
    default_changed_.store(false, std::memory_order_relaxed);

    MNP_LOGD_ERR("Audio",
                 "opened: %d Hz, %dch, devbuf=%u frames, "
                 "req=%d samples, backend=%s",
                 actual_rate_.load(std::memory_order_relaxed),
                 actual_channels_.load(std::memory_order_relaxed),
                 buffer_frames,
                 samples_per_buffer_.load(std::memory_order_relaxed), name());
    return true;
}

void WasapiAudioBackend::markDeviceLost(unsigned long hr, const char* what) {
    bool expected = false;
    if (lost_.compare_exchange_strong(expected, true)) {
        loss_hr_.store(hr, std::memory_order_relaxed);
        // CAS 守卫保证每次失效只打一条（同状态去重）；原因 what/hr 单列不合并。
        MNP_LOGE_ERR("Audio", "wasapi.device.lost what=%s hr=0x%08lx action=fallback_wallclock",
                     what, hr);
    }
    running_ = false;
}

void WasapiAudioBackend::renderLoop() {
    // 渲染线程：WASAPI 要求每个使用 COM 的线程自行初始化。
    // 只有本线程自己成功初始化（S_OK/S_FALSE）才在退出时配对 CoUninitialize；
    // RPC_E_CHANGED_MODE 表示套间已被别的组件以其他模式占用、本次未增计数，
    // 此时 Uninit 会减掉别人的计数（拆掉宿主套间），必须跳过。
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(com_hr);

    const UINT32 frame_bytes = static_cast<UINT32>(
        actual_channels_.load(std::memory_order_relaxed) *
        bytes_per_sample_.load(std::memory_order_relaxed));
    // 测试钩子：第 30 个缓冲伪造 AUDCLNT_E_DEVICE_INVALIDATED。
    // 改为每次 renderLoop 启动时读取（非 static）：
    // 测试可以在进程中途注入环境而不必重开进程；生产环境变量本就固定，语义不变。
    const bool fake_loss = [] {
        const char* s = mnp_env("MNP_FAKE_AUDIO_LOST");
        return s && s[0] && s[0] != '0';
    }();
    // 自愈门禁要验证"丢失一次 → 重开 → 后续健康"，
    // 若按实例计数，重开后的新实例会再次在第 30 个缓冲丢失（自愈退化成死循环）。
    // MNP_FAKE_AUDIO_LOST_ONCE=1 时改进程级 atomic 计数，只注入一次。
    const bool fake_loss_once = [] {
        const char* s = mnp_env("MNP_FAKE_AUDIO_LOST_ONCE");
        return s && s[0] && s[0] != '0';
    }();
    static std::atomic<int> fake_loss_global{0};
    // 计数改实例成员 fake_loss_count_：函数级 static 在设备重开后
    // 不重置（第二个会话要么直接触发要么永不触发），语义漂移
    // 默认端点变化通知注入（只触发一次，理由同上）
    const bool fake_default = [] {
        const char* s = mnp_env("MNP_FAKE_DEFAULT_DEV_CHANGE");
        return s && s[0] && s[0] != '0';
    }();
    static std::atomic<int> fake_default_global{0};

    while (running_) {
        DWORD wait = WaitForSingleObject(impl_->event, 200);
        if (wait == WAIT_FAILED) {
            markDeviceLost((unsigned long)GetLastError(), "WaitForSingleObject");
            break;
        }
        if (wait != WAIT_OBJECT_0) continue;   // 超时 → 复查 running_
        if (!running_) break;

        if (fake_loss) {
            const bool fire = fake_loss_once
                                  ? (fake_loss_global.fetch_add(1) == 29)
                                  : (++fake_loss_count_ == 30);
            if (fire) {
                MNP_LOGD_ERR("Audio", "wasapi.fake.device_invalidated test=1");
                markDeviceLost(0x88890004UL, "fake");
                break;
            }
        }
        if (fake_default && fake_default_global.fetch_add(1) == 29) {
            MNP_LOGD_ERR("Audio", "wasapi.fake.default_changed test=1");
            default_changed_.store(true, std::memory_order_relaxed);
        }

        UINT32 padding = 0;
        HRESULT hr = impl_->client->GetCurrentPadding(&padding);
        if (FAILED(hr)) {
            // 这里此前是 continue：端点失效后事件仍可能 signaled ⇒ 空转烧核，
            // 而且音频永远静默。现在记录并退出渲染线程，由上层回退墙钟/提示。
            markDeviceLost((unsigned long)hr, "GetCurrentPadding");
            break;
        }
        // padding＝还在设备里没播出的帧数。它在一个回调周期内从 0 爬到缓冲满、
        // 再被一次 GetBuffer 抽走 ⇒ 天生锯齿。直接进时钟等于把锯齿喂给调度器（它拿这个
        // 差值决定"再睡多久/要不要丢帧"），所以这里先做一阶低通：α=0.1 在 10ms 周期上
        // τ≈100ms——远大于一个周期（滤得掉锯齿），又远小于一个内容帧（不会把真实漂移抹平）。
        {
            const double e = pad_ema_.load(std::memory_order_relaxed);
            const int rate = actual_rate_.load(std::memory_order_relaxed);
            const double p = (rate > 0) ? (double)padding / (double)rate : 0.0;
            pad_ema_.store(e + 0.1 * (p - e), std::memory_order_relaxed);
        }
        const UINT32 dev_frames = impl_->buffer_frames.load(std::memory_order_relaxed);
        UINT32 avail = dev_frames > padding ? dev_frames - padding : 0;
        if (avail == 0) continue;

        BYTE* data = nullptr;
        hr = impl_->render->GetBuffer(avail, &data);
        if (FAILED(hr) || !data) {
            markDeviceLost(FAILED(hr) ? (unsigned long)hr : 0x80004005UL, "GetBuffer");
            break;
        }

        const int bytes = static_cast<int>(avail) * static_cast<int>(frame_bytes);
        if (fill_) {
            int filled = fill_(data, bytes);
            // 不足部分补静音（与 SDL 路径语义一致：欠数播静音）
            if (filled < bytes) {
                memset(data + filled, 0, static_cast<size_t>(bytes - filled));
            }
        } else {
            memset(data, 0, static_cast<size_t>(bytes));
        }
        hr = impl_->render->ReleaseBuffer(avail, 0);
        if (FAILED(hr)) {
            markDeviceLost((unsigned long)hr, "ReleaseBuffer");
            break;
        }
    }

    // 仅配对本线程自己成功初始化的那次；CHANGED_MODE/失败路径不动别人的计数。
    if (com_owned) CoUninitialize();
}

void WasapiAudioBackend::shutdownRenderThread() {
    // 整段串行：joinable() 与 join() 之间不能被另一条线程插进来
    // （两条线程同时 join 同一个 std::thread ⇒ 后到的抛 errc::no_such_process ⇒ abort）
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    running_ = false;
    // 【暂停/恢复统一语义】renderLoop 平时阻塞在 WaitForSingleObject(200ms)，
    // 不唤醒就要等超时才 join，设备在这段时间继续出声（实测暂停尾巴
    // 0.3~0.5s）。SetEvent 让它立刻复查 running_ 退出，stop 侧随后立即
    // IAudioClient::Stop，暂停点才真正落在用户按键时刻。
    if (impl_ && impl_->event) {
        SetEvent(impl_->event);
    }
    if (render_thread_.joinable()) {
        render_thread_.join();
    }
}

void WasapiAudioBackend::start() {
    // 与 shutdownRenderThread 互斥：start 里的"建线程"和 stop 里的"join"
    // 必须串行，否则可能 join 到一个刚被替换掉的 thread 对象上。
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    if (!initialized_ || !impl_ || !impl_->client) return;
    if (running_) return;
    if (FAILED(impl_->client->Start())) {
        MNP_LOGE_ERR("Audio", "wasapi.start.failed");
        return;
    }
    running_ = true;
    render_thread_ = util::ThreadFactory::create(&WasapiAudioBackend::renderLoop, this);
}

void WasapiAudioBackend::stop() {
    // Stop 必须与 start() 的 Start() 串行。此前
    // shutdownRenderThread 一返回就释放了 thread_mu_，Stop 在锁外执行，
    // 门控释放线程可在 Stop 与 Reset 之间把流重新 Start ⇒ Reset 报
    // AUDCLNT_E_NOT_STOPPED (0x88890005) 并留下不一致的设备状态。
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    if (!initialized_ || !impl_) return;
    shutdownRenderThread();
    if (impl_->client) {
        impl_->client->Stop();
    }
}

void WasapiAudioBackend::flush() {
    // 与 start()/stop() 同一把锁：Reset 的前置条件"流已停止"必须
    // 在持有锁的临界区里成立，否则并发 Start 会让 Reset 失败。
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    if (!initialized_ || !impl_ || !impl_->client) return;
    // 调用方（AudioOutput::flushDevice）已先 stop：渲染线程已 join、
    // IAudioClient 已 Stop。Reset 丢弃设备里未播的旧样本并把位置归零。
    // 注入并发窗口：MNP_FAKE_RESET_NOT_STOPPED=1 时首次 Reset
    // 返回 0x88890005，用来验证 Stop→Reset 兜底路径（不需要真复现竞态）。
    const bool fake_reset = [] {
        const char* s = mnp_env("MNP_FAKE_RESET_NOT_STOPPED");
        return s && s[0] && s[0] != '0';
    }();
    HRESULT hr;
    if (fake_reset && !fake_reset_done_) {
        fake_reset_done_ = true;
        hr = static_cast<HRESULT>(0x88890005L);
        MNP_LOGD_ERR("Audio", "wasapi.fake.reset_not_stopped test=1");
    } else {
        hr = impl_->client->Reset();
    }
    // 0x88890005 = AUDCLNT_E_NOT_STOPPED：Reset 要求流处于 stopped。
    // 兜底补一次 Stop 再 Reset（并发窗口内被别处 Start 过的情况）。
    if (hr == static_cast<HRESULT>(0x88890005L)) {
        impl_->client->Stop();
        hr = impl_->client->Reset();
        if (SUCCEEDED(hr)) {
            MNP_LOGI_ERR("Audio", "wasapi.reset.recovered action=stop_then_reset");
        }
    }
    if (FAILED(hr)) {
        MNP_LOGE_ERR("Audio", "wasapi.reset.failed hr=0x%08lx",
                     (unsigned long)hr);
        // 置端点失效：isOpen() 变 false，AudioOutput::start() 下一次
        // 会走 openDevice() 重新建 client（不再拿失效设备当时钟/消费者）。
        markDeviceLost((unsigned long)hr, "IAudioClient::Reset");
        return;
    }
    pad_ema_.store(0.0, std::memory_order_relaxed);
}

// 枚举活动渲染端点（id + 友好名 + 是否默认）。不需要先 open：
// 只建 enumerator，不 Activate、不占设备。给 AudioOutput 的设备列表与
// --audio-devices 用，保证"列出来的名字"就是"setDevice 能选中的名字"。
std::vector<AudioDeviceInfo> WasapiAudioBackend::enumerateOutputDevices() {
    std::vector<AudioDeviceInfo> out;
    if (!impl_->enumerator) {
        impl_->comRefInit();
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&impl_->enumerator));
        if (FAILED(hr) || !impl_->enumerator) {
            MNP_LOGE_ERR("Audio", "wasapi.enum.failed step=com_create hr=0x%08lx",
                         (unsigned long)hr);
            return out;
        }
    }
    return enumerateWasapiOutputDevices(impl_->enumerator);
}

void WasapiAudioBackend::wasapiForTest(bool* enumerator, bool* device, bool* client,
                                       bool* event, int* com_init_count) const {
    if (!impl_) {
        if (enumerator) *enumerator = false;
        if (device) *device = false;
        if (client) *client = false;
        if (event) *event = false;
        if (com_init_count) *com_init_count = 0;
        return;
    }
    if (enumerator) *enumerator = (impl_->enumerator != nullptr);
    if (device) *device = (impl_->device != nullptr);
    if (client) *client = (impl_->client != nullptr);
    if (event) *event = (impl_->event != nullptr);
    if (com_init_count) *com_init_count = impl_->com_init_count;
}

void WasapiAudioBackend::close() {
    // 按"已获取资源"逐项清理。旧守卫 `!initialized_ && !client` 会让
    // open() 在 enumerator/device 已创建、client 尚未创建的失败路径上直接返回，
    // 导致 COM 引用与 CoInitialize 计数累积（端点自愈每轮重建后端对象）。
    // stop() 对未 open 的实例已早退，这里无条件进入是安全的。
    if (!impl_) return;
    // 关闭全程持有 thread_mu_：stop/flush/start 及正在建立的 render_thread_
    // 都不能在接口指针释放窗口插进来（递归锁：下面 stop() 会再次进入）。
    std::lock_guard<std::recursive_mutex> thread_lk(thread_mu_);
    stop();
    initialized_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(com_mu_);
        MNP_SAFE_RELEASE(impl_->render);
        MNP_SAFE_RELEASE(impl_->clock2);
        MNP_SAFE_RELEASE(impl_->clock);
        MNP_SAFE_RELEASE(impl_->client);
        // 位置/速率快照与接口指针在同一把锁下清零，避免查询线程看到
        // "指针还在但分母已归零"或反之的中间态。
        position_rate_.store(0, std::memory_order_relaxed);
        clock_freq_.store(0, std::memory_order_relaxed);
        impl_->buffer_frames.store(0, std::memory_order_relaxed);
        actual_rate_.store(0, std::memory_order_relaxed);
        actual_channels_.store(0, std::memory_order_relaxed);
        samples_per_buffer_.store(0, std::memory_order_relaxed);
    }
    MNP_SAFE_RELEASE(impl_->device);
    // 【复检·端点自愈】注销要在 enumerator 释放**之前**（回调持有 enumerator
    // 通道），注销后释放自己那份引用；与 takeDefaultDeviceChanged 同锁互斥。
    {
        std::lock_guard<std::mutex> lk(com_mu_);
        if (impl_->notify) {
            unregisterDefaultDeviceNotify(impl_->enumerator, impl_->notify);
            impl_->notify->Release();
            impl_->notify = nullptr;
        }
    }
    MNP_SAFE_RELEASE(impl_->enumerator);
    if (impl_->event) {
        CloseHandle(impl_->event);
        impl_->event = nullptr;
    }
    pad_ema_.store(0.0, std::memory_order_relaxed);   // 换设备/重开后不许沿用上段的读数

    impl_->comRefUninit();   // 按记账次数、且只在当初 init 的线程上配对释放
}

bool WasapiAudioBackend::takeDefaultDeviceChanged() {
    std::lock_guard<std::mutex> lk(com_mu_);
    const bool from_notify =
        (impl_ && impl_->notify) ? consumeDefaultDeviceChanged(impl_->notify) : false;
    const bool from_test_hook =
        default_changed_.exchange(false, std::memory_order_relaxed);
    return from_notify || from_test_hook;
}

int WasapiAudioBackend::latencyMs() const {
    std::lock_guard<std::mutex> lk(com_mu_);
    if (!initialized_.load(std::memory_order_acquire) || !impl_) return 0;
    const int rate = actual_rate_.load(std::memory_order_relaxed);
    const UINT32 frames = impl_->buffer_frames.load(std::memory_order_relaxed);
    if (rate <= 0 || frames == 0) return 0;
    return static_cast<int>((static_cast<double>(frames) /
                             static_cast<double>(rate)) * 1000.0);
}

double WasapiAudioBackend::outputPositionSeconds() const {
    // 查询线程（插件 query_state / 宿主 mnp_ctl_get_state 等）可与 close()
    // 并发：锁内检查 initialized_ 并对局部接口 AddRef 保活，解锁后再调 COM。
    IAudioClock2* c2 = nullptr;
    IAudioClock* c1 = nullptr;
    unsigned long long c2_rate = 0;
    unsigned long long c1_rate = 0;
    {
        std::lock_guard<std::mutex> lk(com_mu_);
        if (!initialized_.load(std::memory_order_acquire) || !impl_) return -1.0;
        c2 = impl_->clock2;
        if (c2) c2->AddRef();
        c1 = impl_->clock;
        if (c1) c1->AddRef();
        const int fallback = actual_rate_.load(std::memory_order_relaxed);
        c2_rate = position_rate_.load(std::memory_order_relaxed);
        if (c2_rate == 0 && fallback > 0) {
            c2_rate = static_cast<unsigned long long>(fallback);
        }
        c1_rate = clock_freq_.load(std::memory_order_relaxed);
        if (c1_rate == 0 && fallback > 0) {
            c1_rate = static_cast<unsigned long long>(fallback);
        }
    }
    if (!c2 && !c1) return -1.0;

    UINT64 pos = 0;
    UINT64 qpc100 = 0;
    HRESULT hr = E_FAIL;
    bool used_c2 = false;
    if (c2) {
        hr = c2->GetDevicePosition(&pos, &qpc100);
        used_c2 = SUCCEEDED(hr);
    }
    if (FAILED(hr) && c1) {
        hr = c1->GetPosition(&pos, &qpc100);
    }
    if (c1) c1->Release();
    if (c2) c2->Release();
    if (FAILED(hr)) return -1.0;

    // GetDevicePosition 是设备引擎采样帧，用混音采样率 position_rate_ 换算；
    // GetPosition 回退分支必须用 IAudioClock::GetFrequency 配套的频率 clock_freq_。
    const unsigned long long rate_u64 = used_c2 ? c2_rate : c1_rate;
    if (rate_u64 == 0) return -1.0;
    const double rate = static_cast<double>(rate_u64);
    double s = static_cast<double>(pos) / rate;
    // qpcPosition 是 100ns 单位（不是裸 QPC 计数）；用它把位置插值到"现在"，
    // 这样 render 线程两次采样之间不会看到 10ms 级台阶。
    if (qpc100 > 0) {
        LARGE_INTEGER f{}, t{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t);
        if (f.QuadPart > 0) {
            const double now100 = static_cast<double>(t.QuadPart) * 1e7 /
                                  static_cast<double>(f.QuadPart);
            double e = (now100 - static_cast<double>(qpc100)) / 1e7;
            if (e < 0.0) e = 0.0;
            if (e > 0.05) e = 0.05;   // 设备位置更新间隔上限；超出按没更新处理
            s += e;
        }
    }
    return s;
}

}  // namespace audio
}  // namespace jishi

#endif  // _WIN32
