#include "platform/window_x11_egl.h"

#if !defined(_WIN32)

#include "util/log.h"

#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <EGL/eglext.h>

namespace jishi { namespace platform {

namespace {
// eglSwapBuffers 的失败不能逐帧刷屏：首次 + 每 30s 一条摘要 suppressed=N。
struct SwapFailState {
    long long count = 0;
    long long logged = 0;
    time_t last = 0;
};
SwapFailState g_swap_fail;
}  // namespace

X11EglBackend::X11EglBackend() {}
X11EglBackend::~X11EglBackend() { destroy(); }

bool X11EglBackend::fail(const char* what) {
    const EGLint e = get_error_ ? get_error_() : 0;
    std::snprintf(err_, sizeof(err_), "%s err=0x%04x", what, (unsigned)e);
    return false;
}

bool X11EglBackend::load() {
    lib_ = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib_) lib_ = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib_) {
        std::snprintf(err_, sizeof(err_), "libEGL_unavailable");
        return false;
    }
#define MNP_EGL_LOAD(field, name)                                  \
    do {                                                           \
        field = (decltype(field))dlsym(lib_, name);                \
        if (!field) {                                              \
            std::snprintf(err_, sizeof(err_), "missing:%s", name); \
            return false;                                          \
        }                                                          \
    } while (0)
    MNP_EGL_LOAD(get_display_, "eglGetDisplay");
    MNP_EGL_LOAD(get_proc_address_, "eglGetProcAddress");
    MNP_EGL_LOAD(initialize_, "eglInitialize");
    MNP_EGL_LOAD(terminate_, "eglTerminate");
    MNP_EGL_LOAD(choose_config_, "eglChooseConfig");
    MNP_EGL_LOAD(get_config_attrib_, "eglGetConfigAttrib");
    MNP_EGL_LOAD(bind_api_, "eglBindAPI");
    MNP_EGL_LOAD(create_context_, "eglCreateContext");
    MNP_EGL_LOAD(destroy_context_, "eglDestroyContext");
    MNP_EGL_LOAD(create_window_surface_, "eglCreateWindowSurface");
    MNP_EGL_LOAD(create_pbuffer_surface_, "eglCreatePbufferSurface");
    MNP_EGL_LOAD(destroy_surface_, "eglDestroySurface");
    MNP_EGL_LOAD(make_current_, "eglMakeCurrent");
    MNP_EGL_LOAD(swap_buffers_, "eglSwapBuffers");
    MNP_EGL_LOAD(swap_interval_, "eglSwapInterval");
    MNP_EGL_LOAD(query_string_, "eglQueryString");
    MNP_EGL_LOAD(get_error_, "eglGetError");
#undef MNP_EGL_LOAD
    return true;
}

