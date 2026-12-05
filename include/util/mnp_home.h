#ifndef MNP_HOME_H
#define MNP_HOME_H

// 家目录判定的唯一入口（C/C++ 两栖、header-only）。
//
// 为什么需要它：全仓原先有四种写法（HOME 优先 / USERPROFILE 优先 / 只看其中一个 /
// 只给 POSIX 兜底）。Windows 原生进程（非 Git Bash）通常没有 HOME，只查 HOME 的
// 调用点会静默失效（自定义键位、遥测、崩溃标记）；反过来 Git Bash 的 HOME 是
// /c/Users/... 这种 POSIX 形，不能当原生路径用。统一语义：
//   Windows：USERPROFILE 优先，缺失才退回 HOME；
//   POSIX  ：HOME。
//
// 返回 getenv 的静态存储指针（不分配、不释放）；未设置返回 NULL。
// 注意：本函数内部是唯一允许出现裸 getenv("HOME")/getenv("USERPROFILE") 的地方。

#include <stddef.h>
#include <stdlib.h>

static const char* mnp_home_dir(void) {
#ifdef _WIN32
    const char* h = getenv("USERPROFILE");
    if (!h || !*h) h = getenv("HOME");
#else
    const char* h = getenv("HOME");
#endif
    return (h && *h) ? h : NULL;
}

#ifdef __cplusplus
#include <string>
namespace jishi {
namespace util {
inline std::string homeDir() {
    const char* h = mnp_home_dir();
    return h ? std::string(h) : std::string();
}
}  // namespace util
}  // namespace jishi
#endif

#endif  // MNP_HOME_H
