#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* RTLD_DEFAULT */
#endif
#include "vaapi_egl.h"

#ifndef _WIN32

/*
 * VAAPI 零拷贝：vaExportSurfaceHandle(DRM_PRIME_2) → EGLImage →
 * glEGLImageTargetTexture2DOES。全部入口点运行期解析（dlopen/dlsym），
 * 因此不新增链接依赖，任何一环缺失都只是"不支持"而不是启动失败。
 */

#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util/mnp_log_c.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>

#include <va/va.h>
#include <va/va_drmcommon.h>

#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/pixfmt.h>

/* ── DRM fourcc / modifier：系统头不一定装了 drm_fourcc.h，这里按规范定义 ── */
#ifndef DRM_FORMAT_R8
#define MNP_DRM_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_FORMAT_NV12 MNP_DRM_FOURCC('N', 'V', '1', '2')
#define DRM_FORMAT_P010 MNP_DRM_FOURCC('P', '0', '1', '0')
#define DRM_FORMAT_R8   MNP_DRM_FOURCC('R', '8', ' ', ' ')
#define DRM_FORMAT_GR88 MNP_DRM_FOURCC('G', 'R', '8', '8')
#define DRM_FORMAT_RG88 MNP_DRM_FOURCC('R', 'G', '8', '8')
#define DRM_FORMAT_R16  MNP_DRM_FOURCC('R', '1', '6', ' ')
#define DRM_FORMAT_GR16 MNP_DRM_FOURCC('G', 'R', '1', '6')
#define DRM_FORMAT_RG16 MNP_DRM_FOURCC('R', 'G', '1', '6')
#define DRM_FORMAT_GR32 MNP_DRM_FOURCC('G', 'R', '3', '2')
#define DRM_FORMAT_RG32 MNP_DRM_FOURCC('R', 'G', '3', '2')
#endif
#define MNP_DRM_FORMAT_MOD_INVALID ((((uint64_t)1) << 56) - 1)
#define MNP_DRM_FORMAT_MOD_LINEAR  0ULL

#ifndef EGL_PLATFORM_X11_KHR
#define EGL_PLATFORM_X11_KHR 0x31D5
#endif
#ifndef EGL_IMAGE_PRESERVED_KHR
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#endif
#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#endif
#ifndef EGL_NO_IMAGE_KHR
#define EGL_NO_IMAGE_KHR ((EGLImageKHR)0)
#endif

typedef void (*PFN_MNP_GLBINDTEXTURE)(GLenum, GLuint);
typedef void (*PFN_MNP_GLTEXPARAMETERI)(GLenum, GLenum, GLint);
typedef const GLubyte* (*PFN_MNP_GLGETSTRING)(GLenum);
typedef const GLubyte* (*PFN_MNP_GLGETSTRINGI)(GLenum, GLuint);
typedef void (*PFN_MNP_GLGETINTEGERV)(GLenum, GLint*);
typedef GLenum (*PFN_MNP_GLGETERROR)(void);
typedef void (*PFN_MNP_GLIMAGETARGET)(GLenum, void*);

#ifndef GL_NUM_EXTENSIONS
#define GL_NUM_EXTENSIONS 0x821D
#endif

/* vaExportSurfaceHandle 在 va.h 里已有原型，但这里只取运行期地址 */
typedef VAStatus (*PFN_MNP_VAEXPORT)(VADisplay, VASurfaceID, uint32_t, uint32_t,
                                     VADRMPRIMESurfaceDescriptor*);
typedef VAStatus (*PFN_MNP_VASYNC)(VADisplay, VASurfaceID);

struct VaapiEgl {
    void* lib_egl;
    void* lib_va;
    void* lib_gl;

    EGLDisplay dpy;
    EGLContext ctx;
    int own_display;   // 1=本模块 eglInitialize 的显示，销毁时要 eglTerminate

