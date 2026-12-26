#ifndef SPECTRUM_ANALYZER_H
#define SPECTRUM_ANALYZER_H

// 【频谱 OSD】音频频谱分析器
// 数据流：SDL 音频回调线程 feed()（seqlock 快照，绝不阻塞回调——铁律）
//        → 渲染线程 compute()（汉宁窗 + 512 点 FFT + 对数分带 + dB 归一 + 平滑）
// 纯逻辑无 SDL/渲染依赖，可独立单测（tests/test_spectrum.cpp）

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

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

    // 双方均 try_lock 的非阻塞快照锁：回调线程拿不到锁立即放弃本次写入（绝不等待），
    // 渲染线程拿不到锁立即返回 false 跳过本帧。内部维护连续环形单声道样本历史，
    // 短回调（<512 帧）也不会把不相邻的时间片拼在同一 FFT 窗内。
    mutable std::mutex mu_;
    float ring_[FFT_SIZE] = {0};            // 最近 FFT_SIZE 帧的单声道混音（-1..1）
    int ring_pos_ = 0;                      // 环形缓冲下一写入位置
    bool has_data_ = false;                 // 受 mu_ 保护

    // FFT 预生成表
    uint32_t rev_[FFT_SIZE];
    float    cos_[FFT_SIZE / 2];
    float    sin_[FFT_SIZE / 2];
    float    hann_[FFT_SIZE];
    float    hann_sum_ = 1.0f;              // 汉宁窗相干增益分母 sum(hann)

    // 分带与平滑状态
    int   n_bars_;
    int   band_lo_[MAX_BARS];
    int   band_hi_[MAX_BARS];               // [lo, hi) bin 区间
    float bars_smooth_[MAX_BARS] = {0};
};

#endif  // SPECTRUM_ANALYZER_H
