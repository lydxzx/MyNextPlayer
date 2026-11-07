// =====================================================================
// 【蓝图 Q 项 · 第 2 批】WasapiAudioBackend 实现（Windows 原生音频）
// 共享模式 + 事件驱动；内部渲染线程把 WASAPI 的"拉取模型"适配成
// IAudioSystem 统一的 fill 回调语义。
// =====================================================================

#ifdef _WIN32

#include "audio/wasapi_audio_backend.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "audio/audio_device_resolve.h"   // 【W-⑨】端点匹配规则（纯函数，可单测）

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>      // IPropertyStore（只用声明，走 vtable；不额外链 propsys.lib）

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <type_traits>

// WASAPI 的 CLSID/IID 由 SDK 提供（mmdeviceapi.h / audioclient.h）
#ifndef MNP_SAFE_RELEASE
#define MNP_SAFE_RELEASE(p) do { if (p) { (p)->Release(); (p) = nullptr; } } while (0)
#endif

namespace jishi {
namespace audio {

namespace {

std::string wideToUtf8(const wchar_t* w) {
    if (!w) return std::string();
    const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return std::string();
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], need, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (need <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], need);
    out.resize(out.size() - 1);
    return out;
}

// 端点的友好显示名（拿不到就返回空，调用方退回 endpoint id）。
// 两个坑，都实测踩过，写在这是为了让以后别再用"看起来标准"的写法：
//  1) 本 SDK 的 IMMDevice::OpenPropertyStore 只收 (stgmAccess, ppProperties)
//     两个参数——直接给回 IPropertyStore*；再传 IID 会编译不过。
//  2) **不要**写死 PKEY_Device_FriendlyName 的完整 GUID 去 GetValue：本机 store 里
//     pid=14 那条的 fmtid 尾段是 8020-67d146a850e0，与公开头文件的
//     8020-16d01e6efa45 前导相同、尾段不同，抄错时 GetValue 返回 S_OK 却给
//     VT_EMPTY——"枚举成功但名字全空"，一点报错都没有。改成以**存储自己的 key**
//     为准：遍历找 fmtid.Data1==a45c254e 且 pid==14 的项，用拿到的 key 取值。
std::string friendlyNameOf(IMMDevice* dev) {
    if (!dev) return std::string();
    IPropertyStore* ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)) || !ps) {
        return std::string();
    }
    std::string out;
    DWORD cnt = 0;
    ps->GetCount(&cnt);
    for (DWORD i = 0; i < cnt && out.empty(); i++) {
        PROPERTYKEY k;
        if (FAILED(ps->GetAt(i, &k))) continue;
        if (k.fmtid.Data1 != 0xa45c254e || k.pid != 14) continue;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(ps->GetValue(k, &pv)) && pv.vt == VT_LPWSTR) {
            out = wideToUtf8(pv.pwszVal);
        }
        PropVariantClear(&pv);
    }
    ps->Release();
    return out;
}
std::string idOf(IMMDevice* dev) {
    if (!dev) return std::string();
    LPWSTR id = nullptr;
    std::string out;
    if (SUCCEEDED(dev->GetId(&id)) && id) {
        out = wideToUtf8(id);
        CoTaskMemFree(id);
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------
// 【SDK 26100 兼容层】IMMDeviceEnumerator / IMMNotificationClient 有两处
// 跨版本签名漂移（26100 起头文件从 winmd 元数据重生成，老 SDK 是手写头）：
//   ① 注册/注销：老 SDK 叫 Register/UnregisterEndpointNotificationData，
//      26100 更名 ...Callback——同一 vtable 槽（COM 接口布局冻结，微软只在
//      ABI 等价的前提下改头文件名）。
//   ② OnPropertyValueChanged 第二参：老 SDK 是 REFPROPERTYKEY（按引用），
//      26100 写成 const PROPERTYKEY 按值。x64 下 >8 字节 POD 一律指针传递，
//      两者 ABI 等价（x86 按值压栈方式不同，但本项目仅 x64/vcpkg x64-windows）。
// 方法名无法用预处理器探测，改用 SFINAE 按本 SDK 的实际声明适配，两头都能编。
// ---------------------------------------------------------------------
template <typename E, typename = void>
struct HasRegisterCallback : std::false_type {};
template <typename E>
struct HasRegisterCallback<E,
    std::void_t<decltype(&E::RegisterEndpointNotificationCallback)>>
    : std::true_type {};

// 必须是模板：if constexpr 的丢弃分支只在依赖模板参数时才免于实例化，
// 非模板语境下两个分支都要过语义检查（本 SDK 没有 ...Data 名字照样报错）。
template <typename E>
static HRESULT mnpRegisterNotify(E* e, IMMNotificationClient* c) {
    if constexpr (HasRegisterCallback<E>::value) {
        return e->RegisterEndpointNotificationCallback(c);
    } else {
        return e->RegisterEndpointNotificationData(c);
    }
}
template <typename E>
static HRESULT mnpUnregisterNotify(E* e, IMMNotificationClient* c) {
    if constexpr (HasRegisterCallback<E>::value) {
        return e->UnregisterEndpointNotificationCallback(c);
    } else {
        return e->UnregisterEndpointNotificationData(c);
    }
}
// OnPropertyValueChanged 第二参的实际类型：函数类型会删掉顶层 cv，
// 按值版的成员指针形参是裸 PROPERTYKEY，据此区分本 SDK 用哪种。
inline constexpr bool kPvcKeyByValue = std::is_same_v<
    HRESULT (STDMETHODCALLTYPE IMMNotificationClient::*)(LPCWSTR, PROPERTYKEY),
    decltype(&IMMNotificationClient::OnPropertyValueChanged)>;
using PvcKeyParam = std::conditional_t<kPvcKeyByValue,
                                       const PROPERTYKEY, const PROPERTYKEY&>;

// 【复检·端点自愈】默认渲染端点变化监听（IMMNotificationClient）。
// 回调在 COM RPC 线程上到达：只做一次原子写，不碰任何后端状态/COM 对象
// （析构时 Unregister 已保证不回调入悬垂 flag，但保持回调最小化是纪律）。
// 生命周期：open() 成功后 Register（持有引用），close() Unregister + Release。
class DefaultDeviceNotify : public IMMNotificationClient {
public:
    explicit DefaultDeviceNotify(std::atomic<bool>* flag) : flag_(flag) {}

    // ---- IUnknown ----
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return ref_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    STDMETHODIMP_(ULONG) Release() override {
        return ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    }

    // ---- IMMNotificationClient（只关心渲染端的默认端点变化）----
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eRender && flag_) {
            flag_->store(true, std::memory_order_relaxed);
        }
        return S_OK;
    }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, PvcKeyParam) override {
        return S_OK;
    }

