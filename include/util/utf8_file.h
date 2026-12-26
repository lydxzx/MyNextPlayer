#ifndef JISHI_UTIL_UTF8_FILE_H
#define JISHI_UTIL_UTF8_FILE_H

// 统一的 UTF-8 文件路径打开辅助：Windows 窄字符 std::ifstream/fopen 默认按 CRT
// 当前 ANSI 代码页解释字节，UTF-8 编码的中文/非拉丁路径会打开失败；这里显式
// 将 UTF-8 转为 UTF-16 宽路径交给宽字符 API，POSIX 直接使用 UTF-8 字节路径。

#include <cstdio>
#include <filesystem>
#include <fstream>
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

inline std::wstring utf8ToWidePathString(const std::string& s) {
#ifdef _WIN32
    if (s.empty()) return std::wstring();
    const int len = static_cast<int>(s.size());
    const int wn = MultiByteToWideChar(CP_UTF8, 0, s.data(), len, nullptr, 0);
    if (wn <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), len, &w[0], wn);
    return w;
#else
    (void)s;
    return std::wstring();
#endif
}

inline std::filesystem::path pathFromUtf8(const std::string& s) {
#ifdef _WIN32
    return std::filesystem::path(utf8ToWidePathString(s));
#else
    return std::filesystem::path(s);
#endif
}

inline std::ifstream openIfstreamUtf8(
    const std::string& path,
    std::ios::openmode mode = std::ios::in | std::ios::binary) {
    return std::ifstream(pathFromUtf8(path), mode);
}

inline std::ofstream openOfstreamUtf8(
    const std::string& path,
    std::ios::openmode mode = std::ios::out | std::ios::binary | std::ios::trunc) {
    return std::ofstream(pathFromUtf8(path), mode);
}

inline FILE* openCFileUtf8(const std::string& path, const char* mode) {
    if (!mode) return nullptr;
#ifdef _WIN32
    const std::wstring wp = utf8ToWidePathString(path);
    if (wp.empty() && !path.empty()) return nullptr;
    wchar_t wm[16] = {0};
    size_t i = 0;
    for (; mode[i] != '\0' && i < 15; ++i) wm[i] = static_cast<wchar_t>(mode[i]);
    wm[i] = L'\0';
    return _wfopen(wp.c_str(), wm);
#else
    return std::fopen(path.c_str(), mode);
#endif
}

inline std::string pathToUtf8(const std::filesystem::path& p) {
#ifdef _WIN32
    const std::wstring w = p.wstring();
    if (w.empty()) return std::string();
    const int len = static_cast<int>(w.size());
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), len, &out[0], n, nullptr, nullptr);
    return out;
#else
    return p.string();
#endif
}

inline bool removeFileUtf8(const std::string& path) {
    std::error_code ec;
    return std::filesystem::remove(pathFromUtf8(path), ec);
}

}  // namespace util
}  // namespace jishi

#endif  // JISHI_UTIL_UTF8_FILE_H
