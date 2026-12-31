// Vulkan Video 能力探测实现（dlopen，无编译期依赖）
#include "vk_video_probe.h"
#include "util/log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// 【Windows 构建适配】动态加载在 Linux 走 dlfcn、Windows 走 LoadLibrary。
// 签名保持与 mnp_dlopen(name, flags) 一致（第二参在 Windows 下忽略），
// 这样调用点无需逐处分叉。
#ifdef _WIN32
#include <windows.h>
static void* mnp_dlopen(const char* name, int /*flags*/ = 0) {
    return reinterpret_cast<void*>(LoadLibraryA(name));
}
static void* mnp_dlsym(void* h, const char* n) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(h), n));
}
static void mnp_dlclose(void* h) { FreeLibrary(static_cast<HMODULE>(h)); }
#else
#include <dlfcn.h>
static void* mnp_dlopen(const char* name, int flags = RTLD_NOW | RTLD_LOCAL) {
    return dlopen(name, flags);
}
static void* mnp_dlsym(void* h, const char* n) { return dlsym(h, n); }
static void mnp_dlclose(void* h) { dlclose(h); }
#endif

#include <vulkan/vulkan.h>

namespace jishi {
namespace core {

namespace {

// Vulkan 函数指针（仅探测所需最小集）
struct VkApi {
    void* lib = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
};

bool has_ext(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

VkVideoCaps probeVkVideo(bool verbose) {
    // 探测结果按进程缓存；解码初始化与 hwAdapterName() 可在不同线程首次并发调用，
    // 用 call_once 保证 cached 写完前不会被另一线程读到半成品。
    static std::once_flag probe_once;
    static VkVideoCaps cached;
    std::call_once(probe_once, [&] {
    VkApi api;
#ifdef _WIN32
    api.lib = mnp_dlopen("vulkan-1.dll");
#else
    api.lib = mnp_dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!api.lib) {
        api.lib = mnp_dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
#endif
    if (!api.lib) {
        cached.error = "libvulkan 不可加载";
        if (verbose) MNP_LOGD_ERR("VK", "probe.failed reason=%s action=fallback_cuda_sw",
                                  cached.error.c_str());
        return;
    }

    api.CreateInstance =
        (PFN_vkCreateInstance)mnp_dlsym(api.lib, "vkCreateInstance");
    api.DestroyInstance =
        (PFN_vkDestroyInstance)mnp_dlsym(api.lib, "vkDestroyInstance");
    api.EnumeratePhysicalDevices =
        (PFN_vkEnumeratePhysicalDevices)mnp_dlsym(api.lib, "vkEnumeratePhysicalDevices");
    api.GetPhysicalDeviceProperties =
        (PFN_vkGetPhysicalDeviceProperties)mnp_dlsym(api.lib, "vkGetPhysicalDeviceProperties");
    api.EnumerateDeviceExtensionProperties =
        (PFN_vkEnumerateDeviceExtensionProperties)mnp_dlsym(
            api.lib, "vkEnumerateDeviceExtensionProperties");
    if (!api.CreateInstance || !api.EnumeratePhysicalDevices ||
        !api.GetPhysicalDeviceProperties || !api.EnumerateDeviceExtensionProperties) {
        cached.error = "Vulkan 入口符号缺失";
        mnp_dlclose(api.lib);
        if (verbose) MNP_LOGD_ERR("VK", "probe.failed reason=%s action=fallback",
                                  cached.error.c_str());
        return;
    }

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult rc = api.CreateInstance(&ici, nullptr, &inst);
    if (rc != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        cached.error = "vkCreateInstance 失败 (rc=" + std::to_string((int)rc) + ")";
        mnp_dlclose(api.lib);
        if (verbose) MNP_LOGD_ERR("VK", "probe.failed reason=%s action=fallback",
                                  cached.error.c_str());
        return;
    }
    cached.vulkan_loaded = true;

    uint32_t n = 0;
    rc = api.EnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs;
    if (rc == VK_SUCCESS && n > 0) {
        devs.resize(n);
        rc = api.EnumeratePhysicalDevices(inst, &n, devs.data());
    }
    if (devs.empty()) {
        cached.error = "无物理设备";
        if (verbose) MNP_LOGD_ERR("VK", "probe.failed reason=%s action=fallback",
                                  cached.error.c_str());
        api.DestroyInstance(inst, nullptr);
        mnp_dlclose(api.lib);
        return;
    }
    cached.has_device = true;
    cached.device_count = (int)devs.size();

    // 遍历**所有**物理设备。原实现只看 devs[0]（注释里就写着
    // "后续可扩展为遍历挑选支持视频解码者"）：混合显卡机器上 0 号常是没有
    // VK_KHR_video_decode_* 的集显，只看它就判"不可用"，会把独显
    // （AMD RADV / NVIDIA）那条后备路挡掉。自此版本起探测结果真正参与选型，
    // 误判不再无害。满足判据的那一台记进 device_index，交给 FFmpeg 选卡——
    // hwcontext_vulkan.c::vulkan_device_create 把 device 串按
    // UUID → 十进制索引 → 设备名 解析，传索引是官方支持的路径。
    for (size_t i = 0; i < devs.size(); ++i) {
        VkPhysicalDeviceProperties props{};
        api.GetPhysicalDeviceProperties(devs[i], &props);
        if (i == 0) {
            cached.device_name = props.deviceName;   // 无一满足时仍报 0 号名（沿用旧日志）
        }

        uint32_t ne = 0;
        std::vector<VkExtensionProperties> exts;
        if (api.EnumerateDeviceExtensionProperties(devs[i], nullptr, &ne, nullptr) == VK_SUCCESS) {
            exts.resize(ne);
            api.EnumerateDeviceExtensionProperties(devs[i], nullptr, &ne, exts.data());
        }

        const bool vq = has_ext(exts, "VK_KHR_video_queue");
        const bool dq = has_ext(exts, "VK_KHR_video_decode_queue");
        const bool h264 = has_ext(exts, "VK_KHR_video_decode_h264");
        // 规范扩展名是 VK_KHR_video_decode_h265（不是 _hevc）；同时兼容早期
        // 驱动/头文件里出现过的 _hevc 别名，避免 HEVC 在真机上被误判为不可用。
        const bool hevc = has_ext(exts, "VK_KHR_video_decode_h265") ||
                          has_ext(exts, "VK_KHR_video_decode_hevc");
        const bool av1 = has_ext(exts, "VK_KHR_video_decode_av1");
        const bool vp9 = has_ext(exts, "VK_KHR_video_decode_vp9");
        if (verbose) {
            MNP_LOGD_ERR("VK", "probe.device idx=%d name=%s video_queue=%d "
                         "decode_queue=%d h264=%d hevc=%d av1=%d vp9=%d",
                         (int)i, props.deviceName, (int)vq, (int)dq, (int)h264,
                         (int)hevc, (int)av1, (int)vp9);
        }

        if (vq && dq && (h264 || hevc || av1 || vp9)) {
            cached.device_index = (int)i;
            cached.device_name = props.deviceName;
            cached.has_video_queue = vq;
            cached.has_decode_queue = dq;
            cached.has_h264 = h264;
            cached.has_hevc = hevc;
            cached.has_av1 = av1;
            cached.has_vp9 = vp9;
            break;
        }
    }

    if (verbose) {
        MNP_LOGD_ERR("VK", "probe.result devices=%d hit=%d name=%s usable=%d",
                     cached.device_count, cached.device_index,
                     cached.device_name.c_str(), cached.usable() ? 1 : 0);
    }

    api.DestroyInstance(inst, nullptr);
    mnp_dlclose(api.lib);
    });
    return cached;
}

}  // namespace core
}  // namespace jishi
