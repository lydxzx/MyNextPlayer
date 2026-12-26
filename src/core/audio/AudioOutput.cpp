#include "audio/AudioOutput.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "audio/AudioFrameQueue.h"
#include "audio/SpectrumAnalyzer.h"
#include "pipeline/diag_ring.h"   // 【常开自诊断】音频线程 start/stop/flush/设备丢失
#include "audio/sdl_audio_backend.h"   // SDL 音频后端（兜底 / Linux 默认）
#ifdef _WIN32
#include "audio/wasapi_audio_backend.h"  // Windows 原生后端
#endif
#ifdef MNP_HAVE_PULSE
#include "audio/pulse_audio_backend.h"   // Linux 原生后端
#endif

#include <array>
#include <cmath>
#include <cstring>

AudioOutput::AudioOutput() {
}

AudioOutput::~AudioOutput() {
    stop();
    // 设备资源归后端所有
    if (backend_) {
        backend_->close();
    }
}

// 倍速设置（0.25-4.0）
void AudioOutput::setSpeed(float speed) {
    if (!std::isfinite(speed)) return;
    if (speed < 0.25f) speed = 0.25f;
    if (speed > 4.0f) speed = 4.0f;
    if (std::fabs(speed - speed_.load(std::memory_order_relaxed)) < 0.001f) {
        return;
    }
    // 【复审修复】只发布值 + 脏标志；OLA 状态由音频回调线程在 popSpeedAdjusted
    // 顶部自行重建（这里 clear vector 会与回调并发 → 堆损坏）。
    speed_.store(speed, std::memory_order_relaxed);
    speed_dirty_.store(true, std::memory_order_release);
    MNP_LOGI_OUT("Audio", "speed.set speed=%.2f mode=wsola", speed);
}

bool AudioOutput::init(int sampleRate, int channels, AVSampleFormat format) {
    // 懒加载：仅记录参数，SDL 设备延迟到 start() 打开
    // （load() 阶段不占音频设备，冷启路径更短；设备仅在播放时存在）
    sample_rate_ = sampleRate;
    channels_ = channels;
    sample_format_ = format;
    params_ready_ = true;
    // DSP 链按采样率重建系数（EQ biquad / 压缩器包络常数）
    eq_.setSampleRate(sampleRate);
    drc_.setSampleRate(sampleRate);
    // 换源复位：上一场的 EQ 双二阶历史样本、压缩器包络不能带进新场，
    // 否则新源首几块会按旧源的历史状态出瞬态；同采样率复用时
    // setSampleRate 内部不会复位状态，这里显式清一次。
    eq_.reset();
    drc_.reset();
    // WSOLA 累加器/源缓存/游标随上一场保留在回调线程；置脏标志，
    // 下一拍回调自行重建，避免新源首块复用旧源 PCM。
    speed_dirty_.store(true, std::memory_order_release);
    return true;
}

