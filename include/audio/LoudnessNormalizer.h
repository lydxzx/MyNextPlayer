#ifndef JISHI_LOUDNESS_NORMALIZER_H
#define JISHI_LOUDNESS_NORMALIZER_H

#include <cstddef>
#include <cstdint>

namespace jishi {
namespace audio {

// 【P3.3】轻量响度归一化（增益式，非动态压缩）：
// 滑动 RMS（~400ms 时间常数）测量输出响度 → 平滑增益把响度拉向目标
// （attack 50ms / release 1s，增益钳制 [0.25, 4]）。逐样本处理，
// 固定大小状态、零分配，可直接用于音频回调线程。
class LoudnessNormalizer {
public:
    // target_dbfs：目标 RMS 电平（dBFS，默认 -20；EBU R128 的 -23 LUFS
    // 对白节目可设 -23）
    explicit LoudnessNormalizer(float target_dbfs = -20.0f);

    void setEnabled(bool on) { enabled_ = on; }
    bool isEnabled() const { return enabled_; }

    // 处理交错 S16 采样（channels 通道，原地修改）
    void process(int16_t* samples, size_t frame_count, int channels);

    // 当前增益（诊断/OSD）
    float currentGain() const { return gain_; }
    float currentRmsDbfs() const { return rms_dbfs_; }

    void reset();

private:
    bool enabled_ = false;
    float target_dbfs_ = -20.0f;
    float target_rms_ = 0.1f;     // 10^(-20/20)
    float rms_sq_ = 0.0f;         // 滑动均方（指数平均）
    float rms_dbfs_ = -96.0f;
    float gain_ = 1.0f;
    float attack_coef_ = 0.0f;    // 每样本增益平滑系数（attack/release）
    float release_coef_ = 0.0f;
    bool inited_ = false;
};

}  // namespace audio
}  // namespace jishi

#endif  // JISHI_LOUDNESS_NORMALIZER_H
