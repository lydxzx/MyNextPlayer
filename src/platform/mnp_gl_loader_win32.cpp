// =====================================================================
// Windows GL 加载器转发桩
//
// 每个桩 = 同名 extern 函数，首次调用时经 wglGetProcAddress 解析真实
// 地址（opengl32.dll 兜底），此后直呼。真实函数指针按 __stdcall 定型
// （Windows ICD 的 GL 导出约定）；桩自身用 cdecl——调用方（gl_renderer.c
// / mnp_render.cpp）只看见桩，约定由指针类型保证。
//
// 线程约束：解析要求 WGL 上下文 current。**不能假设"渲染线程天然满足"**——
// 上下文只对在创建它的线程上 current，而渲染循环可能跑在别的线程（单测用
// std::thread 起 start()、Qt/宿主嵌入用外部上下文）。 已让 Renderer 在线程
// 切换时补 makeCurrent()；本文件的兜底是第二道防线。
// 解析失败（无当前上下文 / 驱动缺该扩展）→ 原先直接调空指针崩溃（原注释自认
// "崩溃前无兜底"）。现改为：告警一次 + 该次调用变为无害空操作，宁可丢一帧
// 黑屏也不让进程段错误——按本项目"能力门控 + 可回退"的既定原则。
// =====================================================================

#ifdef _WIN32

#include <windows.h>
#include <GL/gl.h>
#include <cstdio>
#include "platform/mnp_gl_loader_win32.h"
#include "util/log.h"

// 解析失败时的空操作返回值（void 需特化）。模板不能声明在 extern "C" 块内
// （GCC/Clang 直接报错），故放在链接块之前。
template <class T> struct MnpGlZero { static T value() { return T{}; } };
template <> struct MnpGlZero<void> { static void value() { } };

// 每个入口点只告警一次（解析失败会被逐帧重试，见下方宏内注释）
static void mnp_gl_note_missing(const char* name) {
    static int budget = 16;
    if (budget-- <= 0) return;
    // 原因单列：无当前上下文（可由 makeCurrent 纠正）与驱动缺扩展是两类故障
    const bool have_ctx = (wglGetCurrentContext() != nullptr);
    MNP_LOGW_ERR("GL", "wgl.proc.resolve.failed name=%s reason=%s action=nop",
                 name, have_ctx ? "driver_missing" : "no_current_context");
}

extern "C" {

// MSDN：wglGetProcAddress 失败时返回 NULL **或 1~7 的保留值**（不是错误码）。
// 只判 NULL 会把 1~7 当成有效地址跳进去，症状同样是崩溃。
static int mnp_gl_bad_proc(void* p) {
    return (p == nullptr) || ((INT_PTR)p >= 1 && (INT_PTR)p <= 7);
}

static void* mnp_gl_resolve(const char* name) {
    PROC p = wglGetProcAddress(name);
    if (mnp_gl_bad_proc(p)) {
        // GL 1.1 函数不在 wglGetProcAddress 覆盖内 → opengl32.dll 兜底
        static HMODULE gl32 = GetModuleHandleW(L"opengl32.dll");
        if (gl32) {
            p = (PROC)GetProcAddress(gl32, name);
        }
    }
    if (mnp_gl_bad_proc(p)) {
        return nullptr;   // 统一归一成 NULL，由桩侧做空操作兜底
    }
    return (void*)p;
}

#define MNP_GL_FN(ret, name, params, args)                            \
    typedef ret(__stdcall* mnp_pfn_##name) params;                    \
    static mnp_pfn_##name mnp_fp_##name = nullptr;                    \
    extern "C" ret name params {                                      \
        /* 失败时**不缓存**失败结果：换线程 makeCurrent 之后同一入口点        \
         * 还能解析成功（Renderer::ensureGlCurrent 就是干这个的）。 */        \
        if (!mnp_fp_##name) {                                         \
            mnp_fp_##name = reinterpret_cast<mnp_pfn_##name>(         \
                mnp_gl_resolve(#name));                               \
        }                                                             \
        if (!mnp_fp_##name) {                                         \
            mnp_gl_note_missing(#name);                               \
            return MnpGlZero<ret>::value();                           \
        }                                                             \
        return mnp_fp_##name args;                                    \
    }
#include "mnp_gl_loader_list.inc"
#undef MNP_GL_FN

} /* extern "C" */

#endif /* _WIN32 */
