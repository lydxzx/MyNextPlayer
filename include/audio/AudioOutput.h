#ifndef AUDIO_OUTPUT_H
#define AUDIO_OUTPUT_H

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "audio/i_audio_system.h"

#include "audio/AudioFrameQueue.h"
#include "audio/LoudnessNormalizer.h"
#include "audio/Equalizer.h"
#include "audio/DynamicsCompressor.h"

// AudioOutput 在全局命名空间，设备描述结构属于 jishi::audio——
// 引一个别名免得每个签名都写全限定名（也避免以后误以为是两个不同类型）。
using AudioDeviceInfo = jishi::audio::AudioDeviceInfo;

extern "C" {
    #include <SDL2/SDL.h>
}

class SpectrumAnalyzer;  // 【频谱 OSD】前向声明，回调线程旁路 feed

class AudioOutput {
public:
    AudioOutput();
    ~AudioOutput();
    
    // 初始化音频参数（延迟到 start() 才真正打开 SDL 设备）
    bool init(int sampleRate, int channels, AVSampleFormat format);
    
    // 按需打开音频设备（start/resume 时调用，幂等）
    bool openDevice();

    // 设备当前是否已打开（换源时保持输出率、不重开设备）
    bool isOpen() const {
        auto b = backendSnapshot();
        return b && b->isOpen();
    }

    // 音频回调不做日志/IO：欠载状态由回调写原子快照，由渲染主循环线程
    // 调本函数汇总输出（首次/每 30s 摘要/恢复），避免 fflush 阻塞音频回调。
    void pumpDiagnosticsLogs();
    
    // 设置帧队列
    void setQueue(AudioFrameQueue* queue) { queue_ = queue; }
    
    // 设置音量 (0-150；>100 为软件增益 boost + 软限幅)
    void setVolume(int volume);

    // 枚举音频输出设备（iscapture=0），返回设备名列表（可能为空）
    // 名字取自**将要使用的那个后端**的命名空间（Windows=WASAPI 端点名/id，
    // Linux=Pulse sink 名，Pulse 不可用/强制 SDL 时=SDL 名），
    // 保证"列出来的"就是"setDevice 能选中的"。
    static std::vector<std::string> listDevices();
    // 带 endpoint id 的详细列表（--audio-devices / 门禁断言用）。
    // id 优先于名字：友好名可重复，id 唯一，setDevice 两者都接受。
    static std::vector<AudioDeviceInfo> listDevicesDetailed();
    // SDL 命名空间的原始终枚举（WASAPI/Pulse 枚举不可用时的兜底）
    static std::vector<std::string> sdlDeviceNames();

    // 选择音频输出设备（空串 = 系统默认）。播放中可热切换：
    // 关旧设备 → 按新名重开 → 若原在播放则恢复。
    // 返回 false 表示新设备不可用（保持静默停止），调用方应提示用户。
    bool setDevice(const std::string& name);
    // 强制关闭当前 backend；下一次 start() 按 requestedDeviceName() 重新解析设备。
    void resetDevice();
    // 【前置·诚实化】deviceName() 报的是**实际在用**的设备（空串=系统默认），
    // 不是"请求过的那个"。请求名不可用而后端回退默认时，继续显示请求名就是撒谎——
    // 配置残留一个失效设备名会让 OSD/日志一直显示它，而声音其实走默认设备。
    // 目标名（用户选的、下次仍会重试的）走 requestedDeviceName()。
    std::string deviceName() const {
        std::lock_guard<std::mutex> lk(device_mu_);
        return effective_device_;
    }
    std::string requestedDeviceName() const {
        std::lock_guard<std::mutex> lk(device_mu_);
        return device_name_;
    }
    // 实际在用的后端名（pulse/wasapi/sdl），未 open 过返回 ""。
    // 门禁要靠它证"选设备没有把后端静默降级"——deviceName() 只能证"名字对上了"。
    const char* backendName() const {
        auto b = backendSnapshot();
        return b ? b->name() : "";
    }

    // 倍速播放（0.25-4.0，音调不变的 WSOLA 重叠相加）；
    // 1.0=直通（零开销路径）
    void setSpeed(float speed);
    float getSpeed() const { return speed_.load(std::memory_order_relaxed); }

