// Vulkan 实例、设备、交换链与固定管线初始化（自 vk_renderer.c 迁出）。
// 运行期帧上传/绘制仍在 vk_renderer.c；设备恢复复用本文件的 vk_init。
#include "vk_renderer_internal.h"
#include "util/mnp_log_c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 测试钩子读取（默认关；非 0 值启用，与 vk_renderer.c 的 vk_env_on 同语义）。
static int vk_init_env_on(const char* name) {
    const char* s = getenv(name);
    return s && s[0] && s[0] != '0';
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

// SPIR-V 由 glslang 生成并内嵌（见头文件顶部的 GLSL 源与生成命令）。
#include "vk_yuv_shaders.h"
#include "vk_overlay_shaders.h"

// 平台表面：只接 Windows（HWND → VK_KHR_win32_surface）。
// Linux 的 X11/Wayland 表面留到后续轮；此处明确失败，不悄悄退回 SDL 建窗。
static int vk_create_platform_surface(VkInstance instance, void* native_handle,
                                      VkSurfaceKHR* out) {
#ifdef _WIN32
    if (!native_handle) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=surface reason=no_native_handle");
        return -1;
    }
    VkWin32SurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    ci.hinstance = GetModuleHandleA(NULL);
    ci.hwnd = (HWND)native_handle;
    if (vkCreateWin32SurfaceKHR(instance, &ci, NULL, out) != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_win32_surface hwnd=%p", native_handle);
        return -1;
    }
    return 0;
#else
    (void)instance; (void)native_handle; (void)out;
    MNP_LOGE_ERR("VK", "vk.init.failed step=surface reason=platform_unsupported");
    return -1;
#endif
}

static const char* vk_dev_type_name(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "cpu";
    default:                                     return "other";
    }
}

// graphics/present 队列族各自取第一个满足的（允许分离）。
static int vk_find_queue_families(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                  uint32_t* graphics_out, uint32_t* present_out) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, NULL);
    if (count == 0) return -1;
    VkQueueFamilyProperties* props =
        (VkQueueFamilyProperties*)malloc(count * sizeof(*props));
    if (!props) return -1;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, props);

    uint32_t g = UINT32_MAX, p = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        if (g == UINT32_MAX && (props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) g = i;
        VkBool32 sup = VK_FALSE;
        if (surface) vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &sup);
        if (p == UINT32_MAX && sup == VK_TRUE) p = i;
    }
    free(props);
    if (g == UINT32_MAX) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=queue_family reason=no_graphics_family");
        return -1;
    }
    if (p == UINT32_MAX) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=queue_family reason=no_present_family");
        return -1;
    }
    *graphics_out = g;
    *present_out = p;
    return 0;
}

static int vk_device_has_extension(VkPhysicalDevice pd, const char* name) {
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS) return 0;
    VkExtensionProperties* exts = (VkExtensionProperties*)malloc(n * sizeof(*exts));
    if (!exts) return 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, exts);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) { found = 1; break; }
    }
    free(exts);
    return found;
}

// vk 只有硬件线性采样；不支持的缩放/色度/锐化开关必须明确说明未生效。
static void vk_warn_unsupported_knobs(void) {
    static int warned = 0;
    if (warned) return;
    warned = 1;
    const char* sc = getenv("MNP_SCALE");
    if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
        MNP_LOGW_ERR("VK", "vk.setting_ignored name=MNP_SCALE value=%s reason=linear_only", sc);
    }
    const char* ch = getenv("MNP_CHROMA");
    if (ch && ch[0] && strcmp(ch, "0") != 0 && strcmp(ch, "bilinear") != 0) {
        MNP_LOGW_ERR("VK", "vk.setting_ignored name=MNP_CHROMA value=%s reason=linear_only", ch);
    }
    const char* sh = getenv("MNP_SHARP");
    if (sh && sh[0] && strcmp(sh, "0") != 0) {
        MNP_LOGW_ERR("VK", "vk.setting_ignored name=MNP_SHARP value=%s reason=no_sharpen", sh);
    }
}

