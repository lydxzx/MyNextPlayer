#ifndef I_AUDIO_SYSTEM_H
#define I_AUDIO_SYSTEM_H

// =====================================================================
// 【蓝图 Q 项】音频后端抽象（照 K 项 IWindowSystem 的成功模式）
//
// 背景：窗口层已原生化（IWindowSystem + Win32/X11，SDL 仅作兜底），
// 音频却 100% 直连 SDL。为把音频子系统也迁到平台原生
// （Windows WASAPI / Linux PulseAudio-PipeWire），先把"设备 IO"这一层
// 抽象出来，让 AudioOutput 不再直接触碰任何 SDL 音频 API。
//
// 设计原则（与 IWindowSystem 一致）：
//   1. 抽象只覆盖**设备 IO + 供数时机**；
//      WSOLA 变速 / EQ / DRC / 响度归一 / 频谱旁路 / 队列逻辑
//      全部留在 AudioOutput，不随后端迁移（第 1 批行为零变化）
//   2. 供数统一为**回调模型**：后端在设备需要数据时调用 fill(buffer, len)，
//      SDL / WASAPI / PulseAudio 三者都适用（都是"设备要数据 → 你填"）
//   3. 兜底路径保留：SdlAudioBackend 即现有逻辑原样搬入
// =====================================================================

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace jishi {
namespace audio {

// 【W-⑨】输出设备描述：name 是**本后端命名空间**里的可选题名，
// id 是后端内的唯一标识（WASAPI = endpoint id；SDL/Pulse 可空）。
// 之所以要带 id：友好名可能重复（同型号双耳机 / 虚拟设备），而
// `setDevice()` 必须能精确落到某一个端点。列表与选择必须在同一命名空间——
// 以前 Windows 用 SDL 的名去喂被忽略的 WASAPI，等于给用户一堆点不动的选项。
struct AudioDeviceInfo {
    std::string name;
    std::string id;
    bool is_default = false;
};

class IAudioSystem {
public:
    virtual ~IAudioSystem() = default;

    // 打开设备（懒加载：蓝图 1.5——不播就不开）。参数为期望格式，
    // 后端可协商（SDL/WASAPI 都可能给不同值），实际格式通过
    // actualSampleRate/actualChannels 回报。
    // device 为空串 = 系统默认设备（P3.3 设备热切换在此传入目标设备名）。
    virtual bool open(int sample_rate, int channels, int samples_per_buffer,
                      const std::string& device = std::string()) = 0;

    // 关闭设备（释放资源；与 stop() 区别：stop 只暂停回调）
    virtual void close() = 0;

    virtual bool isOpen() const = 0;

    // 【修改270】端点是否已失效（WASAPI: AUDCLNT_E_DEVICE_INVALIDATED 等）。
    // 默认 false；上层据此回退墙钟时钟并提示，而不是继续拿失效设备当时钟/空转。
    virtual bool deviceLost() const { return false; }
    virtual unsigned long deviceLossHr() const { return 0; }

    // 【复检·端点自愈】取走"系统默认渲染端点已变化"通知（WASAPI
    // IMMNotificationClient；其他后端恒 false，无通知能力）。取走即清零。
    // 上层用它做"跟随系统默认"的主动迁移：不等旧端点失效、无缝切到新默认。
    virtual bool takeDefaultDeviceChanged() { return false; }

    // 开始播放（SDL: unpause；WASAPI: IAudioClient::Start）
    virtual void start() = 0;

    // 停止播放（暂停回调，**不关闭设备**；SDL: pause；WASAPI: Stop）
    virtual void stop() = 0;

    // 丢弃设备侧已提交、尚未播出的样本（seek/重锚用）。
    // 默认空实现 = 后端没有可丢弃的缓冲（回调直取模型）。
    virtual void flush() {}

    // 供数回调：后端每次需要 len 字节时调用，返回实际写入的字节数
    // （不足部分由调用方负责补静音 —— 见 AudioOutput::fillAudio）
    using FillFn = std::function<int(uint8_t* buffer, int len)>;
    virtual void setFillCallback(FillFn fn) = 0;

    // 设备实际格式（open 成功后有效；音频时钟换算与延迟估计要用）
    virtual int actualSampleRate() const = 0;
    virtual int actualChannels() const = 0;
    // 每样本字节数（SDL/WASAPI 协商后的位深；用于 deliveredSeconds 换算）
    virtual int bytesPerSample() const = 0;

    // 设备延迟估计（毫秒；蓝图 4.1 低延迟用）。未知返回 0。
    virtual int latencyMs() const { return 0; }

    // 【#98】此刻**还在设备里、没播出去**的那一段（秒）。与 latencyMs() 的区别：
    // 那个是缓冲**容量**（WASAPI 的 devbuf=1056 帧≈22ms，是个常数），这个是在飞**用量**
    // （padding，随每个回调周期在 0..容量 之间锯齿）。音频时钟按"已交给设备的字节"计，
    // 它天然比耳朵听到的超前这一段 ⇒ 想知道"观众那一刻在听第几秒"必须减掉它。
    // 实现方必须自己平滑（锯齿直接进时钟会让调度器拿着一抖一抖的差值做决定），
    // 拿不到就返回 0（＝与改动前逐字节相同）。
    virtual double outputPaddingSeconds() const { return 0.0; }

    // 【第10章 B/修改240】设备**已播出**位置（秒，本流内单调）；拿不到返回 -1。
    // 与 outputPaddingSeconds 的区别：这是耳朵正在听的位置，不需要再减 padding；
    // 实现方应尽量给出 sample 级位置（WASAPI: IAudioClock2::GetDevicePosition + QPC 插值）。
    virtual double outputPositionSeconds() const { return -1.0; }

    // 【W-⑨】枚举**本后端可打开**的输出设备（不需要先 open）。默认返回空＝
    // 该后端没有自己的枚举实现，上层退回 SDL 枚举（Linux/SDL 路径行为不变）。
    virtual std::vector<AudioDeviceInfo> enumerateOutputDevices() { return {}; }

    // 【W-⑨ 前置·诚实化】open 时**实际**落在哪个设备上：请求的设备名不可用而回退
    // 到系统默认时返回 true。AudioOutput 据此清掉 device_name_，否则配置里残留的
    // 失效名会一直冒充"正在使用的设备"（P3.3 的门禁 test_audio_device 就为此长期红）。
    // 语义必须是"已打开的那个"，不是"请求的那个"。
    virtual bool usedDefaultDevice() const { return true; }

    // 【架构抽取③】后端是否支持"设备侧 padding/位置"查询族
    //（outputPaddingSeconds / outputPositionSeconds 有真实实现）。
    // Pulse/WASAPI 真（设备位置 sample 级可查）；SDL 假（回调直取模型，
    // 两个查询恒 0/-1，音频时钟走 delivered 字节口径）。上层用它决定
    // 音频钟走设备位置口径还是 delivered 口径，不再按后端名硬编码判断。
    virtual bool supportsPadding() const { return false; }

    // 后端名（日志/诊断：sdl / wasapi / pulse / alsa）
    virtual const char* name() const = 0;
};

}  // namespace audio
}  // namespace jishi

#endif  // I_AUDIO_SYSTEM_H
