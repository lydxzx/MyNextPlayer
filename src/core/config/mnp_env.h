#ifndef MNP_ENV_H
#define MNP_ENV_H

/* 【修改391】MNP_* 环境开关的统一读取点（header-only，C/C++ 两栖）。
 *
 * 结构债收口：全仓 142 处散落的 getenv("MNP_*") 纯搬运到这一个入口。
 * 语义与 getenv 完全一致——每次调用都实时读取环境变量，原本支持
 * 运行中热切换的调用点行为保持；返回 nullptr 表示未设置，由调用方
 * 按各自的默认值处理（与原逐点写法一字不差）。
 *
 * 为什么 header-only（static 而非 extern "C"+.cpp）：test_control_bar、
 * test_audio_wsola、mnp_media_service 等目标直接编译单个源文件、不链
 * player_core，库符号对它们不可见；static 定义每个翻译单元自带一份
 * 纯转发函数，零链接依赖（实测 .cpp 方案在这三个目标上 undefined
 * reference）。各文件均已调用本函数，无 unused-static 告警之虞。
 * 收益：单点可发现（docs/SWITCHES.md 的开关从此有唯一入口可查）、
 * 后续加缓存/去重告警/解析辅助只改这一个头文件。
 */
#include <stdlib.h>   /* getenv：C/C++ 两侧都取全局命名空间声明 */

static const char* mnp_env(const char* name) {
    return getenv(name);
}

#endif /* MNP_ENV_H */
