#include "hwdecoder.h"

#include <iostream>
#include <cstring>
#include <cctype>
#include <string>

#ifndef _WIN32
#include <unistd.h>   // access()：硬件后端驱动预判
#endif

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

// Linux priority: CUDA → VAAPI → VULKAN → VDPAU
// CUDA（NVDEC）排最前：NVIDIA 卡上优先用独立解码器。没有 NVIDIA 驱动的机器由
// hwBackendDriverPresent() 用一次 access() 直接剔除，codec 本身不被 NVDEC 支持
// 时 findHwConfig() 也会剔除，两种情况下一个后端尝试都不会白付，照常落 VAAPI。
static const HwBackend kLinuxHwPriority[] = {
    HwBackend::CUDA,
    HwBackend::VAAPI,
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

bool hwBackendDriverPresent(HwBackend backend) {
#if defined(_WIN32) || defined(__APPLE__)
    (void)backend;
    return true;   // 这两个平台没有"内核模块未加载"这条零成本判据
#else
    if (backend != HwBackend::CUDA) return true;
    // CUDA 依赖 NVIDIA 内核模块：模块没加载时 /dev/nvidiactl 不存在，
    // av_hwdevice_ctx_create(CUDA) 只会在 dlopen("libcuda.so.1") / cuInit 上
    // 白花一次初始化。CUDA 现在排在优先级最前，每台 Intel/AMD 机器都会先走到
    // 它，所以用一次 access() 预判；探测本身不建上下文、不加载驱动。
    return access("/dev/nvidiactl", F_OK) == 0;
#endif
}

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