    PFNEGLGETDISPLAYPROC get_display;
    PFNEGLGETCURRENTDISPLAYPROC get_current_display;
    PFNEGLGETCURRENTCONTEXTPROC get_current_context;
    PFNEGLINITIALIZEPROC initialize;
    PFNEGLTERMINATEPROC terminate;
    PFNEGLQUERYSTRINGPROC query_string;
    PFNEGLGETPROCADDRESSPROC get_proc_address;
    PFNEGLCHOOSECONFIGPROC choose_config;
    PFNEGLBINDAPIPROC bind_api;
    PFNEGLCREATECONTEXTPROC create_context;
    PFNEGLGETERRORPROC get_error;
    PFNEGLCREATEIMAGEKHRPROC create_image;        // KHR 变体：EGLint 属性表
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNEGLCREATEIMAGEPROC create_image_core;       // EGL 1.5 核心：EGLAttrib 属性表
    PFNEGLDESTROYIMAGEPROC destroy_image_core;

    PFN_MNP_VAEXPORT va_export;
    PFN_MNP_VASYNC va_sync;

    PFN_MNP_GLBINDTEXTURE gl_bind_texture;
    PFN_MNP_GLTEXPARAMETERI gl_tex_parameteri;
    PFN_MNP_GLGETSTRING gl_get_string;
    PFN_MNP_GLGETSTRINGI gl_get_string_i;
    PFN_MNP_GLGETINTEGERV gl_get_integer_v;
    PFN_MNP_GLGETERROR gl_get_error;
    PFN_MNP_GLIMAGETARGET gl_image_target;

    int has_modifiers;
    char info[160];
};

/* 失败原因只报一次，其余限流（同一原因连续失败每 30s 一条摘要） */
static long long s_fail_count = 0;
static long long s_fail_logged = 0;
static time_t s_fail_last = 0;

static void vaapi_egl_log_fail(const char* reason) {
    ++s_fail_count;
    const time_t now = time(NULL);
    if (s_fail_logged == 0 || now - s_fail_last >= 30) {
        long long suppressed = (s_fail_logged == 0) ? 0 : (s_fail_count - s_fail_logged - 1);
        if (suppressed < 0) suppressed = 0;
        MNP_LOGW_ERR("GL", "vaapi.egl path=fallback reason=%s failures=%lld suppressed=%lld",
                     reason, s_fail_count, suppressed < 0 ? 0 : suppressed);
        s_fail_logged = s_fail_count;
        s_fail_last = now;
    }
}

/* 【门禁钩子】MNP_FAKE_VAAPI_DECERR=N：前 N 次绑定伪造"表面解码失败"
 * （与真实 VA_STATUS_ERROR_DECODING_ERROR 同一出口）。用于验证帧级错误只丢帧、
 * 不把 interop 判成破裂。headless ctest 不可达，真机带 env 取证。 */
static int fake_decerr_take(void) {
    static int left = -1;   /* -1=未解析 */
    if (left < 0) {
        const char* s = getenv("MNP_FAKE_VAAPI_DECERR");
        left = (s && *s) ? atoi(s) : 0;
        if (left < 0) left = 0;
    }
    if (left > 0) {
        --left;
        return 1;
    }
    return 0;
}

static int ext_listed(const char* list, const char* name) {
    if (!list || !name || !*name) return 0;
    const size_t n = strlen(name);
    const char* p = list;
    while ((p = strstr(p, name)) != NULL) {
        const int at_start = (p == list) || (p[-1] == ' ');
        const int at_end = (p[n] == ' ' || p[n] == '\0');
        if (at_start && at_end) return 1;
        p += n;
    }
    return 0;
}

static void* load_sym(void* primary, void* fallback, const char* name) {
    void* p = primary ? dlsym(primary, name) : NULL;
    if (!p && fallback) p = dlsym(fallback, name);
    if (!p) p = dlsym(RTLD_DEFAULT, name);
    return p;
}

static void* open_gl_lib(void) {
    void* h = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!h) h = dlopen("libGL.so", RTLD_LAZY | RTLD_LOCAL);
    return h;
}

