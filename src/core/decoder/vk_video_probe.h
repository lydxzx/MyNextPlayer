#ifndef JISHI_VK_VIDEO_PROBE_H
#define JISHI_VK_VIDEO_PROBE_H

// =====================================================================
// 【任务 B / P4.3】Vulkan Video 能力探测 + 安全降级
//
// 设计原则（与 cuda_gfx 一致）：运行时 dlopen("libvulkan.so.1")，
// 不引入编译期硬依赖——无 Vulkan 驱动/无 libvulkan 的机器照常播放。
// 探测内容：实例创建 → 物理设备枚举 → 设备扩展中是否含
//   VK_KHR_video_queue            （视频队列基础）
//   VK_KHR_video_decode_queue     （解码队列）
//   VK_KHR_video_decode_h264 / _hevc / _av1 / _vp9（具体编解码 profile）
// 【修改257】补齐 AV1/VP9：选型判据从"任意 codec 都走 usable()"改成按 codec 收，
// 设备只有 H.264 时不再放行 AV1/VP9（否则 FFmpeg 在 Vulkan 上打开失败后才悄悄退软解）。
// 结果用于解码器选型：不可用 → 安全降级到 CUDA / 软解（行为完全不变）。
// 【修改91】**遍历全部物理设备**，命中即记 device_index 并交给 FFmpeg 选卡
//（vulkan 的 device 串按 UUID → 十进制索引 → 设备名 解析）——混合显卡机器上
// 只看 0 号集显会把独显那条后备路误杀。
//
// 实测（WSL2/WSLg 2026-10-16）：本环境 Vulkan 设备为 llvmpipe（软件，
// lavapipe），零 VK_KHR_video_* 扩展 → 判定不可用，降级生效。
// =====================================================================

#include <string>

namespace jishi {
namespace core {

struct VkVideoCaps {
    bool vulkan_loaded = false;      // libvulkan 可加载 + 实例创建成功
    bool has_device = false;         // 至少一个物理设备
    bool has_video_queue = false;    // VK_KHR_video_queue
    bool has_decode_queue = false;   // VK_KHR_video_decode_queue
    bool has_h264 = false;           // VK_KHR_video_decode_h264
    bool has_hevc = false;           // VK_KHR_video_decode_hevc
    bool has_av1 = false;            // VK_KHR_video_decode_av1
    bool has_vp9 = false;            // VK_KHR_video_decode_vp9
    std::string device_name;
    int device_count = 0;            // 枚举到的物理设备数
    int device_index = -1;           // 满足判据的设备号（交给 FFmpeg 选卡）；-1=无一满足
    std::string error;               // 失败原因（可空）

    // 是否可用于视频解码（四者必备）
    bool usable() const {
        return vulkan_loaded && has_device && has_video_queue &&
               has_decode_queue &&
               (has_h264 || has_hevc || has_av1 || has_vp9);
    }
};

// 执行探测（内部 1 次结果缓存；MNP_VKPROBE=1 时打印明细）
VkVideoCaps probeVkVideo(bool verbose = false);

// 【修改257】codec → caps 的纯映射（选型用；单测直接构造 caps 覆盖四条与未知项）。
// 未知/不支持的 codec 必须返回 false：设备只有 H.264 时不能因为"整体 usable"就
// 放行 AV1/VP9。
enum class VkVideoCodec { kH264, kHevc, kAv1, kVp9 };

inline bool vkCapsFitCodec(const VkVideoCaps& caps, VkVideoCodec codec) {
    switch (codec) {
        case VkVideoCodec::kH264: return caps.has_h264;
        case VkVideoCodec::kHevc: return caps.has_hevc;
        case VkVideoCodec::kAv1:  return caps.has_av1;
        case VkVideoCodec::kVp9:  return caps.has_vp9;
    }
    return false;
}

}  // namespace core
}  // namespace jishi

#endif  // JISHI_VK_VIDEO_PROBE_H
