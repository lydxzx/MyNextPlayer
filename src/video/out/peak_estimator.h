// 【P1-2b/修改367】HDR 源峰值估计（简单直方图，非完整分析）
//
// 为什么需要：HDR10 静态元数据（MaxCLL）缺失时，PQ 源按 10000nits 归一化，
// hable/mobius/reinhard 三档会把实际只有几百 nits 的中间调压得很暗。
// 做法：每 MNP_PEAK_EST_PERIOD 帧把视频 pass 缩到 64x36 再画一次（着色器 probe
// 分支直接输出**源 PQ 信号**），读回像素后取 max(R,G,B) 的 99.5 分位 → PQ EOTF
// → nits/203。快升慢降（+ 立即、− 每轮 3%），避免场景切换时画面忽明忽暗。
//
// 边界：只对 PQ 源生效（HLG 是场景参考，没有"峰值"语义）；有 MaxCLL 时以元数据为准。
#ifndef MNP_PEAK_ESTIMATOR_H
#define MNP_PEAK_ESTIMATOR_H

#include <math.h>
#include <string.h>

#define MNP_PEAK_EST_W 64
#define MNP_PEAK_EST_H 36
#define MNP_PEAK_EST_PERIOD 45   // 渲染帧数：24~30fps 下约 1.5~1.9s 一次

typedef struct {
    float peak_203;    // 0 = 尚无估计（着色器按 TRC 默认峰值）
    int   countdown;   // 还有多少帧到下一次采样
    int   updates;     // 采样次数（自证用）
} MnpPeakEstimator;

static inline void mnp_peak_est_reset(MnpPeakEstimator* e) {
    if (!e) return;
    memset(e, 0, sizeof(*e));
}

// 返回 1 = 本帧该采样（调用方负责 probe 绘制与读回）
static inline int mnp_peak_est_due(MnpPeakEstimator* e) {
    if (!e) return 0;
    if (e->countdown > 0) {
        e->countdown--;
        return 0;
    }
    e->countdown = MNP_PEAK_EST_PERIOD;
    return 1;
}

static inline double mnp_peak_pq_eotf(double v) {
    const double m1 = 0.1593017578125, m2 = 78.84375;
    const double c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    if (v <= 0.0) return 0.0;
    double p = pow(v, 1.0 / m2);
    double n = p - c1;
    if (n < 0.0) n = 0.0;
    double d = c2 - c3 * p;
    if (d <= 1e-9) return 1.0;
    return pow(n / d, 1.0 / m1);
}

// rgba：probe 采样图（RGBA8，PQ 信号编码在 RGB）；n = 像素数。
// 返回 1 = 估计值有明显变化，调用方应打一行日志（值是 e->peak_203）。
static inline int mnp_peak_est_feed(MnpPeakEstimator* e, const unsigned char* rgba, int n) {
    if (!e || !rgba || n <= 0) return 0;
    int hist[256];
    memset(hist, 0, sizeof(hist));
    for (int i = 0; i < n; ++i) {
        const unsigned char* p = rgba + (size_t)i * 4;
        int m = p[0] > p[1] ? p[0] : p[1];
        if (p[2] > m) m = p[2];
        hist[m]++;
    }
    // 去掉最亮的 0.5% 像素再取峰值：防单像素热噪/字幕描边把整幅压暗
    int cut = (int)((double)n * 0.005);
    if (cut < 1) cut = 1;
    int acc = 0, bin = 255;
    for (int i = 255; i >= 0; --i) {
        acc += hist[i];
        if (acc > cut) { bin = i; break; }
    }
    double nits = mnp_peak_pq_eotf(((double)bin + 0.5) / 255.0) * 10000.0;
    float est = (float)(nits / 203.0);
    if (est < 1.0f) est = 1.0f;      // 下限 203nits：比 SDR 白还"暗"的峰值不采信，
                                     // 否则暗场会被当成峰值放大成白（峰值→显示白的语义）
    if (est > 49.26f) est = 49.26f;  // 10000nits 上限
    float prev = e->peak_203;
    if (prev <= 0.0f) {
        e->peak_203 = est;
    } else if (est >= prev) {
        e->peak_203 = est;           // 快升
    } else {
        float decayed = prev * 0.97f;   // 慢降
        e->peak_203 = (est > decayed) ? est : decayed;
    }
    e->updates++;
    if (prev <= 0.0f) return 1;
    float diff = e->peak_203 - prev;
    if (diff < 0.0f) diff = -diff;
    return diff > 0.10f * prev ? 1 : 0;
}

#endif  // MNP_PEAK_ESTIMATOR_H