private:
    std::atomic<bool>* flag_;
    std::atomic<ULONG> ref_{1};   // 自己那一份 + COM 持有计数
};

struct WasapiAudioBackend::Impl {
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice*           device     = nullptr;
    IAudioClient*        client     = nullptr;
    IAudioRenderClient*  render     = nullptr;
    IAudioClock*         clock      = nullptr;   // 【修改240】设备播放位置
    IAudioClock2*        clock2     = nullptr;   // sample 级设备位置（Win8+）
    DefaultDeviceNotify* notify    = nullptr;    // 【复检·端点自愈】默认端点监听
    HANDLE               event      = nullptr;      // 缓冲就绪事件
    UINT32               buffer_frames = 0;         // 设备缓冲（帧）
    bool                 com_inited = false;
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
    // 【修改270】新设备对象从干净状态开始；失效状态只由渲染线程置位。
    lost_.store(false, std::memory_order_relaxed);
    loss_hr_.store(0, std::memory_order_relaxed);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    impl_->com_inited = SUCCEEDED(hr) || (hr == RPC_E_CHANGED_MODE);

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator),
                          reinterpret_cast<void**>(&impl_->enumerator));
    if (FAILED(hr) || !impl_->enumerator) {
        fprintf(stderr, "[Audio] CoCreateInstance(MMDeviceEnumerator) failed: 0x%08lx\n",
                (unsigned long)hr);
        return false;
    }

    // 【W-⑨】具名端点解析（以前这里是 (void)device 静默忽略，等于对上撒谎）。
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
            const std::wstring did = utf8ToWide(devs[idx].id);
            if (SUCCEEDED(impl_->enumerator->GetDevice(did.c_str(), &impl_->device)) &&
                impl_->device) {
                resolved = true;
                fprintf(stderr, "[Audio] 选中端点 #%d '%s' -> %s\n",
                        idx, devs[idx].name.c_str(), devs[idx].id.c_str());
            }
        }
        if (!resolved) {
            fprintf(stderr, "[Audio] '%s' 未匹配到任何活动渲染端点，回退默认\n",
                    device.c_str());
        }
    }

    if (!resolved) {
        hr = impl_->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &impl_->device);
        if (FAILED(hr) || !impl_->device) {
            fprintf(stderr, "[Audio] GetDefaultAudioEndpoint failed: 0x%08lx\n",
                    (unsigned long)hr);
            return false;
        }
    }
    used_default_ = !resolved;

    hr = impl_->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&impl_->client));
    if (FAILED(hr) || !impl_->client) {
        fprintf(stderr, "[Audio] IAudioClient activate failed: 0x%08lx\n",
                (unsigned long)hr);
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
    hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                   hns_buf, 0, &fmt, nullptr);
    if (FAILED(hr) && hns_buf > 0) {
        fprintf(stderr, "[Audio] Initialize(buf=%lld) failed: 0x%08lx "
                        "⇒ retry default buffer\n",
                (long long)hns_buf, (unsigned long)hr);
        hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                       0, 0, &fmt, nullptr);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[Audio] IAudioClient::Initialize failed: 0x%08lx "
                        "(fallback to SDL backend recommended)\n", (unsigned long)hr);
        return false;
    }

    impl_->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl_->event) {
        fprintf(stderr, "[Audio] CreateEvent failed\n");
        return false;
    }
    hr = impl_->client->SetEventHandle(impl_->event);
    if (FAILED(hr)) {
        fprintf(stderr, "[Audio] SetEventHandle failed: 0x%08lx\n",
                (unsigned long)hr);
        return false;
    }

    hr = impl_->client->GetBufferSize(&impl_->buffer_frames);
    if (FAILED(hr)) {
        fprintf(stderr, "[Audio] GetBufferSize failed: 0x%08lx\n",
                (unsigned long)hr);
        return false;
    }

    hr = impl_->client->GetService(__uuidof(IAudioRenderClient),
                                   reinterpret_cast<void**>(&impl_->render));
    if (FAILED(hr) || !impl_->render) {
        fprintf(stderr, "[Audio] GetService(IAudioRenderClient) failed: 0x%08lx\n",
                (unsigned long)hr);
        return false;
    }

    // 【第10章 B/修改240】设备播放位置（耳朵正在听第几秒）。拿不到不影响播放：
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
        fprintf(stderr, "[Audio] IAudioClock 不可用 ⇒ 音频时钟保持 delivered 口径\n");
    }

    actual_rate_         = sample_rate;
    actual_channels_     = channels;
    bytes_per_sample_    = 2;                       // 16-bit PCM（见上方 fmt）
    samples_per_buffer_  = samples_per_buffer > 0
                               ? samples_per_buffer
                               : static_cast<int>(impl_->buffer_frames);
    initialized_         = true;

    // 【复检·端点自愈】注册默认端点变化监听（失败不致命：管线层还有
    // deviceLost 轮询 + 指数退避恢复兜底，这里只是"立即感知"的加速器）
    // 【修改387d】重复 open 防护：先反注册并释放旧监听。正常链路是 close→open
    // 配对不会走到；但若 open 未配对 close，直接 new 会覆盖旧指针——旧 COM 对象
    // 泄漏、enumerator 仍持旧指针，之后 close() 的 Unregister 再也够不到新对象。
    if (impl_->notify) {
        mnpUnregisterNotify(impl_->enumerator, impl_->notify);
        impl_->notify->Release();
        impl_->notify = nullptr;
    }
    default_changed_.store(false, std::memory_order_relaxed);
    impl_->notify = new DefaultDeviceNotify(&default_changed_);
    hr = mnpRegisterNotify(impl_->enumerator, impl_->notify);
    if (FAILED(hr)) {
        fprintf(stderr, "[Audio] 注册默认端点监听失败: "
                        "0x%08lx（端点自愈退回轮询模式）\n", (unsigned long)hr);
        impl_->notify->Release();
        impl_->notify = nullptr;
    }

    MNP_LOGD_ERR("Audio",
                 "opened: %d Hz, %dch, devbuf=%u frames, "
                 "req=%d samples, backend=%s",
                 actual_rate_, actual_channels_, impl_->buffer_frames,
                 samples_per_buffer_, name());
    return true;
}

