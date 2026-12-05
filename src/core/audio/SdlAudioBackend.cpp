// =====================================================================
// SdlAudioBackend：IAudioSystem 的 SDL 实现
// 逻辑从 AudioOutput 原样搬入（open/close/start/stop + 供数回调）；
// 低延迟缓冲与设备选择由调用方（AudioOutput）算好后传入，本类只做 IO。
// =====================================================================

#include "audio/sdl_audio_backend.h"
#include "util/log.h"

#ifdef __cplusplus
extern "C" {
#endif
#include <SDL2/SDL.h>
#ifdef __cplusplus
}
#endif

#include <utility>

namespace jishi {
namespace audio {

SdlAudioBackend::SdlAudioBackend() = default;

SdlAudioBackend::~SdlAudioBackend() {
    close();
}

bool SdlAudioBackend::open(int sample_rate, int channels, int samples_per_buffer,
                           const std::string& device) {
    // 【真机修复保留】音频子系统懒初始化必须落在打开设备这一步：
    // SDL 窗口兜底路径会 SDL_Init(SDL_INIT_AUDIO)，但 Win32/X11 原生窗口
    // 路径根本不碰 SDL —— 原生窗口下不初始化则 SDL_OpenAudioDevice 直接失败
    // （"Audio subsystem is not initialized"，Windows 真机曾全程无声）。
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        MNP_LOGE_ERR("Audio", "sdl.open.failed step=subsystem_init err=%s",
                     SDL_GetError());
        return false;
    }

    SDL_AudioSpec wanted_spec{};
    wanted_spec.freq = sample_rate;
    wanted_spec.format = AUDIO_S16SYS;
    wanted_spec.channels = static_cast<Uint8>(channels);
    wanted_spec.silence = 0;
    wanted_spec.samples = static_cast<Uint16>(samples_per_buffer);
    wanted_spec.callback = sdlCallback;
    wanted_spec.userdata = this;

    SDL_AudioSpec obtained{};
    const char* dev = device.empty() ? nullptr : device.c_str();
    dev_ = SDL_OpenAudioDevice(dev, 0, &wanted_spec, &obtained, 0);
    bool via_fallback = false;

    if (dev_ == 0 && dev) {
        // 安全降级：指定设备不可用（配置残留/设备拔出）→ 回退默认，
        // 避免"配了个不存在的设备名就全程无声"
        MNP_LOGW_ERR("Audio", "sdl.device.unavailable device=%s err=%s action=fallback_default",
                     dev, SDL_GetError());
        dev_ = SDL_OpenAudioDevice(nullptr, 0, &wanted_spec, &obtained, 0);
        via_fallback = (dev_ != 0);
    }
    if (dev_ == 0) {
        MNP_LOGE_ERR("Audio", "sdl.open.failed step=open_device device=%s err=%s",
                     dev ? dev : "(default)", SDL_GetError());
        return false;
    }

    actual_rate_ = obtained.freq > 0 ? obtained.freq : sample_rate;
    actual_channels_ = obtained.channels > 0 ? obtained.channels : channels;
    // 实际在用的设备是不是系统默认：请求了具名设备且没走回退，才算"用具名设备"
    used_default_ = device.empty() || via_fallback;
    bytes_per_sample_ = SDL_AUDIO_BITSIZE(obtained.format) / 8;
    if (bytes_per_sample_ <= 0) bytes_per_sample_ = 2;
    samples_per_buffer_ = obtained.samples;

    // MNP_LOG 逐行 fflush 到 stderr（emitText）：强杀时日志不丢，
    // 保留旧"无缓冲 stderr"的排障属性；音频初始化是排障首要信息。
    MNP_LOGI_ERR("Audio", "sdl.opened rate=%d ch=%d samples=%d bytes_per_sample=%d device=%s",
                 actual_rate_, actual_channels_, samples_per_buffer_, bytes_per_sample_,
                 dev ? dev : "(default)");
    return true;
}

void SdlAudioBackend::close() {
    if (dev_ == 0) return;
    SDL_PauseAudioDevice(dev_, 1);
    SDL_CloseAudioDevice(dev_);
    dev_ = 0;
    actual_rate_ = 0;
    actual_channels_ = 0;
    samples_per_buffer_ = 0;
}

void SdlAudioBackend::start() {
    if (dev_ == 0) return;
    SDL_PauseAudioDevice(dev_, 0);  // 0 = 恢复播放
}

void SdlAudioBackend::stop() {
    if (dev_ == 0) return;
    SDL_PauseAudioDevice(dev_, 1);  // 1 = 暂停回调，不关闭设备
}

void SdlAudioBackend::flush() {
    // 回调模型没有应用侧排队数据；ClearQueuedAudio 仅对 SDL_QueueAudio
    // 路径有意义，这里调用是幂等的（保证接口语义一致）。
    if (dev_ != 0) SDL_ClearQueuedAudio(dev_);
}

int SdlAudioBackend::latencyMs() const {
    if (actual_rate_ <= 0 || samples_per_buffer_ <= 0) return 0;
    return static_cast<int>((static_cast<double>(samples_per_buffer_) /
                             static_cast<double>(actual_rate_)) * 1000.0);
}

void SdlAudioBackend::sdlCallback(void* userdata, unsigned char* stream, int len) {
    SdlAudioBackend* self = static_cast<SdlAudioBackend*>(userdata);
    if (!self) return;
    if (self->fill_) {
        // 供数由 AudioOutput 负责（队列取数 + DSP + 音频时钟计数）
        self->fill_(stream, len);
    } else {
        SDL_memset(stream, 0, len);
    }
}

}  // namespace audio
}  // namespace jishi
