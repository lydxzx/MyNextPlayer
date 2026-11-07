#ifndef JISHI_AUDIO_EQUALIZER_H
#define JISHI_AUDIO_EQUALIZER_H

// 【P3.3 收尾】多段参量 EQ（图形均衡，10 段 ISO 中心频率）
//
// 设计要点：
//   - 每段一个 RBJ peaking biquad（Audio EQ Cookbook），Q 固定 ≈1.0
//     （带宽约 1.4 倍频程，图形 EQ 惯例）；增益 ±12dB
//   - 串联顺序低→高；每通道独立且**跨调用持久化**的 biquad 状态
//     （x1/x2/y1/y2 全部保留，否则段间/块间会出现相位与频响断裂）
//   - 零开销旁路：未启用或全部增益≈0 时 process() 直接返回，不触碰样本
//   - 定长数组 + 构造函数预分配，process() 内零分配（回调线程安全）
//   - int16 进出：内部 float 处理，末端饱和钳制（float→int16 越界是 UB）

#include <cstddef>
#include <cstdint>

namespace jishi {
namespace audio {

class Equalizer {
public:
    static constexpr int kBands = 10;
    static constexpr int kMaxChannels = 8;

    Equalizer();

    // 采样率变化需重建系数
    void setSampleRate(int sample_rate);
    int sampleRate() const { return sample_rate_; }

    // 设置某段增益（dB，钳制 ±12）
    bool setBandGain(int band, float db);
    float bandGain(int band) const;
    // 批量：逗号分隔（"0,0,3,-2,..."），不足的段补 0
    bool setBandGainsFromString(const char* csv);

    void setEnabled(bool on) { enabled_ = on; }
    bool isEnabled() const { return enabled_; }

    // 旁路判定：未启用，或所有段增益 |dB| <= 0.05
    bool isBypassed() const;

    void reset();  // 清空 biquad 状态（seek/重开设备时调用）

    // 原地处理：frames = 帧数（每帧 channels 个样本）
    void process(int16_t* data, size_t frames, int channels);

    static float bandCenter(int band);

private:
    struct Biquad {
        float b0 = 1.f, b1 = 0.f, b2 = 0.f, a1 = 0.f, a2 = 0.f;
        float x1[kMaxChannels] = {0}, x2[kMaxChannels] = {0};
        float y1[kMaxChannels] = {0}, y2[kMaxChannels] = {0};
    };

    void updateCoeffs(int band);

    bool enabled_ = false;
    int sample_rate_ = 0;
    float gains_[kBands] = {0};
    Biquad biquads_[kBands];
};

}  // namespace audio
}  // namespace jishi

#endif  // JISHI_AUDIO_EQUALIZER_H