void WasapiAudioBackend::markDeviceLost(unsigned long hr, const char* what) {
    bool expected = false;
    if (lost_.compare_exchange_strong(expected, true)) {
        loss_hr_.store(hr, std::memory_order_relaxed);
        fprintf(stderr, "[Audio] %s failed hr=0x%08lx（端点失效；上层回退墙钟）\n",
                what, hr);
        fflush(stderr);
    }
    running_ = false;
}

void WasapiAudioBackend::renderLoop() {
    // 渲染线程：WASAPI 要求每个使用 COM 的线程自行初始化
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    const UINT32 frame_bytes = static_cast<UINT32>(actual_channels_ * bytes_per_sample_);
    // 【修改270】测试钩子：第 30 个缓冲伪造 AUDCLNT_E_DEVICE_INVALIDATED。
    // 【修改420·第3档】改为每次 renderLoop 启动时读取（非 static）：
    // 测试可以在进程中途注入环境而不必重开进程；生产环境变量本就固定，语义不变。
    const bool fake_loss = [] {
        const char* s = mnp_env("MNP_FAKE_AUDIO_LOST");
        return s && s[0] && s[0] != '0';
    }();
    // 【修改420·第3档】自愈门禁要验证"丢失一次 → 重开 → 后续健康"，
    // 若按实例计数，重开后的新实例会再次在第 30 个缓冲丢失（自愈退化成死循环）。
    // MNP_FAKE_AUDIO_LOST_ONCE=1 时改进程级 atomic 计数，只注入一次。
    const bool fake_loss_once = [] {
        const char* s = mnp_env("MNP_FAKE_AUDIO_LOST_ONCE");
        return s && s[0] && s[0] != '0';
    }();
    static std::atomic<int> fake_loss_global{0};
    // 【修改387b】计数改实例成员 fake_loss_count_：函数级 static 在设备重开后
    // 不重置（第二个会话要么直接触发要么永不触发），语义漂移
    // 【修改420·第3档】默认端点变化通知注入（只触发一次，理由同上）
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
                fprintf(stderr, "[Audio] fake device invalidated (test only)\n");
                markDeviceLost(0x88890004UL, "fake");
                break;
            }
        }
        if (fake_default && fake_default_global.fetch_add(1) == 29) {
            fprintf(stderr, "[Audio] fake default endpoint changed (test only)\n");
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
        // 【#98】padding＝还在设备里没播出的帧数。它在一个回调周期内从 0 爬到缓冲满、
        // 再被一次 GetBuffer 抽走 ⇒ 天生锯齿。直接进时钟等于把锯齿喂给调度器（它拿这个
        // 差值决定"再睡多久/要不要丢帧"），所以这里先做一阶低通：α=0.1 在 10ms 周期上
        // τ≈100ms——远大于一个周期（滤得掉锯齿），又远小于一个内容帧（不会把真实漂移抹平）。
        {
            const double e = pad_ema_.load(std::memory_order_relaxed);
            const double p = (actual_rate_ > 0)
                                 ? (double)padding / (double)actual_rate_ : 0.0;
            pad_ema_.store(e + 0.1 * (p - e), std::memory_order_relaxed);
        }
        UINT32 avail = impl_->buffer_frames - padding;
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

    CoUninitialize();
}