static int vk_init_instance_and_surface(VkRendererPriv* priv, MnpGlHost* host,
                                        uint32_t* loader_ver) {
    *loader_ver = VK_API_VERSION_1_0;
    vkEnumerateInstanceVersion(loader_ver);

    VkApplicationInfo app_info;
    memset(&app_info, 0, sizeof(app_info));
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Jishi Player";
    app_info.apiVersion = VK_API_VERSION_1_1;

    const char* inst_exts[2];
    uint32_t ext_count = 0;
    inst_exts[ext_count++] = VK_KHR_SURFACE_EXTENSION_NAME;
#ifdef _WIN32
    inst_exts[ext_count++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#endif

    VkInstanceCreateInfo create_info;
    memset(&create_info, 0, sizeof(create_info));
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app_info;
    create_info.enabledExtensionCount = ext_count;
    create_info.ppEnabledExtensionNames = inst_exts;

    // 测试钩子：伪造实例创建失败（默认关）。不走真实 vkCreateInstance，
    // 用来在没有"建不起实例"的机器上覆盖创建入口失败→上层回收路径。
    VkResult inst_rc = VK_SUCCESS;
    if (vk_init_env_on("MNP_FAKE_VK_INSTANCE_FAIL")) {
        inst_rc = VK_ERROR_INITIALIZATION_FAILED;
    } else {
        inst_rc = vkCreateInstance(&create_info, NULL, &priv->instance);
    }
    if (inst_rc != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_instance loader=%u.%u.%u rc=%d",
                     VK_VERSION_MAJOR(*loader_ver), VK_VERSION_MINOR(*loader_ver),
                     VK_VERSION_PATCH(*loader_ver), (int)inst_rc);
        priv->instance = VK_NULL_HANDLE;
        return -1;
    }

    // present 支持要按真实表面逐队列族判定，因此先建表面。
    if (vk_create_platform_surface(priv->instance,
                                   host ? host->native_handle : NULL,
                                   &priv->surface) != 0) {
        return -1;
    }
    return 0;
}

static int vk_select_physical_device(VkRendererPriv* priv,
                                     VkPhysicalDeviceProperties* props,
                                     int* any_discrete) {
    // 独显优先并记录全量候选；MNP_VK_DEVICE 用名字子串强制选卡。
    uint32_t device_count = 0;
    vkEnumeratePhysicalDevices(priv->instance, &device_count, NULL);
    if (device_count == 0) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=enumerate_devices reason=no_physical_device");
        return -1;
    }
    VkPhysicalDevice* devices =
        (VkPhysicalDevice*)malloc(device_count * sizeof(*devices));
    if (!devices) return -1;
    vkEnumeratePhysicalDevices(priv->instance, &device_count, devices);

    const char* want = getenv("MNP_VK_DEVICE");
    int best = -1, best_score = -1;
    *any_discrete = 0;
    for (uint32_t i = 0; i < device_count; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        int score;
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            score = 100; *any_discrete = 1;
        } else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            score = 60;
        } else {
            score = 30;
        }
        if (p.apiVersion >= VK_API_VERSION_1_1) score += 5;
        if (want && want[0] && strstr(p.deviceName, want)) score += 1000;

        MNP_LOGD_OUT("VK", "vk.candidate idx=%u name=%s type=%s api=%u.%u.%u driver=0x%08x score=%d",
                     i, p.deviceName, vk_dev_type_name(p.deviceType),
                     VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                     VK_VERSION_PATCH(p.apiVersion), p.driverVersion, score);
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=select_device reason=no_usable_device");
        free(devices);
        return -1;
    }
    priv->physical_device = devices[best];
    free(devices);

    vkGetPhysicalDeviceProperties(priv->physical_device, props);
    snprintf(priv->adapter_name, sizeof(priv->adapter_name), "%s", props->deviceName);
    if (want && want[0] && strstr(props->deviceName, want) == NULL) {
        MNP_LOGW_ERR("VK", "vk.device_no_match requested=%s action=score_select", want);
    }
    return 0;
}

