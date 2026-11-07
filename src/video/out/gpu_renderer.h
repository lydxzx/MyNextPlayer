#ifndef GPU_RENDERER_H
#define GPU_RENDERER_H

#include "gpu_api.h"

#ifdef __cplusplus
extern "C" {
#endif

// 【GPU 渲染器】封装 GPU API 的选择和管理
typedef struct {
    GpuApi* api;              // 当前使用的 GPU API
    int initialized;          // 是否已初始化
} GpuRenderer;

// 初始化 GPU 渲染器
// backend: "gl" 或 "vk"；gl_host = MnpGlHost*（src/platform/mnp_gl_host.h）
int gpu_renderer_init(GpuRenderer* renderer, const char* backend,
                      void* gl_host, int width, int height);

// 上传视频帧
void gpu_renderer_upload_frame(GpuRenderer* renderer, const GpuVideoFrame* frame);

// 渲染到屏幕
void gpu_renderer_render(GpuRenderer* renderer, int x, int y, int w, int h);

// 【OpenGL 字幕支持】渲染字幕到屏幕
void gpu_renderer_render_subtitles(GpuRenderer* renderer, void* ass_image_list);

// 【修复 2】设置暂停状态（控制清屏行为）
void gpu_renderer_set_paused(GpuRenderer* renderer, int paused);

// 【方案1】确保纹理配置（w/h/平面布局），必要时重建纹理与 PBO
void gpu_renderer_ensure_config(GpuRenderer* renderer, int w, int h, int two_plane, int ten_bit, int uv_swap);

// 【方案1】获取视频平面纹理 ID（y/uv/u/v，未创建的为 0；供 CUDA interop 注册）
void gpu_renderer_get_video_textures(GpuRenderer* renderer, unsigned int* y, unsigned int* uv,
                                     unsigned int* u, unsigned int* v);

// 【P2.2】设置当前帧色彩空间/值域/传递函数（interop 零拷贝路径用；upload_frame 路径自动带上）
void gpu_renderer_set_colorspace(GpuRenderer* renderer, int color_space, int color_range,
                                 int color_trc);

// 【P3.1】窗口缩放模式：0=适应 1=填充 2=拉伸
void gpu_renderer_set_view_mode(GpuRenderer* renderer, int mode);

// 【P3.1】截图（PPM）；成功返回 0。w/h 为 drawable 尺寸（调用方提供）
int gpu_renderer_save_screenshot(GpuRenderer* renderer, const char* path, int w, int h);

// 【蓝图 P 项】D3D11VA interop 零拷贝（WGL_NV_DX_interop2）：后端完成 GPU 内
// 拷贝+GL 注册+锁定，随后 render() 直接采样；成功 0 / 失败 -1（后端不支持或
// interop 中断，调用方降级 sync CPU 回读）
// 【第9章 R 项 / P2b】同 API 直采 / 渲染侧适配器名
int gpu_renderer_present_hw_frame(GpuRenderer* renderer, void* av_frame);
const char* gpu_renderer_adapter_name(GpuRenderer* renderer);

// 【R-P2b】后端自带的呈现（D3D11 交换链）。后端没实现这个槽就什么都不做
//（GL 路径的 present 在窗口系统里，不走这里）
void gpu_renderer_swap(GpuRenderer* renderer);

// 【修改269】取一次后端故障（设备移除/TDR）。返回 1=有故障且 buf 已填；
// 0=无故障或后端不提供该能力（槽为空）。
int gpu_renderer_take_fault(GpuRenderer* renderer, char* buf, int buflen);

// 【R-P3a】把一张 RGBA8 位图按 alpha 混合叠在当前画面上（矩形单位=drawable 像素、左上原点）。
// 后端没实现这个槽 ⇒ 什么都不做（GL 后端的覆盖层走它自己的 gl_render_osd/progress/spectrum）
void gpu_renderer_draw_rgba_layer(GpuRenderer* renderer, const unsigned char* rgba,
                                  int w, int h, float x, float y, float rw, float rh,
                                  int dirty, int slot);

int gpu_renderer_interop_present(GpuRenderer* renderer, void* d3d11_texture,
                                 int slice_index, int w, int h, int ten_bit);

// 【P2.2】tone mapping 源峰值（MaxCLL/203，SDR 白=1 倍数；0=按 TRC 默认）
void gpu_renderer_set_tonemap_peak(GpuRenderer* renderer, float peak);

// 【P4.1】自适应降分辨率渲染除数：0=关 2=半分辨率（GL 路径生效）
void gpu_renderer_set_render_scale(GpuRenderer* renderer, int divisor);
// 【修改263】后端是否真的实现了 render_scale（0=没有）
int gpu_renderer_render_scale_supported(GpuRenderer* renderer);

// 清理资源
void gpu_renderer_destroy(GpuRenderer* renderer);

#ifdef __cplusplus
}
#endif

#endif // GPU_RENDERER_H
