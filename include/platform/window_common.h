#ifndef MNP_PLATFORM_WINDOW_COMMON_H
#define MNP_PLATFORM_WINDOW_COMMON_H

#include <cstdio>

// 三个窗口后端（X11 / Win32 / SDL）共用的 GL 版本串解析。
//
// GL_VERSION 的形态："4.6.0 NVIDIA 551.23"、"3.3 (Core Profile) Mesa 24.0"、
// "3.3.0 - Build 31.0.101" —— 只取前两段。三份逐字重复的实现容易改一漏二，
// 统一收在这里；解析失败返回 false，调用方保持原来的"不置 ok"语义。
inline bool mnpParseMajorMinor(const char* version, int* major, int* minor) {
    if (!version) {
        return false;
    }
    return std::sscanf(version, "%d.%d", major, minor) == 2;
}

#if !defined(_WIN32)
namespace jishi { namespace platform {
// X11 后端能否把 sample_utf8 逐字画出：Xft 下按 fontconfig 候选逐个核对
// 字形覆盖；未编 Xft 时退回核心字体集探测。判否时调用方必须退回纯 ASCII
// 文案（方块比英文更糟）。
bool mnpX11CanRenderCjk(const char* sample_utf8);
} }
#endif

#endif
