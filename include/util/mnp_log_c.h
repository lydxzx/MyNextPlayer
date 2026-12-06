#ifndef MNP_LOG_C_H
#define MNP_LOG_C_H

// =====================================================================
// util/log.h 的 C 镜像：.c 编译单元（gl_renderer/gl_overlay_gl/vk_init 等）
// 没法直接用 C++ 的 MNP_LOG* 宏（绑 jishi::log 命名空间 + std::string），
// 这里用同名的宏桥到同一条日志管线——同一级别门控、同一环形缓冲、
// 同一落盘文件（MNP_LOG_FILE）。C 代码不要自带 printf/fprintf 直写。
//
// 约束与 util/log.h 相同：
//   - tag 只取 docs/LOGGING.md 的固定子系统清单，一行一个方括号前缀；
//   - 事件名点分层（event.name），键值对 key=value；
//   - error=功能失败、warn=可恢复、info=状态变化、debug=取证。
// =====================================================================

#include <stdarg.h>

// 编译期格式检查（与 include/util/log.h 的 MNP_LOG_PRINTF_ATTR 同义）：
// GCC/Clang 在编译 .c 时就能抓出"格式串与参数不匹配"；MSVC 无等价属性，退化为空。
// 原型名用保留拼写 __printf__：与 printf 等价，且不会触发裸输出门禁的误报。
#ifndef MNP_LOG_PRINTF_ATTR
#if defined(__GNUC__) || defined(__clang__)
#define MNP_LOG_PRINTF_ATTR(fmt_idx, arg_idx) \
    __attribute__((__format__(__printf__, fmt_idx, arg_idx)))
#else
#define MNP_LOG_PRINTF_ATTR(fmt_idx, arg_idx)
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* level: 0=error 1=warn 2=info 3=debug；sink: 0=stdout 1=stderr。
   实现在 src/util/log_c.cpp（编译进 player_core，与 C++ 同管线）。 */
MNP_LOG_PRINTF_ATTR(4, 5)
void mnp_log_emit_c(int level, int sink, const char* tag, const char* fmt, ...);

#ifdef __cplusplus
}
#endif

#define MNP_LOGD_OUT(tag, ...) mnp_log_emit_c(3, 0, tag, __VA_ARGS__)
#define MNP_LOGD_ERR(tag, ...) mnp_log_emit_c(3, 1, tag, __VA_ARGS__)
#define MNP_LOGI_OUT(tag, ...) mnp_log_emit_c(2, 0, tag, __VA_ARGS__)
#define MNP_LOGI_ERR(tag, ...) mnp_log_emit_c(2, 1, tag, __VA_ARGS__)
#define MNP_LOGW_ERR(tag, ...) mnp_log_emit_c(1, 1, tag, __VA_ARGS__)
#define MNP_LOGE_ERR(tag, ...) mnp_log_emit_c(0, 1, tag, __VA_ARGS__)
#define MNP_LOGE_OUT(tag, ...) mnp_log_emit_c(0, 0, tag, __VA_ARGS__)

#endif /* MNP_LOG_C_H */
