#ifndef HWDECODER_H
#define HWDECODER_H

#include <cstdint>
#include <cctype>   // 【T6-④】hwBackendFromName 就地内联所需
#include <string>

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavutil/hwcontext.h>
    #include <libavutil/pixdesc.h>
    #include <libavutil/pixfmt.h>
    #include <libavutil/frame.h>
    #include <libavutil/buffer.h>
}

namespace jishi { namespace core {

// Hardware backend type enumeration
enum class HwBackend : int {
    AUTO = 0,       // Auto-detect best available for current platform
    VAAPI,          // Linux: Intel/AMD GPU video acceleration
    D3D11VA,        // Windows: Direct3D 11 video acceleration
    CUDA,           // Cross-platform: NVIDIA GPU (CUVID/NVDEC)
    VULKAN,         // Cross-platform: Vulkan video decode
    DXVA2,          // Windows: older DirectX video acceleration
    VDPAU,          // Linux: older NVIDIA VDPAU
    NONE = 99       // Software decode only
};

// Get current platform's preferred HW backends in priority order.
// Returns a pointer to a static array and sets count to the number of entries.
const HwBackend* getPlatformHwPriority(int* count);

// 【CUDA 优先】零成本驱动预判：Linux 上 CUDA 需要 NVIDIA 内核模块（/dev/nvidiactl）。
// 优先级表把 CUDA 排在最前时，Intel/AMD 机器不该为它付一次失败的驱动初始化；
// 返回 false 表示"这个后端在这台机器上必然建不出来"，调用方直接跳过。
// Windows/macOS 恒 true（没有等价的低成本判据，交给 FFmpeg 自己判）。
bool hwBackendDriverPresent(HwBackend backend);

// Convert HwBackend to FFmpeg AVHWDeviceType.
AVHWDeviceType hwBackendToAVType(HwBackend backend);

// Get human-readable name of a HwBackend.
const char* hwBackendName(HwBackend backend);

// 【T6-④】反向映射：命令行/配置里的字符串 → HwBackend。// 接受 auto|none|software|d3d11va|d3d11|cuda|vaapi|vulkan|dxva2|vdpau（大小写不敏感）。
// 未知名字返回 false，调用方必须拒绝而不是静默退回 AUTO（否则"--hwdec 打错了
// 却以为生效"会污染每一次硬件解码实验）。
inline bool hwBackendFromName(const char* name, HwBackend* out) {
    if (!name || !*name || !out) return false;
    std::string s(name);
    for (char& c : s) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (s == "auto")                                           *out = HwBackend::AUTO;
    else if (s == "none" || s == "software" || s == "sw")      *out = HwBackend::NONE;
    else if (s == "d3d11va" || s == "d3d11")                   *out = HwBackend::D3D11VA;
    else if (s == "cuda" || s == "nvdec")                      *out = HwBackend::CUDA;
    else if (s == "vaapi")                                     *out = HwBackend::VAAPI;
    else if (s == "vulkan")                                    *out = HwBackend::VULKAN;
    else if (s == "dxva2")                                     *out = HwBackend::DXVA2;
    else if (s == "vdpau")                                     *out = HwBackend::VDPAU;
    else return false;
    return true;
}

// Check if a specific HW device type is available on this system at runtime.
// Calls av_hwdevice_ctx_create with a test device and immediately frees it.
bool isHwDeviceTypeAvailable(AVHWDeviceType type, const char* device = nullptr);

// 【#46 T7】Windows：把 D3D11VA 设备**建在指定适配器上**再交给 FFmpeg。
// d3d11va 的 av_hwdevice_ctx_create() 不认 device 串（头里只文档了 "debug" 键），
// 唯一入口是自己 D3D11CreateDevice(adapter…) 后填 AVD3D11VADeviceContext.device。
//   want 形式：'#<索引>' | 厂商 id（十进制或 0x 十六进制，如 0x10de）| 卡名子串
//             （大小写不敏感，如 "1050" / "GTX" / "HD Graphics"）
// bind_flags：写进 AVD3D11VADeviceContext.BindFlags（**必须在 init 前**，之后
//             FFmpeg 会把它套到每个由此设备派生的 frames 上下文上）；0 = 不改默认。
// 返回 nullptr 表示"这台机器上没有匹配/建不出来"——调用方必须回退默认路径，
// 不允许把"选卡失败"变成"播放失败"。
AVBufferRef* createD3D11DeviceOnAdapter(const char* want, unsigned bind_flags = 0);

// 供 --list-gpu-adapters：每行 "#idx 名称 (0xVENUID:0xDEVID) software=0|1"
// 非 Windows 返回空串（不代表错误，代表这条能力不存在）。
std::string listGpuAdapters();

// 【R-P2b 同 API 直采】D3D11VA 解码纹理默认只有 D3D11_BIND_DECODER（实测 0x200），
// 渲染端要**直接**给它建 SRV 就必须再加 D3D11_BIND_SHADER_RESOURCE。
// Windows 返回 DECODER|SHADER_RESOURCE，其它平台返回 0（= 沿用 FFmpeg 默认）。
// 写进 AVD3D11VADeviceContext.BindFlags（FFmpeg 会套到该设备派生的每个 frames 上下文）。
unsigned d3d11DecoderSrvBindFlags();

// Create a hardware device context for the given type.
// Returns an AVBufferRef (ref-counted) or nullptr on failure.
// Caller must av_buffer_unref() when done.
// 【别改成 alloc→填→init】对 D3D11VA 那样**不会**创建设备：init 只跑 device_init，
// create 才跑 device_create，缺了它 d3d11_device_init 会解引用 device==NULL
// （实测段错误 exit=139）。要动 BindFlags 请在 create 成功之后动。
AVBufferRef* createHwDeviceContext(AVHWDeviceType type, const char* device = nullptr);

// Find the first HW config matching the codec and device type.
// Returns nullptr if no matching config exists.
const AVCodecHWConfig* findHwConfig(const AVCodec* codec, AVHWDeviceType devType);

// Transfer a HW frame to CPU memory.
// If the frame is already a CPU frame (non-HW pixel format), returns nullptr.
// Otherwise, returns a new CPU AVFrame that the caller must av_frame_free().
AVFrame* transferFrameToCpu(AVFrame* hw_frame);

// Check if a pixel format is a hardware format.
inline bool isHwPixelFormat(AVPixelFormat fmt) {
    switch (fmt) {
        case AV_PIX_FMT_VAAPI:
        case AV_PIX_FMT_D3D11:
        case AV_PIX_FMT_D3D11VA_VLD:
        case AV_PIX_FMT_CUDA:
        case AV_PIX_FMT_VDPAU:
        case AV_PIX_FMT_VULKAN:
        case AV_PIX_FMT_VIDEOTOOLBOX:
        case AV_PIX_FMT_MEDIACODEC:
        case AV_PIX_FMT_DRM_PRIME:
        case AV_PIX_FMT_QSV:
        case AV_PIX_FMT_OPENCL:
            return true;
        default:
            return false;
    }
}

}} // namespace jishi::core

#endif // HWDECODER_H