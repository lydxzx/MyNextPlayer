#ifndef MNP_POSIX_COMPAT_H
#define MNP_POSIX_COMPAT_H

// 【Windows 测试目标纳入构建纪律】MSVC 缺的 POSIX 兼容层。
//
// 与 include/common/mnp_time.h 同一套机制：根 CMakeLists 在 MSVC 下用
// `/FI` 强制包含，避免逐个源文件写平台分叉。本头**只对测试目标挂**
// （见 mnp_add_test 里的 if(WIN32) 分支）——产品代码不需要 setenv/access
// 这些符号，挂了反而把测试的临时补丁烙进生产二进制里。
//
// 覆盖的实测缺口（2026-10-20 全目标构建清点）：
//   setenv            C3861  ×7 个测试文件（test_keybind/p3_1/p3_2/
//                        playlist_switch/seek_e2e/subtitle_switch）
//   access + R_OK     配合 <unistd.h> 缺失（test_osd_font / test_osd_lifecycle
//                        只为这一件事 include unistd.h）
//   unlink            同类（POSIX 文件操作）
//   M_PI              C2065  test_eq_drc——MSVC 的 <cmath> 默认不暴露数学常量，
//                        必须在任何 <cmath> 之前定义 _USE_MATH_DEFINES，
//                        所以只能放在这里由 /FI 顶到最前
//
// 语义按 POSIX 逐条对齐，不做"差不多就行"的替代：
//   setenv(name,value,overwrite=0) 已存在时**保留原值**并成功返回；
//   unsetenv 用 "name=" 删除（MSVC 的 _putenv 约定：等号后为空即删除）。

#ifdef _MSC_VER

#define _USE_MATH_DEFINES     // 必须在任何 <cmath>/<math.h> 之前——见文件头注释

#include <stdio.h>    // sprintf_s（本头只用 MSVC 安全族，不分叉）
#include <stdlib.h>
#include <string.h>
#include <io.h>       // _access / _unlink
#include <process.h>

#ifndef R_OK
#define R_OK 4        // 与 MSVC _access 的"可读"位同值（0=存在 2=写 4=读）
#endif

// PATH_MAX：MSVC 的 <limits.h> 只有 _MAX_PATH(260)，而测试用它开解析缓冲区。
// 现代 Windows 允许长路径，取 4096 与 Linux 侧量级一致，避免解析结果被截断。
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static inline int mnp_setenv(const char* name, const char* value, int overwrite) {
    if (!name || !value) return -1;
    if (!overwrite && getenv(name)) return 0;   // POSIX：不覆盖时保留原值
    size_t need = strlen(name) + strlen(value) + 2;
    char stackbuf[256];
    char* buf = (need < sizeof(stackbuf)) ? stackbuf : (char*)malloc(need);
    if (!buf) return -1;
    sprintf_s(buf, need, "%s=%s", name, value);
    int rc = _putenv(buf);
    if (buf != stackbuf) free(buf);
    return rc;
}

static inline int mnp_unsetenv(const char* name) {
    if (!name) return -1;
    size_t need = strlen(name) + 2;
    char stackbuf[256];
    char* buf = (need < sizeof(stackbuf)) ? stackbuf : (char*)malloc(need);
    if (!buf) return -1;
    sprintf_s(buf, need, "%s=", name);
    int rc = _putenv(buf);
    if (buf != stackbuf) free(buf);
    return rc;
}

// realpath：MSVC 无同名函数。_fullpath 只做字面规范化、不校验存在性，而 POSIX
// 在路径不存在时返回 NULL——测试正是拿这个返回值"逐个候选字体路径，能解析才
// 继续"，少了这层校验判据就变松（不存在的候选会被当成有效路径放过去）。
// 注：仍不解析符号链接（Windows 侧极少依赖该语义），差异如实记在这儿。
static inline char* mnp_realpath(const char* path, char* resolved) {
    if (!path || !resolved) return NULL;
    if (_access(path, R_OK) != 0) return NULL;
    return _fullpath(resolved, path, PATH_MAX) ? resolved : NULL;
}

#define setenv mnp_setenv
#define unsetenv mnp_unsetenv
#define access _access
#define unlink _unlink
#define realpath mnp_realpath

#endif  /* _MSC_VER */

#endif  /* MNP_POSIX_COMPAT_H */
