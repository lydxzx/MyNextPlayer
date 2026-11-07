#include "hwdecoder.h"

#include <iostream>
#include <cstring>
#include <cctype>
#include <string>

// d3d11.h **必须在 extern "C" 之前**包含：hwcontext_d3d11va.h 自己会拉 d3d11.h，
// 而 d3d11.h 里有 C++ 运算符重载（operator==），落在 extern "C" 块里直接 C2733。
// 先包含一次让它的 include guard 生效。（同 d3d11_renderer.cpp 的做法）
// 整组只在 Windows 编：非 Windows 的 FFmpeg 头里 hwcontext_d3d11va.h 会找 d3d11.h，
// 那个头在 Linux 上根本不存在。
#ifdef _WIN32
#include <d3d11.h>   // D3D11_BIND_DECODER / D3D11_BIND_SHADER_RESOURCE
#endif
extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavutil/hwcontext.h>
    #include <libavutil/frame.h>
    #include <libavutil/pixdesc.h>
#ifdef _WIN32
    #include <libavutil/hwcontext_d3d11va.h>   // AVD3D11VADeviceContext.BindFlags
#endif
}

namespace jishi { namespace core {

// ─────────────────────────────────────────────────────
// Platform-specific HW backend priority lists
// ─────────────────────────────────────────────────────

// Linux priority: VAAPI → CUDA → VULKAN → VDPAU
static const HwBackend kLinuxHwPriority[] = {
    HwBackend::VAAPI,
    HwBackend::CUDA,
    HwBackend::VULKAN,
    HwBackend::VDPAU,
};
static const int kLinuxHwPriorityCount = 4;

// Windows priority: D3D11VA → CUDA → DXVA2 → VULKAN
static const HwBackend kWindowsHwPriority[] = {
    HwBackend::D3D11VA,
    HwBackend::CUDA,
    HwBackend::DXVA2,
    HwBackend::VULKAN,
};
static const int kWindowsHwPriorityCount = 4;

// macOS priority: currently none (VideoToolbox TBD)
// 注意：不可写成 `[] = {}`——零长数组是 GNU 扩展，MSVC 报 C2466。
// 该组仅在 __APPLE__ 分支被引用，故对 MSVC 整体条件化。
#if !defined(_WIN32)
static const HwBackend kMacosHwPriority[] = {};
static const int kMacosHwPriorityCount = 0;
#endif

const HwBackend* getPlatformHwPriority(int* count) {
#if defined(_WIN32)
    *count = kWindowsHwPriorityCount;
    return kWindowsHwPriority;
#elif defined(__APPLE__)
    *count = kMacosHwPriorityCount;
    return kMacosHwPriority;
#else
    // Linux and everything else
    *count = kLinuxHwPriorityCount;
    return kLinuxHwPriority;
#endif
}

// ─────────────────────────────────────────────────────

AVHWDeviceType hwBackendToAVType(HwBackend backend) {
    switch (backend) {
        case HwBackend::VAAPI:   return AV_HWDEVICE_TYPE_VAAPI;
        case HwBackend::D3D11VA: return AV_HWDEVICE_TYPE_D3D11VA;
        case HwBackend::CUDA:    return AV_HWDEVICE_TYPE_CUDA;
        case HwBackend::VULKAN:  return AV_HWDEVICE_TYPE_VULKAN;
        case HwBackend::DXVA2:   return AV_HWDEVICE_TYPE_DXVA2;
        case HwBackend::VDPAU:   return AV_HWDEVICE_TYPE_VDPAU;
        default:                 return AV_HWDEVICE_TYPE_NONE;
    }
}

const char* hwBackendName(HwBackend backend) {
    switch (backend) {
        case HwBackend::VAAPI:   return "VAAPI";
        case HwBackend::D3D11VA: return "D3D11VA";
        case HwBackend::CUDA:    return "CUDA";
        case HwBackend::VULKAN:  return "VULKAN";
        case HwBackend::DXVA2:   return "DXVA2";
        case HwBackend::VDPAU:   return "VDPAU";
        case HwBackend::NONE:    return "SOFTWARE";
        default:                 return "AUTO";
    }
}

bool isHwDeviceTypeAvailable(AVHWDeviceType type, const char* device) {
    if (type == AV_HWDEVICE_TYPE_NONE) return false;

    // Try to create a test device to verify driver/GPU availability.
    AVBufferRef* test_ctx = nullptr;
    int ret = av_hwdevice_ctx_create(&test_ctx, type, device, nullptr, 0);
    if (ret == 0 && test_ctx) {
        av_buffer_unref(&test_ctx);
        return true;
    }
    return false;
}

unsigned d3d11DecoderSrvBindFlags() {
#ifdef _WIN32
    // 0x200 = D3D11_BIND_DECODER，0x8 = D3D11_BIND_SHADER_RESOURCE
    return D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
#else
    return 0;
#endif
}

AVBufferRef* createHwDeviceContext(AVHWDeviceType type, const char* device) {
    AVBufferRef* hw_dev_ctx = nullptr;
    int ret = av_hwdevice_ctx_create(&hw_dev_ctx, type, device, nullptr, 0);
    if (ret < 0 || !hw_dev_ctx) {
        return nullptr;
    }
    return hw_dev_ctx;
}

const AVCodecHWConfig* findHwConfig(const AVCodec* codec, AVHWDeviceType devType) {
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) break;
        // Both device_type and pixel format must match hardware expectations.
        if (config->device_type == devType && isHwPixelFormat(config->pix_fmt)) {
            return config;
        }
    }
    return nullptr;
}

AVFrame* transferFrameToCpu(AVFrame* hw_frame) {
    if (!hw_frame) return nullptr;

    // If it's already a CPU frame, no transfer needed.
    if (!isHwPixelFormat((AVPixelFormat)hw_frame->format)) {
        return nullptr;
    }

    // Allocate a CPU-side frame
    AVFrame* cpu_frame = av_frame_alloc();
    if (!cpu_frame) return nullptr;

    // Determine the CPU format from the hw_frames_ctx
    AVHWFramesContext* hw_frames_ctx = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
    enum AVPixelFormat cpu_format = hw_frames_ctx->sw_format;

    cpu_frame->width  = hw_frame->width;
    cpu_frame->height = hw_frame->height;
    cpu_frame->format = cpu_format;

    // Allocate buffers for the CPU frame
    int ret = av_frame_get_buffer(cpu_frame, 0);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    // Copy metadata (PTS, duration, etc.)
    ret = av_frame_copy_props(cpu_frame, hw_frame);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    // Transfer actual pixel data from HW to CPU
    ret = av_hwframe_transfer_data(cpu_frame, hw_frame, 0);
    if (ret < 0) {
        av_frame_free(&cpu_frame);
        return nullptr;
    }

    return cpu_frame;
}

}} // namespace jishi::core