    // 测试取证（只读，无副作用）：WSOLA 重建脏标志。B5-A 换源复位回归钉用。
    int64_t olaAnaCursorForTest() const { return ola_ana_next_; }
    bool olaDirtyForTest() const {
        return speed_dirty_.load(std::memory_order_relaxed);
    }

    // 响度归一化（MNP_LOUDNORM=1 开启；目标 dBFS 可配）
    void setLoudnessNorm(bool on, float target_dbfs = -20.0f) {
        // 先按目标重建（LoudnessNormalizer 的 enabled_ 默认 false），再发布开关；
        // 反过来写会让赋值把刚置的 enabled_ 清零，MNP_LOUDNORM=1 静默不生效。
        if (on) {
            loudnorm_ = jishi::audio::LoudnessNormalizer(target_dbfs);
        }
        loudnorm_.setEnabled(on);
    }
    bool isLoudnessNormOn() const { return loudnorm_.isEnabled(); }
    float loudnessGain() const { return loudnorm_.currentGain(); }

    // 【收尾】多段参量 EQ（MNP_EQ=1 开启，段增益用 MNP_EQ_BANDS 逗号分隔）
    // 处理位置：解码输出之后、音量之前（EQ→压缩→音量→响度归一）
    jishi::audio::Equalizer& equalizer() { return eq_; }
    void setEqualizer(bool on, const char* csv_gains = nullptr) {
        eq_.setEnabled(on);
        if (on && csv_gains) eq_.setBandGainsFromString(csv_gains);
    }
    bool isEqOn() const { return eq_.isEnabled(); }

    // 【收尾】动态压缩（MNP_DRC=1 开启；阈值/比率/时间常数可覆盖）
    jishi::audio::DynamicsCompressor& compressor() { return drc_; }
    void setCompressor(bool on, float threshold_db = -18.f, float ratio = 4.f,
                       float attack_ms = 15.f, float release_ms = 250.f) {
        drc_.setParams(threshold_db, ratio, attack_ms, release_ms);
        drc_.setEnabled(on);
    }
    bool isDrcOn() const { return drc_.isEnabled(); }

    // 低延迟模式：设备探测优选 + 小回调缓冲联动
    void setLowLatency(bool on) { low_latency_ = on; }
    // 探测输出设备中缓冲最小的（SDL_GetAudioDeviceSpec）；无可用信息返回空
    static std::string probeLowLatencyDevice();
    // WSOLA 消费路径（audioCallback 调用；公开以便单测）
    int popSpeedAdjusted(uint8_t* out, int len);

    // 【频谱 OSD】挂接频谱分析器（所有权在调用方；nullptr = 关闭旁路）
    void attachSpectrum(SpectrumAnalyzer* spectrum) { spectrum_ = spectrum; }
    
    // 开始播放
    void start();
    
    // 停止播放（暂停回调，不关闭设备）
    void stop();

