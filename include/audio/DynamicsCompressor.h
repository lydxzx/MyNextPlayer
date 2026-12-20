#ifndef JISHI_AUDIO_DYNAMICS_COMPRESSOR_H
#define JISHI_AUDIO_DYNAMICS_COMPRESSOR_H

// 【收尾】轻量动态压缩器（DRC）
//
// 形态：前馈式、软膝（soft knee）压缩器 + 自动补偿增益（makeup）
//   - 检波：逐样本峰值检波 → 单极点包络（attack/release 不同时间常数）
//   - 增益计算在 dB 域：over = level_db - threshold
//     · 硬膝区（over > knee/2）：gain = -over * (1 - 1/ratio)
//     · 软膝区：二次曲线过渡，避免阈值处"拐点"引起的呼吸感
//   - makeup：阈值相关自动补偿（threshold 越低补得越多），上限 +12dB
//   - 旁路：未启用时 process() 直接返回（回调零开销）
//   - process() 内零分配；输出末端饱和钳制（float→int16 越界是 UB）

#include <cstddef>
#include <cstdint>

namespace jishi {
namespace audio {

class DynamicsCompressor {
public:
    void setSampleRate(int sample_rate);
    int sampleRate() const { return sample_rate_; }

    // 参数（单位见注释）。kPa 范围：0.1..0.99 → ratio 1.1:1 .. 100:1
    void setParams(float threshold_db, float ratio,
                   float attack_ms, float release_ms,
                   float knee_db = 6.0f);

    void setMakeup(bool on, float manual_db = 0.f);

    void setEnabled(bool on) { enabled_ = on; }
    bool isEnabled() const { return enabled_; }

    float thresholdDb() const { return threshold_db_; }
    float ratio() const { return ratio_; }
    float makeupDb() const { return makeup_db_; }
    float attackMs() const { return attack_ms_; }
    float releaseMs() const { return release_ms_; }
    float currentGainDb() const { return current_gain_db_; }

    void reset();

    // 原地处理：frames = 帧数（每帧 channels 个样本）
    void process(int16_t* data, size_t frames, int channels);

private:
    float computeGainDb(float level_db) const;

    bool enabled_ = false;
    int sample_rate_ = 0;

    float threshold_db_ = -18.f;
    float ratio_ = 4.f;
    float attack_ms_ = 15.f;
    float release_ms_ = 250.f;
    float knee_db_ = 6.f;

    bool makeup_on_ = true;
    float makeup_db_ = 0.f;      // 自动或手动补偿量（dB）

    float envelope_ = 0.f;       // 线性域包络（0..1）
    float current_gain_db_ = 0.f;
    float attack_coef_ = 0.f;
    float release_coef_ = 0.f;
};

}  // namespace audio
}  // namespace jishi

#endif  // JISHI_AUDIO_DYNAMICS_COMPRESSOR_H