static int vk_init_logical_device(VkRendererPriv* priv,
                                  const VkPhysicalDeviceProperties* props,
                                  uint32_t loader_ver, int any_discrete) {
    if (vk_find_queue_families(priv->physical_device, priv->surface,
                               &priv->queue_family_index,
                               &priv->present_family_index) != 0) {
        return -1;
    }
    if (!vk_device_has_extension(priv->physical_device, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=check_extension ext=%s reason=missing",
                     VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        return -1;
    }
    const char* dev_exts[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo qinfo[2];
    memset(qinfo, 0, sizeof(qinfo));
    qinfo[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qinfo[0].queueFamilyIndex = priv->queue_family_index;
    qinfo[0].queueCount = 1;
    qinfo[0].pQueuePriorities = &queue_priority;
    uint32_t qinfo_count = 1;
    if (priv->present_family_index != priv->queue_family_index) {
        qinfo[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qinfo[1].queueFamilyIndex = priv->present_family_index;
        qinfo[1].queueCount = 1;
        qinfo[1].pQueuePriorities = &queue_priority;
        qinfo_count = 2;
    }

    VkDeviceCreateInfo device_create_info;
    memset(&device_create_info, 0, sizeof(device_create_info));
    device_create_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_create_info.queueCreateInfoCount = qinfo_count;
    device_create_info.pQueueCreateInfos = qinfo;
    device_create_info.enabledExtensionCount = 1;
    device_create_info.ppEnabledExtensionNames = dev_exts;

    if (vkCreateDevice(priv->physical_device, &device_create_info, NULL,
                       &priv->device) != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_device adapter=%s", priv->adapter_name);
        return -1;
    }
    vkGetDeviceQueue(priv->device, priv->queue_family_index, 0, &priv->graphics_queue);
    if (priv->present_family_index == priv->queue_family_index) {
        priv->present_queue = priv->graphics_queue;
    } else {
        vkGetDeviceQueue(priv->device, priv->present_family_index, 0, &priv->present_queue);
    }

    MNP_LOGI_OUT("VK", "vk.adapter_selected name=%s type=%s api=%u.%u.%u driver=0x%08x "
                 "loader=%u.%u.%u graphics_family=%u present_family=%u",
                 props->deviceName, vk_dev_type_name(props->deviceType),
                 VK_VERSION_MAJOR(props->apiVersion), VK_VERSION_MINOR(props->apiVersion),
                 VK_VERSION_PATCH(props->apiVersion), props->driverVersion,
                 VK_VERSION_MAJOR(loader_ver), VK_VERSION_MINOR(loader_ver),
                 VK_VERSION_PATCH(loader_ver), priv->queue_family_index,
                 priv->present_family_index);
    if (any_discrete && props->deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        MNP_LOGW_ERR("VK", "vk.integrated_selected hint=set MNP_VK_DEVICE to force discrete");
    }
    return 0;
}

static int vk_init_swapchain(VkRendererPriv* priv, MnpGlHost* host,
                             int width, int height) {
    VkSurfaceCapabilitiesKHR capabilities;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(priv->physical_device, priv->surface, &capabilities));

    uint32_t format_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(priv->physical_device, priv->surface, &format_count, NULL);
    if (format_count == 0) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=surface_formats reason=empty");
        return -1;
    }

    VkSurfaceFormatKHR* formats = (VkSurfaceFormatKHR*)malloc(format_count * sizeof(VkSurfaceFormatKHR));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) { free(formats); formats = NULL; }
    if (!formats) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=surface_formats reason=oom");
        return -1;
    }
    vkGetPhysicalDeviceSurfaceFormatsKHR(priv->physical_device, priv->surface, &format_count, formats);

    // 只探测并记录 HDR 能力；HDR 源仍走 tone map→SDR。
    int ten_bit_fmt = 0;
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ten_bit_fmt = 1;
    }
    priv->swapchain_ten_bit = ten_bit_fmt;
    priv->has_hdr_metadata = vk_device_has_extension(priv->physical_device, "VK_EXT_hdr_metadata");
    priv->has_swapchain_colorspace = vk_device_has_extension(priv->physical_device, "VK_EXT_swapchain_colorspace");
    if (priv->recover_count == 0) {
        MNP_LOGI_OUT("VK", "vk.hdr_capability tenbit_format=%d ext_hdr_metadata=%d "
                     "swapchain_colorspace=%d action=tone_map_to_sdr",
                     priv->swapchain_ten_bit ? 1 : 0,
                     priv->has_hdr_metadata ? 1 : 0,
                     priv->has_swapchain_colorspace ? 1 : 0);
    }

    VkSurfaceFormatKHR surface_format = formats[0];
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            surface_format = formats[i];
            break;
        }
    }
    free(formats);

    uint32_t present_mode_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(priv->physical_device, priv->surface, &present_mode_count, NULL);
    if (present_mode_count == 0) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=present_modes reason=empty");
        return -1;
    }

    VkPresentModeKHR* present_modes = (VkPresentModeKHR*)malloc(present_mode_count * sizeof(VkPresentModeKHR));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) { free(present_modes); present_modes = NULL; }
    if (!present_modes) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=present_modes reason=oom");
        return -1;
    }
    vkGetPhysicalDeviceSurfacePresentModesKHR(priv->physical_device, priv->surface, &present_mode_count, present_modes);

    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < present_mode_count; i++) {
        if (present_modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
            break;
        }
    }
    free(present_modes);

    priv->host = host;
    priv->swapchain_color_space = surface_format.colorSpace;
    priv->present_mode = present_mode;
    priv->swapchain_dirty = 0;

    uint32_t image_count = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0 && image_count > capabilities.maxImageCount) {
        image_count = capabilities.maxImageCount;
    }

    // currentExtent==0xFFFFFFFF 表示由应用决定：取宿主绘制区并按 min/max 夹紧。
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == 0xFFFFFFFFu || extent.height == 0xFFFFFFFFu) {
        int dw = width, dh = height;
        if (host && host->get_drawable_size) {
            host->get_drawable_size(host->impl, &dw, &dh);
        }
        if (dw <= 0 || dh <= 0) { dw = width; dh = height; }
        extent.width = (uint32_t)dw;
        extent.height = (uint32_t)dh;
        if (extent.width < capabilities.minImageExtent.width)
            extent.width = capabilities.minImageExtent.width;
        if (extent.width > capabilities.maxImageExtent.width)
            extent.width = capabilities.maxImageExtent.width;
        if (extent.height < capabilities.minImageExtent.height)
            extent.height = capabilities.minImageExtent.height;
        if (extent.height > capabilities.maxImageExtent.height)
            extent.height = capabilities.maxImageExtent.height;
    }

    VkSwapchainCreateInfoKHR swapchain_create_info = {0};
    swapchain_create_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapchain_create_info.surface = priv->surface;
    swapchain_create_info.minImageCount = image_count;
    swapchain_create_info.imageFormat = surface_format.format;
    swapchain_create_info.imageColorSpace = surface_format.colorSpace;
    swapchain_create_info.imageExtent = extent;
    swapchain_create_info.imageArrayLayers = 1;
    swapchain_create_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    uint32_t family_indices[2] = { priv->queue_family_index, priv->present_family_index };
    if (priv->queue_family_index != priv->present_family_index) {
        swapchain_create_info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain_create_info.queueFamilyIndexCount = 2;
        swapchain_create_info.pQueueFamilyIndices = family_indices;
    } else {
        swapchain_create_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    swapchain_create_info.preTransform = capabilities.currentTransform;
    swapchain_create_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swapchain_create_info.presentMode = present_mode;
    swapchain_create_info.clipped = VK_TRUE;
    swapchain_create_info.oldSwapchain = VK_NULL_HANDLE;

    // 测试钩子：伪造交换链创建失败（默认关），覆盖初始创建失败→回收路径。
    VkResult sc_rc = VK_SUCCESS;
    if (vk_init_env_on("MNP_FAKE_VK_SWAPCHAIN_FAIL")) {
        sc_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    } else {
        sc_rc = vkCreateSwapchainKHR(priv->device, &swapchain_create_info, NULL, &priv->swapchain);
    }
    if (sc_rc != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_swapchain rc=%d", (int)sc_rc);
        return -1;
    }

    vkGetSwapchainImagesKHR(priv->device, priv->swapchain, &image_count, NULL);
    priv->swapchain_images = (VkImage*)malloc(image_count * sizeof(VkImage));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) {
        free(priv->swapchain_images);
        priv->swapchain_images = NULL;
    }
    if (!priv->swapchain_images) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=swapchain_images reason=oom");
        return -1;
    }
    vkGetSwapchainImagesKHR(priv->device, priv->swapchain, &image_count, priv->swapchain_images);

    priv->swapchain_image_count = image_count;
    priv->swapchain_format = surface_format.format;
    priv->swapchain_extent = extent;

    priv->swapchain_views = (VkImageView*)malloc(image_count * sizeof(VkImageView));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) {
        free(priv->swapchain_views);
        priv->swapchain_views = NULL;
    }
    if (!priv->swapchain_views) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=swapchain_views reason=oom");
        free(priv->swapchain_images);
        priv->swapchain_images = NULL;
        return -1;
    }
    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view_info = {0};
        view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_info.image = priv->swapchain_images[i];
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = surface_format.format;
        view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        view_info.subresourceRange.baseMipLevel = 0;
        view_info.subresourceRange.levelCount = 1;
        view_info.subresourceRange.baseArrayLayer = 0;
        view_info.subresourceRange.layerCount = 1;

        VK_CHECK(vkCreateImageView(priv->device, &view_info, NULL, &priv->swapchain_views[i]));
    }

    MNP_LOGI_OUT("VK", "vk.swapchain_created w=%u h=%u images=%u format=%d cs=%d present_mode=%d",
                 extent.width, extent.height, image_count,
                 (int)surface_format.format, (int)surface_format.colorSpace,
                 (int)present_mode);
    return 0;
}

