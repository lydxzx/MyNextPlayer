#ifndef RENDER_GL_OVERLAY_H
#define RENDER_GL_OVERLAY_H

// 【第9章 R 项 / P1】GL 覆盖层与探测入口的**唯一**声明处。
//
// 为什么要有这个头：这 7 个函数原来在 `async_pipeline.cpp` 里自己 extern 一遍，
// 管线直接拿着 `GpuRenderer::api->priv` 当 `void* ctx` 调用 ⇒ GL 私件结构泄漏到了
// 调度层。第二后端（D3D11）接不上这套调用，所以先把声明收在一处、把调用沉到
// `IRenderer` 接口后面（见 `common/i_renderer.h`）。**搬家不改行为**：实现体与
// 搬之前逐行等价，判据是比色类门禁全绿。
//
// 参数一律 `void* ctx`（GL 后端传 `api->priv`），这样接口不必暴露 gpu_renderer.h
// 的内部结构，也不会把 GL 词汇渗进后来的 D3D11 实现。
extern "C" {
#include "../video/out/gpu_renderer.h"

// 顶栏 OSD / 底部进度条 / 左下角频谱：CPU 侧已由 SubtitleRenderer 合成成位图，
// 这里只做上传 + 混合绘制。video_* 是**窗口客户区**尺寸（不是 drawable，见蓝图
// 第 3 章"drawable≠窗口"那条陷阱，调用方负责传对）。
void gl_render_osd(void* ctx, unsigned char* osd_bitmap_data, int bitmap_width,
                   int bitmap_height, int video_width, int video_height);
void gl_render_progress(void* ctx, unsigned char* bitmap_data, int bitmap_width,
                        int bitmap_height, int video_width, int video_height);
void gl_render_spectrum(void* ctx, unsigned char* bitmap_data, int bitmap_width,
                        int bitmap_height, int video_width, int video_height);

// 【性能对打】位图脏标志：未变则跳过 TexSubImage2D（每帧只发 draw call）。
// 这是**全局状态**而非 ctx 参数——历史如此，P1 不顺手改语义，留给单独一轮取证。
void gl_set_osd_upload(int dirty);
void gl_set_progress_upload(int dirty);

// 【R2】视频 pass 的 GPU 实际耗时均值（ms）。【#61】三态口径：<0 = 这台机器/驱动没有
// GL_ARB_timer_query 这条能力（或被 MNP_GPU_TIMING=0 关掉），0 = 有但样本未回收，>0 = 实测。
// 只给 GL 后端用；上层必须经 GpuApi::video_pass_ms 槽问，不许拿这个函数读别的后端的 priv。
double gl_get_video_pass_ms(void* ctx);

// 【解码路径可观测】建上下文时缓存的 GL_RENDERER（含厂商型号），非 GL 路径返回空串
const char* gl_get_renderer_name(void* ctx);
}

#endif  // RENDER_GL_OVERLAY_H