bool X11EglBackend::init(Display* xdpy) {
    if (!xdpy) {
        std::snprintf(err_, sizeof(err_), "no_x11_display");
        return false;
    }
    if (!load()) return false;
    xdpy_ = xdpy;

    // EGL 显示必须绑定到本进程这条 X 连接（不能用 EGL_DEFAULT_DISPLAY：
    // 那样拿到的可能是另一个 X 连接，窗口 surface 会 EGL_BAD_MATCH）。
    using PFN_GetPlatformDisplayExt = EGLDisplay (*)(EGLenum, void*, const EGLint*);
    auto get_pd_ext = (PFN_GetPlatformDisplayExt)get_proc_address_(
        "eglGetPlatformDisplayEXT");
    auto get_pd =
        (PFNEGLGETPLATFORMDISPLAYPROC)dlsym(lib_, "eglGetPlatformDisplay");
    if (get_pd_ext) {
        dpy_ = get_pd_ext(EGL_PLATFORM_X11_EXT, (void*)xdpy, nullptr);
    } else if (get_pd) {
        dpy_ = get_pd(EGL_PLATFORM_X11_KHR, (void*)xdpy, nullptr);
    } else {
        dpy_ = get_display_((EGLNativeDisplayType)xdpy);
    }
    if (dpy_ == EGL_NO_DISPLAY) return fail("eglGetDisplay");
    EGLint major = 0, minor = 0;
    if (!initialize_(dpy_, &major, &minor)) {
        dpy_ = EGL_NO_DISPLAY;
        return fail("eglInitialize");
    }
    initialized_ = true;

    const EGLint win_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_DEPTH_SIZE, 24,
        EGL_NONE};
    EGLint n = 0;
    if (!choose_config_(dpy_, win_attrs, &cfg_, 1, &n) || n < 1) {
        const EGLint win_only[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_NONE};
        if (!choose_config_(dpy_, win_only, &cfg_, 1, &n) || n < 1) {
            return fail("eglChooseConfig");
        }
    }

    EGLint vid = 0;
    if (!get_config_attrib_(dpy_, cfg_, EGL_NATIVE_VISUAL_ID, &vid) || vid == 0) {
        return fail("egl_native_visual");
    }
    XVisualInfo tmpl;
    std::memset(&tmpl, 0, sizeof(tmpl));
    tmpl.visualid = (VisualID)vid;
    int count = 0;
    vis_ = XGetVisualInfo(xdpy_, VisualIDMask, &tmpl, &count);
    if (!vis_ || count < 1) {
        vis_ = nullptr;
        return fail("XGetVisualInfo");
    }

    const char* ver = query_string_(dpy_, EGL_VERSION);
    const char* vendor = query_string_(dpy_, EGL_VENDOR);
    std::snprintf(info_, sizeof(info_), "%s/%s", ver ? ver : "?",
                  vendor ? vendor : "?");
    return true;
}

XVisualInfo* X11EglBackend::takeVisual() {
    XVisualInfo* v = vis_;
    vis_ = nullptr;
    return v;
}

void X11EglBackend::releaseVisual() {
    if (vis_) {
        XFree(vis_);
        vis_ = nullptr;
    }
}

bool X11EglBackend::createContext(int major, int minor) {
    if (dpy_ == EGL_NO_DISPLAY || !cfg_) {
        std::snprintf(err_, sizeof(err_), "egl_not_initialized");
        return false;
    }
    if (!bind_api_(EGL_OPENGL_API)) return fail("eglBindAPI");
    const EGLint attrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, major,
        EGL_CONTEXT_MINOR_VERSION, minor,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE};
    ctx_ = create_context_(dpy_, cfg_, EGL_NO_CONTEXT, attrs);
    if (ctx_ == EGL_NO_CONTEXT) {
        // EGL 1.4 驱动不认 MINOR/PROFILE 属性：退到客户端版本口径。
        const EGLint legacy[] = {EGL_CONTEXT_CLIENT_VERSION, major, EGL_NONE};
        ctx_ = create_context_(dpy_, cfg_, EGL_NO_CONTEXT, legacy);
    }
    if (ctx_ == EGL_NO_CONTEXT) return fail("eglCreateContext");
    return true;
}

bool X11EglBackend::createWindowSurface(Window win) {
    if (dpy_ == EGL_NO_DISPLAY || !cfg_ || !win) {
        std::snprintf(err_, sizeof(err_), "egl_surface_bad_args");
        return false;
    }
    const EGLint attrs[] = {EGL_NONE};
    surf_ = create_window_surface_(dpy_, cfg_, (EGLNativeWindowType)win, attrs);
    if (surf_ == EGL_NO_SURFACE) return fail("eglCreateWindowSurface");
    return true;
}