VaapiEgl* mnp_vaapi_egl_create(void) {
    VaapiEgl* v = (VaapiEgl*)calloc(1, sizeof(VaapiEgl));
    if (!v) return NULL;
    v->dpy = EGL_NO_DISPLAY;
    v->ctx = EGL_NO_CONTEXT;

    v->lib_egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!v->lib_egl) v->lib_egl = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    v->lib_va = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!v->lib_va) v->lib_va = dlopen("libva.so.1", RTLD_LAZY | RTLD_LOCAL);
    v->lib_gl = open_gl_lib();

    if (!v->lib_egl) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=libEGL_unavailable");
        goto fail;
    }

    v->get_display = (PFNEGLGETDISPLAYPROC)dlsym(v->lib_egl, "eglGetDisplay");
    v->get_current_display = (PFNEGLGETCURRENTDISPLAYPROC)dlsym(v->lib_egl, "eglGetCurrentDisplay");
    v->get_current_context = (PFNEGLGETCURRENTCONTEXTPROC)dlsym(v->lib_egl, "eglGetCurrentContext");
    v->initialize = (PFNEGLINITIALIZEPROC)dlsym(v->lib_egl, "eglInitialize");
    v->terminate = (PFNEGLTERMINATEPROC)dlsym(v->lib_egl, "eglTerminate");
    v->query_string = (PFNEGLQUERYSTRINGPROC)dlsym(v->lib_egl, "eglQueryString");
    v->get_proc_address = (PFNEGLGETPROCADDRESSPROC)dlsym(v->lib_egl, "eglGetProcAddress");
    v->get_error = (PFNEGLGETERRORPROC)dlsym(v->lib_egl, "eglGetError");
    if (!v->get_display || !v->initialize || !v->query_string || !v->get_proc_address) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=egl_entry_missing");
        goto fail;
    }

    /* EGL 显示必须与"当前 GL 上下文所在的 EGL 显示"是同一个：
       不同 EGLDisplay 上创建的 EGLImage 不能被当前上下文消费，
       glEGLImageTargetTexture2DOES 只会回报 GL_INVALID_VALUE。
       宿主（SDL/Wayland 等）已初始化过显示时直接复用，绝不由本模块
       eglTerminate，否则会把宿主的显示一起关掉。 */
    EGLDisplay cur_dpy = v->get_current_display ? v->get_current_display() : EGL_NO_DISPLAY;
    if (cur_dpy != EGL_NO_DISPLAY) {
        v->dpy = cur_dpy;
        v->own_display = 0;
        if (v->get_current_context) v->ctx = v->get_current_context();
    } else {
        /* 无 EGL 上下文：仅作为探测兜底。真正导入仍会因显示不一致失败，
           调用方应在 GLX 前端提前拒绝，不进入本路径。 */
        v->dpy = v->get_display(EGL_DEFAULT_DISPLAY);
        v->own_display = 1;
    }
    if (v->dpy == EGL_NO_DISPLAY) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=eglGetDisplay_failed");
        goto fail;
    }
    EGLint egl_major = 0, egl_minor = 0;
    if (v->own_display) {
        if (!v->initialize(v->dpy, &egl_major, &egl_minor)) {
            MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=eglInitialize_failed");
            v->dpy = EGL_NO_DISPLAY;
            goto fail;
        }
    } else {
        /* 复用宿主 EGLDisplay：宿主已持有初始化引用，不能再次调用
           eglInitialize（每次成功都会递增显示引用计数）；这里只从
           EGL_VERSION 解析版号用于诊断，不改变引用计数。 */
        const char* egl_ver = v->query_string ? v->query_string(v->dpy, EGL_VERSION) : NULL;
        int major = 0, minor = 0;
        if (egl_ver && sscanf(egl_ver, "%d.%d", &major, &minor) == 2) {
            egl_major = major;
            egl_minor = minor;
        }
    }

    const char* egl_exts = v->query_string(v->dpy, EGL_EXTENSIONS);
    if (!ext_listed(egl_exts, "EGL_KHR_image_base")) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=EGL_KHR_image_base_missing");
        goto fail;
    }
    if (!ext_listed(egl_exts, "EGL_EXT_image_dma_buf_import")) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=EGL_EXT_image_dma_buf_import_missing");
        goto fail;
    }
    v->has_modifiers = ext_listed(egl_exts, "EGL_EXT_image_dma_buf_import_modifiers");

    /* EGL 1.5 把 eglCreateImage 收进核心；KHR 别名在部分驱动不再导出符号，
       所以先找 KHR（eglGetProcAddress 可返回别名），再回落核心入口。 */
    v->create_image = (PFNEGLCREATEIMAGEKHRPROC)dlsym(v->lib_egl, "eglCreateImageKHR");
    v->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)dlsym(v->lib_egl, "eglDestroyImageKHR");
    if (!v->create_image || !v->destroy_image) {
        v->create_image = (PFNEGLCREATEIMAGEKHRPROC)v->get_proc_address("eglCreateImageKHR");
        v->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)v->get_proc_address("eglDestroyImageKHR");
    }
    if (!v->create_image || !v->destroy_image) {
        v->create_image = NULL;
        v->destroy_image = NULL;
        v->create_image_core = (PFNEGLCREATEIMAGEPROC)dlsym(v->lib_egl, "eglCreateImage");
        v->destroy_image_core = (PFNEGLDESTROYIMAGEPROC)dlsym(v->lib_egl, "eglDestroyImage");
        if (!v->create_image_core || !v->destroy_image_core) {
            MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=eglCreateImage_missing");
            goto fail;
        }
    }

    /* GL 侧入口点 + GL_OES_EGL_image（GLX 上下文必须 advertise 才谈得上导入） */
    v->gl_bind_texture = (PFN_MNP_GLBINDTEXTURE)load_sym(v->lib_gl, NULL, "glBindTexture");
    v->gl_tex_parameteri = (PFN_MNP_GLTEXPARAMETERI)load_sym(v->lib_gl, NULL, "glTexParameteri");
    v->gl_get_string = (PFN_MNP_GLGETSTRING)load_sym(v->lib_gl, NULL, "glGetString");
    v->gl_get_string_i = (PFN_MNP_GLGETSTRINGI)load_sym(v->lib_gl, NULL, "glGetStringi");
    v->gl_get_integer_v = (PFN_MNP_GLGETINTEGERV)load_sym(v->lib_gl, NULL, "glGetIntegerv");
    v->gl_get_error = (PFN_MNP_GLGETERROR)load_sym(v->lib_gl, NULL, "glGetError");
    void* target = (void*)v->get_proc_address("glEGLImageTargetTexture2DOES");
    if (!target) target = load_sym(v->lib_gl, NULL, "glEGLImageTargetTexture2DOES");
    v->gl_image_target = (PFN_MNP_GLIMAGETARGET)target;
    if (!v->gl_image_target || !v->gl_bind_texture || !v->gl_tex_parameteri ||
        !v->gl_get_string || !v->gl_get_error) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=gl_entry_missing");
        goto fail;
    }
    {
        /* core profile（3.2+）下 glGetString(GL_EXTENSIONS) 返回 NULL，
           必须走 glGetStringi 逐条枚举。两种口径都查，谁可用用谁。 */
        int has_egl_image = 0;
        const char* gl_exts = (const char*)v->gl_get_string(GL_EXTENSIONS);
        if (gl_exts) {
            has_egl_image = ext_listed(gl_exts, "GL_OES_EGL_image");
        } else if (v->gl_get_integer_v && v->gl_get_string_i) {
            GLint count = 0;
            v->gl_get_integer_v(GL_NUM_EXTENSIONS, &count);
            for (GLint i = 0; i < count; ++i) {
                const char* e = (const char*)v->gl_get_string_i(GL_EXTENSIONS, (GLuint)i);
                if (e && strcmp(e, "GL_OES_EGL_image") == 0) { has_egl_image = 1; break; }
            }
        }
        if (!has_egl_image) {
            MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=GL_OES_EGL_image_missing");
            goto fail;
        }
    }

    /* VA 侧导出入口（libva 2.0+ 才有 vaExportSurfaceHandle） */
    if (!v->lib_va) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=libva_unavailable");
        goto fail;
    }
    v->va_export = (PFN_MNP_VAEXPORT)dlsym(v->lib_va, "vaExportSurfaceHandle");
    v->va_sync = (PFN_MNP_VASYNC)dlsym(v->lib_va, "vaSyncSurface");
    if (!v->va_export) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=vaExportSurfaceHandle_missing");
        goto fail;
    }
    if (!v->va_sync) {
        MNP_LOGE_ERR("GL", "vaapi.egl probe=fail reason=vaSyncSurface_missing");
        goto fail;
    }

    /* 可选：自建显示时才补一个不 make current 的 EGL 上下文 */
    v->choose_config = (PFNEGLCHOOSECONFIGPROC)dlsym(v->lib_egl, "eglChooseConfig");
    v->bind_api = (PFNEGLBINDAPIPROC)dlsym(v->lib_egl, "eglBindAPI");
    v->create_context = (PFNEGLCREATECONTEXTPROC)dlsym(v->lib_egl, "eglCreateContext");
    if (v->ctx == EGL_NO_CONTEXT &&
        v->choose_config && v->bind_api && v->create_context) {
        EGLint cfg_attrs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                               EGL_NONE };
        EGLConfig cfg = NULL;
        EGLint n = 0;
        if (v->choose_config(v->dpy, cfg_attrs, &cfg, 1, &n) && n > 0 && cfg) {
            v->bind_api(EGL_OPENGL_API);
            v->ctx = v->create_context(v->dpy, cfg, EGL_NO_CONTEXT, NULL);
        }
    }

    snprintf(v->info, sizeof(v->info),
             "egl_vendor=%s egl_version=%d.%d modifiers=%d dpy=%s ctx=%d",
             v->query_string(v->dpy, EGL_VENDOR) ? v->query_string(v->dpy, EGL_VENDOR) : "?",
             (int)egl_major, (int)egl_minor, v->has_modifiers,
             v->own_display ? "private" : "current",
             v->ctx != EGL_NO_CONTEXT ? 1 : 0);
    MNP_LOGI_ERR("GL", "vaapi.egl probe=ok %s", v->info);
    return v;

