// =====================================================================
// 【平台原生化窗口层】窗口系统工厂
//
// MNP_WINDOW=native|sdl（2026-10-17 起默认 native；sdl 为显式兜底）。
// native 请求但编译期无实现 / 运行期无显示连接 → 自动落 Sdl 并打日志。
// =====================================================================

#include "platform/platform_window.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#if !defined(_WIN32) && defined(MNP_HAVE_X11)
#include "platform/window_common.h"   // mnpX11CanRenderCjk（引导文案的 CJK 探测）
#endif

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
    // 【默认翻转】unset/其它值 → 原生窗口为主路径；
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

namespace {
// 启动引导窗的交接槽：只允许一次取用，避免播放器后续再建第二个窗口。
IWindowSystem* g_pending_window = nullptr;
}  // namespace

IWindowSystem* createWindowSystem() {
    if (g_pending_window) {
        IWindowSystem* ws = g_pending_window;
        g_pending_window = nullptr;
        return ws;
    }
    WindowFlavor f = resolveWindowFlavor();
#if defined(_WIN32)
    if (f != WindowFlavor::Sdl) {
        return makeWin32WindowSystem();
    }
#else
#ifdef MNP_HAVE_X11
    if (f != WindowFlavor::Sdl) {
        if (!nativeWindowSupported()) {
            MNP_LOGW_ERR("Window",
                         "window.backend.fallback requested=native reason=no_x11_display selected=sdl");
            return makeSdlWindowSystem();
        }
        return makeX11WindowSystem();
    }
#else
    if (f != WindowFlavor::Sdl) {
        MNP_LOGW_ERR("Window",
                     "window.backend.fallback requested=native reason=not_compiled selected=sdl");
    }
#endif
#endif
    return makeSdlWindowSystem();
}

void offerWindowSystem(IWindowSystem* ws) {
    // 已有待交接实例（理论上不会发生）：释放旧的，避免泄漏掩盖问题。
    delete g_pending_window;
    g_pending_window = ws;
}

bool platformCanRenderCjk(const char* sample_utf8) {
    if (!sample_utf8 || !*sample_utf8) return false;
#if defined(_WIN32)
    // Win32 引导文字由 win32_hint 走 GDI 自绘（字体回退覆盖中文）；SDL 后端只写
    // 标题栏，字体由系统负责。两者都不会出现方块。
    return true;
#else
    if (resolveWindowFlavor() == WindowFlavor::Sdl) {
        return false;  // SDL 后端没有文字栈，引导文案只能走英文
    }
#ifdef MNP_HAVE_X11
    if (!nativeWindowSupported()) return false;
    return mnpX11CanRenderCjk(sample_utf8);
#else
    return false;
#endif
#endif
}

} } // namespace jishi::platform
