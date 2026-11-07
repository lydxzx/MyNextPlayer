#ifndef JISHI_PIPELINE_STARTUP_PROBE_C_H
#define JISHI_PIPELINE_STARTUP_PROBE_C_H

// 【启动分段计时】C 兼容打点入口（供 gl_renderer.c 等 C 编译单元使用）。
// 与 startup_probe.h（C++）共享同一时间原点：main() 首行的
// mnpStartupProbeInit()。MNP_STARTUP_PROFILE=1 时输出
// "[STARTUP] <phase>=<距进程启动 ms>"，默认关闭零输出。
//
// 实现位于 src/pipeline/async_pipeline.cpp（mnp_startup_c_tick）。

#ifdef __cplusplus
extern "C" {
#endif

void mnp_startup_c_tick(const char* phase);

// 打点器是否开着。诊断行必须与 [STARTUP] 共用同一个开关：分开写就会出现
// "有耗时没身份 / 有身份没耗时"的半截现场，而 #67 要的是同一批里两者都在。
int mnp_startup_c_enabled(void);

#ifdef __cplusplus
}
#endif

#endif  // JISHI_PIPELINE_STARTUP_PROBE_C_H