void WasapiAudioBackend::shutdownRenderThread() {
    // 【#101 修】整段串行：joinable() 与 join() 之间不能被另一条线程插进来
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
    // 【#101】与 shutdownRenderThread 互斥：start 里的"建线程"和 stop 里的"join"
    // 必须串行，否则可能 join 到一个刚被替换掉的 thread 对象上。
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    if (!initialized_ || !impl_ || !impl_->client) return;
    if (running_) return;
    if (FAILED(impl_->client->Start())) {
        fprintf(stderr, "[Audio] IAudioClient::Start failed\n");
        return;
    }
    running_ = true;
    render_thread_ = std::thread(&WasapiAudioBackend::renderLoop, this);
}

void WasapiAudioBackend::stop() {
    // 【F3·2026-11-06】Stop 必须与 start() 的 Start() 串行。此前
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
    // 【F3】与 start()/stop() 同一把锁：Reset 的前置条件"流已停止"必须
    // 在持有锁的临界区里成立，否则并发 Start 会让 Reset 失败。
    std::lock_guard<std::recursive_mutex> lk(thread_mu_);
    if (!initialized_ || !impl_ || !impl_->client) return;
    // 调用方（AudioOutput::flushDevice）已先 stop：渲染线程已 join、
    // IAudioClient 已 Stop。Reset 丢弃设备里未播的旧样本并把位置归零。
    // 【修改420·第3档】注入并发窗口：MNP_FAKE_RESET_NOT_STOPPED=1 时首次 Reset
    // 返回 0x88890005，用来验证 Stop→Reset 兜底路径（不需要真复现竞态）。
    const bool fake_reset = [] {
        const char* s = mnp_env("MNP_FAKE_RESET_NOT_STOPPED");
        return s && s[0] && s[0] != '0';
    }();
    HRESULT hr;
    if (fake_reset && !fake_reset_done_) {
        fake_reset_done_ = true;
        hr = static_cast<HRESULT>(0x88890005L);
        fprintf(stderr, "[Audio] fake Reset NOT_STOPPED (test only)\n");
    } else {
        hr = impl_->client->Reset();
    }
    // 0x88890005 = AUDCLNT_E_NOT_STOPPED：Reset 要求流处于 stopped。
    // 兜底补一次 Stop 再 Reset（并发窗口内被别处 Start 过的情况）。
    if (hr == static_cast<HRESULT>(0x88890005L)) {
        impl_->client->Stop();
        hr = impl_->client->Reset();
        if (SUCCEEDED(hr)) {
            fprintf(stderr, "[Audio] Reset retried after Stop -> ok\n");
        }
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[Audio] IAudioClient::Reset failed: 0x%08lx\n",
                (unsigned long)hr);
        // 【F3】置端点失效：isOpen() 变 false，AudioOutput::start() 下一次
        // 会走 openDevice() 重新建 client（不再拿失效设备当时钟/消费者）。
        markDeviceLost((unsigned long)hr, "IAudioClient::Reset");
        return;
    }
    pad_ema_.store(0.0, std::memory_order_relaxed);
}