bool AudioOutput::openDevice() {
    if (backend_ && backend_->isOpen()) {
        return true;  // 已打开（幂等）
    }
    // 【期间发现的存量缺陷】下面的"创建 + open"整块原先被 `if (!backend_)`
    // 罩住：对象一旦存在（setDevice 会 close 旧后端但**不销毁对象**），后续
    // openDevice() 就跳过整个 open 流程，只打印 `Initialized: 0 Hz, 0 channels`
    // 并返回 true —— 也就是**切换音频设备其实从未重开设备**（声音留在旧端点或全无），
    // 而调用方看到的是成功。停后再启不受影响（stop() 只暂停、isOpen() 仍真）。
    // 修法：关闭状态的后端对象没有复用价值（换设备还必须按新后端命名空间解析），
    // 直接丢弃，让创建+open 全流程重跑。
    if (backend_) {
        backend_.reset();
    }
    if (!params_ready_) {
        return false;
    }

    // 回调缓冲：默认 2048（~42ms @48k）；低延迟 512（~10.7ms @48k）
    int samples = 2048;
    {
        const char* ll = mnp_env("MNP_LOWLAT");
        if (ll && strcmp(ll, "1") == 0) {
            samples = 512;
            MNP_LOGI_OUT("Audio", "lowlat.buffer samples=512 latency_ms=10.7");
        }
    }

    // 设备选择：只承载**显式指定**的设备名。三个后端的设备命名空间互不兼容
    // （SDL 名 ≠ PulseAudio sink 名 ≠ WASAPI endpoint id），不可混传——
    // 低延迟设备探测（probeLowLatencyDevice，SDL_GetAudioDeviceSpec 实现）
    // 是 SDL 专有，仅用于 SDL 分支；pulse/wasapi 靠显式缓冲控制低延迟。
    std::string dev;
    {
        std::lock_guard<std::mutex> lk(device_mu_);
        dev = device_name_;
    }

    // 后端懒创建 + 选择（原生优先 + SDL 兜底）：
    //   Windows 默认 WASAPI（第 2 批），Linux 默认 PulseAudio（第 3 批）；
    //   MNP_AUDIO_BACKEND=sdl 可强制走 SDL（回退路径验证/门禁用）。
    if (!backend_) {
        auto attach = [this](jishi::audio::IAudioSystem* b) {
            b->setFillCallback([this](uint8_t* buf, int len) -> int {
                return this->fillAudio(buf, len);
            });
        };
        const char* be = mnp_env("MNP_AUDIO_BACKEND");
        const bool force_sdl = (be && strcmp(be, "sdl") == 0);

#ifdef _WIN32
        if (!force_sdl) {
            auto wasapi = std::make_unique<jishi::audio::WasapiAudioBackend>();
            attach(wasapi.get());
            if (wasapi->open(sample_rate_, channels_, samples, dev)) {
                backend_ = std::move(wasapi);
            } else {
                MNP_LOGW_ERR("Audio", "backend.fallback from=wasapi to=sdl");
            }
        }
#endif
#ifdef MNP_HAVE_PULSE
        // 【默认翻转】Linux 默认走 PulseAudio 原生后端
        // （用户确认依据：新版 Ubuntu 22.10+/24.04 LTS 与 Deepin 20.9+/23
        // 默认 PipeWire，其 pipewire-pulse 兼容层使 libpulse 客户端零改动
        // 工作；老 PulseAudio 系统直连 daemon；极简环境 open 失败 → 下方
        // 回退 SDL，兜底链完备）。WSLg 已实测（tlength 30ms / diff ±50ms）。
        if (!backend_ && !force_sdl) {
            auto pulse = std::make_unique<jishi::audio::PulseAudioBackend>();
            attach(pulse.get());
            if (pulse->open(sample_rate_, channels_, samples, dev)) {
                backend_ = std::move(pulse);
            } else {
                MNP_LOGW_ERR("Audio", "backend.fallback from=pulse to=sdl");
            }
        }
#endif
        if (!backend_) {
            // SDL 兜底路径：低延迟设备探测仅此分支可用（SDL 专有 API）
            std::string sdl_dev = dev;
            if (sdl_dev.empty() && low_latency_) {
                sdl_dev = probeLowLatencyDevice();
            }
            auto sdl = std::make_unique<jishi::audio::SdlAudioBackend>();
            attach(sdl.get());
            if (!sdl->open(sample_rate_, channels_, samples, sdl_dev)) {
                return false;   // 兜底也失败才算失败
            }
            backend_ = std::move(sdl);
        }
    }

    MNP_LOGI_OUT("Audio", "initialized rate=%d ch=%d samples=%d backend=%s",
                 backend_->actualSampleRate(), backend_->actualChannels(), samples,
                 backend_->name());

    // 口径必须自己说清楚：开着（默认开启）时 mediaClock 减掉
    // "设备里还没播出去"的那一段，说的是**耳朵正在听第几秒**；关着说的是
    // **交到设备第几秒**。这行是 A/B 的现场证据，而且**不依赖 SYNCDBG**——
    // 对照实验因此不必打开诊断，免得往被测路径加每 60 帧一次的 stderr 写
    // （#96 的采样器同规矩）。
    // 边界：WASAPI 与 Pulse 提供平滑的 padding 读数；SDL 返回 0 ⇒ 开关在
    // 那个后端上是空操作。
    MNP_LOGD_OUT("Audio", "audioClock 口径=%s（env MNP_AUDIO_CLOCK_PADDING）",
           !audioClockValid() ? "pending：设备刚开、等首个音频帧锚定"
           : audioClockIsAudible() ? "audible：已减设备内未播出段"
                                   : "delivered：设备已接收位置（显式回退）");

    // 【前置】"实际在用的设备"由后端说了算：请求名不可用（或后端一期不支持具名
    // 设备，如 WASAPI 只取默认端点）时 effective 为空，deviceName() 就不再冒充。
    std::string requested;
    std::string effective;
    {
        std::lock_guard<std::mutex> lk(device_mu_);
        requested = device_name_;
        effective = backend_->usedDefaultDevice() ? std::string() : requested;
        effective_device_ = effective;
    }
    if (effective.empty() && !requested.empty()) {
        MNP_LOGW_ERR("Audio", "device.not_applied requested=%s action=report_default",
                     requested.c_str());
    }

    // 【音频时钟】设备（重）开使旧锚作废——上层在下一音频帧处重新锚定。
    // 首场是"门控先 anchorAudioClock、start() 才 openDevice"：锚点
    // 在设备未开时只记 pending，这里开成功后在起播之前补应用，否则首场视频
    // 全程走墙钟（[AUDCLK] rel=-1），设备开播延迟直接变成音画偏移。
    const bool pending = pending_anchor_.exchange(false, std::memory_order_relaxed);
    const double pending_pts = pending_anchor_pts_.load(std::memory_order_relaxed);
    invalidateAudioClock();
    if (pending) {
        applyAudioClockAnchor(pending_pts);
    }

    return true;
}

// 详细枚举：名字必须来自**将要使用的后端**的命名空间。
// Windows 默认走 WASAPI（init 里先试 WASAPI，失败才回退 SDL），所以列表也必须
// 是 WASAPI 的端点名/id——以前列表取自 SDL 命名空间而选择走 WASAPI（且被忽略），
// 等于给用户一排点不动的选项。WASAPI 枚举为空（COM 失败等）才退回 SDL。
std::vector<AudioDeviceInfo> AudioOutput::listDevicesDetailed() {
    std::vector<AudioDeviceInfo> out;
#ifdef _WIN32
    {
        jishi::audio::WasapiAudioBackend wasapi;
        out = wasapi.enumerateOutputDevices();
        if (!out.empty()) return out;
    }
#endif
#ifdef MNP_HAVE_PULSE
    // Linux 默认后端是 Pulse（init 里先试 Pulse），所以列表必须取自 Pulse 的
    // sink 命名空间。以前这里一律返回 SDL 名，而 open 走 Pulse：用户照列表选设备＝
    // 拿 SDL 名去喂 pa_stream_connect_playback → 连不上 → 后端静默降到 SDL。
    // MNP_AUDIO_BACKEND=sdl 强制走 SDL 时不抢列表（两边要一致）。
    {
        const char* be = mnp_env("MNP_AUDIO_BACKEND");
        if (!(be && strcmp(be, "sdl") == 0)) {
            jishi::audio::PulseAudioBackend pulse;
            out = pulse.enumerateOutputDevices();
            if (!out.empty()) return out;
        }
    }
#endif
    // SDL 命名空间（Pulse 不可用/被强制 SDL 时；SDL 后端接收的就是这些名字，两边一致）
    for (const std::string& n : sdlDeviceNames()) {
        AudioDeviceInfo d;
        d.name = n;
        d.id = n;      // SDL 没有独立 id
        out.push_back(std::move(d));
    }
    return out;
}

