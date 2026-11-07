#ifndef JISHI_PIPELINE_STARTUP_PROBE_H
#define JISHI_PIPELINE_STARTUP_PROBE_H

// 【启动分段计时（2026-10-17）】跨文件的轻量打点器。
//
// MNP_STARTUP_PROFILE=1 时，各阶段打印 "[STARTUP] <phase>=<ms>"（距进程
// 启动的单调时钟毫秒数），供 bench/bench_startup.sh 定位冷启动瓶颈。
// 默认关闭：不污染既有门禁的日志判据（多处 grep 依赖精确行格式）。
//
// 用法：mnpStartupProbeTick("decoder_init");
//      头文件内定义 + inline，避免为一条诊断代码新增编译单元。

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <mutex>

inline double mnpStartupProbeMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

// 进程起点：由 main() 首行调用一次；未调用时以首次打点为基准（差值仍具参考性）
inline double& mnpStartupProbeOriginMs() {
    static double origin = -1.0;
    return origin;
}

inline void mnpStartupProbeInit() {
    mnpStartupProbeOriginMs() = mnpStartupProbeMs();
}

// ── 【#77 缺页/工作集】────────────────────────────────────────────
// 静置后首启的惩罚在 s2c 里分成好几截（config_load 之前 219ms + 管线构造 156ms），
// 而连跑时全部归零。"多处各花一整块、且只在冷的时候出现"这个**形状**本身指向
// 工作集被裁剪后重新缺页，而不是某个函数的算法成本。这一对计数器就是用来判掉它的：
// 每个打点旁边输出"距上一个打点新增的缺页数"与"当前工作集"。若某一段 200ms 伴随
// 几万~几十万缺页 ⇒ 成立；若几乎不变 ⇒ 换方向（杀软首访、句柄冷、AV 扫描）。
struct MnpProbeMem {
    unsigned long long faults;   // 累计缺页（Windows PageFaultCount / Linux minflt+majflt）
    unsigned long long major;    // Linux 才有意义：major fault（真要读盘的）；Windows 记 0
    unsigned long long ws_bytes; // 当前工作集
    bool ok;
};

#ifdef _WIN32
// 手写 PROCESS_MEMORY_COUNTERS 的兼容布局（DWORD + 8×SIZE_T，x64 下 72 字节），
// 为的是**不在这个被多处 include 的头里拉 windows.h/psapi.h**——那会牵连 FFmpeg 头。
// K32GetProcessMemoryInfo 由 kernel32 导出（默认就链），extern "C" 才解得不带修饰的名字。
struct MnpWinPMC {
    unsigned long cb;
    unsigned long page_fault_count;
    unsigned long long peak_working_set;
    unsigned long long working_set;
    unsigned long long quota_peak_paged;
    unsigned long long quota_paged;
    unsigned long long quota_peak_nonpaged;
    unsigned long long quota_nonpaged;
    unsigned long long pagefile;
    unsigned long long peak_pagefile;
};
extern "C" __declspec(dllimport) int __stdcall
K32GetProcessMemoryInfo(void* process, MnpWinPMC* pmins, unsigned long cb);
#define MNP_CURRENT_PROCESS ((void*)(long long)-1)   // GetCurrentProcess() 就是伪句柄 -1
#endif

inline MnpProbeMem mnpStartupProbeMem() {
    MnpProbeMem m = {0, 0, 0, false};
#ifdef _WIN32
    MnpWinPMC pmc;
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(MNP_CURRENT_PROCESS, &pmc, pmc.cb)) {
        m.faults = pmc.page_fault_count;
        m.ws_bytes = pmc.working_set;
        m.ok = true;
    }
