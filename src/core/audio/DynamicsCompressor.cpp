#include "audio/DynamicsCompressor.h"

#include <algorithm>
#include <cmath>

namespace jishi {
namespace audio {

namespace {
constexpr float kEps = 1e-7f;
// dB → 线性 / 线性 → dB
inline float dbToLin(float db) { return std::pow(10.f, db / 20.f); }
inline float linToDb(float v) { return 20.f * std::log10(std::max(v, kEps)); }
}  // namespace

DynamicsCompressor::DynamicsCompressor() {}

void DynamicsCompressor::setSampleRate(int sample_rate) {
    if (sample_rate <= 0) return;
    sample_rate_ = sample_rate;
    // 单极点平滑系数：coef = exp(-1 / (time_s * fs))
    attack_coef_ = std::exp(-1.f / std::max(0.0001f, attack_ms_ * 0.001f * sample_rate_));
    release_coef_ = std::exp(-1.f / std::max(0.0001f, release_ms_ * 0.001f * sample_rate_));
}

void DynamicsCompressor::setParams(float threshold_db, float ratio,
                                   float attack_ms, float release_ms,
                                   float knee_db) {
    threshold_db_ = std::min(-0.5f, std::max(-60.f, threshold_db));
    ratio_ = std::min(20.f, std::max(1.f, ratio));
    attack_ms_ = std::min(500.f, std::max(0.5f, attack_ms));
    release_ms_ = std::min(2000.f, std::max(20.f, release_ms));
    knee_db_ = std::min(24.f, std::max(0.f, knee_db));
    if (sample_rate_ > 0) setSampleRate(sample_rate_);  // 重算系数

    // 自动补偿：经验公式 makeup ≈ |threshold| * (1/ratio - 1) * 0.5，
    // 上限 +12dB（防止把底噪一起抬起来）
    if (makeup_on_) {
        const float m = std::fabs(threshold_db_) * (1.f / ratio_ - 1.f) * 0.5f;
        makeup_db_ = std::min(12.f, std::max(0.f, m));
    }
}

void DynamicsCompressor::setMakeup(bool on, float manual_db) {
    makeup_on_ = on;
    if (!on) {
        makeup_db_ = manual_db;
    } else {
        setParams(threshold_db_, ratio_, attack_ms_, release_ms_, knee_db_);
    }
}

void DynamicsCompressor::reset() {
    envelope_ = 0.f;
    current_gain_db_ = 0.f;
}

float DynamicsCompressor::computeGainDb(float level_db) const {
    if (level_db < -120.f) return makeup_db_;  // 静音：仅补偿
    const float over = level_db - threshold_db_;

    if (knee_db_ <= 0.f) {  // 硬膝
        if (over <= 0.f) return makeup_db_;
        return makeup_db_ - over * (1.f - 1.f / ratio_);
    }
    // 软膝：|over| < knee/2 区间用二次曲线过渡
    const float half = knee_db_ * 0.5f;
    if (over <= -half) return makeup_db_;
    if (over >= half) return makeup_db_ - over * (1.f - 1.f / ratio_);
    const float x = over + half;                 // 0..knee
    return makeup_db_ - (x * x) / (2.f * knee_db_) * (1.f - 1.f / ratio_);
}

void DynamicsCompressor::process(int16_t* data, size_t frames, int channels) {
    if (!data || frames == 0 || channels <= 0 || !enabled_) return;

    const float inv_32768 = 1.f / 32768.f;
    for (size_t f = 0; f < frames; ++f) {
        // 峰值检波：取该帧各通道最大绝对值
        float peak = 0.f;
        for (int c = 0; c < channels; ++c) {
            peak = std::max(peak, std::fabs((float)data[f * channels + c]) * inv_32768);
        }
        // 包络跟随（attack 快、release 慢）
        const float coef = (peak > envelope_) ? attack_coef_ : release_coef_;
        envelope_ = coef * envelope_ + (1.f - coef) * peak;

        const float gain_db = computeGainDb(linToDb(envelope_));
        current_gain_db_ = gain_db;
        const float g = dbToLin(gain_db);

        for (int c = 0; c < channels; ++c) {
            float v = (float)data[f * channels + c] * g;
            if (v > 32767.f) v = 32767.f;
            if (v < -32768.f) v = -32768.f;
            data[f * channels + c] = (int16_t)v;
        }
    }
}

}  // namespace audio
}  // namespace jishi