static int vk_init_command_resources(VkRendererPriv* priv) {
    VkCommandPoolCreateInfo pool_info = {0};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.queueFamilyIndex = priv->queue_family_index;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

    VK_CHECK(vkCreateCommandPool(priv->device, &pool_info, NULL, &priv->command_pool));

    // 每帧主命令缓冲同时承载上传、视频与覆盖层，不再另占提交缓冲。
    VkCommandBufferAllocateInfo alloc_info = {0};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = priv->command_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = VK_MAX_FRAMES_IN_FLIGHT;

    VkCommandBuffer command_buffers[VK_MAX_FRAMES_IN_FLIGHT];
    memset(command_buffers, 0, sizeof(command_buffers));
    VK_CHECK(vkAllocateCommandBuffers(priv->device, &alloc_info, command_buffers));
    for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
        priv->command_buffer[i] = command_buffers[i];
    }

    VkSemaphoreCreateInfo semaphore_info = {0};
    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fence_info = {0};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
        VK_CHECK(vkCreateSemaphore(priv->device, &semaphore_info, NULL, &priv->image_available[i]));
        VK_CHECK(vkCreateFence(priv->device, &fence_info, NULL, &priv->in_flight_fence[i]));
    }
    VK_CHECK(vkCreateFence(priv->device, &fence_info, NULL, &priv->screenshot_fence));

    // 按交换链图像各一条渲染完成信号量，重建交换链时一并重建。
    priv->render_finished = (VkSemaphore*)calloc(priv->swapchain_image_count, sizeof(VkSemaphore));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) {
        free(priv->render_finished);
        priv->render_finished = NULL;
    }
    if (!priv->render_finished) return -1;
    for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
        VK_CHECK(vkCreateSemaphore(priv->device, &semaphore_info, NULL, &priv->render_finished[i]));
    }
    priv->current_frame = 0;
    priv->pending_frame = 0;
    priv->video_last_use_frame = -1;
    priv->pending_present = 0;
    priv->pending_image_index = 0;
    return 0;
}

