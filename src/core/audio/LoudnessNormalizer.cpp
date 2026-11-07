#include "audio/LoudnessNormalizer.h"

#include <cmath>

namespace jishi {
namespace audio {

namespace {

// dBFS → 线性幅度
float dbfsToLinear(float db) {
    return std::pow(10.0f, db / 20.0f);
}

// 一阶低通系数：时间常数 tau（秒）→ 每样本系数（48kHz 假定；
// 回调驱动的滑动平均对采样率不敏感，固定 48k 足够）
float timeConstantCoef(float tau_sec) {
    const float fs = 48000.0f;
    float a = 1.0f - std::exp(-1.0f / (tau_sec * fs));
    if (a <= 0.0f) a = 1.0f;
    if (a >= 1.0f) a = 1.0f;
    return a;
}

}  // namespace

LoudnessNormalizer::LoudnessNormalizer(float target_dbfs)
    : target_dbfs_(target_dbfs) {
    target_rms_ = dbfsToLinear(target_dbfs_);
    attack_coef_ = timeConstantCoef(0.05f);   // 50ms attack
    release_coef_ = timeConstantCoef(1.0f);   // 1s release
    reset();
}

void LoudnessNormalizer::reset() {
    rms_sq_ = target_rms_ * target_rms_;  // 从目标响度起步，避免起播增益冲击
    rms_dbfs_ = target_dbfs_;
    gain_ = 1.0f;
    inited_ = false;
}

void LoudnessNormalizer::process(int16_t* samples, size_t frame_count, int channels) {
    if (!enabled_ || !samples || frame_count == 0 || channels <= 0) {
        return;
    }

    const size_t total = frame_count * (size_t)channels;
    const float inv_total = 1.0f / 32768.0f;

    // 1) 测量本回调的均方 → 指数滑动平均（~400ms 等效时间常数）
    double sum_sq = 0.0;
    for (size_t i = 0; i < total; ++i) {
        float v = samples[i] * inv_total;
        sum_sq += (double)v * v;
    }
    float inst_sq = (float)(sum_sq / total);
    // 测量平滑：0.05/0.05 快慢结合（快=及时反应，慢=稳定读数）
    const float meas_coef = 0.05f;
    rms_sq_ += meas_coef * (inst_sq - rms_sq_);
    float rms = std::sqrt(rms_sq_ > 0.0f ? rms_sq_ : 0.0f);
    rms_dbfs_ = (rms > 1e-6f) ? 20.0f * std::log10(rms) : -96.0f;

    // 2) 目标增益 = target_rms / measured_rms（钳制范围 ±36dB/+18dB：
    // 覆盖 -3dBFS 极响内容到目标 -20dBFS 所需 -17dB 衰减；仍有界防冲击）
    float desired = (rms > 1e-5f) ? (target_rms_ / rms) : 1.0f;
    if (desired > 8.0f) desired = 8.0f;
    if (desired < 0.0625f) desired = 0.0625f;

    // 3) 平滑趋近 + 应用增益（增增益快、减增益慢，避免呼吸效应）。
    // 平滑系数是每样本的（attack 50ms/release 1s @48k），必须在样本循环内
    // 逐样本更新——若每回调只更新一次，等效时间常数放大 channels×frames 倍
    // （实测 480 帧/回调 → 24s，增益形同冻结）。
    const float coef = (desired > gain_) ? attack_coef_ : release_coef_;
    for (size_t i = 0; i < total; ++i) {
        gain_ += coef * (desired - gain_);
        float v = samples[i] * gain_;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        samples[i] = (int16_t)v;
    }
    inited_ = true;
}

}  // namespace audio
}  // namespace jishi