// 枚举音频输出设备
std::vector<std::string> AudioOutput::listDevices() {
    std::vector<std::string> out;
    for (const AudioDeviceInfo& d : listDevicesDetailed()) out.push_back(d.name);
    return out;
}

// SDL 原始枚举（兜底路径；也供低延迟探测复用）
std::vector<std::string> AudioOutput::sdlDeviceNames() {
    std::vector<std::string> out;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        return out;  // 音频子系统不可用 → 空列表（调用方安全降级）
    }
    const int n = SDL_GetNumAudioDevices(0);  // 0 = 输出设备
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetAudioDeviceName(i, 0);
        if (name && *name) {
            out.emplace_back(name);
        }
    }
    return out;
}

// 探测输出设备中回调缓冲最小者（低延迟优选）。
// SDL_GetAudioDeviceSpec 返回设备当前 spec（samples=缓冲帧数）；
// 无设备/无信息返回空串（调用方用系统默认）。
std::string AudioOutput::probeLowLatencyDevice() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        return "";
    }
    const int n = SDL_GetNumAudioDevices(0);
    std::string best;
    int best_samples = 1 << 30;
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetAudioDeviceName(i, 0);
        if (!name || !*name) {
            continue;
        }
        SDL_AudioSpec spec;
        if (SDL_GetAudioDeviceSpec(i, 0, &spec) != 0) {
            continue;  // 设备不可查询，跳过
        }
        if (spec.samples > 0 && spec.samples < best_samples) {
            best_samples = spec.samples;
            best = name;
        }
    }
    if (!best.empty()) {
        MNP_LOGD_ERR("Audio", "lowlat.probe device=%s buffer=%d",
                     best.c_str(), best_samples);
    }
    return best;
}

// 选择音频输出设备（空串 = 默认），支持播放中热切换
bool AudioOutput::setDevice(const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(device_mu_);
        if (name == device_name_) {
            return true;  // 无变化
        }
        device_name_ = name;
        // 未播放时 deviceName() 显示登记的目标设备；一旦 open 成功，init() 会按后端
        // 实际情况把它校正为"真正在用的设备"（回退默认 → 清空）。
        effective_device_ = name;
    }

    const bool was_playing = playing_;

    // 已打开 → 关闭设备，避免音频线程持有已释放对象
    if (backend_) {
        backend_->close();   // 设备关闭归后端
        // 设备关闭后时钟不再有效：此前只关后端不清 aclock_valid_，
        // 暂停态切设备后 audioClockValid() 仍会假报 true（新设备尚未打开）。
        invalidateAudioClock();
        playing_ = false;
    }

    const std::string requested = requestedDeviceName();
    MNP_LOGI_OUT("Audio", "device.selected device=%s",
                 requested.empty() ? "(default)" : requested.c_str());

    // 原在播放 → 用新设备恢复；恢复失败则保持停止状态并如实报错
    if (was_playing) {
        if (openDevice() && backend_) {
            backend_->start();
            playing_ = true;
        } else {
            MNP_LOGE_ERR("Audio", "device.switch_failed action=stopped");
            return false;
        }
    }
    return true;
}

void AudioOutput::resetDevice() {
    if (backend_) {
        backend_->stop();
        backend_->close();
        backend_.reset();
    }
    playing_ = false;
    // 后端销毁后旧时钟不再有效：否则 audioClockValid() 仍为真而
    // audioClockSeconds() 恒 0，getCurrentTime() 退化成 clock_offset_。
    invalidateAudioClock();
    {
        std::lock_guard<std::mutex> lk(device_mu_);
        effective_device_.clear();
    }
}

void AudioOutput::setVolume(int volume) {
    // 限制范围 0-150（>100% 为软件增益 boost）
    if (volume < 0) volume = 0;
    if (volume > 150) volume = 150;
    volume_ = volume;
}

