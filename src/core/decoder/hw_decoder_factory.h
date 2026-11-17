#ifndef HW_DECODER_FACTORY_H
#define HW_DECODER_FACTORY_H

// 【架构抽取②】硬解传输模式协商收口。
// 背景：协商逻辑原先在 AsyncPipeline::load() 里（CUDA/D3D11VA/VAAPI 三段
// 平台分支），与 seek/pause 状态机同文件——历次音画同步 bug 的温床
// （上层同步逻辑与平台 interop 协商混在一起）。本轮把它整体搬到解码侧，
// 上层只看到一次函数调用；语义逐字不变：只改位置不改逻辑。
//
// 与最初设计的差异（诚实命名）：这段逻辑协商的是"渲染能力 × 解码后端 →
// 传输模式"，不是创建解码器对象——解码器本身仍由 Decoder/VideoDecoder
// 负责（已有 av_hwdevice_ctx_create 路径，不重复造）。工厂职责因此定为
// negotiateTransferMode()；IHwDecoder 的 wrap()（AVFrame→GpuFrame 视图）
// 是后续轮的接入点，本轮只立接口、不给实现（见文件尾注释）。

#include <functional>
#include <string>

#include "hwdecoder.h"          // HwBackend（同目录；枚举底层类型显式 int）
#include "common/gpu_frame.h"

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavutil/hwcontext.h>
    #include <libavutil/pixfmt.h>
}

namespace jishi { namespace core {

// 渲染侧能力面：由管线从 Renderer 的探测入口填充。
// 工厂不反向依赖 Renderer 类型（头文件解耦）。三个探测用惰性回调而不是
// 预填布尔：探测有顺序依赖（probeCudaInterop 必须在 cuda_gfx_set_context
// 之后）与成本（VAAPI/D3D11 探测会 dlopen/建试探资源），只在对应分支里
// 调用——与原 AsyncPipeline 行为逐点一致（CUDA 会话不跑 VAAPI 探测等）。
struct RenderInteropCaps {
    bool gpu_path = false;         // Renderer::gpuPathActive()（认 gl/d3d11 拼法）
    bool using_d3d11 = false;      // Renderer::usingD3D11()（渲染后端是 D3D11）
    std::string renderer_name;     // Renderer::gpuRendererName()（跨适配器门控用）
    std::function<bool()> probe_cuda;      // Renderer::probeCudaInterop()
    std::function<bool()> d3d11_interop;   // Renderer::d3d11InteropAvailable()
    std::function<bool()> vaapi_egl;       // Renderer::probeVaapiEglInterop()
};

// 协商结果：mode 与 VideoDecoder::setTransferMode 的整型口径一致（0..3）。
// interop_available/passthrough_target/pending 原样回传，由调用方应用到
// VideoDecoder（工厂不直接操作解码器对象，保持单向数据流）。
struct HwTransferDecision {
    int mode = 0;                       // 0=SYNC-CPU 1=PINNED 2=INTEROP 3=HW-DIRECT
    bool interop_available = false;     // → VideoDecoder::setInteropAvailable
    int passthrough_target = 0;         // → VideoDecoder::setPassthroughTarget（2/3）
    bool pending = false;               // load 阶段读不到 sw_format，待首帧升档
    bool is_d3d11_backend = false;
    bool is_vaapi_backend = false;
};

class HwDecoderFactory {
public:
    // 传输模式协商：CUDA / D3D11VA / VAAPI 三分支 + 协商诊断日志。
    // 参数与原 AsyncPipeline 成员读取一一对应：
    //   hw_backend      ← video_decoder_.getActiveHwBackend()
    //   hw_decoding     ← video_decoder_.isHardwareDecoding()
    //   hw_adapter_name ← video_decoder_.hwAdapterName()（跨适配器门控）
    //   hw_sw_format    ← video_decoder_.getHwSwFormat()（load 阶段常为 NONE）
    //   hw_device_ctx   ← video_decoder_.getHwDeviceCtx()（仅 CUDA：全局上下文绑定副作用）
    //   caps/headless   ← renderer_ 探测结果 / headless_
    static HwTransferDecision negotiateTransferMode(
        HwBackend hw_backend, bool hw_decoding, const std::string& hw_adapter_name,
        int hw_sw_format, AVBufferRef* hw_device_ctx,
        const RenderInteropCaps& caps, bool headless);
};

// 【#143/#46 跨适配器门控共用】厂商词提取（原 async_pipeline.cpp 的
// gpuVendorOf）：管线的外部 interop 入口（enableExternalGlInterop 等）与
// 协商两处共用 → 收口到解码侧唯一归属，async_pipeline 转为调用本函数。
std::string gpuVendorTag(const std::string& s);

// 【骨架·后续轮接入】非所有权 GPU 帧视图包装接口。
// wrap() 的实现要接管 postProcessHwFrame 的首帧升档/注册逻辑（每帧路径），
// 本轮不动——避免与传输模式搬移混进同一个回归窗口。open()/gpuBackend()
// 供后续轮把 Decoder 的 hwdevice 初始化并入工厂时使用。
class IHwDecoder {
public:
    virtual ~IHwDecoder() = default;
    virtual bool open(AVCodecContext* codecctx, AVHWDeviceType type) = 0;
    virtual common::GpuBackend gpuBackend() const = 0;
    virtual common::GpuFrame wrap(AVFrame* hw_frame) = 0;
};

}} // namespace jishi::core

#endif // HW_DECODER_FACTORY_H
