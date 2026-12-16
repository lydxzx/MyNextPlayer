#ifdef _WIN32
// =====================================================================
// GL/Vulkan 也拿到合成栅格与真呈现取证（Windows）
//
// 为什么能共用 D3D11 的那一套：
//   · vsync 周期问的是 DWM 的 rateRefresh（有理数 Hz），它描述的是**合成节拍**，
//     与哪个渲染 API 无关；d3d_vsync_ns 的注释已否证"从帧间隔拟合"和"标称 60Hz"。
// · [MNPVBLK] 用 DXGI 桌面输出自己报的 WaitForVBlank，**不需要** D3D11 设备；
//     这里只造一个 DXGIFactory 找 AttachedToDesktop 的输出。
//   · [MNPPRES] 由 Renderer::swapWindow() 在 GL 的 SwapBuffers 返回后调用，
// 与 D3D11 的 d3d_swap 同一格式（qpc_freq/seq/q），cadence_stats 不用改解析。
//
// 线程不 join：WaitForVBlank 无超时，收尾时置旗后不管它（与 #105 同策略；
// 线程持有自己 AddRef 的 IDXGIOutput 引用）。
// =====================================================================
#include "video/out/win_vsync_trace.h"
#include "core/config/mnp_env.h"
#include "util/detached_thread.h"
#include "video/out/present_sync.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

// 【为什么没有停旗】GL/Vulkan 的 vblank 取证是 detached 的"可抛弃观察者"：
// WaitForVBlank 没有超时，收尾时 join 会卡死在熄屏/驱动不再翻帧的机器上
// （本仓库栽过"停在 join"）。旧代码曾留过一个全仓无置真点的停旗变量，
// 读起来像可停、实际只能随进程结束——这里删掉这个假悬念，语义写死为
// "取证线程随进程退出"。（D3D11 后端的同名线程另有 shared 停旗，
// 因为它的后端对象会在会话内重建。）
bool present_trace_on() {
    static const bool on = [] {
        const char* s = mnp_env("MNP_PRESENT_TRACE");
        return s && s[0] && s[0] != '0';
    }();
    return on;
}

bool avdisp_on() { return mnp_present_sync_enabled() != 0; }
bool phase_lock_on() {
    static const bool on = [] {
        const char* s = mnp_env("MNP_PACE_PHASE_LOCK");
        return !(s && s[0] == '0');
    }();
    return on;
}
bool need_vblank() { return present_trace_on() || avdisp_on() || phase_lock_on(); }

void vblank_loop(IDXGIOutput* out) {
    LARGE_INTEGER freq{}, t{};
    QueryPerformanceFrequency(&freq);
    unsigned long long k = 0;
    const bool print = present_trace_on();
    if (print) fprintf(stderr, "[Decoder] qpc_freq=%lld\n", (long long)freq.QuadPart);
    for (;;) {
        HRESULT hr = out->WaitForVBlank();
        QueryPerformanceCounter(&t);
        if (FAILED(hr)) {
            if (print) {
                fprintf(stderr, "[Decoder] wait_failed hr=0x%08lx ⇒ 栅格取证中止\n",
                        (unsigned long)hr);
            }
            break;
        }
        mnp_present_sync_vblank(t.QuadPart);
        if (print) fprintf(stderr, "[Decoder] k=%llu q=%lld\n", k, (long long)t.QuadPart);
        ++k;
    }
    out->Release();
}

bool start_vblank_trace() {
    const bool print = present_trace_on();
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f)) || !f) {
        if (print) fprintf(stderr, "[GL] MNP_PRESENT_TRACE：vsync 栅格取证起不来 ⇒ 造不出 DXGI factory\n");
        else if (avdisp_on()) fprintf(stderr, "[Sync] vblank 观察起不来：造不出 DXGI factory\n");
        return false;
    }
    IDXGIOutput* pick = nullptr;
    for (UINT ai = 0; !pick; ++ai) {
        IDXGIAdapter1* ad = nullptr;
        if (f->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
        if (!ad) break;
        for (UINT oi = 0; !pick; ++oi) {
            IDXGIOutput* out = nullptr;
            if (ad->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
            if (!out) break;
            DXGI_OUTPUT_DESC d{};
            if (SUCCEEDED(out->GetDesc(&d)) && d.AttachedToDesktop) pick = out;
            else out->Release();
        }
        ad->Release();
    }
    f->Release();
    if (!pick) {
        if (print) fprintf(stderr, "[GL] MNP_PRESENT_TRACE：vsync 栅格取证起不来 ⇒ 没有桌面输出\n");
        else if (avdisp_on()) fprintf(stderr, "[Sync] vblank 观察起不来：没有桌面输出\n");
        return false;
    }
    jishi::util::DetachedThread::spawn(vblank_loop, pick);
    if (print) fprintf(stderr, "[GL] MNP_PRESENT_TRACE：vsync 栅格取证已启动（DXGI desktop output）\n");
    return true;
}

}  // namespace

extern "C" long long mnp_win_vsync_ns(void*) {
    DWM_TIMING_INFO ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = sizeof(ti);
    const HRESULT hr = DwmGetCompositionTimingInfo(nullptr, &ti);
    // qpcRefreshPeriod 在头文件里叫 "Actual period"，rateRefresh
    // 是标称刷新率（实测 48Hz 会在 48.000~48.015 间抖）。只在 env 打开时打一次。
    static const bool dbg = [] { const char* v = mnp_env("MNP_DWMDBG"); return v && *v && v[0] != '0'; }();
    if (dbg) {
        static bool once = false;
        if (!once) {
            once = true;
            LARGE_INTEGER qf{};
            QueryPerformanceFrequency(&qf);
            fprintf(stderr, "[Window] sizeof=%zu hr=0x%08lx rate=%u/%u qpc_period=%llu "
                            "(%.4fms) qpc_vblank=%llu cRefresh=%llu\n",
                    sizeof(ti), (unsigned long)hr, ti.rateRefresh.uiNumerator,
                    ti.rateRefresh.uiDenominator,
                    (unsigned long long)ti.qpcRefreshPeriod,
                    qf.QuadPart > 0 ? (double)ti.qpcRefreshPeriod * 1000.0 / qf.QuadPart : 0.0,
                    (unsigned long long)ti.qpcVBlank, (unsigned long long)ti.cRefresh);
        }
    }
    if (FAILED(hr)) return 0;
    if (ti.rateRefresh.uiNumerator == 0) return 0;
    const double hz = (double)ti.rateRefresh.uiNumerator /
                      (double)ti.rateRefresh.uiDenominator;
    if (hz < 10.0 || hz > 1000.0) return 0;
    return (long long)(1e9 / hz);
}

extern "C" void mnp_win_present_trace_mark(void) {
    if (!need_vblank()) return;
    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    const bool print = present_trace_on();
    // 旗标只在取证线程真正起来后置位；首攻失败（造不出 factory / 无桌面输出 /
    // 线程创建失败）不置位，下一次 present 再试，避免"试过一次就永久放弃"。
    static std::atomic<bool> started{false};
    if (!started.load(std::memory_order_relaxed)) {
        if (start_vblank_trace()) {
            started.store(true, std::memory_order_relaxed);
            if (print) fprintf(stderr, "[Renderer] qpc_freq=%lld\n", (long long)freq.QuadPart);
        }
    }
    static unsigned long long seq = 0;
    if (print) fprintf(stderr, "[Renderer] seq=%llu q=%lld\n", seq, (long long)now.QuadPart);
    ++seq;
}

#endif  // _WIN32
