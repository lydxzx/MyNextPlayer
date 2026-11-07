#ifndef MNP_GL_HOST_H
#define MNP_GL_HOST_H

// =====================================================================
// 【蓝图 K 项：平台原生化窗口层】GL 渲染器宿主包（C 兼容）
//
// 语义：窗口与 GL 上下文归宿主（IWindowSystem）所有；gl_renderer.c 只经
// 此包操作 swap/interval/drawable 尺寸/proc 解析——SDL 依赖从 GL 渲染层
// 摘除（mpv 的 vo→gl 需求同构：窗口/上下文层与渲染层解耦）。
// =====================================================================

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MnpGlHost {
    void* impl;                    // IWindowSystem*（C 侧不透明）
    void (*swap)(void* impl);      // 交换后备缓冲（glXSwapBuffers/SwapBuffers/SDL_GL_SwapWindow）
    void (*set_swap_interval)(void* impl, int interval);   // vsync（0=关 1=开）
    void (*get_drawable_size)(void* impl, int* w, int* h); // 实际像素尺寸（DPI 缩放后）
    void* (*get_proc_address)(void* impl, const char* name);
    void (*make_current)(void* impl);
    // 【第9章 R 项 / P2】原生窗口句柄（Win32=HWND）。D3D11 后端要在**同一个窗口**上
    // 建 DXGI 交换链，而它只能经这个 C 边界拿到窗口；GL 后端不读该字段（零成本）。
    // 宿主没填=0 ⇒ 后端据此不启用 D3D11 路径（能力门控，见 IWindowSystem::nativeHandle）。
    void* native_handle;
} MnpGlHost;

#ifdef __cplusplus
}
#endif

#endif // MNP_GL_HOST_H