// 【W-⑨】枚举活动渲染端点（id + 友好名 + 是否默认）。不需要先 open：
// 只建 enumerator，不 Activate、不占设备。给 AudioOutput 的设备列表与
// --audio-devices 用，保证"列出来的名字"就是"setDevice 能选中的名字"。
std::vector<AudioDeviceInfo> WasapiAudioBackend::enumerateOutputDevices() {
    std::vector<AudioDeviceInfo> out;
    if (!impl_->enumerator) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        impl_->com_inited = SUCCEEDED(hr) || (hr == RPC_E_CHANGED_MODE);
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&impl_->enumerator));
        if (FAILED(hr) || !impl_->enumerator) {
            fprintf(stderr, "[Audio] 枚举失败：建 MMDeviceEnumerator 0x%08lx\n",
                    (unsigned long)hr);
            return out;
        }
    }

    std::string default_id;
    IMMDevice* def = nullptr;
    if (SUCCEEDED(impl_->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
        default_id = idOf(def);
        def->Release();
    }

    IMMDeviceCollection* coll = nullptr;
    if (FAILED(impl_->enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) ||
        !coll) {
        return out;
    }
    UINT n = 0;
    coll->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        IMMDevice* dev = nullptr;
        if (FAILED(coll->Item(i, &dev)) || !dev) continue;
        AudioDeviceInfo d;
        d.id = idOf(dev);
        d.name = friendlyNameOf(dev);
        if (d.name.empty()) d.name = d.id;   // 拿不到友好名时退回唯一 id
        d.is_default = (!default_id.empty() && d.id == default_id);
        dev->Release();
        out.push_back(std::move(d));
    }
    coll->Release();
    return out;
}

