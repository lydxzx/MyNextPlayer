// Linux 端窗口图标：把构建期内嵌的 PNG 解码成 RGBA8 像素。
//
// 用途：X11 后端要自己写 _NET_WM_ICON，SDL 后端要喂 SDL_SetWindowIcon；
// 两者都需要运行期拿到像素。图标字节由 CMake 在构建期编进二进制（
// cmake/embed_font.py），不依赖 AppImage 里 /usr/share/icons 的系统安装，
// 也不读外部文件——换桌面环境不会变成通用图标。
//
// 仅非 Windows 编译：Windows 侧图标走 .rc 资源与窗口类 hIcon。
#ifndef MNP_PLATFORM_WINDOW_ICON_H
#define MNP_PLATFORM_WINDOW_ICON_H

#if !defined(_WIN32)

#include <vector>

namespace jishi { namespace platform {

// 解码内嵌窗口图标。成功时 *w/*h 为像素尺寸，rgba 为行优先 RGBA8
// （自上而下，每像素 4 字节，无行填充），返回 true；失败返回 false。
bool embeddedWindowIcon(int* w, int* h, std::vector<unsigned char>* rgba);

}}  // namespace jishi::platform

#endif  // !_WIN32

#endif  // MNP_PLATFORM_WINDOW_ICON_H
