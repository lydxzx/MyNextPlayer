#ifndef MNP_COMMON_GPU_FRAME_H
#define MNP_COMMON_GPU_FRAME_H

// 【架构抽取①】统一 GPU 帧视图与后端枚举。
// 原则：接口只加不改——现有 void* 槽位（gpu_api.h 的 present_hw_frame /
// interop_present）与 AVFrame 数据路径保持兼容，后续轮逐步迁移到本类型。

#include <cstdint>

extern "C" {
    #include <libavutil/pixfmt.h>
}

namespace jishi { namespace common {

// 渲染/硬解两侧共用的后端词表（协商、帧包装、日志都只认这一份）。
enum class GpuBackend : int {
    None = 0,
    Gl,       // GL 纹理（GLuint 纹理名 / VAAPI-EGLImage 挂载后的采样目标）
    D3D11,    // ID3D11Texture2D*（同 API 直采）
    Vulkan,   // VkImage（Vulkan 渲染后端；硬解 interop 未接，见 vk_renderer.c）
    Cuda,     // CUdeviceptr / CUDA array（CUDA↔GL interop）
    Vaapi,    // VASurfaceID（DRM_PRIME → EGLImage）
};

// 【非所有权视图】GpuFrame 不拥有任何资源：AVFrame 的生命周期仍由
// VideoFrameQueue（av_frame_move_ref 引用转移）管理，本结构只把 GPU 句柄
// 从 AVFrame->data[0] / hw_frames_ctx 的隐式解释里显式化。
// 禁止给 handle 加引用计数/删除器——两套生命周期必然打架（历次 UAF 教训）。
struct GpuFrame {
    GpuBackend backend = GpuBackend::None;
    // GL 纹理名是 32 位整型名不是指针：约定
    //   存入 reinterpret_cast<void*>((uintptr_t)tex)
    //   取回 static_cast<GLuint>(reinterpret_cast<uintptr_t>(handle))
    // 往返无损（GLuint ≤ 32 位）；指针型句柄（ID3D11Texture2D*/VASurfaceID/
    // CUdeviceptr）直接放指针值。用 uintptr_t 而不是 void*：GL 侧不再需要
    // 指针↔整型的双重转换。
    uintptr_t handle = 0;
    int plane_or_slice = 0;       // 数组层/平面索引（D3D11 array slice、VAAPI surface 索引）
    int width = 0;
    int height = 0;
    AVPixelFormat fmt = AV_PIX_FMT_NONE;   // 保留 FFmpeg 色彩语义（NV12/P010…）
    const void* owner = nullptr;  // AVFrame*（只读借用；不增减引用计数）
};

// 与 Decoder::setTransferMode 的既有整型口径一致（0..3），只是显式命名。
enum class HwTransferMode : int {
    SyncCpu = 0,        // 每帧同步 DtoH 回读
    PinnedAsync = 1,    // CUDA 锁页异步 D2H（无 GL 依赖）
    InteropZeroCopy = 2,// 跨 API 零拷贝（CUDA↔GL / VAAPI→EGLImage / D3D11↔WGL）
    HwDirect = 3,       // 同 API 直采（D3D11VA → D3D11 渲染后端）
};

}} // namespace jishi::common

#endif // MNP_COMMON_GPU_FRAME_H