fail:
    mnp_vaapi_egl_destroy(v);
    return NULL;
}

void mnp_vaapi_egl_destroy(VaapiEgl* v) {
    if (!v) return;
    /* 复用的显示属于宿主（SDL/Wayland），终止会连宿主一起关掉；
       只有本模块 eglGetDisplay 出来的私有显示才由这里收尾。 */
    if (v->own_display && v->dpy != EGL_NO_DISPLAY) {
        if (v->terminate) v->terminate(v->dpy);
    }
    if (v->lib_egl) dlclose(v->lib_egl);
    if (v->lib_va) dlclose(v->lib_va);
    if (v->lib_gl) dlclose(v->lib_gl);
    free(v);
}

const char* mnp_vaapi_egl_info(const VaapiEgl* v) {
    return v ? v->info : "";
}

static int import_plane(VaapiEgl* v, uint32_t fourcc, int fd, uint32_t offset,
                        uint32_t pitch, uint64_t modifier, int pw, int ph,
                        unsigned tex, char* err, int err_len) {
    EGLint attrs[32];
    int n = 0;
    attrs[n++] = EGL_WIDTH;
    attrs[n++] = pw;
    attrs[n++] = EGL_HEIGHT;
    attrs[n++] = ph;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    attrs[n++] = (EGLint)fourcc;
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
    attrs[n++] = fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
    attrs[n++] = (EGLint)offset;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
    attrs[n++] = (EGLint)pitch;
    attrs[n++] = EGL_IMAGE_PRESERVED_KHR;
    attrs[n++] = EGL_TRUE;
    if (v->has_modifiers && modifier != MNP_DRM_FORMAT_MOD_INVALID) {
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        attrs[n++] = (EGLint)(modifier & 0xffffffffu);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        attrs[n++] = (EGLint)(modifier >> 32);
    }
    attrs[n++] = EGL_NONE;

    EGLImageKHR img;
    if (v->create_image) {
        img = v->create_image(v->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    } else {
        EGLAttrib core_attrs[32];
        int ci = 0;
        for (; ci < n; ++ci) core_attrs[ci] = (EGLAttrib)(uint32_t)attrs[ci];
        core_attrs[ci] = 0;
        img = v->create_image_core(v->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, core_attrs);
    }
    if (img == EGL_NO_IMAGE_KHR) {
        snprintf(err, err_len, "eglCreateImage_failed fourcc=%08x egl=0x%04x mod=0x%llx pitch=%u %dx%d",
                 fourcc, v->get_error ? (unsigned)v->get_error() : 0u,
                 (unsigned long long)modifier, pitch, pw, ph);
        return -1;
    }

    while (v->gl_get_error() != GL_NO_ERROR) { /* 清掉旧错误 */ }
    v->gl_bind_texture(GL_TEXTURE_2D, (GLuint)tex);
    v->gl_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    v->gl_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    v->gl_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    v->gl_tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    v->gl_image_target(GL_TEXTURE_2D, (void*)img);
    const GLenum glerr = v->gl_get_error();
    v->gl_bind_texture(GL_TEXTURE_2D, 0);

    /* 纹理已持有底层存储，EGLImage 可以立即销毁 */
    if (v->destroy_image) v->destroy_image(v->dpy, img);
    else v->destroy_image_core(v->dpy, img);
    if (glerr != GL_NO_ERROR) {
        snprintf(err, err_len, "glEGLImageTargetTexture2D_failed_0x%04x", (unsigned)glerr);
        return -1;
    }
    return 0;
}

int mnp_vaapi_egl_bind(VaapiEgl* v, void* av_frame, unsigned tex_y, unsigned tex_uv,
                       int width, int height, int is_p010, char* err, int err_len) {
    if (err && err_len > 0) err[0] = '\0';
    if (!v || !av_frame) return -1;
    AVFrame* frame = (AVFrame*)av_frame;

    if (frame->format != AV_PIX_FMT_VAAPI) {
        if (err) snprintf(err, err_len, "frame_not_vaapi");
        return -1;
    }
    if (!frame->hw_frames_ctx) {
        if (err) snprintf(err, err_len, "hw_frames_ctx_missing");
        return -1;
    }
    AVHWFramesContext* fw = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    AVVAAPIFramesContext* vafc = (AVVAAPIFramesContext*)fw->hwctx;
    if (!vafc || !fw->device_ref) {
        if (err) snprintf(err, err_len, "va_frames_ctx_missing");
        return -1;
    }
    AVHWDeviceContext* dev = (AVHWDeviceContext*)fw->device_ref->data;
    AVVAAPIDeviceContext* vad = (AVVAAPIDeviceContext*)dev->hwctx;
    if (!vad || !vad->display) {
        if (err) snprintf(err, err_len, "va_display_missing");
        return -1;
    }
    VADisplay dpy = vad->display;
    VASurfaceID surface = (VASurfaceID)(uintptr_t)frame->data[3];

    if (fake_decerr_take()) {
        if (err) snprintf(err, err_len, "fake_surface_decode_error");
        return MNP_VAAPI_EGL_FRAME_BAD;
    }

    /* 解码写入必须已完成；已完成的表面这里几乎零成本 */
    const VAStatus sync_st = v->va_sync(dpy, surface);
    if (sync_st != VA_STATUS_SUCCESS) {
        /* VA_STATUS_ERROR_DECODING_ERROR：该表面硬件解码失败（直播沿 GOP 缺
         * 参考帧 / 丢包 / 换台从半 GOP 起解），是**帧级错误**——导出与 EGL
         * 基础设施本身没坏。必须与真正的 interop 失败（-1）区分：曾把它一律
         * 当"interop 破裂"，一次瞬态解码错误就把整场永久降级成同步 DtoH
         * （4K P010 实测 50fps → 1.3fps，用户可见的卡顿）。 */
        if (sync_st == VA_STATUS_ERROR_DECODING_ERROR) {
            if (err) snprintf(err, err_len, "surface_decode_error");
            return MNP_VAAPI_EGL_FRAME_BAD;
        }
        if (err) snprintf(err, err_len, "vaSyncSurface_status_%d", (int)sync_st);
        return -1;
    }

    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    const uint32_t export_flags =
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS;
    const VAStatus ex = v->va_export(dpy, surface,
                                     VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                     export_flags, &desc);
    if (ex != VA_STATUS_SUCCESS) {
        if (err) snprintf(err, err_len, "vaExportSurfaceHandle_status_%d", (int)ex);
        return -1;
    }

    int rc = -1;
    const uint32_t want_fourcc = is_p010 ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;
    uint32_t y_fmt = 0, uv_fmt = 0;

    if (desc.fourcc != want_fourcc) {
        if (err) snprintf(err, err_len, "fourcc_mismatch_%08x_want_%08x",
                          desc.fourcc, want_fourcc);
        goto out;
    }
    if (desc.num_layers < 2 || desc.layers[0].num_planes < 1 ||
        desc.layers[1].num_planes < 1) {
        if (err) snprintf(err, err_len, "plane_layout_unsupported_layers_%u",
                          desc.num_layers);
        goto out;
    }
    {
 /* 平面 fourcc 用驱动实际报的（iHD 的 P010 色度是 GR32，不是 GR16），
           但要落进已知集合，否则 GL 纹理格式与着色器约定不符就等于花屏。 */
        y_fmt = desc.layers[0].drm_format;
        uv_fmt = desc.layers[1].drm_format;
        const int y_ok = is_p010 ? (y_fmt == DRM_FORMAT_R16) : (y_fmt == DRM_FORMAT_R8);
        const int uv_ok = is_p010
            ? (uv_fmt == DRM_FORMAT_GR16 || uv_fmt == DRM_FORMAT_RG16 ||
               uv_fmt == DRM_FORMAT_GR32 || uv_fmt == DRM_FORMAT_RG32)
            : (uv_fmt == DRM_FORMAT_GR88 || uv_fmt == DRM_FORMAT_RG88);
        if (!y_ok || !uv_ok) {
            if (err) snprintf(err, err_len, "plane_format_%08x_%08x", y_fmt, uv_fmt);
            goto out;
        }
    }

    {
        const uint32_t obj0 = desc.layers[0].object_index[0];
        const uint32_t obj1 = desc.layers[1].object_index[0];
        if (obj0 >= desc.num_objects || obj1 >= desc.num_objects) {
            if (err) snprintf(err, err_len, "object_index_out_of_range");
            goto out;
        }
        const uint64_t mod0 = desc.objects[obj0].drm_format_modifier;
        const uint64_t mod1 = desc.objects[obj1].drm_format_modifier;
        if (!v->has_modifiers &&
            ((mod0 != MNP_DRM_FORMAT_MOD_LINEAR && mod0 != MNP_DRM_FORMAT_MOD_INVALID) ||
             (mod1 != MNP_DRM_FORMAT_MOD_LINEAR && mod1 != MNP_DRM_FORMAT_MOD_INVALID))) {
            if (err) snprintf(err, err_len, "tiled_modifier_without_egl_support");
            goto out;
        }

        char plane_err[128] = { 0 };
        if (import_plane(v, y_fmt, desc.objects[obj0].fd,
                         desc.layers[0].offset[0],
                         desc.layers[0].pitch[0], mod0,
                         (int)desc.width, (int)desc.height, tex_y,
                         plane_err, (int)sizeof(plane_err)) != 0) {
            if (err) snprintf(err, err_len, "y_plane_%s", plane_err);
            goto out;
        }
        if (import_plane(v, uv_fmt, desc.objects[obj1].fd,
                         desc.layers[1].offset[0],
                         desc.layers[1].pitch[0], mod1,
                         (int)desc.width / 2, (int)desc.height / 2, tex_uv,
                         plane_err, (int)sizeof(plane_err)) != 0) {
            if (err) snprintf(err, err_len, "uv_plane_%s", plane_err);
            goto out;
        }
    }
    rc = 0;

out:
    for (uint32_t i = 0; i < desc.num_objects && i < 4; ++i) {
        if (desc.objects[i].fd >= 0) close(desc.objects[i].fd);
    }
    if (rc != 0) vaapi_egl_log_fail(err && err[0] ? err : "unknown");
    return rc;
}

#endif /* !_WIN32 */
