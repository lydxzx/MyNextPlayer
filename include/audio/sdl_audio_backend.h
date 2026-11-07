#ifndef SDL_AUDIO_BACKEND_H
#define SDL_AUDIO_BACKEND_H

// =====================================================================
// 【蓝图 Q 项 · 第 1 批】SdlAudioBackend：IAudioSystem 的 SDL 实现
//
// 定位：把 AudioOutput 里原有的 SDL 音频逻辑**原样搬入**，作为
//   - 抽象落地后的默认后端（Linux 行为零变化）
//   - 后续 WASAPI / PulseAudio 后端上线后的兜底路径
// 本类只负责「设备 IO + 何时回调供数」，不含任何 DSP/队列逻辑。
// =====================================================================

#include "audio/i_audio_system.h"

struct SDL_AudioSpec;

namespace jishi {
namespace audio {

class SdlAudioBackend : public IAudioSystem {
public:
    SdlAudioBackend();
    ~SdlAudioBackend() override;

    bool open(int sample_rate, int channels, int samples_per_buffer,
              const std::string& device = std::string()) override;
    void close() override;
    bool isOpen() const override { return dev_ != 0; }
    void start() override;
    void stop() override;
    void flush() override;
    void setFillCallback(FillFn fn) override { fill_ = std::move(fn); }

    int actualSampleRate() const override { return actual_rate_; }
    int actualChannels() const override { return actual_channels_; }
    int bytesPerSample() const override { return bytes_per_sample_; }
    int latencyMs() const override;
    // 【W-⑨ 前置】请求的设备不可用而回退默认时返回 true（open 里置位）
    bool usedDefaultDevice() const override { return used_default_; }

    const char* name() const override { return "sdl"; }

    // SDL 专有（设备热切换诊断用；未来后端各自的等价物不必提供）
    unsigned int deviceId() const { return dev_; }

private:
    static void sdlCallback(void* userdata, unsigned char* stream, int len);

    unsigned int dev_ = 0;              // SDL_AudioDeviceID
    FillFn fill_;                        // 供数回调（AudioOutput 提供）
    int actual_rate_ = 0;
    int actual_channels_ = 0;
    int bytes_per_sample_ = 2;           // 默认 S16（open 后按 obtained spec 更新）
    int samples_per_buffer_ = 0;
    bool used_default_ = true;   // 实际用的是不是系统默认设备
};

}  // namespace audio
}  // namespace jishi

#endif  // SDL_AUDIO_BACKEND_H
