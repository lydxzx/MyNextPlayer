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
    for (int i = 0; i < FFT_SIZE; i++) {
        hann_[i] = (float)(0.5 * (1.0 - std::cos(2.0 * M_PI * i / (FFT_SIZE - 1))));
    }
}

void SpectrumAnalyzer::feed(const int16_t* interleaved, size_t total_samples, int channels) {
    if (!interleaved || channels < 1) return;
    // seqlock 写侧：奇序号 = 写入中（回调线程唯一写者，绝不等待/阻塞）
    uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    size_t frames = total_samples / (size_t)channels;
    if (frames > FFT_SIZE) frames = FFT_SIZE;
    const float inv = 1.0f / 32768.0f;
    for (size_t f = 0; f < frames; f++) {
        const int16_t* p = interleaved + f * (size_t)channels;
        int32_t acc = 0;
        for (int c = 0; c < channels; c++) acc += p[c];
        snapshot_[f] = (acc / channels) * inv;
    }
    // 不足 512 帧时余下保留上一窗样本（回调缓冲通常 ≥512 帧，仅低延迟 512 采样边缘场景）

    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(s + 2, std::memory_order_relaxed);
    has_data_ = true;
}

bool SpectrumAnalyzer::compute(float* bars_out, int n_bars) {
    if (!bars_out || n_bars <= 0) return false;
    int nb = (n_bars < n_bars_) ? n_bars : n_bars_;

    // seqlock 读侧：序号奇 = 写入中；前后不一致 = 被覆盖 → 放弃本帧（渲染端跳过）
    uint32_t s1 = seq_.load(std::memory_order_acquire);
    if (s1 & 1) return false;
    if (!has_data_) return false;
    float re[FFT_SIZE];
    std::memcpy(re, snapshot_, sizeof(re));
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t s2 = seq_.load(std::memory_order_relaxed);
    if (s1 != s2) return false;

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

    // 功率幅值（除以 N/2 恢复真实幅值：未归一化 FFT 峰值 = A*N/2*窗增益）
    // → dB → 归一化 → 分带取峰 → 平滑（attack 即时 / release 余辉）
    float mag[FFT_SIZE / 2];
    const float NORM = 2.0f / FFT_SIZE;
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