#else
    // /proc/self/stat 的第 2 个字段是 comm，里面可能有空格和括号 ⇒ 从**最后**一个 ')'
    // 之后开始数。⚠ ')' 之后的第一个 token 是 **state 字符**（R/S/D…），不是整数：
    //   按 %*d 跳会让字段整体错一位，sscanf 静默匹配失败、这行就什么都不印。
    //   字段序（proc(5)）：3 state, 4 ppid, 5 pgrp, 6 session, 7 tty_nr, 8 tpgid,
    //   9 flags, 10 minflt, 11 cminflt, 12 majflt。只取 10 与 12——Linux 的 vsize 不是
    //   工作集语义，硬凑一个字段只会让两个平台的读数看起来"同一件事"。
    FILE* f = fopen("/proc/self/stat", "r");
    if (f) {
        char buf[2048];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        char* p = (n ? strrchr(buf, ')') : 0);
        unsigned long long minflt = 0, majflt = 0;
        if (p && sscanf(p + 1,
                        " %*c %*d %*d %*d %*d %*d %*d %llu %*d %llu",
                        &minflt, &majflt) == 2) {
            m.faults = minflt + majflt;
            m.major = majflt;
            m.ws_bytes = 0;   // Linux 侧不报工作集（见上面注释），打印里也就不会出现它
            m.ok = true;
        }
    }
#endif
    return m;
}

// 打点器是否开着（诊断行与 [STARTUP] 必须共用这一个判断，否则会出现
// "有耗时没有身份"或"有身份没有耗时"的半截现场——#67 要的正是同一批里两者都在）
inline bool mnpStartupProbeEnabled() {
    const char* on = getenv("MNP_STARTUP_PROFILE");
    return on && on[0] != '0';
}

inline void mnpStartupProbeTick(const char* phase) {
    if (!mnpStartupProbeEnabled()) return;
    // 【G⑧】GPU 路径的 libass 预初始化在 worker 上打点，与主线程并发；
    // 下面的缺页/上次写是跨打点的静态量，必须串行（只在探针开启时付锁）。
    static std::mutex probe_mu;
    std::lock_guard<std::mutex> probe_lk(probe_mu);
    double origin = mnpStartupProbeOriginMs();
    const double now = mnpStartupProbeMs();
    if (origin < 0.0) {
        origin = now;
        mnpStartupProbeOriginMs() = origin;
    }
    // 【#77】同一行里带上"这一段新增多少缺页 / 当前工作集"。绝对值没法看，差值才是证据；
    //   行首格式 [STARTUP] <phase>=<ms> 一字不动 ⇒ 现有门禁的 sed/grep 全部照旧生效。
    static unsigned long long prev_faults = 0;
    // 【#76 候选①】`now` 取在下面那次 fprintf **之前**，所以第 N 段的区间里含着
    //   第 N−1 个 tick 写 stderr 的时间。不把它单独报出来，"这一段慢"和"上一次写被卡"
    //   就永远分不开——而这两者的修法完全不同。
    static double prev_write_ms = -1.0;
    const MnpProbeMem m = mnpStartupProbeMem();
    char mem_txt[128] = "";
    if (m.ok) {
        const unsigned long long d = (prev_faults && m.faults >= prev_faults)
                                        ? (m.faults - prev_faults) : 0;
        prev_faults = m.faults;
        // "没量过"和"量到 0.0ms"必须是两个不同的读数（#61 那条三态口径，同一个坑不踩第三次）
        char wfield[24];
        if (prev_write_ms < 0.0) snprintf(wfield, sizeof(wfield), "NA");
        else snprintf(wfield, sizeof(wfield), "%.1fms", prev_write_ms);
#ifdef _WIN32
        snprintf(mem_txt, sizeof(mem_txt), "  Δ缺页=%llu 工作集=%.1fMB 上次写=%s",
                 d, (double)m.ws_bytes / (1024.0 * 1024.0), wfield);
#else
        snprintf(mem_txt, sizeof(mem_txt),
                 "  Δ缺页=%llu(含 major=%llu) 工作集=NA 上次写=%s",
                 d, m.major, wfield);
#endif
    }
    const double pre_write = mnpStartupProbeMs();
    fprintf(stderr, "[STARTUP] %s=%.1f ms%s\n", phase, now - origin, mem_txt);
    prev_write_ms = mnpStartupProbeMs() - pre_write;
    fflush(stderr);   // 写完就确认落盘 ⇒ 这一笔时间归到"本行的写"，不会漂到下一段里
}

#endif  // JISHI_PIPELINE_STARTUP_PROBE_H