static int vk_init_video_render_pass(VkRendererPriv* priv) {
    // YUV 图像/staging 到首帧按视频尺寸惰性创建。
    VkSamplerCreateInfo sampler_info = {0};
    sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.anisotropyEnable = VK_FALSE;
    sampler_info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    sampler_info.unnormalizedCoordinates = VK_FALSE;
    sampler_info.compareEnable = VK_FALSE;
    sampler_info.compareOp = VK_COMPARE_OP_ALWAYS;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;

    VK_CHECK(vkCreateSampler(priv->device, &sampler_info, NULL, &priv->yuv_sampler));

    VkAttachmentDescription color_attachment = {0};
    color_attachment.format = priv->swapchain_format;
    color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color_attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_attachment_ref = {0};
    color_attachment_ref.attachment = 0;
    color_attachment_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {0};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_attachment_ref;

    VkRenderPassCreateInfo render_pass_info = {0};
    render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    render_pass_info.attachmentCount = 1;
    render_pass_info.pAttachments = &color_attachment;
    render_pass_info.subpassCount = 1;
    render_pass_info.pSubpasses = &subpass;

    VK_CHECK(vkCreateRenderPass(priv->device, &render_pass_info, NULL, &priv->render_pass));

    priv->framebuffers = (VkFramebuffer*)malloc(priv->swapchain_image_count * sizeof(VkFramebuffer));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) {
        free(priv->framebuffers);
        priv->framebuffers = NULL;
    }
    if (!priv->framebuffers) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=framebuffers reason=oom");
        return -1;
    }
    for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
        VkImageView attachments[] = {priv->swapchain_views[i]};

        VkFramebufferCreateInfo framebuffer_info = {0};
        framebuffer_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        framebuffer_info.renderPass = priv->render_pass;
        framebuffer_info.attachmentCount = 1;
        framebuffer_info.pAttachments = attachments;
        framebuffer_info.width = priv->swapchain_extent.width;
        framebuffer_info.height = priv->swapchain_extent.height;
        framebuffer_info.layers = 1;

        VK_CHECK(vkCreateFramebuffer(priv->device, &framebuffer_info, NULL, &priv->framebuffers[i]));
    }
    return 0;
}

