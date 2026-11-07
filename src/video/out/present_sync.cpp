#ifdef _WIN32
// =====================================================================
// 【第 10 章 A / 修改239】每帧显示时刻误差：提交 QPC ↔ 下一个 vblank QPC
//
// 已有两路原始数据，这里只做配对，不新增观察线程：
//   submit: Renderer::swapWindow() 返回后，presentGpu() 调 mnp_present_sync_submit
//   vblank: D3D11 vblankLoop / win_vsync_trace vblank_loop 调 mnp_present_sync_vblank
//
// 口径：av = video_time − (audio_time@submit + (vblank − submit))
//   submit 之后第一个 vblank 视为该帧的扫描时刻；submit→vblank 超过 100ms 视为
//   停播/丢流，计入 late 但不进分布。
// 注意：这是"估计上屏"，不是显示器的物理扫描确认（DWM/MPO 下没有逐窗口呈现
// 时刻，#105 已取证）；它的用途是给控制环一个显示参考读数，而不是宣称绝对真值。
// =====================================================================
#include "video/out/present_sync.h"
#include "core/config/mnp_env.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <vector>

namespace {

struct Submit {
    long long qpc = 0;
    double video_time = 0.0;
    double audio_time = 0.0;
};

constexpr int kWindow = 60;          // ~2.5s at 24fps
constexpr int kMaxPending = 8;

std::atomic<long long> g_last_vb_qpc{0};

std::mutex g_mu;
std::deque<Submit> g_pending;
std::vector<double> g_av_ms;
std::vector<double> g_submit_ms;
int g_late = 0;
long long g_freq = 0;
double g_fake_ms = 0.0;
bool g_cfg_printed = false;

bool env_on() {
    static const bool on = [] {
        const char* s = mnp_env("MNP_AVDISP");
        return s && s[0] && s[0] != '0';
    }();
    return on;
}

void cfg_once_locked() {
    if (g_cfg_printed) return;
    g_cfg_printed = true;
    if (const char* f = mnp_env("MNP_AVDISP_FAKE_MS")) {
        const double v = atof(f);
        if (std::isfinite(v)) g_fake_ms = v;
    }
    fprintf(stderr, "[Sync] enabled fake_ms=%.1f window=%d\n", g_fake_ms, kWindow);
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    int k = (int)std::ceil(p * (double)v.size()) - 1;
    if (k < 0) k = 0;
    if (k >= (int)v.size()) k = (int)v.size() - 1;
    return v[(size_t)k];
}

void flush_locked() {
    if ((int)g_av_ms.size() < kWindow) return;
    std::vector<double> av = g_av_ms;
    std::vector<double> sub = g_submit_ms;
    std::vector<double> aabs;
    aabs.reserve(av.size());
    for (double v : av) aabs.push_back(std::fabs(v));

    const double av_med = pct(av, 0.5);
    const double av_p90 = pct(aabs, 0.9);
    const double av_max = pct(aabs, 1.0);
    const double sub_med = pct(sub, 0.5);
    const double sub_p90 = pct(sub, 0.9);
    fprintf(stderr,
            "[Sync] n=%d av_med=%+.2fms av_abs_p90=%.2fms av_abs_max=%.2fms "
            "submit_med=%.2fms submit_p90=%.2fms late=%d\n",
            (int)av.size(), av_med, av_p90, av_max, sub_med, sub_p90, g_late);
    g_av_ms.clear();
    g_submit_ms.clear();
    g_late = 0;
}

}  // namespace

extern "C" int mnp_present_sync_enabled(void) {
    return env_on() ? 1 : 0;
}

extern "C" void mnp_present_sync_submit(double video_time, double audio_time) {
    if (!env_on()) return;
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    std::lock_guard<std::mutex> lk(g_mu);
    cfg_once_locked();
    if ((int)g_pending.size() >= kMaxPending) g_pending.pop_front();
    g_pending.push_back({t.QuadPart, video_time, audio_time});
}

extern "C" void mnp_present_sync_vblank(long long qpc) {
    // 【#116】pacer 起始相位锁：即使 AVDISP 关着也记录最近一次 vblank。
    g_last_vb_qpc.store(qpc, std::memory_order_relaxed);
    if (!env_on()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
    }
    if (g_freq <= 0) return;
    while (!g_pending.empty() && g_pending.front().qpc <= qpc) {
        const Submit s = g_pending.front();
        g_pending.pop_front();
        const double delta_ms = 1000.0 * (double)(qpc - s.qpc) / (double)g_freq;
        if (delta_ms > 100.0) {
            ++g_late;   // 停播/丢流：不是这一帧的扫描时刻
            continue;
        }
        const double av_ms =
            (s.video_time - (s.audio_time + delta_ms / 1000.0)) * 1000.0 + g_fake_ms;
        g_av_ms.push_back(av_ms);
        g_submit_ms.push_back(delta_ms);
        if ((int)g_av_ms.size() >= kWindow) flush_locked();
    }
}

extern "C" long long mnp_present_sync_last_vblank_steady_ns(void) {
    const long long q = g_last_vb_qpc.load(std::memory_order_relaxed);
    if (q <= 0) return 0;
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    if (f.QuadPart <= 0) return 0;
    const long long steady_now = (long long)std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const double delta_ns = (double)(t.QuadPart - q) * 1e9 / (double)f.QuadPart;
    if (delta_ns < 0.0 || delta_ns > 1e9) return 0;
    return steady_now - (long long)delta_ns;
}

#endif  // _WIN32
