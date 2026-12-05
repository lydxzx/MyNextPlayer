// 跨 TU 共享的同步/诊断状态（原为 async_pipeline.cpp 文件级 static）。
// 这些量本就是"每进程一份"的语义；拆出同步策略 TU 后仍需共享，改为
// inline 变量/函数，语义与进程内唯一性不变。
#pragma once

#include <ctime>

#include "core/config/mnp_env.h"
#include "pipeline/startup_probe.h"

extern "C" {
#include <libavutil/frame.h>
}

#ifndef _WIN32
#include <unistd.h>
#endif

namespace jishi {
namespace pipeline {

// 单调毫秒（控制条超时/节流用）
inline long long mnpUiNowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

// SYNCDBG / [VIDEO SYNC] 诊断计数（每进程一份）
inline int g_dbg_renders = 0;      // SYNCDBG：本窗口渲染帧数
inline int g_dbg_drops = 0;        // SYNCDBG：本窗口丢弃帧数
inline int g_sync_log_count = 0;   // [VIDEO SYNC] 打印/速度微调的分帧计数
// 同一帧的两个时刻配对：applySyncPolicy 记下"将要画的那一帧的媒体时间"，
// presentGpu 在 swapWindow 返回后读音频时钟。
inline double g_avres_vt = 0.0;
inline bool g_avres_pending = false;

// 【MEM 取证·MNP_MEM_DIAG】帧像素缓冲字节（按 buf 累加，与 VideoFrameQueue::heldBytes 同口径）
inline long long mnpFrameBytes(const AVFrame* f) {
    if (!f) return 0;
    long long n = 0;
    for (int i = 0; i < AV_NUM_DATA_POINTERS && f->buf[i]; ++i) {
        n += (long long)f->buf[i]->size;
    }
    return n;
}

// 【MEM 取证】进程 RSS（MB）。Windows 走 startup_probe.h 的 K32GetProcessMemoryInfo
// 手写布局；Linux 读 /proc/self/statm。只被 MNP_MEM_DIAG 周期打印调用。
inline double mnpProcessRssMb() {
#ifdef _WIN32
    MnpProbeMem m = mnpStartupProbeMem();
    return m.ok ? (double)m.ws_bytes / (1024.0 * 1024.0) : -1.0;
#else
    FILE* fp = fopen("/proc/self/statm", "r");
    if (!fp) return -1.0;
    long pages = 0, resident = 0;
    const int ok = fscanf(fp, "%ld %ld", &pages, &resident);
    fclose(fp);
    if (ok != 2) return -1.0;
    return (double)resident * (double)sysconf(_SC_PAGESIZE) / (1024.0 * 1024.0);
#endif
}

// MNP_FF_DIAG_STARVED 兼容入口（测试钩子只有开/关两种状态，缓存一次）。
inline bool ffDiagStarved() {
    static int cached = -1;
    if (cached < 0) cached = mnp_env("MNP_FF_DIAG_STARVED") ? 1 : 0;
    return cached == 1;
}

}  // namespace pipeline
}  // namespace jishi
