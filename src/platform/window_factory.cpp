// =====================================================================
// 【蓝图 K 项：平台原生化窗口层】窗口系统工厂
//
// MNP_WINDOW=native|sdl（2026-10-17 起默认 native；sdl 为显式兜底）。
// native 请求但编译期无实现 / 运行期无显示连接 → 自动落 Sdl 并打日志。
// =====================================================================

#include "platform/platform_window.h"
#include "core/config/mnp_env.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(_WIN32) && defined(MNP_HAVE_X11)
#include <X11/Xlib.h>
#endif

namespace jishi { namespace platform {

bool nativeWindowCompiled() {
#if defined(_WIN32)
    return true;
#else
#ifdef MNP_HAVE_X11
    return true;
#else
    return false;
#endif
#endif
}

WindowFlavor resolveWindowFlavor() {
    const char* env = mnp_env("MNP_WINDOW");
    if (env && (strcmp(env, "sdl") == 0 || strcmp(env, "SDL") == 0)) {
        return WindowFlavor::Sdl;  // 显式兜底（注入类测试/门禁对照）
    }
    // 【蓝图 K 项·默认翻转（2026-10-17）】unset/其它值 → 原生窗口为主路径；
    // 编译期不支持或运行期无显示连接时由 createWindowSystem 自动落 Sdl。
    // 注入类测试已在测试源内固定 MNP_WINDOW=sdl（SDL_PushEvent 依赖事件泵）。
    return WindowFlavor::NativeX11;  // 编译期按平台取 X11/Win32 实现
}

bool nativeWindowSupported() {
    if (!nativeWindowCompiled()) return false;
#if !defined(_WIN32)
#ifdef MNP_HAVE_X11
    // 运行期探测：XOpenDisplay 是否可用（不持有，仅探测）
    Display* d = XOpenDisplay(nullptr);
    if (!d) return false;
    XCloseDisplay(d);
    return true;
#else
    return false;
#endif
#else
    return true;  // Windows 桌面会话恒可用
#endif
}

IWindowSystem* createWindowSystem() {
    WindowFlavor f = resolveWindowFlavor();
#if defined(_WIN32)
    if (f != WindowFlavor::Sdl) {
        return makeWin32WindowSystem();
    }
#else
#ifdef MNP_HAVE_X11
    if (f != WindowFlavor::Sdl) {
        if (!nativeWindowSupported()) {
            fprintf(stderr,
                    "[Window] MNP_WINDOW=native but no X11 display -> fallback sdl\n");
            return makeSdlWindowSystem();
        }
        return makeX11WindowSystem();
    }
#else
    if (f != WindowFlavor::Sdl) {
        fprintf(stderr,
                "[Window] native window backend not compiled -> fallback sdl\n");
    }
#endif
#endif
    return makeSdlWindowSystem();
}

} } // namespace jishi::platform