bool X11EglBackend::createPbufferSurface(int w, int h) {
    if (dpy_ == EGL_NO_DISPLAY || !cfg_) {
        std::snprintf(err_, sizeof(err_), "egl_surface_bad_args");
        return false;
    }
    const EGLint attrs[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
    surf_ = create_pbuffer_surface_(dpy_, cfg_, attrs);
    if (surf_ == EGL_NO_SURFACE) {
        // 选到的窗口 config 可能不带 EGL_PBUFFER_BIT：单独选一个纯 pbuffer
        // config 再试（上下文已建立，config 只影响 surface）。
        const EGLint pb_attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                   EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                                   EGL_NONE};
        EGLConfig pcfg = nullptr;
        EGLint n = 0;
        if (choose_config_(dpy_, pb_attrs, &pcfg, 1, &n) && n >= 1) {
            surf_ = create_pbuffer_surface_(dpy_, pcfg, attrs);
        }
    }
    if (surf_ == EGL_NO_SURFACE) return fail("eglCreatePbufferSurface");
    return true;
}

void X11EglBackend::makeCurrent() {
    if (dpy_ == EGL_NO_DISPLAY || surf_ == EGL_NO_SURFACE ||
        ctx_ == EGL_NO_CONTEXT) {
        return;
    }
    make_current_(dpy_, surf_, surf_, ctx_);
}

void X11EglBackend::swapBuffers() {
    if (dpy_ == EGL_NO_DISPLAY || surf_ == EGL_NO_SURFACE) return;
    if (swap_buffers_(dpy_, surf_)) return;
    ++g_swap_fail.count;
    const time_t now = time(nullptr);
    if (g_swap_fail.logged != 0 && now - g_swap_fail.last < 30) return;
    const long long suppressed =
        g_swap_fail.logged ? (g_swap_fail.count - g_swap_fail.logged - 1) : 0;
    MNP_LOGW_ERR("Window", "x11.egl swap=fail err=0x%04x failures=%lld suppressed=%lld",
                 (unsigned)get_error_(), g_swap_fail.count,
                 suppressed < 0 ? 0 : suppressed);
    g_swap_fail.logged = g_swap_fail.count;
    g_swap_fail.last = now;
}

void X11EglBackend::setSwapInterval(int interval) {
    if (dpy_ == EGL_NO_DISPLAY || surf_ == EGL_NO_SURFACE ||
        ctx_ == EGL_NO_CONTEXT) {
        return;
    }
    // eglSwapInterval 作用于"当前上下文绑定的 surface"，先确保绑定关系。
    make_current_(dpy_, surf_, surf_, ctx_);
    if (!swap_interval_(dpy_, interval)) {
        MNP_LOGW_ERR("Window", "x11.egl swap_interval=%d status=unsupported err=0x%04x",
                     interval, (unsigned)get_error_());
    }
}

void* X11EglBackend::getProcAddress(const char* name) {
    if (!name) return nullptr;
    void* p = get_proc_address_ ? (void*)get_proc_address_(name) : nullptr;
    if (!p) p = dlsym(RTLD_DEFAULT, name);
    return p;
}

void X11EglBackend::destroy() {
    if (dpy_ != EGL_NO_DISPLAY) {
        if (surf_ != EGL_NO_SURFACE) {
            make_current_(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            destroy_surface_(dpy_, surf_);
            surf_ = EGL_NO_SURFACE;
        }
        if (ctx_ != EGL_NO_CONTEXT) {
            destroy_context_(dpy_, ctx_);
            ctx_ = EGL_NO_CONTEXT;
        }
        if (initialized_) {
            terminate_(dpy_);
            initialized_ = false;
        }
        dpy_ = EGL_NO_DISPLAY;
    }
    releaseVisual();
    // 不 dlclose(libEGL)：Mesa 的 X11 平台在 eglInitialize 时把状态挂进了
    // 这条 X 连接，XCloseDisplay 仍会回调到库内；此时若已卸载 libEGL，
    // 现场就是 XCloseDisplay 内 SIGSEGV。整个进程只加载一次，句柄留着。
    cfg_ = nullptr;
    xdpy_ = nullptr;
}

}}  // namespace jishi::platform

#endif  // !_WIN32