    // 停掉输出并丢弃设备侧已提交未播出的样本（seek 前调用）。
    // 之后由管线在 seek 后首个视频帧呈现（音频门控）重新 start。
    void flushDevice();


private:
    // 音频后端：设备 IO 全部经此抽象。默认 SDL（SdlAudioBackend），
    // 后续接 WASAPI / PulseAudio 时只换实现，AudioOutput 不动。
    // AudioOutput 不再直接持有 SDL 设备句柄与 spec——实际格式由后端回报
    //（actualSampleRate / actualChannels / bytesPerSample）。
    // 跨线程查询（插件 query_state / 外部 mnp_ctl_get_state 的 pos 等）与
    // 切设备/重置（close + 清空 backend_）并发：用 shared_ptr 快照保证查询
    // 持有的实例在整个调用期间存活，指针本身的读写由 backend_mu_ 串行化。
    mutable std::mutex backend_mu_;
    std::shared_ptr<jishi::audio::IAudioSystem> backend_;
    std::shared_ptr<jishi::audio::IAudioSystem> backendSnapshot() const {
        std::lock_guard<std::mutex> lk(backend_mu_);
        return backend_;
    }
    void setBackendPtr(std::shared_ptr<jishi::audio::IAudioSystem> b) {
        std::lock_guard<std::mutex> lk(backend_mu_);
        backend_ = std::move(b);
    }
    AudioFrameQueue* queue_ = nullptr;
    std::atomic<int> volume_{100};   // 音量 0-150（>100 为 boost）；setVolume 跨线程写、fillAudio 回调线程读
    std::string device_name_;  // 目标音频设备名（空 = 系统默认）
    std::string effective_device_;  // 【前置】实际在用的设备名（回退默认时为空）
    // 单标量状态位，start()/stop() 由门控/暂停路径在不同线程调用，
    // 测试会从控制线程暂停而渲染线程可能正好在释放门控；flag 用 atomic 即可，
    // 设备 open/close 本体仍由既有门控/暂停状态机串行化（不在此加锁，避免
    // 与后端回调等待形成新的锁序）。
    std::atomic<bool> playing_{false};  // 当前处于播放态（热切换后据此恢复）
    mutable std::mutex device_mu_;      // 保护 device_name_/effective_device_ 的跨线程读写
    jishi::audio::LoudnessNormalizer loudnorm_;  // 响度归一化
    jishi::audio::Equalizer eq_;                 // 【收尾】10 段参量 EQ
    jishi::audio::DynamicsCompressor drc_;       // 【收尾】动态压缩
    bool low_latency_ = false;  // 低延迟模式（探测优选设备）
    SpectrumAnalyzer* spectrum_ = nullptr;  // 【频谱 OSD】回调旁路（非拥有）

    // 倍速：WSOLA 重叠相加状态（音调不变）
    // 【复审修复】speed_ 只由控制线程发布、回调线程读取；OLA 状态全部归回调
    // 线程所有，控制线程只置脏标志，由回调自己重建——旧实现控制线程直接
    // clear vector / 改 ola_inited_，与回调并发会堆损坏。
    std::atomic<float> speed_{1.0f};
    std::atomic<bool> speed_dirty_{false};
    static constexpr int OLA_N = 1024;   // 分析/窗长度（帧，立体声计 1 帧）
    // 合成步长固定为 OLA_N/4：重叠因子恒为整数 4，Hann 窗 COLA 和恒为常数，
    // 任何倍速下恒值信号都保持平坦（可变合成步长会在非整数重叠时破坏 COLA）。
    static constexpr int OLA_HOP_S = OLA_N / 4;
    // OLA 流水状态（加窗 WSOLA 重叠相加实现）
    std::vector<int16_t> ola_acc_;       // 加窗累加器（OLA_N 帧）
    int ola_pos_ = 0;                    // 累加器中下一待发帧（一个 Hop 内）
    int ola_hs_ = 0;                     // 当前合成步长（恒为 OLA_HOP_S）
    bool ola_inited_ = false;
    // ola_src_ 只保存连续未丢弃的源帧：ola_src_[0] 对应全局源帧号 ola_src_base_，
    // 末尾对应 (ola_src_base_ + size/ch)。无独立读游标，消除压实时的索引错位。
    std::vector<int16_t> ola_src_;
    int64_t ola_src_base_ = 0;           // ola_src_[0] 对应的全局源帧号
    int64_t ola_ana_next_ = 0;           // 下一分析窗名义源位置（全局源帧号）
    double ola_ana_rem_ = 0.0;           // 分析步长小数余数累加（[0,1)，消除取整漂移）
    int64_t ola_prev_start_ = 0;         // 上一分析窗实际源起点（相位相关模板基准）
    bool ola_has_template_ = false;      // 模板可用（首帧前为 false）
    // 本轮 WSOLA 取源断供（WSOLA 恒填满输出，只能用这个标志区分静音）
    bool ola_starved_ = false;
    
    // 延迟打开：init() 仅记录参数，设备在首次 start() 时打开
    int sample_rate_ = 0;
    int channels_ = 0;
    AVSampleFormat sample_format_ = AV_SAMPLE_FMT_NONE;
    bool params_ready_ = false;