static int vk_init_video_pipeline(VkRendererPriv* priv) {
    VkShaderModuleCreateInfo vert_module_info = {0};
    vert_module_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vert_module_info.codeSize = sizeof(vert_shader_code);
    vert_module_info.pCode = vert_shader_code;

    VK_CHECK(vkCreateShaderModule(priv->device, &vert_module_info, NULL, &priv->vert_shader));

    VkShaderModuleCreateInfo frag_module_info = {0};
    frag_module_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    frag_module_info.codeSize = sizeof(frag_shader_code);
    frag_module_info.pCode = frag_shader_code;

    VK_CHECK(vkCreateShaderModule(priv->device, &frag_module_info, NULL, &priv->frag_shader));

    MNP_LOGI_OUT("VK", "vk.shader_modules_created");

    // 局部结构含 pNext，必须整体清零，避免驱动读到栈垃圾指针。
    VkDescriptorSetLayoutBinding bindings[3];
    memset(bindings, 0, sizeof(bindings));
    for (int i = 0; i < 3; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[i].pImmutableSamplers = NULL;
    }

    VkDescriptorSetLayoutCreateInfo layout_info = {0};
    layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layout_info.bindingCount = 3;
    layout_info.pBindings = bindings;

    VK_CHECK(vkCreateDescriptorSetLayout(priv->device, &layout_info, NULL, &priv->desc_layout));

    // 片元推送常量：3×vec4 色彩矩阵 + 1×vec4 HDR 模式。
    VkPushConstantRange push_range;
    memset(&push_range, 0, sizeof(push_range));
    push_range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    push_range.offset = 0;
    push_range.size = 64;

    VkPipelineLayoutCreateInfo pipeline_layout_info = {0};
    pipeline_layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipeline_layout_info.setLayoutCount = 1;
    pipeline_layout_info.pSetLayouts = &priv->desc_layout;
    pipeline_layout_info.pushConstantRangeCount = 1;
    pipeline_layout_info.pPushConstantRanges = &push_range;

    VK_CHECK(vkCreatePipelineLayout(priv->device, &pipeline_layout_info, NULL, &priv->pipeline_layout));

    VkDescriptorPoolSize pool_sizes[3];
    for (int i = 0; i < 3; i++) {
        pool_sizes[i].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        pool_sizes[i].descriptorCount = 1;
    }

    VkDescriptorPoolCreateInfo desc_pool_info = {0};
    desc_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    desc_pool_info.poolSizeCount = 3;
    desc_pool_info.pPoolSizes = pool_sizes;
    desc_pool_info.maxSets = 1;

    VK_CHECK(vkCreateDescriptorPool(priv->device, &desc_pool_info, NULL, &priv->desc_pool));

    VkDescriptorSetAllocateInfo desc_alloc_info = {0};
    desc_alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    desc_alloc_info.descriptorPool = priv->desc_pool;
    desc_alloc_info.descriptorSetCount = 1;
    desc_alloc_info.pSetLayouts = &priv->desc_layout;

    VK_CHECK(vkAllocateDescriptorSets(priv->device, &desc_alloc_info, &priv->desc_set));

    // 首帧创建 YUV 视图后再由 vk_update_video_descriptors 统一绑定。
    MNP_LOGI_OUT("VK", "vk.descriptor_sets_created action=binding_deferred");

    VkPipelineShaderStageCreateInfo shader_stages[2];
    memset(shader_stages, 0, sizeof(shader_stages));

    shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stages[0].module = priv->vert_shader;
    shader_stages[0].pName = "main";

    shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shader_stages[1].module = priv->frag_shader;
    shader_stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertex_input_info = {0};
    vertex_input_info.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo input_assembly = {0};
    input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    input_assembly.primitiveRestartEnable = VK_FALSE;

    VkViewport viewport = {0};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = (float)priv->swapchain_extent.width;
    viewport.height = (float)priv->swapchain_extent.height;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    VkRect2D scissor = {0};
    scissor.offset.x = 0;
    scissor.offset.y = 0;
    scissor.extent = priv->swapchain_extent;

    VkPipelineViewportStateCreateInfo viewport_state = {0};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = 1;
    viewport_state.pViewports = &viewport;
    viewport_state.scissorCount = 1;
    viewport_state.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo rasterizer = {0};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;
    // 全屏三角形不剔除：负 viewport height 会翻转屏幕空间绕序。
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rasterizer.depthBiasEnable = VK_FALSE;

    VkPipelineMultisampleStateCreateInfo multisampling = {0};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState color_blend_attachment = {0};
    color_blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    color_blend_attachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo color_blending = {0};
    color_blending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    color_blending.logicOpEnable = VK_FALSE;
    color_blending.attachmentCount = 1;
    color_blending.pAttachments = &color_blend_attachment;

    VkPipelineDepthStencilStateCreateInfo depth_stencil = {0};
    depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth_stencil.depthTestEnable = VK_FALSE;
    depth_stencil.depthWriteEnable = VK_FALSE;

    VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_state = {0};
    dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic_state.dynamicStateCount = 2;
    dynamic_state.pDynamicStates = dynamic_states;

    VkGraphicsPipelineCreateInfo pipeline_info = {0};
    pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = shader_stages;
    pipeline_info.pVertexInputState = &vertex_input_info;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &rasterizer;
    pipeline_info.pMultisampleState = &multisampling;
    pipeline_info.pDepthStencilState = &depth_stencil;
    pipeline_info.pColorBlendState = &color_blending;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = priv->pipeline_layout;
    pipeline_info.renderPass = priv->render_pass;
    pipeline_info.subpass = 0;
    pipeline_info.basePipelineHandle = VK_NULL_HANDLE;
    pipeline_info.basePipelineIndex = -1;

    VkResult pipe_res = vkCreateGraphicsPipelines(priv->device, VK_NULL_HANDLE, 1,
                                                  &pipeline_info, NULL, &priv->pipeline);
    if (pipe_res != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_graphics_pipelines rc=%d",
                     (int)pipe_res);
        return -1;
    }

    MNP_LOGI_OUT("VK", "vk.graphics_pipeline_created");
    return 0;
}