void AudioOutput::start() {
    // MNP_LOWLAT=1：低延迟模式（设备探测优选 + 小回调缓冲）
    {
        const char* ll = mnp_env("MNP_LOWLAT");
        if (ll && strcmp(ll, "1") == 0) {
            low_latency_ = true;
        }
    }

    // MNP_LOUDNORM=1：响度归一化（目标 dBFS 可用 MNP_LOUDNORM_TARGET 覆盖）
    {
        const char* ln = mnp_env("MNP_LOUDNORM");
        if (ln && strcmp(ln, "1") == 0) {
            float target = -20.0f;
            const char* tt = mnp_env("MNP_LOUDNORM_TARGET");
            if (tt && tt[0]) {
                float v = (float)atof(tt);
                if (v >= -40.0f && v <= 0.0f) {
                    target = v;
                }
            }
            setLoudnessNorm(true, target);
            MNP_LOGI_OUT("Audio", "loudnorm.on target_dbfs=%.1f", target);
        }
    }

    // MNP_EQ=1：10 段参量 EQ（MNP_EQ_BANDS="0,0,3,-2,..." dB）
    {
        const char* eq = mnp_env("MNP_EQ");
        if (eq && strcmp(eq, "1") == 0) {
            const char* bands = mnp_env("MNP_EQ_BANDS");
            setEqualizer(true, bands);
            MNP_LOGI_OUT("Audio", "eq.on bands=%s", bands ? bands : "flat");
        }
    }

    // MNP_DRC=1：动态压缩（阈值/比率/时间常数可覆盖）
    {
        const char* drc = mnp_env("MNP_DRC");
        if (drc && strcmp(drc, "1") == 0) {
            auto envf = [](const char* name, float def, float lo, float hi) -> float {
                const char* s = getenv(name);
                if (!s || !s[0]) return def;
                float v = (float)atof(s);
                if (v < lo) v = lo;
                if (v > hi) v = hi;
                return v;
            };
            const float th = envf("MNP_DRC_THRESH", -18.f, -60.f, -0.5f);
            const float ra = envf("MNP_DRC_RATIO", 4.f, 1.f, 20.f);
            const float at = envf("MNP_DRC_ATTACK", 15.f, 0.5f, 500.f);
            const float re = envf("MNP_DRC_RELEASE", 250.f, 20.f, 2000.f);
            setCompressor(true, th, ra, at, re);
            MNP_LOGI_OUT("Audio", "drc.on thresh_db=%.1f ratio=%.1f attack_ms=%.1f release_ms=%.1f",
                         th, ra, at, re);
        }
    }

    // 按需打开：首次播放时才打开音频设备（经后端）
    if (openDevice() && backend_) {
        // 记录起播时刻：起播瞬态（首次交付前）设备位置常滞后，上层据此
        // 禁用"停走→墙钟外推"，避免音频钟凭空前移 0.2~0.3s 造成恒定失步。
        start_wall_ms_.store(
            (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
        backend_->start();
        playing_ = true;  // 供热切换后恢复
    }
    // 【常开自诊断】音频线程起停/水位/设备失效（断环定位：输出端有没有被拉起）
    jishi::pipeline::diag::record(jishi::pipeline::diag::kAudioStart,
                                   (int)isOpen(), (int)deviceLost(),
                                   anchorPts(),
                                   queue_ ? (double)queue_->queuedBytes() : 0.0, 0.0);
}

void AudioOutput::stop() {
    if (backend_) {
        backend_->stop();   // 暂停回调，不关闭设备
        playing_ = false;   // 
    }
    jishi::pipeline::diag::record(jishi::pipeline::diag::kAudioStop,
                                   (int)isOpen(), (int)deviceLost(),
                                   anchorPts(),
                                   queue_ ? (double)queue_->queuedBytes() : 0.0, 0.0);
}

void AudioOutput::flushDevice() {
    if (!backend_) return;
    // 先停回调/设备（WASAPI 的 Reset 要求流已停止），再丢弃设备侧样本。
    // 不在这里重启：seek 后由音频门控在首个视频帧呈现时 start。
    backend_->stop();
    backend_->flush();
    playing_ = false;
    jishi::pipeline::diag::record(jishi::pipeline::diag::kAudioFlush,
                                   (int)isOpen(), (int)deviceLost(),
                                   anchorPts(),
                                   queue_ ? (double)queue_->queuedBytes() : 0.0, 0.0);
}

// OLA 累加限幅（int16 饱和）
static inline int16_t wsolaClampAdd(int16_t acc, float add) {
    float v = (float)acc + add;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)std::lround(v);
}

// ─────────────────────────────────────────────────────
// 倍速消费路径：加窗 WSOLA（波形相似重叠相加）
//
// 标准加窗 OLA：分析帧长 Na、分析步长 Ha=Na/2；合成步长 Hs=Ha/S。
// 每个分析帧乘 Hann 窗后按 COLA 缩放累加到累加器，发出一个 Hop(Hs)，
// 累加器左移——帧贡献持续 Na/Hs 个 Hop，重叠区多帧权重和为常数
// （Hann 窗在 Hop=Na/m 时 OLA 和恒为 m/2，缩放 2*Hs/Na 补偿）。
// 全程无重采样 → 音调不变（atempo 语义）。
//   S∈[0.5,4]：直接 OLA；S<0.5：OLA@0.5 + 输出帧保持（同样不变调）
// 环形缓冲不足补静音（欠载）。
// ─────────────────────────────────────────────────────
int AudioOutput::popSpeedAdjusted(uint8_t* out, int len) {
    const int Na = OLA_N;
    const int Ha = Na / 2;
    // 声道口径统一 channels_（init() 一次性赋值，先于任何回调）：契约边界 =
    // 解码器恒输出 2ch S16（AudioDecoder 的 swr 收敛到立体声），channels_ 实际
    // 恒为 2。不写死字面量：谁改了输出声道数，WSOLA 状态分配处会显式跟着变。
    const int ch = channels_ > 0 ? channels_ : 2;
    const int frame_bytes = ch * (int)sizeof(int16_t);

    // 【复审修复】变速点状态重建只发生在回调线程（见 setSpeed）。
    if (speed_dirty_.exchange(false, std::memory_order_acquire)) {
        ola_inited_ = false;
    }
    const double requested = speed_.load(std::memory_order_relaxed);
    double s = requested;
    // 慢速档：OLA 先做到 0.5x，再用**小数**重复比例补足到目标速度。
    // 旧实现用 round(0.5/s) 取整 ⇒ 0.4x 实际播 0.5x（误差 25%），
    // 与管线时钟（仍按 0.4 推进）持续漂移。
    double dup_ratio = 1.0;            // 输出重复倍率（1=不重复）
    if (s < 0.5) {
        dup_ratio = 0.5 / std::max(s, 0.25);
        s = 0.5;
    }
    int Hs = (int)std::lround((double)Ha / s);
    if (Hs < 1) Hs = 1;
    if (Hs > Na) Hs = Na;

    const int out_frames = len / frame_bytes;
    int16_t* dst = reinterpret_cast<int16_t*>(out);
    ola_starved_ = false;   // 本轮取源是否断供（WSOLA 恒填满 len，需自报）

    if (!ola_inited_ || ola_hs_ != Hs) {
        ola_acc_.assign((size_t)Na * ch, 0);
        ola_frame_.assign((size_t)Na * ch, 0);
        ola_pos_ = 0;
        ola_ana_next_ = 0;
        ola_prev_end_ = 0;
        ola_has_template_ = false;
        ola_src_.clear();
        ola_src_off_ = 0;
        ola_src_base_ = 0;
        ola_hold_acc_ = 0.0;
        ola_hs_ = Hs;
        ola_inited_ = true;
    }

    // Hann 窗（COLA：Hop=Na/m 时 OLA 和 = m/2，缩放 2*Hs/Na 补偿）
    const float cola_scale = 2.0f * (float)Hs / (float)Na;

    // Hann 窗表只算一次：此前每个 hop 重算 Na 次 cos（48k/512 步长下
    // ~9.6 万次/秒，全部落在音频回调线程）。表与速度无关（只依赖 Na），
    // 值与原式逐点一致，听感不变。
    static const std::array<float, OLA_N> hann = [] {
        std::array<float, OLA_N> w{};
        for (int i = 0; i < OLA_N; ++i) {
            w[(size_t)i] = 0.5f * (1.0f - std::cos(6.2831853f * (float)i / (float)OLA_N));
        }
        return w;
    }();

    int produced = 0;
    while (produced < out_frames) {
        int emit = std::min(Hs - ola_pos_, out_frames - produced);
        const int16_t* src = ola_acc_.data() + (size_t)ola_pos_ * ch;
        std::memcpy(dst + (size_t)produced * ch, src, (size_t)emit * frame_bytes);

        // 慢速档：按小数比例重复本块（平均重复率 = 0.5/s，总速精确到目标）
        if (dup_ratio > 1.0) {
            ola_hold_acc_ += dup_ratio - 1.0;
            int extra = 0;
            if (ola_hold_acc_ >= 1.0 && emit > 0) {
                const int room = out_frames - (produced + emit);
                if (room > 0) {
                    extra = std::min(emit, room);
                    std::memcpy(dst + (size_t)(produced + emit) * ch, src,
                                (size_t)extra * frame_bytes);
                    ola_hold_acc_ -= 1.0;
                }
            }
            produced += emit + extra;
        } else {
            produced += emit;
        }
        ola_pos_ += emit;

        if (ola_pos_ < Hs) {
            break;  // 本回调结束，剩余待下一回调
        }

        // ── 一个 Hop 发完：累加器左移，加入下一个加窗分析帧 ──
        // 左移 Hs 帧（丢已发部分，尾部补零）
        if (Hs < Na) {
            std::memmove(ola_acc_.data(), ola_acc_.data() + (size_t)Hs * ch,
                         (size_t)(Na - Hs) * ch * sizeof(int16_t));
        }
        std::memset(ola_acc_.data() + (size_t)(Na - Hs) * ch, 0,
                    (size_t)Hs * ch * sizeof(int16_t));

        // 拉取源帧：覆盖搜索区间 [p-D, p+D+Na)（含模板与帧长）
        {
            int64_t p = ola_ana_next_;
            int64_t need_end = p + Ha / 2 + Na;
            if (p - ola_src_base_ > (1 << 20)) {
                // 【崩溃修复 2026-11】压缩必须按**实际可用帧数**钳制：欠载时
                // ola_src_ 为空/远短于 drop（ana_next 仍按 Hop 推进），旧实现
                // erase(begin, begin + drop*ch) 直接越过 vector 尾部 →
                // memmove 读野指针（现场 0xc0000005，栈 AudioOutput.cpp:502）。
                // drop >= avail 时等价于"整段丢"，clear() 后 base 对齐 p 语义不变。
                // 改为读游标：drop 只推进 ola_src_off_，不再搬移剩余样本。
                const size_t avail_frames =
                    ola_src_.size() / (size_t)ch - ola_src_off_;
                const size_t drop = (size_t)(p - ola_src_base_);
                if (drop >= avail_frames) {
                    ola_src_.clear();
                    ola_src_off_ = 0;
                } else {
                    ola_src_off_ += drop;
                }
                ola_src_base_ = p;
            }
            while ((int64_t)(ola_src_.size() / (size_t)ch - ola_src_off_) +
                       ola_src_base_ < need_end) {
                uint8_t tmp[4096];
                int got = queue_->pop(tmp, sizeof(tmp));
                if (got <= 0) {
                    ola_starved_ = true;
                    break;  // 欠载：补静音
                }
                // 被读掉的头部每累计 ≥64KB 才压实一次（摊还 O(1)），
                // 取代原来每次丢帧都从头 memmove 剩余样本。
                if (ola_src_off_ > 0 &&
                    ola_src_off_ * (size_t)ch * sizeof(int16_t) >= (64u << 10)) {
                    const size_t keep =
                        ola_src_.size() - ola_src_off_ * (size_t)ch;
                    if (keep) {
                        std::memmove(ola_src_.data(),
                                     ola_src_.data() + ola_src_off_ * (size_t)ch,
                                     keep * sizeof(int16_t));
                    }
                    ola_src_.resize(keep);
                    ola_src_off_ = 0;
                }
                size_t old = ola_src_.size();
                ola_src_.resize(old + got / (int)sizeof(int16_t));
                std::memcpy(ola_src_.data() + old, tmp, got);
            }
        }
        int64_t avail = (int64_t)(ola_src_.size() / (size_t)ch - ola_src_off_) +
                        ola_src_base_;

        // ── 【WSOLA】波形相似搜索：在新帧名义位置 p 附近（±Ha/2）找与
        //    上一分析段自然延续（模板）相位最对齐的起点 δ ──
        //    这是音调保持的关键：相位连续则相邻帧无拍频失真。
        const int D = Ha / 2;                    // 搜索半径
        const int L_corr = std::min(Hs, 256);    // 相关长度
        int64_t frame_start = ola_ana_next_;
        if (ola_has_template_) {
            int64_t tpl = ola_prev_end_;
            int best_d = 0;
            double best_corr = -1e30;
            bool tpl_ok = (tpl >= ola_src_base_) && (tpl + L_corr <= avail);
            if (tpl_ok) {
                const int16_t* tdata = ola_src_.data() +
                    ((size_t)(tpl - ola_src_base_) + ola_src_off_) * (size_t)ch;
                for (int d = -D; d <= D; d++) {
                    int64_t s0 = ola_ana_next_ + d;
                    if (s0 < ola_src_base_ || s0 + L_corr > avail) continue;
                    const int16_t* sdata = ola_src_.data() +
                        ((size_t)(s0 - ola_src_base_) + ola_src_off_) * (size_t)ch;
                    int64_t corr = 0;
                    // 双声道相关和（ch>=2 守卫：越界读 1 个样本会算错相关系数；
                    // 单声道回退左通道，ch 为奇数时末样本不越界）
                    const int corr_ch = (ch >= 2) ? 2 : ch;
                    if (corr_ch >= 1) {
                        for (int i = 0; i < L_corr; i++) {
                            for (int c = 0; c < corr_ch; c++) {
                                corr += (int64_t)tdata[(size_t)i * ch + c] *
                                        sdata[(size_t)i * ch + c];
                            }
                        }
                    }
                    if (corr > best_corr) {
                        best_corr = (double)corr;
                        best_d = d;
                    }
                }
            }
            frame_start = ola_ana_next_ + best_d;
        }
        ola_prev_end_ = frame_start + Na;
        ola_has_template_ = true;

        // 加窗累加：acc[i] += cola_scale * hann(i) * A[i]（A 取自对齐位置）
        for (int i = 0; i < Na; i++) {
            float w = hann[(size_t)i];
            float g = w * cola_scale;
            int64_t gframe = frame_start + i;
            if (gframe < avail && gframe >= ola_src_base_) {
                size_t idx = ((size_t)(gframe - ola_src_base_) + ola_src_off_) *
                             (size_t)ch;
                // 按实际声道数累加：硬编码双声道时单声道会写到下一帧的
                // 槽位（帧间污染），>2 声道的第 3 声道起永远不累加。
                for (int c = 0; c < ch; c++) {
                    ola_acc_[(size_t)i * ch + c] = wsolaClampAdd(
                        ola_acc_[(size_t)i * ch + c], ola_src_[idx + c] * g);
                }
            }
        }
        ola_ana_next_ += Ha;
        ola_pos_ = 0;
    }

    return out_frames * frame_bytes;
}

// 非回调线程输出欠载日志：回调只写原子快照，这里负责格式化和写日志，
// 避免音频实时回调内 fflush 阻塞造成新的欠载。
void AudioOutput::pumpDiagnosticsLogs() {
    if (underrun_begin_pending_.exchange(false, std::memory_order_acq_rel)) {
        MNP_LOGW_ERR("AudioClock",
                     "audio.underrun state=begin filled=%d len=%d "
                     "src_starved=%d pcm_b=%d suppressed=0",
                     underrun_b_filled_.load(std::memory_order_relaxed),
                     underrun_b_len_.load(std::memory_order_relaxed),
                     underrun_b_starved_.load(std::memory_order_relaxed),
                     underrun_b_pcm_b_.load(std::memory_order_relaxed));
    }
    if (underrun_summary_pending_.exchange(false, std::memory_order_acq_rel)) {
        MNP_LOGW_ERR("AudioClock",
                     "audio.underrun state=ongoing elapsed_ms=%lld "
                     "events=%d suppressed=%d filled=%d len=%d "
                     "src_starved=%d pcm_b=%d",
                     underrun_s_elapsed_ms_.load(std::memory_order_relaxed),
                     underrun_s_events_.load(std::memory_order_relaxed),
                     underrun_s_suppressed_.load(std::memory_order_relaxed),
                     underrun_s_filled_.load(std::memory_order_relaxed),
                     underrun_s_len_.load(std::memory_order_relaxed),
                     underrun_s_starved_.load(std::memory_order_relaxed),
                     underrun_s_pcm_b_.load(std::memory_order_relaxed));
    }
    if (underrun_recover_pending_.exchange(false, std::memory_order_acq_rel)) {
        MNP_LOGI_OUT("AudioClock",
                     "audio.underrun state=recovered underrun_ms=%lld "
                     "events=%d suppressed=%d",
                     underrun_r_elapsed_ms_.load(std::memory_order_relaxed),
                     underrun_r_events_.load(std::memory_order_relaxed),
                     underrun_r_suppressed_.load(std::memory_order_relaxed));
    }
}

// 供数实现：由音频后端在设备需要数据时回调。
// 这里是**与后端无关的业务逻辑**（队列取数 + DSP 链 + 音频时钟计数），
// SDL / WASAPI / PulseAudio 三条路径共用，切换后端时本函数不动。
int AudioOutput::fillAudio(uint8_t* stream, int len) {
    if (!stream || len <= 0) return 0;
    // 声道数统一入口归一（解码契约恒 2ch；channels_ 在 open 前或异常路径
    // 若为 0 会导致下面所有按声道除法崩溃）。
    const int ch = channels_ > 0 ? channels_ : 2;

    // 【参考MPV】从队列取数据填充
    // 倍速：非 1.0 走 WSOLA 音调不变路径；1.0 直通（零开销）
    int filled = 0;
    bool starved = false;
    if (queue_) {
        if (speed_.load(std::memory_order_relaxed) != 1.0f) {
            filled = popSpeedAdjusted(stream, len);
            starved = ola_starved_;   // WSOLA 始终填满 len，欠载只能由它自报
        } else {
            filled = queue_->pop(stream, len);
        }
    }

    // 数据不足 → 剩余填静音
    if (filled < len) {
        memset(stream + (filled > 0 ? filled : 0), 0, len - (filled > 0 ? filled : 0));
    }

    // 【拖动静音】交付增益包络：按住拖动淡出、松手淡入（只乘 PCM，不改正弦
    // 时钟计数）。放在欠载补零之后：静音段本身已是 0，不受影响。
    applyScrubGain(stream, filled);

    // 【音频时钟】只把**真实 PCM** 计入"已播"：欠载补的静音不是媒体内容，
    // 计进去会让音频时钟跑在声音前面（设备播 1s 静音 = 时钟 +1s，而耳朵听到的
    // 还是 1s 前的内容）——用户现场"连续拖动边框后音画不平"就是这条：每次欠载
    // 都把整段静音时长永久折算成 A/V 偏移，拖动越久偏得越多。
    // 静音段时钟冻结，恢复后同一位置继续（ffplay 同语义），画面按音频主时钟等住。
    const bool underrun = (filled < len) || starved;
    if (underrun) {
        // 设备位置口径会把静音算进"已播位置"（位置时钟来自设备，不是内容），
        // 欠载期间作废它；下次重新锚定/恢复后由锚点重建。
        aclock_pos_mode_.store(false, std::memory_order_relaxed);
        if (!playing_) {
            // 门控/未起播时 PA 会先要几轮数据（音频输出尚未 start）：这是
            // 计划内静音，不是供数故障，不计数也不报（否则每次切台固定多
            // 一条 0/5760）。真实 PCM 仍按 filled 计入 delivered。
            aclock_underrun_.store(false, std::memory_order_relaxed);
        } else {
        const bool was_ok = !aclock_underrun_.exchange(true, std::memory_order_relaxed);
        const long long now = steadyNowMs();
        const int queued_b = (queue_ != nullptr) ? (int)queue_->logicalSize() : 0;
        if (was_ok) {
            underrun_begin_ms_.store(now, std::memory_order_relaxed);
            underrun_events_.store(1, std::memory_order_relaxed);
            underrun_suppressed_.store(0, std::memory_order_relaxed);
            underrun_log_ms_.store(now, std::memory_order_relaxed);
            underrun_b_filled_.store(filled, std::memory_order_relaxed);
            underrun_b_len_.store(len, std::memory_order_relaxed);
            underrun_b_starved_.store(starved ? 1 : 0, std::memory_order_relaxed);
            underrun_b_pcm_b_.store(queued_b, std::memory_order_relaxed);
            underrun_begin_pending_.store(true, std::memory_order_release);
        } else {
            underrun_events_.fetch_add(1, std::memory_order_relaxed);
            const long long last = underrun_log_ms_.load(std::memory_order_relaxed);
            if (now - last >= 30000) {
                // 摘要由非回调线程输出；上一次摘要尚未取走时保留计数，
                // 下个回调再快照，避免两次快照互相覆盖。
                if (!underrun_summary_pending_.load(std::memory_order_acquire)) {
                    const int suppressed =
                        underrun_suppressed_.exchange(0, std::memory_order_relaxed);
                    underrun_log_ms_.store(now, std::memory_order_relaxed);
                    const long long began =
                        underrun_begin_ms_.load(std::memory_order_relaxed);
                    underrun_s_elapsed_ms_.store(began > 0 ? now - began : 0,
                                                 std::memory_order_relaxed);
                    underrun_s_events_.store(
                        underrun_events_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    underrun_s_suppressed_.store(suppressed, std::memory_order_relaxed);
                    underrun_s_filled_.store(filled, std::memory_order_relaxed);
                    underrun_s_len_.store(len, std::memory_order_relaxed);
                    underrun_s_starved_.store(starved ? 1 : 0,
                                              std::memory_order_relaxed);
                    underrun_s_pcm_b_.store(queued_b, std::memory_order_relaxed);
                    underrun_summary_pending_.store(true, std::memory_order_release);
                }
            } else {
                underrun_suppressed_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        }
    } else {
        if (aclock_underrun_.exchange(false, std::memory_order_relaxed)) {
            const long long now = steadyNowMs();
            const long long began =
                underrun_begin_ms_.load(std::memory_order_relaxed);
            const int suppressed =
                underrun_suppressed_.exchange(0, std::memory_order_relaxed);
            underrun_r_elapsed_ms_.store(began > 0 ? now - began : 0,
                                         std::memory_order_relaxed);
            underrun_r_events_.store(
                underrun_events_.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
            underrun_r_suppressed_.store(suppressed, std::memory_order_relaxed);
            underrun_begin_ms_.store(0, std::memory_order_relaxed);
            underrun_events_.store(0, std::memory_order_relaxed);
            underrun_log_ms_.store(now, std::memory_order_relaxed);
            underrun_recover_pending_.store(true, std::memory_order_release);
        }
    }
    // 只计真实 PCM：直通路径欠载时 filled 就是真实部分；WSOLA 路径只要本轮
    // 取源断过（starved）整段都按静音处理（该回调 ≤ 一个设备缓冲，误差有界）。
    delivered_bytes_ += (underrun && filled >= len) ? 0 : (long long)filled;

    // DSP 链（音量之前）：EQ → 动态压缩
    // 旁路时零开销：isBypassed()/isEnabled() 为假即不触碰样本
    if (filled > 0) {
        if (!eq_.isBypassed()) {
            eq_.process(reinterpret_cast<int16_t*>(stream),
                        (size_t)filled / sizeof(int16_t) / ch, ch);
        }
        if (drc_.isEnabled()) {
            drc_.process(reinterpret_cast<int16_t*>(stream),
                         (size_t)filled / sizeof(int16_t) / ch, ch);
        }
    }

    // 音量缩放（<100 衰减，>100 boost + 软限幅）
    if (volume_ != 100 && filled > 0) {
        int16_t* samples = reinterpret_cast<int16_t*>(stream);
        int sample_count = filled / sizeof(int16_t);
        float volume_factor = volume_ / 100.0f;
        for (int i = 0; i < sample_count; i++) {
            float v = samples[i] * volume_factor;
            // 显式饱和：float→int16 超范围是 UB，boost 时必须钳制
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            samples[i] = static_cast<int16_t>(v);
        }
    }

    // 响度归一化（MNP_LOUDNORM=1）：音量之后、输出之前
    // 声道数与 EQ/DRC 同源（channels_），不再硬编码 2：解码器契约变化时
    // 不会静默算错帧数。
    if (loudnorm_.isEnabled() && filled > 0) {
        loudnorm_.process(reinterpret_cast<int16_t*>(stream),
                          (size_t)filled / sizeof(int16_t) / ch, ch);
    }

    // 输出样本旁路（seqlock 快照，回调内零等待零分配）
    if (spectrum_ && filled > 0) {
        spectrum_->feed(reinterpret_cast<int16_t*>(stream),
                        (size_t)filled / sizeof(int16_t),
                        ch);
    }

    // 【切台音频取证】回调线程 250ms 上报一次实时状态。视频停摆时渲染线程
    // 不再 note_present，旧诊断只剩最后一次上屏的旧值，判词会把"音频 0
    // 字节供数断"说成"音频在走"。这里让 diag 在没帧可画时也能看到音频真相。
    {
        const long long now = steadyNowMs();
        if (now - diag_last_ms_.load(std::memory_order_relaxed) >= 250) {
            diag_last_ms_.store(now, std::memory_order_relaxed);
            jishi::pipeline::diag::note_audio_fill(
                audioClockValid(), isOpen(), deviceLost(),
                anchorPts(), anchorPts(),
                queue_ ? (double)queue_->logicalSize() : 0.0,
                underrun, filled > 0);
        }
    }

    return filled;
}

// 【拖动静音】按 30ms 线性斜坡把 scrub_gain_ 推向目标（0=静音 / 1=正常），
// 逐帧步进、单调不过冲；只处理本次真实交付的 filled 字节（S16，三后端一致）。
void AudioOutput::applyScrubGain(uint8_t* stream, int filled_bytes) {
    if (!stream || filled_bytes <= 0) return;
    const float target = scrub_mute_target_.load(std::memory_order_relaxed) ? 0.0f : 1.0f;
    if (scrub_gain_ >= 1.0f && target >= 1.0f) return;   // 常开快路径
    const int ch = backend_ && backend_->actualChannels() > 0
                       ? backend_->actualChannels() : 2;
    const int rate = sample_rate_ > 0 ? sample_rate_ : 48000;
    const int frame_bytes = 2 * ch;                      // S16 interleaved
    const int frames = filled_bytes / frame_bytes;
    if (frames <= 0) return;
    const float step = 1.0f / std::max(1.0f, 0.030f * (float)rate);   // 30ms 满幅
    int16_t* p = reinterpret_cast<int16_t*>(stream);
    float g = scrub_gain_;
    for (int i = 0; i < frames; ++i) {
        if (g < target) {
            g = std::min(target, g + step);
        } else if (g > target) {
            g = std::max(target, g - step);
        }
        if (g < 0.9999f) {
            const float gg = g;
            for (int c = 0; c < ch; ++c) {
                p[(size_t)i * ch + c] = (int16_t)((float)p[(size_t)i * ch + c] * gg);
            }
        }
    }
    scrub_gain_ = g;
}