    // =====================================================================
    // 【音频时钟·真机修复】设备已消费字节（单调累计）+ 锚定快照
    // audio_time 的物理基准：SDL 回调真实交付给设备的字节数。
    // 旧 mediaClock 用墙钟流逝（Synchronizer），隐含"音频设备从锚定时刻
    // 即时标称起播"——Windows SDL WASAPI 的设备初始化与内部缓冲使实际
    // 起播滞后于锚定，audio_time 与视频 PTS 出现**恒定偏移**
    // （1.mkv 4K 实测 +0.46s 不收敛；Linux ALSA/Pulse 后端偏差小未暴露）。
    //
    // v2 语义（v1 的"清零计数"在 seek 路径翻车：seek 不清 first_audio_pts_，
    // 旧锚 + 全量累计 → mediaClock 跳到 seek 前位置，实测 diff -15s）：
    //   anchorAudioClock(pts)  在**设备已开**的前提下拍快照（锚 PTS + 当前
    //                          字节位置），首音频帧/seek 重锚/变速重锚时调用；
    //   invalidateAudioClock() 流断裂（clear/flush/stop）时作废，上层回退墙钟；
    //   audioClockSeconds()    = (累计字节 - 锚点字节) / 换算率，锚点以来的
    // 真实 PCM 秒。欠载补的静音**不计**（：静音不是
    //                          媒体内容，计进去会把 A/V 永久推偏；欠载期间时钟冻结）。
    // mediaClock = anchor_pts + audioClockSeconds × speed。
    // =====================================================================
    std::atomic<long long> delivered_bytes_{0};   // 回调累计真实 PCM 字节（静音不计）
    std::atomic<bool>      aclock_underrun_{false};   // 最近一轮供数欠载（补了静音）
    std::atomic<long long> underrun_log_ms_{0};
    // 【欠载限流/汇总】同一段欠载只报首条 + 每 5s 一条摘要，恢复时给总量。
    // 旧实现 1s 窗口 + 只在 false→true 转换时打印，PCM 一有零星补齐就会
    // 反复触发转换，实测 30s 内二十多条 0/2048，既刷屏又没有总量。
    std::atomic<long long> underrun_begin_ms_{0};
    std::atomic<int>       underrun_events_{0};
    std::atomic<int>       underrun_suppressed_{0};
    std::atomic<long long> diag_last_ms_{0};   // 回调侧 diag 上报节流（250ms）
    // 欠载日志快照（回调写、pumpDiagnosticsLogs 读；先写值后 release 置位）
    std::atomic<bool> underrun_begin_pending_{false};
    std::atomic<bool> underrun_summary_pending_{false};
    std::atomic<bool> underrun_recover_pending_{false};
    std::atomic<int> underrun_b_filled_{0};
    std::atomic<int> underrun_b_len_{0};
    std::atomic<int> underrun_b_starved_{0};
    std::atomic<int> underrun_b_pcm_b_{0};
    std::atomic<int> underrun_s_filled_{0};
    std::atomic<int> underrun_s_len_{0};
    std::atomic<int> underrun_s_starved_{0};
    std::atomic<int> underrun_s_pcm_b_{0};
    std::atomic<int> underrun_s_events_{0};
    std::atomic<int> underrun_s_suppressed_{0};
    std::atomic<long long> underrun_s_elapsed_ms_{0};
    std::atomic<int> underrun_r_events_{0};
    std::atomic<int> underrun_r_suppressed_{0};
    std::atomic<long long> underrun_r_elapsed_ms_{0};
    std::atomic<bool>      aclock_valid_{false};
    // 最近一次 start() 的 steady 毫秒时刻（0 = 尚未启动）；msSinceStart 用
    std::atomic<long long> start_wall_ms_{0};
    std::atomic<long long> aclock_anchor_bytes_{0};
    std::atomic<double>    aclock_pts_{0.0};
    // 位置时钟起播跳变守卫：锚点时的墙钟（steady ms）。
    mutable std::atomic<long long> aclock_anchor_wall_ms_{0};
    // 设备播放位置锚点（秒）；pos 模式关闭时不用
    mutable std::atomic<double>    aclock_anchor_pos_{-1.0};
    mutable std::atomic<bool> aclock_pos_mode_{false};
    // 设备未打开时的待生效锚点：首场播放是"先锚定、start() 才开设备"，
    // 旧实现见设备未开直接 return ⇒ 整场音频时钟 invalid、视频退回墙钟，
    // 设备开播延迟被固化成音画偏移。现在记下来，openDevice() 成功后再应用。
    std::atomic<double> pending_anchor_pts_{0.0};
    std::atomic<bool>   pending_anchor_{false};

