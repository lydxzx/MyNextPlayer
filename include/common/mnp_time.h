#ifndef MNP_COMMON_TIME_H
#define MNP_COMMON_TIME_H

// ===================================================================
// 【Windows 构建适配】跨平台时间 API 兼容层（C/C++ 双兼容）
//
// 背景：项目在多处使用 POSIX 的 clock_gettime(CLOCK_MONOTONIC) 与
// localtime_r，MSVC 没有这两个 API（表现为 error C3861 "找不到标识符"
// 与 C2065 "CLOCK_MONOTONIC 未声明"）。
//
// 用法：在 CMake 中对 MSVC 加 /FI 强制包含本头文件（见 CMakeLists.txt），
// 源文件无需逐个改 include。
//   - clock_gettime(CLOCK_MONOTONIC, &ts)  →  Windows 用 QueryPerformanceCounter
//     （与 Linux 单调时钟同语义：不受系统时间调整影响）
//   - localtime_r(&t, &tm)                →  Windows 用 localtime_s
//     （注意两者参数顺序相反，宏内已处理）
//
// ⚠️ 本头文件会被强制包含进 .c 文件（gl_renderer.c 等），因此**必须同时
// 兼容 C 与 C++**：C++ 专属结构（namespace）一律用 __cplusplus 包住，
// 否则 C 编译器会报 STL1003 / C2061 等错误。
// ===================================================================

#ifdef _WIN32

// SDL_stdinc.h 会先定义 _USE_MATH_DEFINES 再包含 <math.h>；若同一 TU 里
// libavutil/mathematics.h 更早（它用 #ifndef 定义 M_E 等常量），corecrt 的
// 再次定义会刷 C4005。这里在一切头文件之前定义，让 UCRT 先落地常量、
// 第三方头里的 #ifndef 自然跳过。
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif

#include <windows.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// 单调时钟，与 clock_gettime(CLOCK_MONOTONIC) 语义一致。
//
// 【真机修复】曾用 QueryPerformanceCounter + 函数内 static LARGE_INTEGER
// 缓存频率，结果 Windows 真机上 clock_gettime 返回**负数**时间戳
// （实测 now ≈ -556692 ms）：static 变量的懒初始化不是线程安全的，
// 渲染/音频/demux 多线程首次并发调用时会读到"撕裂"的频率值，
// c.QuadPart * 1000000000LL 溢出 long long → 负数。
// 连锁后果：showOsd 设的 expire = now + 2000 也是负数 →
//   current_time_ms > osd_expire_time_ms_ 立即成立 → OSD 一设立即过期
//   → 所有 OSD（含"播放器已启动"、统计顶栏）在 Windows 上完全不显示。
//
// 改用 GetTickCount64：纯函数、线程安全、单调递增、永不为负、
// 无溢出。精度毫秒级——对本项目的全部消费方（OSD 过期 2000ms、
// 统计/FPS 窗口 500ms、冷启动分段计时）完全够用；音画同步走的是
// 媒体时钟（AVFrame PTS）与音频设备时钟，不依赖本函数。
static inline void mnp_monotonic_now(struct timespec* ts) {
    unsigned long long ms = GetTickCount64();
    ts->tv_sec  = (time_t)(ms / 1000ULL);
    ts->tv_nsec = (long)((ms % 1000ULL) * 1000000ULL);
}

#ifdef __cplusplus
}  // extern "C"
#endif

// CLOCK_MONOTONIC 只作占位（mnp_monotonic_now 不读该值）
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 0
#endif

// clock_gettime 签名：int clock_gettime(clockid_t, struct timespec*)
// 忽略第一个参数，统一走单调时钟（本项目只用到 CLOCK_MONOTONIC）。
#define clock_gettime(clk_id, ts) mnp_monotonic_now(ts)

// localtime_r(const time_t* timer, struct tm* buf)  ← POSIX
// localtime_s(struct tm* const tmDest, time_t const* const sourceTime) ← MSVC
// 参数顺序相反，宏内交换，返回值语义对齐（失败返回 nullptr/NULL）。
#define localtime_r(timer, buf) \
    (localtime_s((buf), (timer)) == 0 ? (buf) : NULL)

#else  // !_WIN32

#include <time.h>

#endif  // _WIN32

#endif  // MNP_COMMON_TIME_H
