#ifndef CUDA_GFX_H
#define CUDA_GFX_H

// 【方案1：CUDA-GL 零拷贝】CUDA Driver API 动态加载层
//
// 不依赖 CUDA SDK 头文件，运行时 dlopen("libcuda.so.1") / LoadLibrary("nvcuda.dll")。
// 提供两条 GPU 直达传输路径，全部失败时回退 av_hwframe_transfer_data 同步拷贝：
//   模式 2 GL-INTEROP   : 解码帧驻留 GPU，渲染线程经 cuGraphics* 直接写入 GL 纹理（零 CPU 拷贝）
//   模式 1 PINNED-ASYNC : DtoH 走锁页内存 + cuMemcpy2DAsync 异步拷贝（WSLg 环境的优化路径）
//   模式 0 SYNC-CPU     : 原有 av_hwframe_transfer_data 同步路径
//
// 线程约定：
//   cuda_gfx_set_context / negotiate / probe : 主线程（load 阶段，GL 上下文当前）
//   cuda_gfx_pinned_transfer                 : demux 线程（decode 内部，codec_mutex_ 已持有）
//   cuda_gfx_pinned_wait                     : 渲染线程
//   cuda_gfx_interop_register/copy           : 渲染线程（GL 上下文当前）

extern "C" {
    struct AVFrame;
    struct AVBufferRef;
}

namespace jishi { namespace gfx {

// 传输模式（数值即日志级别）
enum CudaTransferMode {
    CUDA_TMODE_SYNC_CPU = 0,
    CUDA_TMODE_PINNED_ASYNC = 1,
    CUDA_TMODE_GL_INTEROP = 2,
};

// 从 FFmpeg AVHWDeviceContext（AV_HWDEVICE_TYPE_CUDA）提取 CUcontext / CUstream。
// 必须在解码器初始化后、任何传输调用前调用一次。
void cuda_gfx_set_context(AVBufferRef* cuda_hw_device_ctx);

// 当前 CUDA 上下文绑定的设备名（cuCtxGetDevice + cuDeviceGetName）。
// 用于 [DECODE] 结论的“适配器=”：headless/嵌入式路径没有 GL 渲染器可借名。
// 上下文未就绪时返回空串。
const char* cuda_gfx_device_name();

// 上下文是否已就绪（pinned/interop 的前置）。诊断用。
bool cuda_gfx_context_ready();

// 运行时探测：GL 纹理能否注册为 CUDA 资源（WSLg 预期失败，native 预期成功）。
// probe_tex 必须是当前 GL 上下文中已存在的 2D 纹理；gl_target 传 GL_TEXTURE_2D (0x0DE1)。
bool cuda_gfx_probe_gl_interop(unsigned probe_tex, unsigned gl_target);

// 最近一次 GL interop 探测/注册/拷贝失败的 CUresult（0 = 成功或尚未执行）。
// 协商失败时上层用它落诊断行：驱动返回码是判断"跨卡/不支持"的唯一硬证据。
int cuda_gfx_last_gl_interop_error();

// 最近一次 interop 失败的环节（register_y/register_uv/map/array/copy/sync/…）。
// 降级日志必须报真实环节；未失败时返回 "none"。
const char* cuda_gfx_last_gl_interop_reason();

// 锁页内存可用性（决定能否使用模式 1）
bool cuda_gfx_pinned_available();

// ---- 模式 1：pinned 异步 DtoH（demux 线程） ----
// 将 HW 帧（NV12）异步拷贝到锁页内存环槽位，返回携带槽位的 CPU AVFrame；
// 调用方 av_frame_free 时槽位自动归还。失败返回 nullptr（调用方应降级到同步路径）。
AVFrame* cuda_gfx_pinned_transfer(AVFrame* hw_frame);

// 渲染线程等待槽位拷贝完成（事件同步；未在传输中则为空操作）。
// opaque 为帧的 opaque 字段；非本模块槽位自动忽略。
void cuda_gfx_pinned_wait(const void* opaque_slot);

// ---- 模式 2：CUDA-GL interop 零拷贝（渲染线程） ----
// 将 Y/UV 两个 GL 纹理注册为 CUDA 资源（纹理 ID / 尺寸变化时自动重注册）
bool cuda_gfx_interop_register(unsigned tex_y, unsigned tex_uv, int width, int height);
// 查询当前注册状态：纹理 ID、尺寸与 CUDA 上下文必须全部一致才算“已注册”。
// 只比纹理 ID 会在换流（CUDA 上下文变了、GL 纹理名被复用）时误判。
bool cuda_gfx_interop_registered(unsigned tex_y, unsigned tex_uv, int width, int height);
// 注销当前 interop 资源并复位失败标志（GL 纹理即将重建/换流时调用）。
// 必须在旧 CUDA 上下文仍有效时调用，否则只能丢弃句柄。
void cuda_gfx_interop_invalidate();
// 将 HW 帧（AV_PIX_FMT_CUDA，data[0]/data[1] 为 CUdeviceptr）拷贝进已注册纹理
bool cuda_gfx_interop_copy(AVFrame* hw_frame);
// 是否降级由调用方按连续失败次数决定（本模块只记录 last reason/error，不做全局熔断）

// ---- 清理 ----
// 释放 interop 资源（Renderer::cleanup 时调用，GL 上下文当前）
void cuda_gfx_shutdown_gl();
// 释放锁页内存环（~Decoder 时调用，所有帧引用已释放）
bool cuda_gfx_release_pinned();

// 旧 CUDA 设备上下文即将被销毁（换台/重开解码器）时调用：
// 在本上下文内注销 interop 资源、释放锁页环与自有 stream，并复位全部派生状态。
// 不调用它 ⇒ 新流会拿旧上下文的事件/资源做同步/映射（挂死）或按旧分辨率
// 写入过小的锁页缓冲（越界崩溃）。
bool cuda_gfx_release_session();

// 延迟回退热路径专用的非阻塞会话释放尝试：
// 调用方须已在进入延迟回退时调过 cuda_gfx_shutdown_gl()；本函数只检查并释放
// 当前已不活跃（active=false）的 pinned 槽与自有 stream/上下文镜像，不做 wait_for
// 条件等待、不重复拆 GL interop。任一槽仍 active 立即返回 false（耗时亚毫秒级），
// 避免在 codec_mutex_ 内每次重试最多阻塞 2 秒。
bool cuda_gfx_try_release_session();

// ---- 测试取证（无产品行为副作用）：锁页环四枚降级标志。B5-A 换会话复位回归钉用。
// 读：malloc_ring / sync_memcpy / ffmpeg_transfer / ff_fail_count；任一出参为 nullptr 跳过。
void cuda_gfx_pinned_flags_for_test(bool* malloc_ring, bool* sync_memcpy,
                                    bool* ffmpeg_transfer, int* ff_fail_count);
// 写：仅测试预置脏值用，不触发任何 CUDA/GL 路径。
void cuda_gfx_pinned_flags_set_for_test(bool malloc_ring, bool sync_memcpy,
                                        bool ffmpeg_transfer, int ff_fail_count);

}} // namespace jishi::gfx

#endif // CUDA_GFX_H