    void applyAudioClockAnchor(double pts) {
        aclock_anchor_bytes_ = delivered_bytes_.load(std::memory_order_relaxed);
        aclock_pts_ = pts;
        aclock_anchor_wall_ms_.store(steadyNowMs(), std::memory_order_relaxed);
        aclock_pos_mode_ = false;
        if (positionClockEnabled()) {
            auto b = backendSnapshot();
            const double p = b ? b->outputPositionSeconds() : -1.0;
            if (p >= 0.0) {
                aclock_anchor_pos_.store(p, std::memory_order_relaxed);
                aclock_pos_mode_ = true;
            }
        }
        aclock_valid_ = true;
        aclock_underrun_.store(false, std::memory_order_relaxed);
    }

public:
    // 流断裂（seek/flush/stop/清队列）：作废音频时钟，上层回退墙钟，
    // 直到下一音频帧重新锚定
    void invalidateAudioClock() {
        aclock_valid_ = false;
        aclock_pos_mode_ = false;
        aclock_underrun_.store(false, std::memory_order_relaxed);
        pending_anchor_.store(false, std::memory_order_relaxed);
    }
    // 锚定音频时钟：pts = 该锚点帧的媒体 PTS。设备尚未打开（首场）时记下来，
    // 由 openDevice() 在开成功、起播之前补应用。
    void anchorAudioClock(double pts) {
        auto b = backendSnapshot();
        if (!b || !b->isOpen() || b->deviceLost()) {
            pending_anchor_pts_.store(pts, std::memory_order_relaxed);
            pending_anchor_.store(true, std::memory_order_relaxed);
            return;
        }
        pending_anchor_.store(false, std::memory_order_relaxed);
        applyAudioClockAnchor(pts);
    }
    // 【暂停/恢复时钟连续性】在设备已 start 之后调用：把"锚点以来已播秒"
    // 恢复成暂停时冻结的值，而不是从 0 重新起算。
    // 为什么不能沿用旧锚点：Windows 的 IAudioClient::Start 会让设备位置一次性
    // 跳过设备缓冲（实测 +0.44~0.55s），Linux Pulse 的 trigger 也会预填一段；
    // 直接沿用旧锚点会把 mediaClock 推到暂停点之后，视频只能靠等待/丢帧消化。
    // 这里用"当前位置 − 冻结秒数"重建锚点，两平台的后端差异被完全吸收。
    void resumeAudioClockAfterPause(double frozen_seconds) {
        auto b = backendSnapshot();
        if (!b || !b->isOpen() || b->deviceLost()) return;
        if (frozen_seconds < 0.0) frozen_seconds = 0.0;
        const int bytes_per_sample = b->bytesPerSample();
        const int ch = b->actualChannels() > 0 ? b->actualChannels() : 2;
        const int rate = sample_rate_ > 0 ? sample_rate_ : 48000;
        const double denom = (double)bytes_per_sample * (double)ch * (double)rate;
        if (denom > 0.0) {
            aclock_anchor_bytes_ = delivered_bytes_.load(std::memory_order_relaxed)
                                 - (long long)(frozen_seconds * denom);
        }
        // 暂停恢复：墙钟锚点往回拨 frozen，位置口径的 s 也包含这段冻结时间。
        aclock_anchor_wall_ms_.store(steadyNowMs() - (long long)(frozen_seconds * 1000.0),
                                     std::memory_order_relaxed);
        aclock_pos_mode_ = false;
        if (positionClockEnabled()) {
            const double p = b->outputPositionSeconds();
            if (p >= 0.0) {
                aclock_anchor_pos_.store(p - frozen_seconds, std::memory_order_relaxed);
                aclock_pos_mode_ = true;
            }
        }
        aclock_valid_ = true;
        aclock_underrun_.store(false, std::memory_order_relaxed);
    }
    bool audioClockValid() const {
        // 端点失效后这条时钟不再可用：上层必须回退墙钟，
        // 否则会拿一个冻住的设备位置继续调度。
        auto b = backendSnapshot();
        return aclock_valid_ && !(b && b->deviceLost());
    }
    // 最近一轮供数是否欠载（设备拿到的是补零静音）。true 时音频时钟
    // 停在最后一段真实 PCM；上层不得用"停走外推"把视频单独推出去。
    bool audioClockUnderrun() const { return aclock_underrun_.load(std::memory_order_relaxed); }
    // 距最近一次 start() 的毫秒数；-1 = 本会话尚未 start。
    // 起播瞬态（WASAPI 首次交付前的启动延迟）期间设备位置常滞后，
    // 上层据此禁用"停走→墙钟外推"，否则音频钟会凭空前移 0.2~0.3s。
    long long msSinceStart() const {
        const long long t0 = start_wall_ms_.load(std::memory_order_relaxed);
        if (t0 <= 0) return -1;
        const long long now = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        return now - t0;
    }
    // 端点失效与 HRESULT（供管线打日志/OSD）；重新选择设备后恢复。
    bool deviceLost() const {
        auto b = backendSnapshot();
        return b && b->deviceLost();
    }
    unsigned long deviceLossHr() const {
        auto b = backendSnapshot();
        return b ? b->deviceLossHr() : 0;
    }
    // 【复检·端点自愈】取走"系统默认渲染端点已变化"通知（WASAPI
    // IMMNotificationClient；其他后端恒 false，无通知能力）。取走即清零。
    bool takeDefaultDeviceChanged() {
        auto b = backendSnapshot();
        return b && b->takeDefaultDeviceChanged();
    }
    // 【复检·端点自愈】实际打开的是不是系统默认端点。只有"跟随默认"的流，
    // 默认端点变化才构成迁移理由；用户具名选中的端点不受默认变化影响。
    bool usedDefaultDevice() const {
        auto b = backendSnapshot();
        return b && b->usedDefaultDevice();
    }
    double anchorPts() const { return aclock_pts_.load(); }
    // 【拖动静音】按住拖动期间把 PCM 交付增益淡出到 0，松手后淡入；只改交付
    // 增益（30ms 线性斜坡），不动全局音量/静音状态、不动音频钟计数。
    void setScrubMute(bool on) { scrub_mute_target_.store(on, std::memory_order_relaxed); }
    bool scrubMuteActive() const {
        return scrub_mute_target_.load(std::memory_order_relaxed) || scrub_gain_ < 1.0f;
    }
    // 锚点以来设备已播秒数（按实际打开的设备格式换算）
    double audioClockSeconds() const {
        auto b = backendSnapshot();
        if (!b || !b->isOpen() || b->deviceLost()) return 0.0;
        // 设备播放位置优先：IAudioClock2 的位置是"耳朵正在听"
        // 的口径，且 sample 级（48kHz 一帧 20.8µs），不再需要减 padding EMA。
        if (aclock_pos_mode_.load(std::memory_order_relaxed)) {
            const double p = b->outputPositionSeconds();
            if (p >= 0.0) {
                double s = p - aclock_anchor_pos_.load(std::memory_order_relaxed);
                if (s < 0.0) s = 0.0;
                // 端点位置可能带全局原点：起播瞬间从 ~0 跳到数百秒，
                // 会把 video 误判成"远远落后音频"并触发 BatchDrop。位置秒数不可能
                // 比锚点以来的墙钟多出 1s 以上（设备缓冲只有几十 ms），超过即作废
                // 本次位置口径，退回 delivered（本会话不再尝试）。
                const long long wall0 = aclock_anchor_wall_ms_.load(std::memory_order_relaxed);
                const double wall_s = wall0 > 0
                    ? (double)(steadyNowMs() - wall0) / 1000.0 : -1.0;
                if (wall_s >= 0.0 && s > wall_s + 1.0) {
                    // 起播瞬间设备位置可能从 0 跳到端点全局位置（本机实测 842s）。
                    // 1s 内视为同一个起播瞬态：把锚点改到当前全局位置，继续用位置
                    // 时钟（不要退回 delivered，否则丢掉 sample 级精度）。
                    if (wall_s < 1.0) {
                        aclock_anchor_pos_.store(p, std::memory_order_relaxed);
                        aclock_anchor_wall_ms_.store(steadyNowMs(), std::memory_order_relaxed);
                        return 0.0;
                    }
                    aclock_pos_mode_.store(false, std::memory_order_relaxed);
                    static std::atomic<bool> warned{false};
                    if (!warned.exchange(true)) {
                        std::fprintf(stderr,
                            "[Audio] position clock discontinuity "
                            "(pos=%.3fs wall=%.3fs) -> delivered\n", s, wall_s);
                    }
                } else {
                    return s;
                }
            }
            // 设备位置这一拍拿不到：本会话退回 delivered 口径，别让时钟冻住
            aclock_pos_mode_ = false;
        }
        const int bytes_per_sample = b->bytesPerSample();
        const int ch = b->actualChannels() > 0 ? b->actualChannels() : 2;
        const int denom = bytes_per_sample * ch * (sample_rate_ > 0 ? sample_rate_ : 48000);
        if (denom <= 0) return 0.0;
        const long long delta = delivered_bytes_.load(std::memory_order_relaxed)
                              - aclock_anchor_bytes_.load(std::memory_order_relaxed);
        double s = (double)delta / (double)denom;
        // 可选口径：减掉"还在设备缓冲里、此刻还没播出"的那一段，让这条时钟说的是
        // **耳朵正在听第几秒**，而不是"交到设备第几秒"（后者天然超前一段，实测容量 22ms）。
        // 默认关 ⇒ 与改动前逐字节相同；开着时同步 diff 的目标随之换成"对上正在播的声音"。
        if (paddingAwareClock()) s -= b->outputPaddingSeconds();
        return s;
    }

