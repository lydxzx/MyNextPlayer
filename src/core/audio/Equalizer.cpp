#include "audio/Equalizer.h"

#include <cmath>
#include <cstdlib>
#include <string>

namespace jishi {
namespace audio {

namespace {
constexpr float kMaxGainDb = 12.0f;
constexpr float kQ = 1.0f;             // ≈1.4 倍频程带宽（图形 EQ 惯例）
constexpr float kBypassEpsilon = 0.05f;
constexpr float kPi = 3.14159265358979323846f;
}  // namespace

float Equalizer::bandCenter(int band) {
    // ISO 图形均衡器常用中心频率（10 段）
    static const float kCenters[kBands] = {
        31.5f, 63.f, 125.f, 250.f, 500.f,
        1000.f, 2000.f, 4000.f, 8000.f, 16000.f
    };
    if (band < 0 || band >= kBands) return 0.f;
    return kCenters[band];
}

void Equalizer::setSampleRate(int sample_rate) {
    if (sample_rate <= 0 || sample_rate == sample_rate_) return;
    sample_rate_ = sample_rate;
    reset();
    for (int i = 0; i < kBands; ++i) updateCoeffs(i);
}

bool Equalizer::setBandGain(int band, float db) {
    if (band < 0 || band >= kBands || !std::isfinite(db)) return false;
    if (db > kMaxGainDb) db = kMaxGainDb;
    if (db < -kMaxGainDb) db = -kMaxGainDb;
    gains_[band] = db;
    updateCoeffs(band);
    return true;
}

float Equalizer::bandGain(int band) const {
    if (band < 0 || band >= kBands) return 0.f;
    return gains_[band];
}

bool Equalizer::setBandGainsFromString(const char* csv) {
    if (!csv || !csv[0]) return false;
    // 先完整解析到临时数组并校验全部 token，任何非法/NaN/inf/空段都整体失败，
    // 绝不出现“返回成功却把后半段清零或写入 NaN”的半成品状态。
    float parsed[kBands] = {0.f};
    int count = 0;
    const char* p = csv;
    for (;;) {
        while (*p == ' ' || *p == '\t') ++p;
        const char* token_begin = p;
        while (*p && *p != ',') ++p;
        const char* token_end = p;
        while (token_end > token_begin &&
               (token_end[-1] == ' ' || token_end[-1] == '\t')) {
            --token_end;
        }
        if (token_end == token_begin) return false;   // 空段（含空串、",,"、首尾逗号）
        if (count >= kBands) return false;            // 超过 10 段视为非法配置
        std::string token(token_begin, token_end);
        char* end = nullptr;
        const float v = std::strtof(token.c_str(), &end);
        if (!end || end == token.c_str() || *end != '\0' || !std::isfinite(v)) {
            return false;
        }
        parsed[count++] = v;
        if (*p == ',') {
            ++p;
            // 允许末尾一个逗号后只有空白（CSV 尾逗号习惯），但不允许空中间段
            const char* rest = p;
            while (*rest == ' ' || *rest == '\t') ++rest;
            if (*rest == '\0') break;
            continue;
        }
        break;   // *p == '\0' 正常结束
    }
    if (count <= 0) return false;
    for (int i = 0; i < kBands; ++i) {
        setBandGain(i, (i < count) ? parsed[i] : 0.f);
    }
    return true;
}

bool Equalizer::isBypassed() const {
    if (!enabled_) return true;
    for (int i = 0; i < kBands; ++i) {
        if (std::fabs(gains_[i]) > kBypassEpsilon) return false;
    }
    return true;
}

void Equalizer::reset() {
    for (int i = 0; i < kBands; ++i) {
        Biquad& b = biquads_[i];
        for (int c = 0; c < kMaxChannels; ++c) {
            b.x1[c] = b.x2[c] = b.y1[c] = b.y2[c] = 0.f;
        }
    }
}

void Equalizer::updateCoeffs(int band) {
    // RBJ Audio EQ Cookbook — peakingEQ:
    //   A = 10^(dB/40), w0 = 2*pi*f0/Fs, alpha = sin(w0)/(2Q)
    if (sample_rate_ <= 0) return;
    const float f0 = bandCenter(band);
    Biquad& b = biquads_[band];
    if (f0 <= 0.f || f0 >= sample_rate_ * 0.5f) {
        // 超出奈奎斯特（如 16k 段在 32k 采样率下）退化为直通
        b.b0 = 1.f; b.b1 = 0.f; b.b2 = 0.f; b.a1 = 0.f; b.a2 = 0.f;
        return;
    }
    const float A = std::pow(10.f, gains_[band] / 40.f);
    const float w0 = 2.f * kPi * f0 / (float)sample_rate_;
    const float alpha = std::sin(w0) / (2.f * kQ);
    const float cw = std::cos(w0);

    const float b0 = 1.f + alpha * A;
    const float b1 = -2.f * cw;
    const float b2 = 1.f - alpha * A;
    const float a0 = 1.f + alpha / A;
    const float a1 = -2.f * cw;
    const float a2 = 1.f - alpha / A;

    b.b0 = b0 / a0;
    b.b1 = b1 / a0;
    b.b2 = b2 / a0;
    b.a1 = a1 / a0;
    b.a2 = a2 / a0;
}

void Equalizer::process(int16_t* data, size_t frames, int channels) {
    if (!data || frames == 0 || channels <= 0) return;
    if (isBypassed()) return;

    const int ch = (channels > kMaxChannels) ? kMaxChannels : channels;
    for (size_t f = 0; f < frames; ++f) {
        for (int c = 0; c < channels; ++c) {
            const int ci = (c < kMaxChannels) ? c : kMaxChannels - 1;
            float x = (float)data[f * channels + c];
            for (int bi = 0; bi < kBands; ++bi) {
                if (std::fabs(gains_[bi]) <= kBypassEpsilon) continue;
                Biquad& b = biquads_[bi];
                const float y = b.b0 * x + b.b1 * b.x1[ci] + b.b2 * b.x2[ci]
                                - b.a1 * b.y1[ci] - b.a2 * b.y2[ci];
                b.x2[ci] = b.x1[ci];
                b.x1[ci] = x;
                b.y2[ci] = b.y1[ci];
                b.y1[ci] = y;
                x = y;  // 本段输出 = 下段输入
            }
            if (x > 32767.f) x = 32767.f;
            if (x < -32768.f) x = -32768.f;
            data[f * channels + c] = (int16_t)x;
        }
    }
    (void)ch;
}

}  // namespace audio
}  // namespace jishi