static int vk_init_overlay_render_pass(VkRendererPriv* priv) {
    VkAttachmentDescription att;
    memset(&att, 0, sizeof(att));
    att.format = priv->swapchain_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;      // 不清屏，保住视频画面
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_ref;
    memset(&color_ref, 0, sizeof(color_ref));
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass;
    memset(&subpass, 0, sizeof(subpass));
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency deps[2];
    memset(deps, 0, sizeof(deps));
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = 0;

    VkRenderPassCreateInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &subpass;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    VK_CHECK(vkCreateRenderPass(priv->device, &rp, NULL, &priv->overlay_render_pass));

    VkDescriptorSetLayoutBinding lb;
    memset(&lb, 0, sizeof(lb));
    lb.binding = 0;
    lb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    lb.descriptorCount = 1;
    lb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dl;
    memset(&dl, 0, sizeof(dl));
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 1;
    dl.pBindings = &lb;
    VK_CHECK(vkCreateDescriptorSetLayout(priv->device, &dl, NULL, &priv->overlay_desc_layout));

    VkDescriptorPoolSize psz;
    memset(&psz, 0, sizeof(psz));
    psz.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    psz.descriptorCount = VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS;
    VkDescriptorPoolCreateInfo dp;
    memset(&dp, 0, sizeof(dp));
    dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &psz;
    dp.maxSets = VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS;
    VK_CHECK(vkCreateDescriptorPool(priv->device, &dp, NULL, &priv->overlay_desc_pool));

    VkDescriptorSetLayout set_layouts[VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS];
    for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS; i++) set_layouts[i] = priv->overlay_desc_layout;
    VkDescriptorSetAllocateInfo da;
    memset(&da, 0, sizeof(da));
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = priv->overlay_desc_pool;
    da.descriptorSetCount = VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS;
    da.pSetLayouts = set_layouts;
    VkDescriptorSet sets[VK_MAX_FRAMES_IN_FLIGHT * VK_MAX_LAYERS];
    memset(sets, 0, sizeof(sets));
    VK_CHECK(vkAllocateDescriptorSets(priv->device, &da, sets));
    for (int f = 0; f < VK_MAX_FRAMES_IN_FLIGHT; f++) {
        for (int i = 0; i < VK_MAX_LAYERS; i++) {
            priv->layers[f][i].desc = sets[f * VK_MAX_LAYERS + i];
        }
    }

    VkPipelineLayoutCreateInfo pl;
    memset(&pl, 0, sizeof(pl));
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &priv->overlay_desc_layout;
    VK_CHECK(vkCreatePipelineLayout(priv->device, &pl, NULL, &priv->overlay_pipeline_layout));
    return 0;
}

