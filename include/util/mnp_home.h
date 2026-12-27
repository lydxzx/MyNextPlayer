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
// 注意：裸 getenv("HOME")/getenv("USERPROFILE") 全仓只允许两处：
//   1) 本函数——家目录判定的唯一语义收口（Windows USERPROFILE 优先，POSIX HOME）；
//   2) include/util/log.h 的 defaultLogDir()（仅 POSIX 分支）——它是一条
//      "XDG_STATE_HOME → $HOME/.local/state → current_path" 的三级回退链，
//      helper 只能提供 HOME 一段，XDG 优先级与 ".local/state" 拼接仍须原地
//      表达；引 helper 只省一行 getenv 反增 include 依赖。登记为例外，非遗漏。

#include <stddef.h>
#include <stdlib.h>

static inline const char* mnp_home_dir(void) {
#ifdef _WIN32
    const char* h = getenv("USERPROFILE");
    if (!h || !*h) h = getenv("HOME");
#else
    const char* h = getenv("HOME");
#endif
    return (h && *h) ? h : NULL;
}

// 临时目录判定的唯一入口（与家目录同口径，C/C++ 两栖、header-only）。
//
// 为什么需要它：帧转储 / 截图 / vk 与此相关的三处代码各自写了一遍
// "Windows 取 TEMP、缺失退回当前目录；POSIX 硬编码 /tmp"，且都是在**运行期
// 每次调用**重新 getenv。语义收口后：
//   Windows：TEMP → TMP → "."（GETENV 静态存储指针，不分配）；
//   POSIX  ："/tmp"（与旧行为逐字一致，不引入 TMPDIR，避免 chroot 内行为漂移）。
// 返回值可直接拼 "文件名"，**不带**结尾分隔符。
static inline const char* mnp_temp_dir(void) {
#ifdef _WIN32
    const char* t = getenv("TEMP");
    if (!t || !*t) t = getenv("TMP");
    if (!t || !*t) return ".";
    return t;
#else
    return "/tmp";
#endif
}

#ifdef __cplusplus
#include <string>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
namespace jishi {
namespace util {
inline std::string homeDir() {
    const char* h = mnp_home_dir();
    return h ? std::string(h) : std::string();
}
inline std::string tempDir() {
    const char* t = mnp_temp_dir();
    return t ? std::string(t) : std::string();
}
// UTF-8 家目录：供使用 openIfstreamUtf8/openCFileUtf8/pathFromUtf8 等宽字符
// 路径 API 的模块使用。Windows 原生窄字符 getenv("USERPROFILE") 是 ANSI(ACP)
// 字节，直接交给 CP_UTF8 解码会把中文用户名转成乱码目录。
inline std::string homeDirUtf8() {
#ifdef _WIN32
    auto readEnvW = [](const wchar_t* name) -> std::wstring {
        const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
        if (n == 0) return std::wstring();
        std::wstring buf(static_cast<size_t>(n), L'\0');
        const DWORD written = GetEnvironmentVariableW(name, &buf[0], n);
        if (written == 0 || written >= n) return std::wstring();
        buf.resize(static_cast<size_t>(written));
        return buf;
    };
    std::wstring w = readEnvW(L"USERPROFILE");
    if (w.empty()) w = readEnvW(L"HOME");
    if (w.empty()) return std::string();
    const int len = static_cast<int>(w.size());
    const int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), len, nullptr, 0,
                                       nullptr, nullptr);
    if (un <= 0) return std::string();
    std::string out(static_cast<size_t>(un), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), len, &out[0], un, nullptr, nullptr);
    return out;
#else
    return homeDir();
#endif
}
}  // namespace util
}  // namespace jishi
#endif

#endif  // MNP_HOME_H
