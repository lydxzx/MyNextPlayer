#ifndef MNP_GL_LOADER_WIN32_H
#define MNP_GL_LOADER_WIN32_H

// =====================================================================
// 【蓝图 K 项·阶段③】Windows GL 加载器头（gl_renderer.c / mnp_render.cpp
// 的 Windows 分支用它替代裸 <GL/gl.h>）
//
// 背景：opengl32.dll 只导出 GL 1.1——gl_renderer.c 直接调用的 3.3 Core
// 函数（glCreateShader 等 40 个）在 Windows 上既无原型也无符号。
// 本头提供：≥1.2 类型补丁 + 全部原型声明；符号由 mnp_gl_loader_win32.cpp
// 的转发桩在运行期经 wglGetProcAddress 解析（player_core 静态库自带）。
//
// Linux 不受影响：#ifdef _WIN32 整体跳过（跨平台纪律：深度系统零改动）。
// =====================================================================

#ifdef _WIN32

#include <GL/gl.h>

/* MinGW 的 GL/gl.h 是 1.1 时代头——补 ≥1.2 类型。
   用 #define（可 #ifndef 防重）而非 typedef：MinGW 各版本头内容不一，
   typedef 重定义在 C 下是硬错误，宏定义天然幂等。 */
#ifndef GLsizeiptr
#define GLsizeiptr long long
#endif
#ifndef GLintptr
#define GLintptr long long
#endif
#ifndef GLsync
#define GLsync struct __GLsync*
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* GL 3.x 原型（GLchar 一律写 char，规避 MinGW 头 GLchar 缺失/重定义） */
#define MNP_GL_FN(ret, name, params, args) ret name params;
#include "mnp_gl_loader_list.inc"
#undef MNP_GL_FN

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */

#endif /* MNP_GL_LOADER_WIN32_H */