static int vk_init_overlay_pipeline(VkRendererPriv* priv) {
    VkShaderModuleCreateInfo sm;
    memset(&sm, 0, sizeof(sm));
    sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    sm.codeSize = sizeof(overlay_vert_shader_code);
    sm.pCode = overlay_vert_shader_code;
    VK_CHECK(vkCreateShaderModule(priv->device, &sm, NULL, &priv->overlay_vert));
    sm.codeSize = sizeof(overlay_frag_shader_code);
    sm.pCode = overlay_frag_shader_code;
    VK_CHECK(vkCreateShaderModule(priv->device, &sm, NULL, &priv->overlay_frag));

    VkPipelineShaderStageCreateInfo ost[2];
    memset(ost, 0, sizeof(ost));
    ost[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ost[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    ost[0].module = priv->overlay_vert;
    ost[0].pName = "main";
    ost[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ost[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    ost[1].module = priv->overlay_frag;
    ost[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo ovi;
    memset(&ovi, 0, sizeof(ovi));
    ovi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo oia;
    memset(&oia, 0, sizeof(oia));
    oia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    oia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo ovs;
    memset(&ovs, 0, sizeof(ovs));
    ovs.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    ovs.viewportCount = 1;
    ovs.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo ors;
    memset(&ors, 0, sizeof(ors));
    ors.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    ors.polygonMode = VK_POLYGON_MODE_FILL;
    ors.lineWidth = 1.0f;
    ors.cullMode = VK_CULL_MODE_NONE;
    ors.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

    VkPipelineMultisampleStateCreateInfo oms;
    memset(&oms, 0, sizeof(oms));
    oms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    oms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof(cba));
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo ocb;
    memset(&ocb, 0, sizeof(ocb));
    ocb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    ocb.attachmentCount = 1;
    ocb.pAttachments = &cba;

    VkPipelineDepthStencilStateCreateInfo ods;
    memset(&ods, 0, sizeof(ods));
    ods.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    VkDynamicState oDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo odd;
    memset(&odd, 0, sizeof(odd));
    odd.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    odd.dynamicStateCount = 2;
    odd.pDynamicStates = oDynamic;

    VkGraphicsPipelineCreateInfo opi;
    memset(&opi, 0, sizeof(opi));
    opi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    opi.stageCount = 2;
    opi.pStages = ost;
    opi.pVertexInputState = &ovi;
    opi.pInputAssemblyState = &oia;
    opi.pViewportState = &ovs;
    opi.pRasterizationState = &ors;
    opi.pMultisampleState = &oms;
    opi.pDepthStencilState = &ods;
    opi.pColorBlendState = &ocb;
    opi.pDynamicState = &odd;
    opi.layout = priv->overlay_pipeline_layout;
    opi.renderPass = priv->overlay_render_pass;
    opi.subpass = 0;
    opi.basePipelineHandle = VK_NULL_HANDLE;
    opi.basePipelineIndex = -1;
    VkResult ores = vkCreateGraphicsPipelines(priv->device, VK_NULL_HANDLE, 1,
                                             &opi, NULL, &priv->overlay_pipeline);
    if (ores != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=create_overlay_pipeline rc=%d", (int)ores);
        return -1;
    }
    MNP_LOGI_OUT("VK", "vk.overlay_pipeline_created slots=%d", VK_MAX_LAYERS);

    // 叠加层 framebuffer 必须与本 render pass 配套，不能复用视频 pass 的。
    priv->overlay_framebuffers = (VkFramebuffer*)calloc(
        priv->swapchain_image_count, sizeof(VkFramebuffer));
    if (vk_init_env_on("MNP_FAKE_VK_ALLOC_FAIL")) {
        free(priv->overlay_framebuffers);
        priv->overlay_framebuffers = NULL;
    }
    if (!priv->overlay_framebuffers) return -1;
    for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
        VkImageView att = priv->swapchain_views[i];
        VkFramebufferCreateInfo fi;
        memset(&fi, 0, sizeof(fi));
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fi.renderPass = priv->overlay_render_pass;
        fi.attachmentCount = 1;
        fi.pAttachments = &att;
        fi.width = priv->swapchain_extent.width;
        fi.height = priv->swapchain_extent.height;
        fi.layers = 1;
        if (vkCreateFramebuffer(priv->device, &fi, NULL, &priv->overlay_framebuffers[i]) != VK_SUCCESS) {
            MNP_LOGE_ERR("VK", "vk.init.failed step=create_overlay_framebuffer idx=%u", i);
            return -1;
        }
    }
    return 0;
}

int vk_init(void* ctx, void* gl_host, int width, int height) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    MnpGlHost* host = (MnpGlHost*)gl_host;

    // 测试钩子：在碰任何 Vulkan 调用前强制初始化失败（默认关）。
    // 覆盖"后端入口失败 → 上层回收 api/priv → 状态可重试"路径；不造壳、不 stub 驱动。
    if (vk_init_env_on("MNP_FAKE_VK_INIT_FAIL")) {
        MNP_LOGE_ERR("VK", "vk.init.failed step=entry reason=injected MNP_FAKE_VK_INIT_FAIL");
        return -1;
    }

    vk_warn_unsupported_knobs();
    priv->width = width;
    priv->height = height;

    uint32_t loader_ver = VK_API_VERSION_1_0;
    if (vk_init_instance_and_surface(priv, host, &loader_ver) != 0) return -1;

    VkPhysicalDeviceProperties props;
    int any_discrete = 0;
    if (vk_select_physical_device(priv, &props, &any_discrete) != 0) return -1;

    if (vk_init_logical_device(priv, &props, loader_ver, any_discrete) != 0) return -1;

    if (vk_init_swapchain(priv, host, width, height) != 0) return -1;

    if (vk_init_command_resources(priv) != 0) return -1;

    if (vk_init_video_render_pass(priv) != 0) return -1;

    if (vk_init_video_pipeline(priv) != 0) return -1;

    // 叠加层使用 LOAD 型 render pass 保留视频，每层独立纹理/描述符集。
    if (vk_init_overlay_render_pass(priv) != 0) return -1;

    if (vk_init_overlay_pipeline(priv) != 0) return -1;

    MNP_LOGI_OUT("VK", "vk.initialized w=%d h=%d", width, height);
    return 0;
}
