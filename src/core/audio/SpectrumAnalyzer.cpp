#include "audio/SpectrumAnalyzer.h"

#include <cmath>
#include <cstring>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

SpectrumAnalyzer::SpectrumAnalyzer(int n_bars) : n_bars_(n_bars) {
    if (n_bars_ < 1) n_bars_ = 1;
    if (n_bars_ > MAX_BARS) n_bars_ = MAX_BARS;
    buildTables();

    // 对数分带：可用频域 = bin [1, FFT_SIZE/2)（去 DC，到 Nyquist）。
    // 低频端保底 1 bin 宽（bin1≈43Hz@48k），高频端按对数展宽。
    constexpr int BIN_LO = 1;
    constexpr int BIN_HI = FFT_SIZE / 2;
    double lo = std::log((double)BIN_LO);
    double hi = std::log((double)BIN_HI);
    int prev_hi = BIN_LO;
    for (int b = 0; b < n_bars_; b++) {
        int e0 = (int)std::exp(lo + (hi - lo) * b / n_bars_);
        int e1 = (int)std::exp(lo + (hi - lo) * (b + 1) / n_bars_);
        if (e0 < prev_hi) e0 = prev_hi;   // 分带单调不重叠
        if (e0 < BIN_LO) e0 = BIN_LO;
        if (e1 <= e0) e1 = e0 + 1;
        if (e1 > BIN_HI) e1 = BIN_HI;
        band_lo_[b] = e0;
        band_hi_[b] = e1;
        prev_hi = e1;
    }
}

void SpectrumAnalyzer::buildTables() {
    // bit-reversal（FFT_SIZE 是 2 的幂）
    int bits = 0;
    while ((1 << bits) < FFT_SIZE) bits++;
    for (uint32_t i = 0; i < FFT_SIZE; i++) {
        uint32_t r = 0, x = i;
        for (int b = 0; b < bits; b++) {
            r = (r << 1) | (x & 1);
            x >>= 1;
        }
        rev_[i] = r;
    }
    for (int i = 0; i < FFT_SIZE / 2; i++) {
        double a = -2.0 * M_PI * i / FFT_SIZE;
        cos_[i] = (float)std::cos(a);
        sin_[i] = (float)std::sin(a);
    }
    float sum_h = 0.0f;
    for (int i = 0; i < FFT_SIZE; i++) {
        hann_[i] = (float)(0.5 * (1.0 - std::cos(2.0 * M_PI * i / (FFT_SIZE - 1))));
        sum_h += hann_[i];
    }
    hann_sum_ = (sum_h > 0.0f) ? sum_h : (FFT_SIZE * 0.5f);
}

void SpectrumAnalyzer::feed(const int16_t* interleaved, size_t total_samples, int channels) {
    if (!interleaved || channels < 1) return;
    // 实时音频回调铁律：绝不阻塞、零分配；锁被渲染线程短暂持有时直接跳过本次快照。
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) return;

    const size_t frames = total_samples / (size_t)channels;
    const float inv = 1.0f / 32768.0f;
    for (size_t f = 0; f < frames; ++f) {
        const int16_t* p = interleaved + f * (size_t)channels;
        int32_t acc = 0;
        for (int c = 0; c < channels; ++c) acc += p[c];
        ring_[ring_pos_] = ((float)acc / (float)channels) * inv;
        ring_pos_ = (ring_pos_ + 1) % FFT_SIZE;
    }
    has_data_ = true;
}

bool SpectrumAnalyzer::compute(float* bars_out, int n_bars) {
    if (!bars_out || n_bars <= 0) return false;
    int nb = (n_bars < n_bars_) ? n_bars : n_bars_;

    float re[FFT_SIZE];
    {
        std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
        if (!lk.owns_lock() || !has_data_) return false;
        // 从环形游标按时间顺序线性化最近 512 帧（不足部分为初始零前缀），拷贝后即放锁。
        for (int i = 0; i < FFT_SIZE; ++i) {
            re[i] = ring_[(ring_pos_ + i) % FFT_SIZE];
        }
    }

    // 汉宁窗 + 就地 radix-2 迭代 FFT（实输入，复数实现保证相位正确）
    for (int i = 0; i < FFT_SIZE; i++) re[i] *= hann_[i];
    float im[FFT_SIZE];
    std::memset(im, 0, sizeof(im));
    for (int i = 0; i < FFT_SIZE; i++) {
        uint32_t j = rev_[i];
        if (j > (uint32_t)i) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= FFT_SIZE; len <<= 1) {
        int half = len >> 1;
        int step = FFT_SIZE / len;
        for (int i = 0; i < FFT_SIZE; i += len) {
            for (int j = 0; j < half; j++) {
                int k = j * step;
                float wr = cos_[k], wi = sin_[k];
                float pr = re[i + j], pi = im[i + j];
                float qr = re[i + j + half] * wr - im[i + j + half] * wi;
                float qi = re[i + j + half] * wi + im[i + j + half] * wr;
                re[i + j] = pr + qr;
                im[i + j] = pi + qi;
                re[i + j + half] = pr - qr;
                im[i + j + half] = pi - qi;
            }
        }
    }

    // 功率幅值：加窗正弦峰值 = A * sum(hann) / 2 ⇒ 恢复真实幅值 A 需乘 2/sum(hann)
    // （Hann 相干增益 0.5 ⇒ 等价 4/N；旧写 2/N 把正弦幅值整体低估了 6dB）。
    float mag[FFT_SIZE / 2];
    const float NORM = 2.0f / hann_sum_;
    for (int i = 0; i < FFT_SIZE / 2; i++) {
        mag[i] = std::sqrt(re[i] * re[i] + im[i] * im[i]) * NORM;
    }

    const float DB_FLOOR = -60.0f;
    const float RELEASE_PER_CALL = 0.05f;  // 每次调用衰减 5%（60fps 下 ~0.6s 余辉）
    for (int b = 0; b < nb; b++) {
        float peak = 0.0f;
        for (int k = band_lo_[b]; k < band_hi_[b] && k < FFT_SIZE / 2; k++) {
            if (mag[k] > peak) peak = mag[k];
        }
        float db = (peak > 1e-6f) ? 20.0f * std::log10(peak) : DB_FLOOR;
        float v = (db - DB_FLOOR) / (0.0f - DB_FLOOR);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        float s = bars_smooth_[b];
        bars_smooth_[b] = (v > s) ? v : (s - RELEASE_PER_CALL < v ? v : s - RELEASE_PER_CALL);
        bars_out[b] = bars_smooth_[b];
    }
    return true;
}