    // 当前音频时钟是否走设备播放位置（诊断/门禁）
    bool audioClockPositionMode() const { return aclock_pos_mode_.load(); }
    // 配置层是否启用位置时钟（不依赖本会话是否已锚定成功）
    static bool positionClockConfigured() { return positionClockEnabled(); }
    // 诊断用：设备里还没播出去的那一段（秒，后端已平滑）；无后端 0
    double outputPaddingSeconds() const {
        auto b = backendSnapshot();
        return (b && b->isOpen()) ? b->outputPaddingSeconds() : 0.0;
    }
    bool audioClockIsAudible() const {
        return aclock_pos_mode_.load() || paddingAwareClock();
    }

private:
    static long long steadyNowMs() {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // 设备播放位置时钟（默认关；拿不到位置时自动退回 delivered）
    static bool positionClockEnabled() {
        static const bool on = [] {
            const char* s = getenv("MNP_AUDIO_CLOCK_POS");
            return !(s && s[0] == '0');   // 默认开；MNP_AUDIO_CLOCK_POS=0 回退 delivered
        }();
        return on;
    }
    // env 只读一次（与 renderDiag 同规矩：运行期改 env 从来不是契约）
    // 默认改为**开**：delivered 口径比耳朵听到的内容超前
    // 一个设备缓冲（Pulse tlength 100~250ms，唇音同步感知阈值 45ms ⇒ 用户
    // 报告"声音与字幕不同步"），且 Pulse 后端已实现平滑的 padding 读数
    // （锯齿不进时钟）。无读数的后端（SDL）outputPaddingSeconds 返回 0，
    // 开关形同关；MNP_AUDIO_CLOCK_PADDING=0 显式回退 delivered 口径。
    static bool paddingAwareClock() {
        static const bool on = [] { const char* v = getenv("MNP_AUDIO_CLOCK_PADDING"); return !(v && v[0] == '0'); }();
        return on;
    }

public:

private:
    // 供数实现：由音频后端（SDL / WASAPI / PulseAudio）在设备需要
    // 数据时回调。含队列取数 + DSP 链 + 音频时钟计数，与后端类型无关。
    int fillAudio(uint8_t* stream, int len);
    // 【拖动静音】把本回调交付的 S16 PCM 乘增益包络（30ms 线性斜坡到目标）。
    void applyScrubGain(uint8_t* stream, int filled_bytes);
    std::atomic<bool> scrub_mute_target_{false};
    float scrub_gain_ = 1.0f;      // 仅音频回调线程读写
};

#endif