#ifndef SPECTRUM_ANALYZER_H
#define SPECTRUM_ANALYZER_H

// 【P3.3 频谱 OSD】音频频谱分析器
// 数据流：SDL 音频回调线程 feed()（seqlock 快照，绝不阻塞回调——修改2 铁律）
//        → 渲染线程 compute()（汉宁窗 + 512 点 FFT + 对数分带 + dB 归一 + 平滑）
// 纯逻辑无 SDL/渲染依赖，可独立单测（tests/test_spectrum.cpp）

#include <atomic>
#include <cstddef>
#include <cstdint>

class SpectrumAnalyzer {
public:
    static constexpr int FFT_SIZE = 512;    // 分析窗（帧）
    static constexpr int MAX_BARS = 32;     // 输出频带数上限

    explicit SpectrumAnalyzer(int n_bars = 24);

    // 回调线程：把交错 S16 PCM 写入快照（拷贝前 512 帧混成单声道，覆盖式）
    // total_samples = 交错样本总数（含所有通道）；仅回调线程调用
    void feed(const int16_t* interleaved, size_t total_samples, int channels);

    // 渲染线程：快照有效时计算频带能量，写入 bars_out[0..n_bars)
    // 返回 false = 快照被并发覆盖/尚无数据（调用方跳过本帧即可）
    // 值域 0.0~1.0（-60dB→0，0dB→1），带内平滑（attack 即时 / release 衰减）
    bool compute(float* bars_out, int n_bars);

    int barCount() const { return n_bars_; }

private:
    void buildTables();                     // bit-reversal + twiddle + 汉宁窗
    int  bandBinStart(int band) const;      // 对数分带起 bin

    // seqlock 快照（回调唯一写者，渲染读侧校验序号）
    std::atomic<uint32_t> seq_{0};          // 偶=稳定 奇=写入中
    float snapshot_[FFT_SIZE] = {0};        // 单声道混合（-1..1）
    bool has_data_ = false;                 // 非 atomic：读侧由 seqlock 保护

    // FFT 预生成表
    uint32_t rev_[FFT_SIZE];
    float    cos_[FFT_SIZE / 2];
    float    sin_[FFT_SIZE / 2];
    float    hann_[FFT_SIZE];

    // 分带与平滑状态
    int   n_bars_;
    int   band_lo_[MAX_BARS];
    int   band_hi_[MAX_BARS];               // [lo, hi) bin 区间
    float bars_smooth_[MAX_BARS] = {0};
};

#endif  // SPECTRUM_ANALYZER_H