void WasapiAudioBackend::close() {
    if (!initialized_ && !impl_->client) return;
    stop();

    MNP_SAFE_RELEASE(impl_->render);
    MNP_SAFE_RELEASE(impl_->clock2);
    MNP_SAFE_RELEASE(impl_->clock);
    MNP_SAFE_RELEASE(impl_->client);
    MNP_SAFE_RELEASE(impl_->device);
    // 【复检·端点自愈】注销要在 enumerator 释放**之前**（回调持有 enumerator
    // 通道），注销后释放自己那份引用
    if (impl_->notify) {
        mnpUnregisterNotify(impl_->enumerator, impl_->notify);
        impl_->notify->Release();
        impl_->notify = nullptr;
    }
    MNP_SAFE_RELEASE(impl_->enumerator);
    if (impl_->event) {
        CloseHandle(impl_->event);
        impl_->event = nullptr;
    }
    impl_->buffer_frames = 0;
    pad_ema_.store(0.0, std::memory_order_relaxed);   // 【#98】换设备/重开后不许沿用上段的读数

    if (impl_->com_inited) {
        CoUninitialize();
        impl_->com_inited = false;
    }
    initialized_ = false;
    actual_rate_ = 0;
    actual_channels_ = 0;
    samples_per_buffer_ = 0;
}

int WasapiAudioBackend::latencyMs() const {
    if (!initialized_ || actual_rate_ <= 0 || impl_->buffer_frames == 0) return 0;
    return static_cast<int>((static_cast<double>(impl_->buffer_frames) /
                             static_cast<double>(actual_rate_)) * 1000.0);
}

double WasapiAudioBackend::outputPositionSeconds() const {
    if (!initialized_ || !impl_ || (!impl_->clock && !impl_->clock2)) return -1.0;
    UINT64 pos = 0;
    UINT64 qpc100 = 0;
    HRESULT hr = E_FAIL;
    if (impl_->clock2) {
        hr = impl_->clock2->GetDevicePosition(&pos, &qpc100);
    }
    if (FAILED(hr) && impl_->clock) {
        hr = impl_->clock->GetPosition(&pos, &qpc100);
    }
    if (FAILED(hr) || actual_rate_ <= 0) return -1.0;

    const double rate = static_cast<double>(actual_rate_);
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
