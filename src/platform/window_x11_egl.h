#ifndef MNP_PLATFORM_WINDOW_X11_EGL_H
#define MNP_PLATFORM_WINDOW_X11_EGL_H

// =====================================================================
// X11 + EGL 的 GL 上下文后端（Linux 默认呈现路径）
//
// 为什么单独成文件：EGL 入口点全部运行期 dlopen —— 不新增链接依赖，
// 缺 libEGL 只是"回落 GLX"而不是启动失败；GLX 仍是 window_x11.cpp 里的
// 回退实现，两套上下文/交换逻辑分开写才不会互相污染。
//
// 调用顺序（上下文不依赖窗口，所以"建不上上下文"能在建窗前回落）：
//   init(xdpy) -> takeVisual() -> createContext(3,3)
//   -> [用 takeVisual() 的 visual 建 X 窗口] -> createWindowSurface(win)
//   -> makeCurrent() / swapBuffers() / setSwapInterval()
// =====================================================================

#if !defined(_WIN32)

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <EGL/egl.h>

namespace jishi { namespace platform {

class X11EglBackend {
public:
    // 默认构造 + init(Display*) 是调用方的使用模式（window_x11.cpp 的
    // createWindow/probeGl33 都是先空构造再 init 失败回落 GLX）。
    X11EglBackend() = default;

    ~X11EglBackend();

    X11EglBackend(const X11EglBackend&) = delete;
    X11EglBackend& operator=(const X11EglBackend&) = delete;

    // 绑定 X 显示、eglInitialize、选 config，并取出对应 XVisualInfo。
    bool init(Display* xdpy);
    // 取走视觉信息（调用方负责 XFree；只有 init 成功后非空）。
    XVisualInfo* takeVisual();

    bool createContext(int major, int minor);
    bool createWindowSurface(Window win);
    bool createPbufferSurface(int w, int h);

    void makeCurrent();
    void swapBuffers();
    void setSwapInterval(int interval);
    void* getProcAddress(const char* name);

    bool valid() const { return ctx_ != EGL_NO_CONTEXT; }
    // 失败原因（稳定短串，直接进日志 key=value）与诊断信息（EGL 版本/厂商）。
    const char* error() const { return err_; }
    const char* info() const { return info_; }

    void destroy();

private:
    bool load();
    bool fail(const char* what);
    void releaseVisual();

    void* lib_ = nullptr;
    Display* xdpy_ = nullptr;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLConfig cfg_ = nullptr;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    EGLSurface surf_ = EGL_NO_SURFACE;
    XVisualInfo* vis_ = nullptr;
    bool initialized_ = false;
    char err_[96] = { 0 };
    char info_[160] = { 0 };

    PFNEGLGETDISPLAYPROC get_display_ = nullptr;
    PFNEGLGETPROCADDRESSPROC get_proc_address_ = nullptr;
    PFNEGLINITIALIZEPROC initialize_ = nullptr;
    PFNEGLTERMINATEPROC terminate_ = nullptr;
    PFNEGLCHOOSECONFIGPROC choose_config_ = nullptr;
    PFNEGLGETCONFIGATTRIBPROC get_config_attrib_ = nullptr;
    PFNEGLBINDAPIPROC bind_api_ = nullptr;
    PFNEGLCREATECONTEXTPROC create_context_ = nullptr;
    PFNEGLDESTROYCONTEXTPROC destroy_context_ = nullptr;
    PFNEGLCREATEWINDOWSURFACEPROC create_window_surface_ = nullptr;
    PFNEGLCREATEPBUFFERSURFACEPROC create_pbuffer_surface_ = nullptr;
    PFNEGLDESTROYSURFACEPROC destroy_surface_ = nullptr;
    PFNEGLMAKECURRENTPROC make_current_ = nullptr;
    PFNEGLSWAPBUFFERSPROC swap_buffers_ = nullptr;
    PFNEGLSWAPINTERVALPROC swap_interval_ = nullptr;
    PFNEGLQUERYSTRINGPROC query_string_ = nullptr;
    PFNEGLGETERRORPROC get_error_ = nullptr;
};

}}  // namespace jishi::platform

#endif  // !_WIN32

#endif  // MNP_PLATFORM_WINDOW_X11_EGL_H
