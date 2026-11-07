#include "gpu_api.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>   // 【VK-R6】floorf/ceilf（字幕画布包围盒）

// =====================================================================
// 【VK-R1】Vulkan 呈现后端（MVP 接线中，必须显式选：--backend vk）
//
// 已完成（第1轮）：白名单/Renderer 第三路、实例+平台表面（Windows）、物理设备
// 打分选卡（优先独显；MNP_VK_DEVICE=<名字子串> 可强制）、graphics/present 队列族
// 查找（允许分离）、VK_KHR_swapchain 启用、适配器名与 Vulkan 版本可观测。
// 已知未完成：HDR（第7项）、硬解互操作/Vulkan Video（第8项，均不在本轮范围）。
// 【VK-R5】格式与上传：NV12/NV21/P010/YUV420P10（8/10-bit、双平面去交错）、
// 紧凑 staging + bufferRowLength=0（不再按源 stride 假设容量）、色彩矩阵推送常量
// （BT.601/709/2020 × limited/full）。
// =====================================================================

// 【死命令】只能包含 Vulkan 头文件（外加宿主窗口包的 C 头、libass 的 C 头）
#include <vulkan/vulkan.h>
#include "platform/mnp_gl_host.h"
#include "video/out/win_vsync_trace.h"   // 【VK-P1】Windows 合成栅格（与 GL/D3D11 同源）
#include <ass/ass.h>   // 【VK-R6】ASS_Image（字幕碎片链表；与 D3D11/GL 同一份数据）

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

// 【VK-R2】同时在飞的帧数（2 = 双缓冲；每槽独立的命令缓冲/栅栏/取图信号量）
#define VK_MAX_FRAMES_IN_FLIGHT 2

// 【辅助宏】Vulkan 错误检查
#define VK_CHECK(x) do { \
    VkResult err = x; \
    if (err) { \
        fprintf(stderr, "[VK] Vulkan error: %d at %s:%d\n", err, __FILE__, __LINE__); \
        return -1; \
    } \
} while (0)

#define VK_CHECK_VOID(x) do { \
    VkResult err = x; \
    if (err) { \
        fprintf(stderr, "[VK] Vulkan error: %d at %s:%d\n", err, __FILE__, __LINE__); \
    } \
} while (0)

// 【VK-R7】0/1 环境开关（未设置=默认值；表见 docs/SWITCHES.md）
static int vk_env_on(const char* name, int defv) {
    const char* v = getenv(name);
    if (!v || !v[0]) return defv;
    return atoi(v) != 0;
}

// 【辅助函数】查找合适的内存类型
static uint32_t find_memory_type(VkPhysicalDevice physical_device, uint32_t type_filter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties mem_properties;
    vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_properties);
    
    for (uint32_t i = 0; i < mem_properties.memoryTypeCount; i++) {
        if ((type_filter & (1 << i)) && 
            (mem_properties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    
    fprintf(stderr, "[VK] Failed to find suitable memory type\n");
    return UINT32_MAX;
}

// 【VK-R1】SPIR-V 由 glslang 生成并内嵌（见 vk_yuv_shaders.h 顶部的 GLSL 源与生成命令）
#include "vk_yuv_shaders.h"
// 【VK-R4】叠加层 RGBA 四边形着色器（内嵌 SPIR-V）
#include "vk_overlay_shaders.h"

// 【VK-R4】叠加层槽：OSD/字幕/控制栏/频谱（与 Renderer 的 anchor 一一对应）
#define VK_MAX_LAYERS 4

typedef struct {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkBuffer staging;
    VkDeviceMemory staging_mem;
    void* mapped;
    size_t cap;               // staging 容量（字节）
    int w, h;                 // 当前纹理尺寸
    int ready;                // 已至少上传过一次（布局为 SHADER_READ_ONLY）
    VkDescriptorSet desc;     // 该槽专属描述符集
} VkLayer;

// 【Vulkan 上下文私有数据】
typedef struct {
    VkInstance instance;              // Vulkan 实例
    VkPhysicalDevice physical_device; // 物理设备
    VkDevice device;                  // 逻辑设备
    VkQueue graphics_queue;           // 图形队列
    uint32_t queue_family_index;      // 队列族索引
    // 【VK-R1】呈现队列族（可与 graphics 不同；同族时共用同一个 VkQueue）
    uint32_t present_family_index;
    VkQueue present_queue;
    char adapter_name[256];           // 适配器名（日志 + adapter_name 槽）
    
    VkSurfaceKHR surface;             // 表面（窗口）
    VkSwapchainKHR swapchain;         // 交换链
    VkImage* swapchain_images;        // 交换链图像
    VkImageView* swapchain_views;     // 交换链图像视图
    uint32_t swapchain_image_count;   // 交换链图像数量
    VkFormat swapchain_format;        // 交换链格式
    VkColorSpaceKHR swapchain_color_space;  // 交换链色彩空间（重建时复用）
    VkPresentModeKHR present_mode;    // 呈现模式（重建时复用）
    VkExtent2D swapchain_extent;      // 交换链尺寸
    MnpGlHost* host;                  // 宿主包（重建交换链时查绘制区尺寸）
    int swapchain_dirty;              // 收到 OUT_OF_DATE/SUBOPTIMAL 后置位
    
    // YUV 纹理
    VkImage yuv_images[3];            // Y, U, V 图像
    VkDeviceMemory yuv_memory[3];     // Y, U, V 内存
    VkImageView yuv_views[3];         // Y, U, V 图像视图
    VkSampler yuv_sampler;            // YUV 采样器
    
    // Staging buffers（用于上传 YUV 数据）
    VkBuffer staging_buffers[3];      // Staging 缓冲区
    VkDeviceMemory staging_memory[3]; // Staging 内存
    void* mapped_staging[3];          // 映射的内存指针
    
    // 【VK-R4】叠加层：独立 render pass（LOAD 保留视频画面）+ alpha 混合管线
    VkRenderPass overlay_render_pass;
    VkDescriptorSetLayout overlay_desc_layout;
    VkDescriptorPool overlay_desc_pool;
    VkPipelineLayout overlay_pipeline_layout;
    VkPipeline overlay_pipeline;
    VkShaderModule overlay_vert;
    VkShaderModule overlay_frag;
    VkFramebuffer* overlay_framebuffers;   // 与 overlay_render_pass 配套（不可复用视频 pass 的）
    VkLayer layers[VK_MAX_LAYERS];

    // 渲染管线
    VkRenderPass render_pass;          // 渲染通道
    VkFramebuffer* framebuffers;       // 帧缓冲区数组
    VkDescriptorSetLayout desc_layout; // 描述符集布局
    VkDescriptorPool desc_pool;        // 描述符池
    VkDescriptorSet desc_set;          // 描述符集
    VkPipelineLayout pipeline_layout;  // 管线布局
    VkPipeline pipeline;               // 渲染管线
    VkShaderModule vert_shader;        // 顶点着色器模块
    VkShaderModule frag_shader;        // 片元着色器模块
    
    // 命令缓冲
    VkCommandPool command_pool;        // 命令池
    // 【VK-R2】多帧在飞：每槽独立命令缓冲/栅栏/取图信号量
    VkCommandBuffer command_buffer[VK_MAX_FRAMES_IN_FLIGHT];
    VkCommandBuffer upload_command;    // 上传命令缓冲
    
    // 同步对象
    VkSemaphore image_available[VK_MAX_FRAMES_IN_FLIGHT];
    // 【VK-R2】按交换链图像各一条"渲染完成"信号量：上一条 present 未消费完时，
    // 不得再次 signal 同一条信号量（旧实现单条信号量在飞会被校验层判错）。
    VkSemaphore* render_finished;
    VkFence in_flight_fence[VK_MAX_FRAMES_IN_FLIGHT];
    uint32_t current_frame;

    // 【VK-R2】render 只记录并提交，present 留到 swap 槽（与 D3D11 同契约）
    int pending_present;
    uint32_t pending_image_index;

    // 【VK-R3】后端故障（设备移除/TDR/提交失败）→ 上层明确报错退出
    char fault[128];
    int has_fault;
    
    int width;                         // 窗口绘制宽
    int height;                        // 窗口绘制高
    int view_mode;                     // 【VK-P4】0=适应 1=填充 2=拉伸（与 GL/D3D11 同语义）

    // 【VK-R1】视频资源按**视频帧尺寸**惰性创建（不能拿窗口尺寸建）
    int video_inited;
    int video_w, video_h, video_fmt;   // 当前已创建资源的视频口径
    int video_planes;                  // 2=双平面(NV12/P010) 3=YUV420P
    int video_ten_bit;                 // 1=R16_UNORM（P010/YUV420P10）
    int video_stride[3];               // 源平面行字节数（上传时按紧凑 staging 逐行拷）
    size_t staging_bytes[3];           // staging 实际容量（越界检查用）
    // 【VK-R5/R7】推送常量 4×vec4：前 3 组=YUV→RGB（xyz=系数, w=偏移），
    // 第 4 组=tm（x=0 SDR / 1 PQ / 2 HLG，y/z/w 预留）。每次上传按帧标记重算。
    float pc_data[16];

    // 【VK-R6】ASS 字幕：碎片先 CPU 合成成一张 RGBA，再走叠加层 slot 3
    unsigned char* sub_buf;
    size_t sub_cap;
    int sub_logged;

    // 【VK-R7】HDR 降级：源 TRC=PQ/HLG 时一律 tone map→SDR（8-bit 交换链）；
    // 能力探测只用于日志自证（HD 630 上实际走哪条）。
    int hdr_logged;            // 只刷一次降级说明
    int swapchain_ten_bit;     // 表面是否提供 10-bit 格式（A2B10G10R10）
    int has_hdr_metadata;      // VK_EXT_hdr_metadata
    int has_swapchain_colorspace;  // VK_EXT_swapchain_colorspace（HDR10 色彩空间枚举）

    // 【VK-R7】设备丢失：会话内重建（MNP_VK_RECOVER，默认开；最多 3 次/会话）
    int recover_count;
} VkRendererPriv;

// =====================================================================
// 【VK-R1】平台表面：MVP 只接 Windows（HWND → VK_KHR_win32_surface）。
// Linux 的 X11/Wayland 表面留到后续轮；此处明确失败（不悄悄退回 SDL 建窗，
// 免得窗口两套归属）。失败时 Renderer 会按既有失败路径收口。
// =====================================================================
static int vk_create_platform_surface(VkInstance instance, void* native_handle,
                                      VkSurfaceKHR* out) {
#ifdef _WIN32
    if (!native_handle) {
        fprintf(stderr, "[VK] 宿主未提供原生窗口句柄（HWND）⇒ 无法创建表面\n");
        return -1;
    }
    VkWin32SurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    ci.hinstance = GetModuleHandleA(NULL);
    ci.hwnd = (HWND)native_handle;
    if (vkCreateWin32SurfaceKHR(instance, &ci, NULL, out) != VK_SUCCESS) {
        fprintf(stderr, "[VK] vkCreateWin32SurfaceKHR 失败（HWND=%p）\n", native_handle);
        return -1;
    }
    return 0;
#else
    (void)instance; (void)native_handle; (void)out;
    fprintf(stderr, "[VK] MVP 第1轮仅接 Windows 表面（Linux X11/Wayland 留到后续轮）\n");
    return -1;
#endif
}

// 【VK-R1】设备类型名（选卡日志用）
static const char* vk_dev_type_name(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "cpu";
    default:                                     return "other";
    }
}

// 【VK-R1】graphics/present 队列族：各自取第一个满足的（允许分离）。
// 返回 0=找到；-1=没有图形族或没有 present 族（该卡不能走 Vulkan 呈现）。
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
        fprintf(stderr, "[VK] 找不到带 VK_QUEUE_GRAPHICS_BIT 的队列族\n");
        return -1;
    }
    if (p == UINT32_MAX) {
        fprintf(stderr, "[VK] 找不到支持 present 的队列族（表面不可呈现）\n");
        return -1;
    }
    *graphics_out = g;
    *present_out = p;
    return 0;
}

// 【VK-R1】设备扩展可用性（本轮只关心 swapchain——没有它根本不能上屏）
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

// 【VK-P2】vk 只有硬件线性采样（无自研缩放/锐化/色度上采样），这些开关在这里
// 接不上。只做一次性明确告警，不改渲染路径：宁可说“没生效”，不让用户误判。
static void vk_warn_unsupported_knobs(void) {
    static int warned = 0;
    if (warned) return;
    warned = 1;
    const char* sc = getenv("MNP_SCALE");
    if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
        fprintf(stderr, "[VK] MNP_SCALE=%s 在 vk 后端无效：vk 恒线性采样，该设置被忽略\n", sc);
    }
    const char* ch = getenv("MNP_CHROMA");
    if (ch && ch[0] && strcmp(ch, "0") != 0 && strcmp(ch, "bilinear") != 0) {
        fprintf(stderr, "[VK] MNP_CHROMA=%s 在 vk 后端无效：亮度/色度共用线性采样器，该设置被忽略\n", ch);
    }
    const char* sh = getenv("MNP_SHARP");
    if (sh && sh[0] && strcmp(sh, "0") != 0) {
        fprintf(stderr, "[VK] MNP_SHARP=%s 在 vk 后端无效：vk 未接锐化，该设置被忽略\n", sh);
    }
}

// 【初始化 Vulkan 上下文】
static int vk_init(void* ctx, void* gl_host, int width, int height) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    MnpGlHost* host = (MnpGlHost*)gl_host;

    vk_warn_unsupported_knobs();
    priv->width = width;
    priv->height = height;

    uint32_t loader_ver = VK_API_VERSION_1_0;
    vkEnumerateInstanceVersion(&loader_ver);

    // 1. 实例（1.1 基线；只开平台表面的必需扩展）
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

    if (vkCreateInstance(&create_info, NULL, &priv->instance) != VK_SUCCESS) {
        fprintf(stderr, "[VK] vkCreateInstance 失败（loader=%u.%u.%u）\n",
                VK_VERSION_MAJOR(loader_ver), VK_VERSION_MINOR(loader_ver),
                VK_VERSION_PATCH(loader_ver));
        priv->instance = VK_NULL_HANDLE;
        return -1;
    }

    // 2. 平台表面：必须先建，present 支持要按真实表面逐队列族判定
    if (vk_create_platform_surface(priv->instance,
                                   host ? host->native_handle : NULL,
                                   &priv->surface) != 0) {
        return -1;
    }

    // 3. 选卡：打分（独显优先）+ 全量候选日志；MNP_VK_DEVICE 可强制
    uint32_t device_count = 0;
    vkEnumeratePhysicalDevices(priv->instance, &device_count, NULL);
    if (device_count == 0) {
        fprintf(stderr, "[VK] 没有可用的 Vulkan 物理设备\n");
        return -1;
    }
    VkPhysicalDevice* devices =
        (VkPhysicalDevice*)malloc(device_count * sizeof(*devices));
    if (!devices) return -1;
    vkEnumeratePhysicalDevices(priv->instance, &device_count, devices);

    const char* want = getenv("MNP_VK_DEVICE");   // 名字子串覆盖（诊断/门禁用）
    int best = -1, best_score = -1, any_discrete = 0;
    for (uint32_t i = 0; i < device_count; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        int score;
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            score = 100; any_discrete = 1;
        } else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            score = 60;
        } else {
            score = 30;
        }
        if (p.apiVersion >= VK_API_VERSION_1_1) score += 5;
        if (want && want[0] && strstr(p.deviceName, want)) score += 1000;

        printf("[VK] device[%u] name=\"%s\" type=%s api=%u.%u.%u driver=0x%08x score=%d\n",
               i, p.deviceName, vk_dev_type_name(p.deviceType),
               VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
               VK_VERSION_PATCH(p.apiVersion), p.driverVersion, score);
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    fflush(stdout);
    if (best < 0) {
        fprintf(stderr, "[VK] 没有可选的物理设备\n");
        free(devices);
        return -1;
    }
    priv->physical_device = devices[best];
    free(devices);

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(priv->physical_device, &props);
    snprintf(priv->adapter_name, sizeof(priv->adapter_name), "%s", props.deviceName);
    if (want && want[0] && strstr(props.deviceName, want) == NULL) {
        fprintf(stderr, "[VK] MNP_VK_DEVICE=\"%s\" 无匹配 ⇒ 按打分选择\n", want);
    }

    // 4. 队列族 + 设备扩展（swapchain 是上屏的硬前提）
    if (vk_find_queue_families(priv->physical_device, priv->surface,
                               &priv->queue_family_index,
                               &priv->present_family_index) != 0) {
        return -1;
    }
    if (!vk_device_has_extension(priv->physical_device, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        fprintf(stderr, "[VK] 设备不支持 %s ⇒ 该卡无法走 Vulkan 呈现\n",
                VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        return -1;
    }
    const char* dev_exts[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

    // 5. 逻辑设备：队列族可分离时分别开队列（同族只开一条，present 复用图形队列）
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
        fprintf(stderr, "[VK] vkCreateDevice 失败（adapter=\"%s\"）\n", priv->adapter_name);
        return -1;
    }
    vkGetDeviceQueue(priv->device, priv->queue_family_index, 0, &priv->graphics_queue);
    if (priv->present_family_index == priv->queue_family_index) {
        priv->present_queue = priv->graphics_queue;
    } else {
        vkGetDeviceQueue(priv->device, priv->present_family_index, 0, &priv->present_queue);
    }

    // 【VK-R1】可观测性：适配器名 + Vulkan 版本 + 队列族（门禁/选卡排障全靠这行）
    printf("[VK] selected adapter=\"%s\" type=%s api=%u.%u.%u driver=0x%08x "
           "loader=%u.%u.%u graphics_family=%u present_family=%u\n",
           props.deviceName, vk_dev_type_name(props.deviceType),
           VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion), props.driverVersion,
           VK_VERSION_MAJOR(loader_ver), VK_VERSION_MINOR(loader_ver),
           VK_VERSION_PATCH(loader_ver), priv->queue_family_index,
           priv->present_family_index);
    if (any_discrete && props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        printf("[VK] 注意：有多张卡但未选中独显（可设 MNP_VK_DEVICE 强制）\n");
    }
    fflush(stdout);

    // 6. 查询表面能力
    VkSurfaceCapabilitiesKHR capabilities;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(priv->physical_device, priv->surface, &capabilities));
    
    // 6. 查询表面格式
    uint32_t format_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(priv->physical_device, priv->surface, &format_count, NULL);
    if (format_count == 0) {
        fprintf(stderr, "[VK] No surface formats found\n");
        return -1;
    }
    
    VkSurfaceFormatKHR* formats = (VkSurfaceFormatKHR*)malloc(format_count * sizeof(VkSurfaceFormatKHR));
    vkGetPhysicalDeviceSurfaceFormatsKHR(priv->physical_device, priv->surface, &format_count, formats);
    
    // 【VK-R7】能力探测：是否存在 10-bit 交换链格式 / HDR 元数据扩展。
    // 只作日志自证与门禁口径——本轮不实现 HDR10 直通，HDR 源一律 tone map→SDR。
    int ten_bit_fmt = 0;
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ten_bit_fmt = 1;
    }
    priv->swapchain_ten_bit = ten_bit_fmt;
    priv->has_hdr_metadata = vk_device_has_extension(priv->physical_device, "VK_EXT_hdr_metadata");
    priv->has_swapchain_colorspace = vk_device_has_extension(priv->physical_device, "VK_EXT_swapchain_colorspace");
    if (priv->recover_count == 0) {
        printf("[VK] HDR capability: 10bit_format=%s ext_hdr_metadata=%s swapchain_colorspace=%s "
               "⇒ HDR 源走 tone map→SDR（10-bit/HDR10 直通未实现）\n",
               priv->swapchain_ten_bit ? "yes" : "no",
               priv->has_hdr_metadata ? "yes" : "no",
               priv->has_swapchain_colorspace ? "yes" : "no");
        fflush(stdout);
    }

    // 选择 BGRA8_UNORM 或第一个可用格式
    VkSurfaceFormatKHR surface_format = formats[0];
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            surface_format = formats[i];
            break;
        }
    }
    free(formats);
    
    // 7. 查询呈现模式
    uint32_t present_mode_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(priv->physical_device, priv->surface, &present_mode_count, NULL);
    if (present_mode_count == 0) {
        fprintf(stderr, "[VK] No present modes found\n");
        return -1;
    }
    
    VkPresentModeKHR* present_modes = (VkPresentModeKHR*)malloc(present_mode_count * sizeof(VkPresentModeKHR));
    vkGetPhysicalDeviceSurfacePresentModesKHR(priv->physical_device, priv->surface, &present_mode_count, present_modes);
    
    // 优先使用 MAILBOX，否则用 FIFO
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < present_mode_count; i++) {
        if (present_modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
            break;
        }
    }
    free(present_modes);

    // 【VK-R1】记录重建交换链所需的稳定参数与宿主包
    priv->host = host;
    priv->swapchain_color_space = surface_format.colorSpace;
    priv->present_mode = present_mode;
    priv->swapchain_dirty = 0;
    
    // 8. 确定交换链图像数量
    uint32_t image_count = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0 && image_count > capabilities.maxImageCount) {
        image_count = capabilities.maxImageCount;
    }
    
    // 【VK-R1】currentExtent==0xFFFFFFFF 表示"由应用决定"（普通窗口常见）：
    // 用宿主绘制区尺寸，并按 min/max 夹紧；不能直接拿 0xFFFFFFFF 建交换链。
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

    // 10. 创建交换链（队列族分离时用 CONCURRENT，并把两个族都列出来）
    VkSwapchainCreateInfoKHR swapchain_create_info = {0};
    swapchain_create_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapchain_create_info.surface = priv->surface;
    swapchain_create_info.minImageCount = image_count;
    swapchain_create_info.imageFormat = surface_format.format;
    swapchain_create_info.imageColorSpace = surface_format.colorSpace;
    swapchain_create_info.imageExtent = extent;
    swapchain_create_info.imageArrayLayers = 1;
    swapchain_create_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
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
    
    VK_CHECK(vkCreateSwapchainKHR(priv->device, &swapchain_create_info, NULL, &priv->swapchain));
    
    // 11. 获取交换链图像
    vkGetSwapchainImagesKHR(priv->device, priv->swapchain, &image_count, NULL);
    priv->swapchain_images = (VkImage*)malloc(image_count * sizeof(VkImage));
    vkGetSwapchainImagesKHR(priv->device, priv->swapchain, &image_count, priv->swapchain_images);
    
    priv->swapchain_image_count = image_count;
    priv->swapchain_format = surface_format.format;
    priv->swapchain_extent = extent;
    
    // 12. 创建交换链图像视图
    priv->swapchain_views = (VkImageView*)malloc(image_count * sizeof(VkImageView));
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
    
    printf("[VK] swapchain %ux%u images=%u format=%d cs=%d present_mode=%d\n",
           extent.width, extent.height, image_count,
           (int)surface_format.format, (int)surface_format.colorSpace, (int)present_mode);
    fflush(stdout);
    
    // 13. 创建命令池和命令缓冲
    VkCommandPoolCreateInfo pool_info = {0};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.queueFamilyIndex = priv->queue_family_index;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    
    VK_CHECK(vkCreateCommandPool(priv->device, &pool_info, NULL, &priv->command_pool));
    
    // 【VK-R2】命令缓冲：VK_MAX_FRAMES_IN_FLIGHT 个渲染槽 + 1 个上传
    VkCommandBufferAllocateInfo alloc_info = {0};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = priv->command_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = VK_MAX_FRAMES_IN_FLIGHT + 1;
    
    VkCommandBuffer command_buffers[VK_MAX_FRAMES_IN_FLIGHT + 1];
    memset(command_buffers, 0, sizeof(command_buffers));
    VK_CHECK(vkAllocateCommandBuffers(priv->device, &alloc_info, command_buffers));
    for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
        priv->command_buffer[i] = command_buffers[i];
    }
    priv->upload_command = command_buffers[VK_MAX_FRAMES_IN_FLIGHT];
    
    // 13. 创建同步对象
    VkSemaphoreCreateInfo semaphore_info = {0};
    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fence_info = {0};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
        VK_CHECK(vkCreateSemaphore(priv->device, &semaphore_info, NULL, &priv->image_available[i]));
        VK_CHECK(vkCreateFence(priv->device, &fence_info, NULL, &priv->in_flight_fence[i]));
    }

    // 【VK-R2】按图像各一条渲染完成信号量（数量随交换链，重建时重建）
    priv->render_finished = (VkSemaphore*)calloc(priv->swapchain_image_count, sizeof(VkSemaphore));
    if (!priv->render_finished) return -1;
    for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
        VK_CHECK(vkCreateSemaphore(priv->device, &semaphore_info, NULL, &priv->render_finished[i]));
    }
    priv->current_frame = 0;
    priv->pending_present = 0;
    priv->pending_image_index = 0;
    
    // 14. 采样器（YUV 图像/staging 改到首帧按视频尺寸惰性创建，见 vk_create_video_resources）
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
    
    // 15. 创建 RenderPass
    VkAttachmentDescription color_attachment = {0};
    color_attachment.format = priv->swapchain_format;
    color_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color_attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    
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
    
    // 18. 创建 Framebuffers
    priv->framebuffers = (VkFramebuffer*)malloc(priv->swapchain_image_count * sizeof(VkFramebuffer));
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
    
    // 19. 创建着色器模块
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
    
    printf("[VK] Shader modules created\n");
    
    // 20. 创建描述符集布局（YUV 三个纹理）
    // 【VK-R1】这些局部结构含 pNext：必须整体清零，否则驱动会读到栈垃圾指针
    // （旧代码从未真实运行过，这类"只有真跑才会炸"的初始化缺口就是它跑不起来的第二层原因）。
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
    
    // 21. 创建管线布局（【VK-R5/R7】片元推送常量：3×vec4 色彩矩阵 + 1×vec4 HDR 模式）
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
    
    // 22. 创建描述符池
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
    
    // 23. 分配描述符集
    VkDescriptorSetAllocateInfo desc_alloc_info = {0};
    desc_alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    desc_alloc_info.descriptorPool = priv->desc_pool;
    desc_alloc_info.descriptorSetCount = 1;
    desc_alloc_info.pSetLayouts = &priv->desc_layout;
    
    VK_CHECK(vkAllocateDescriptorSets(priv->device, &desc_alloc_info, &priv->desc_set));
    
    // 24. 描述符集此刻先不写：YUV 视图要等首帧按视频尺寸创建后才有
    //（vk_create_video_resources → vk_update_video_descriptors 统一绑定）
    printf("[VK] Descriptor sets created (binding deferred to first frame)\n");
    
    // 25. 创建图形管线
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
    // 【VK-R3】全屏三角形不剔除：负 viewport height（用于抵消 UV 翻转）会把
    // 屏幕空间的绕序一并翻过来，固定 BACK/CLOCKWISE 会把三角形整片剔掉（黑屏）。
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
        fprintf(stderr, "[VK] vkCreateGraphicsPipelines 失败: %d\n", (int)pipe_res);
        return -1;
    }
    
    printf("[VK] Graphics pipeline created successfully\n");

    // =================================================================
    // 26. 【VK-R4】叠加层资源：LOAD 型 render pass（保留已画好的视频）+ RGBA
    //     alpha 混合管线。每层独立纹理/描述符集，避免 OSD 与进度条交替时每帧重建。
    // =================================================================
    {
        VkAttachmentDescription att;
        memset(&att, 0, sizeof(att));
        att.format = priv->swapchain_format;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;      // 关键：不清屏，保住视频画面
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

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
        psz.descriptorCount = VK_MAX_LAYERS;
        VkDescriptorPoolCreateInfo dp;
        memset(&dp, 0, sizeof(dp));
        dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &psz;
        dp.maxSets = VK_MAX_LAYERS;
        VK_CHECK(vkCreateDescriptorPool(priv->device, &dp, NULL, &priv->overlay_desc_pool));

        VkDescriptorSetLayout set_layouts[VK_MAX_LAYERS];
        for (int i = 0; i < VK_MAX_LAYERS; i++) set_layouts[i] = priv->overlay_desc_layout;
        VkDescriptorSetAllocateInfo da;
        memset(&da, 0, sizeof(da));
        da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        da.descriptorPool = priv->overlay_desc_pool;
        da.descriptorSetCount = VK_MAX_LAYERS;
        da.pSetLayouts = set_layouts;
        VkDescriptorSet sets[VK_MAX_LAYERS];
        memset(sets, 0, sizeof(sets));
        VK_CHECK(vkAllocateDescriptorSets(priv->device, &da, sets));
        for (int i = 0; i < VK_MAX_LAYERS; i++) priv->layers[i].desc = sets[i];

        VkPipelineLayoutCreateInfo pl;
        memset(&pl, 0, sizeof(pl));
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &priv->overlay_desc_layout;
        VK_CHECK(vkCreatePipelineLayout(priv->device, &pl, NULL, &priv->overlay_pipeline_layout));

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
            fprintf(stderr, "[VK] 叠加层管线创建失败: %d\n", (int)ores);
            return -1;
        }
        printf("[VK] Overlay pipeline created (LOAD + alpha blend, slots=%d)\n",
               VK_MAX_LAYERS);

        // 叠加层 framebuffer（必须与本 render pass 配套，不能复用视频 pass 的）
        priv->overlay_framebuffers = (VkFramebuffer*)calloc(
            priv->swapchain_image_count, sizeof(VkFramebuffer));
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
                fprintf(stderr, "[VK] 叠加层 framebuffer 创建失败 i=%u\n", i);
                return -1;
            }
        }
    }

    printf("[VK] Initialized successfully (%dx%d)\n", width, height);
    return 0;
}

// =====================================================================
// 【VK-R1】视频资源：按视频帧尺寸/stride 惰性创建，尺寸或 stride 变化时重建。
// 旧实现拿窗口尺寸建 YUV images/staging（302x133），首帧却按 1920x1080 拷贝
// ⇒ vkCmdCopyBufferToImage 越界 ⇒ VK_ERROR_DEVICE_LOST（跑不起来的直接原因）。
// 【VK-R5】口径：平面宽/高取 ceil（奇数尺寸不能截断）；staging 是**紧凑**尺寸
// （pw*ph*每采样字节），上传逐行从源 stride 拷入；10-bit 用 R16_UNORM。
// =====================================================================
static void vk_destroy_video_resources(VkRendererPriv* priv) {
    if (!priv || !priv->device) return;
    for (int i = 0; i < 3; i++) {
        if (priv->mapped_staging[i]) {
            vkUnmapMemory(priv->device, priv->staging_memory[i]);
            priv->mapped_staging[i] = NULL;
        }
        if (priv->yuv_views[i]) {
            vkDestroyImageView(priv->device, priv->yuv_views[i], NULL);
            priv->yuv_views[i] = VK_NULL_HANDLE;
        }
        if (priv->yuv_images[i]) {
            vkDestroyImage(priv->device, priv->yuv_images[i], NULL);
            priv->yuv_images[i] = VK_NULL_HANDLE;
        }
        if (priv->yuv_memory[i]) {
            vkFreeMemory(priv->device, priv->yuv_memory[i], NULL);
            priv->yuv_memory[i] = VK_NULL_HANDLE;
        }
        if (priv->staging_buffers[i]) {
            vkDestroyBuffer(priv->device, priv->staging_buffers[i], NULL);
            priv->staging_buffers[i] = VK_NULL_HANDLE;
        }
        if (priv->staging_memory[i]) {
            vkFreeMemory(priv->device, priv->staging_memory[i], NULL);
            priv->staging_memory[i] = VK_NULL_HANDLE;
        }
        priv->video_stride[i] = 0;
        priv->staging_bytes[i] = 0;
    }
    priv->video_inited = 0;
    priv->video_w = priv->video_h = 0;
    priv->video_fmt = -1;
    priv->video_planes = 0;
}

static void vk_update_video_descriptors(VkRendererPriv* priv) {
    if (!priv->desc_set || !priv->yuv_sampler) return;
    VkDescriptorImageInfo image_infos[3];
    memset(image_infos, 0, sizeof(image_infos));
    for (int i = 0; i < 3; i++) {
        image_infos[i].sampler = priv->yuv_sampler;
        image_infos[i].imageView = priv->yuv_views[i];
        image_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkWriteDescriptorSet writes[3];
    memset(writes, 0, sizeof(writes));
    for (int i = 0; i < 3; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = priv->desc_set;
        writes[i].dstBinding = (uint32_t)i;
        writes[i].dstArrayElement = 0;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &image_infos[i];
    }
    vkUpdateDescriptorSets(priv->device, 3, writes, 0, NULL);
}

// 平面口径：Y=w×h；U/V=ceil(w/2)×ceil(h/2)（8/10-bit 与单/双平面共用）
static void vk_plane_dims(int w, int h, uint32_t pw[3], uint32_t ph[3]) {
    pw[0] = (uint32_t)w;  ph[0] = (uint32_t)h;
    pw[1] = (uint32_t)((w + 1) / 2); ph[1] = (uint32_t)((h + 1) / 2);
    pw[2] = pw[1];        ph[2] = ph[1];
}

static int vk_format_ten_bit(int format) {
    return format == MNP_PIX_FMT_P010 || format == MNP_PIX_FMT_YUV420P10;
}

static int vk_format_two_plane(int format) {
    return format == MNP_PIX_FMT_NV12 || format == MNP_PIX_FMT_NV21 ||
           format == MNP_PIX_FMT_P010;
}

// 【VK-R5】色彩标记 → 3×vec4（行 R/G/B；xyz=系数、w=偏移），与 GL/D3D11 同口径。
// 归一化按码值/255 计（R16_UNORM 的 1024 档与 255 档差异 <0.1 灰阶，在容差内）。
static void vk_fill_color_rows(int color_space, int color_range, float* r) {
    int full = (color_range == MNP_RANGE_FULL);
    float ky = full ? 1.0f : 1.164383562f;
    float oy = full ? 0.0f : -ky * 16.0f / 255.0f;   // -ky*16/255

    float kRv, kGu, kGv, kBu;
    if (color_space == MNP_CSP_BT709) {
        if (full) { kRv = 1.5748f; kGu = -0.1873f; kGv = -0.4681f; kBu = 1.8556f; }
        else      { kRv = 1.793f;  kGu = -0.213f;  kGv = -0.534f;  kBu = 2.112f;  }
    } else if (color_space == MNP_CSP_BT2020) {
        if (full) { kRv = 1.4746f; kGu = -0.1646f; kGv = -0.5714f; kBu = 1.8814f; }
        else      { kRv = 1.678f;  kGu = -0.187f;  kGv = -0.650f;  kBu = 2.145f;  }
    } else {
        if (full) { kRv = 1.402f;  kGu = -0.344136f; kGv = -0.714136f; kBu = 1.772f; }
        else      { kRv = 1.596f;  kGu = -0.392f;    kGv = -0.813f;    kBu = 2.017f; }
    }

    float oc = 128.0f / 255.0f;
    r[0] = ky;  r[1] = 0.0f; r[2] = kRv; r[3] = oy - kRv * oc;
    r[4] = ky;  r[5] = kGu;  r[6] = kGv; r[7] = oy - (kGu + kGv) * oc;
    r[8] = ky;  r[9] = kBu;  r[10] = 0.0f; r[11] = oy - kBu * oc;
}

static int vk_create_video_resources(VkRendererPriv* priv, int w, int h, int format,
                                     const int* strides) {
    if (!priv || !priv->device || w <= 0 || h <= 0) return -1;

    vk_destroy_video_resources(priv);

    int ten_bit = vk_format_ten_bit(format);
    int two_plane = vk_format_two_plane(format);
    int bps = ten_bit ? 2 : 1;
    int plane_count = two_plane ? 2 : 3;

    uint32_t pw[3], ph[3];
    vk_plane_dims(w, h, pw, ph);

    // 源行字节数：两平面时 U/V 都从 plane1（交错 UV）取，stride 同一条
    int src_stride[3];
    src_stride[0] = (strides && strides[0] > 0) ? strides[0] : (int)pw[0] * bps;
    if (two_plane) {
        src_stride[1] = (strides && strides[1] > 0) ? strides[1] : (int)pw[0] * bps;
        src_stride[2] = src_stride[1];
    } else {
        src_stride[1] = (strides && strides[1] > 0) ? strides[1] : (int)pw[1] * bps;
        src_stride[2] = (strides && strides[2] > 0) ? strides[2] : (int)pw[2] * bps;
    }

    for (int i = 0; i < 3; i++) {
        VkFormat vfmt = ten_bit ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;

        // 图像：转入设备本地内存，布局由每次上传的 barrier 管理
        VkImageCreateInfo image_info = {0};
        image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image_info.imageType = VK_IMAGE_TYPE_2D;
        image_info.extent.width = pw[i];
        image_info.extent.height = ph[i];
        image_info.extent.depth = 1;
        image_info.mipLevels = 1;
        image_info.arrayLayers = 1;
        image_info.format = vfmt;
        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        image_info.samples = VK_SAMPLE_COUNT_1_BIT;
        image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (vkCreateImage(priv->device, &image_info, NULL, &priv->yuv_images[i]) != VK_SUCCESS) {
            fprintf(stderr, "[VK] vkCreateImage 失败 plane=%d (%ux%u)\n", i, pw[i], ph[i]);
            return -1;
        }

        VkMemoryRequirements mem_reqs;
        vkGetImageMemoryRequirements(priv->device, priv->yuv_images[i], &mem_reqs);
        VkMemoryAllocateInfo alloc_info = {0};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = mem_reqs.size;
        alloc_info.memoryTypeIndex = find_memory_type(priv->physical_device, mem_reqs.memoryTypeBits,
                                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc_info.memoryTypeIndex == UINT32_MAX) return -1;
        if (vkAllocateMemory(priv->device, &alloc_info, NULL, &priv->yuv_memory[i]) != VK_SUCCESS ||
            vkBindImageMemory(priv->device, priv->yuv_images[i], priv->yuv_memory[i], 0) != VK_SUCCESS) {
            fprintf(stderr, "[VK] YUV image 内存分配/绑定失败 plane=%d\n", i);
            return -1;
        }

        VkImageViewCreateInfo view_info = {0};
        view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_info.image = priv->yuv_images[i];
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = vfmt;
        view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        view_info.subresourceRange.baseMipLevel = 0;
        view_info.subresourceRange.levelCount = 1;
        view_info.subresourceRange.baseArrayLayer = 0;
        view_info.subresourceRange.layerCount = 1;
        if (vkCreateImageView(priv->device, &view_info, NULL, &priv->yuv_views[i]) != VK_SUCCESS) {
            fprintf(stderr, "[VK] YUV image view 创建失败 plane=%d\n", i);
            return -1;
        }

        // 【VK-R5】staging 改为**紧凑打包**（pw*ph*bps）：上传时逐行从源 stride 拷入，
        // 越界不再依赖"源 stride 是否小于容量"这种脆弱假设。
        VkDeviceSize buffer_size = (VkDeviceSize)pw[i] * ph[i] * (VkDeviceSize)bps;
        VkBufferCreateInfo buffer_info = {0};
        buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer_info.size = buffer_size;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(priv->device, &buffer_info, NULL, &priv->staging_buffers[i]) != VK_SUCCESS) {
            fprintf(stderr, "[VK] staging buffer 创建失败 plane=%d\n", i);
            return -1;
        }

        vkGetBufferMemoryRequirements(priv->device, priv->staging_buffers[i], &mem_reqs);
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = mem_reqs.size;
        alloc_info.memoryTypeIndex = find_memory_type(
            priv->physical_device, mem_reqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (alloc_info.memoryTypeIndex == UINT32_MAX) return -1;
        if (vkAllocateMemory(priv->device, &alloc_info, NULL, &priv->staging_memory[i]) != VK_SUCCESS ||
            vkBindBufferMemory(priv->device, priv->staging_buffers[i], priv->staging_memory[i], 0) != VK_SUCCESS ||
            vkMapMemory(priv->device, priv->staging_memory[i], 0, VK_WHOLE_SIZE, 0, &priv->mapped_staging[i]) != VK_SUCCESS) {
            fprintf(stderr, "[VK] staging 内存分配/映射失败 plane=%d\n", i);
            return -1;
        }
        priv->video_stride[i] = src_stride[i];
        priv->staging_bytes[i] = (size_t)buffer_size;
    }

    priv->video_w = w;
    priv->video_h = h;
    priv->video_fmt = format;
    priv->video_planes = plane_count;
    priv->video_ten_bit = ten_bit;
    priv->video_inited = 1;
    // 默认 BT.601 limited（首帧上传会按帧标记重算）
    vk_fill_color_rows(MNP_CSP_BT601, MNP_RANGE_LIMITED, priv->pc_data);

    vk_update_video_descriptors(priv);
    printf("[VK] video resources %dx%d fmt=%d planes=%d ten_bit=%d stride=%d/%d/%d\n",
           w, h, format, plane_count, ten_bit, priv->video_stride[0],
           priv->video_stride[1], priv->video_stride[2]);
    fflush(stdout);
    return 0;
}

// 【上传视频帧到 GPU 纹理】
static void vk_upload_frame(void* ctx, const GpuVideoFrame* frame) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;

    if (!priv->device || !frame) return;
    if (frame->width <= 0 || frame->height <= 0 || !frame->planes[0]) return;

    // 1. 资源口径一致性：尺寸或格式变化时重建（staging 是紧凑尺寸，不受 stride 影响）
    uint32_t pw[3], ph[3];
    vk_plane_dims(frame->width, frame->height, pw, ph);
    int need = !priv->video_inited ||
               priv->video_w != frame->width ||
               priv->video_h != frame->height ||
               priv->video_fmt != frame->format;
    if (need && vk_create_video_resources(priv, frame->width, frame->height,
                                          frame->format, frame->stride) != 0) {
        return;
    }
    if (!priv->video_inited) return;

    // 2. 色彩矩阵随帧标记更新（不重建资源）；第 4 组推送常量是 HDR 降级模式
    vk_fill_color_rows(frame->color_space, frame->color_range, priv->pc_data);
    priv->pc_data[12] = priv->pc_data[13] = priv->pc_data[14] = priv->pc_data[15] = 0.0f;
    if (frame->color_trc == MNP_TRC_PQ || frame->color_trc == MNP_TRC_HLG) {
        // 【VK-R7】本后端只有 8-bit BGRA8 交换链、且未接 VK_EXT_hdr_metadata 直通：
        // HDR 源必须**明确降级**（tone map→SDR，与 GL/D3D11 同一 BT.2390 公式），
        // 否则 PQ/HLG 码值直接上屏就是"不黑屏但静默错色"。
        int degrade = vk_env_on("MNP_VK_HDR_DEGRADE", 1);
        if (degrade) {
            priv->pc_data[12] = (frame->color_trc == MNP_TRC_PQ) ? 1.0f : 2.0f;
        }
        if (!priv->hdr_logged) {
            priv->hdr_logged = 1;
            const char* trc = (frame->color_trc == MNP_TRC_PQ) ? "PQ" : "HLG";
            if (degrade) {
                printf("[VK] HDR 降级: trc=%s 交换链=B8G8R8A8_UNORM 10bit_format=%s "
                       "ext_hdr_metadata=%s ⇒ tone map→SDR（BT.2390 + BT.2020→709，8-bit 输出）\n",
                       trc, priv->swapchain_ten_bit ? "yes" : "no",
                       priv->has_hdr_metadata ? "yes" : "no");
            } else {
                fprintf(stderr, "[VK] 警告: HDR 源直出（MNP_VK_HDR_DEGRADE=0）——"
                                "PQ/HLG 码值直接上屏，颜色会偏暗/偏淡（仅对照用，不是产品路径）\n");
            }
            fflush(stdout);
        }
    }

    int ten_bit = priv->video_ten_bit;
    int two_plane = vk_format_two_plane(frame->format);
    int bps = ten_bit ? 2 : 1;
    size_t row_bytes[3] = {
        (size_t)pw[0] * bps, (size_t)pw[1] * bps, (size_t)pw[2] * bps
    };
    size_t src_row[3];
    src_row[0] = (frame->stride[0] > 0) ? (size_t)frame->stride[0] : (size_t)priv->video_stride[0];
    if (two_plane) {
        src_row[1] = src_row[2] =
            (frame->stride[1] > 0) ? (size_t)frame->stride[1] : (size_t)priv->video_stride[1];
    } else {
        src_row[1] = (frame->stride[1] > 0) ? (size_t)frame->stride[1] : (size_t)priv->video_stride[1];
        src_row[2] = (frame->stride[2] > 0) ? (size_t)frame->stride[2] : (size_t)priv->video_stride[2];
    }

    // 3. CPU 端逐行拷入紧凑 staging（源 stride ≥ 行字节数才按整行拷，否则按可用长度）
    //    Y
    if (frame->planes[0] && priv->mapped_staging[0] && src_row[0] > 0) {
        size_t n = row_bytes[0];
        if (n > src_row[0]) n = src_row[0];
        for (uint32_t y = 0; y < ph[0]; y++) {
            const uint8_t* s = frame->planes[0] + (size_t)y * src_row[0];
            uint8_t* d = (uint8_t*)priv->mapped_staging[0] + (size_t)y * row_bytes[0];
            if (!ten_bit) {
                memcpy(d, s, n);
            } else if (frame->format == MNP_PIX_FMT_YUV420P10) {
                // planar 10-bit 码值在低 10 位 → 左移 6 位对齐到 R16_UNORM 的 MSB
                uint32_t cnt = (uint32_t)(n / 2);
                for (uint32_t x = 0; x < cnt; x++)
                    ((uint16_t*)d)[x] = (uint16_t)(((const uint16_t*)s)[x] << 6);
            } else {
                memcpy(d, s, n);   // P010 已按 MSB 对齐
            }
        }
    }

    //    U/V：两平面需从交错 UV 去交错；三平面直接逐行拷
    if (two_plane) {
        if (frame->planes[1] && priv->mapped_staging[1] && priv->mapped_staging[2] &&
            src_row[1] >= (size_t)pw[1] * bps * 2) {
            int u_first = (frame->format != MNP_PIX_FMT_NV21);
            for (uint32_t y = 0; y < ph[1]; y++) {
                const uint8_t* s = frame->planes[1] + (size_t)y * src_row[1];
                uint8_t* du = (uint8_t*)priv->mapped_staging[1] + (size_t)y * row_bytes[1];
                uint8_t* dv = (uint8_t*)priv->mapped_staging[2] + (size_t)y * row_bytes[2];
                if (!ten_bit) {
                    for (uint32_t x = 0; x < pw[1]; x++) {
                        uint8_t a = s[2 * x], b = s[2 * x + 1];
                        ((uint8_t*)du)[x] = u_first ? a : b;
                        ((uint8_t*)dv)[x] = u_first ? b : a;
                    }
                } else {
                    const uint16_t* s16 = (const uint16_t*)s;
                    for (uint32_t x = 0; x < pw[1]; x++) {
                        uint16_t a = s16[2 * x], b = s16[2 * x + 1];
                        ((uint16_t*)du)[x] = u_first ? a : b;
                        ((uint16_t*)dv)[x] = u_first ? b : a;
                    }
                }
            }
        } else if (frame->planes[1]) {
            static int warn = 0;
            if (!warn++) fprintf(stderr, "[VK] 交错 UV 源 stride=%zu 小于色度行字节数"
                                        "（%u px），跳过本帧色度上传\n",
                                 src_row[1], pw[1]);
        }
    } else {
        for (int i = 1; i < 3; i++) {
            if (!frame->planes[i] || !priv->mapped_staging[i] || src_row[i] == 0) continue;
            size_t n = row_bytes[i];
            if (n > src_row[i]) n = src_row[i];
            for (uint32_t y = 0; y < ph[i]; y++) {
                const uint8_t* s = frame->planes[i] + (size_t)y * src_row[i];
                uint8_t* d = (uint8_t*)priv->mapped_staging[i] + (size_t)y * row_bytes[i];
                if (!ten_bit) {
                    memcpy(d, s, n);
                } else if (frame->format == MNP_PIX_FMT_YUV420P10) {
                    uint32_t cnt = (uint32_t)(n / 2);
                    for (uint32_t x = 0; x < cnt; x++)
                        ((uint16_t*)d)[x] = (uint16_t)(((const uint16_t*)s)[x] << 6);
                } else {
                    memcpy(d, s, n);
                }
            }
        }
    }

    // 4. 录制命令缓冲：紧凑 staging → device images（bufferRowLength=0 表示紧密排列）
    VkCommandBufferBeginInfo begin_info = {0};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;

    VK_CHECK_VOID(vkBeginCommandBuffer(priv->upload_command, &begin_info));

    for (int i = 0; i < 3; i++) {
        VkImageMemoryBarrier barrier = {0};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = priv->yuv_images[i];
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

        vkCmdPipelineBarrier(
            priv->upload_command,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &barrier
        );

        // V 平面（i=2）在两平面格式下同样来自 plane1；其它按各自平面
        int has_data;
        if (i == 0) has_data = (frame->planes[0] != NULL) && src_row[0] > 0;
        else if (two_plane) has_data = (frame->planes[1] != NULL) &&
                                       src_row[1] >= (size_t)pw[1] * bps * 2;
        else has_data = (frame->planes[i] != NULL) && src_row[i] > 0;

        if (has_data && priv->staging_buffers[i] != VK_NULL_HANDLE) {
            VkBufferImageCopy region = {0};
            region.bufferOffset = 0;
            region.bufferRowLength = 0;        // 紧密排列（每行 pw*bps 字节）
            region.bufferImageHeight = 0;
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.mipLevel = 0;
            region.imageSubresource.baseArrayLayer = 0;
            region.imageSubresource.layerCount = 1;
            region.imageOffset.x = 0;
            region.imageOffset.y = 0;
            region.imageOffset.z = 0;
            region.imageExtent.width = pw[i];
            region.imageExtent.height = ph[i];
            region.imageExtent.depth = 1;

            vkCmdCopyBufferToImage(
                priv->upload_command,
                priv->staging_buffers[i],
                priv->yuv_images[i],
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1,
                &region
            );
        }

        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        vkCmdPipelineBarrier(
            priv->upload_command,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, NULL, 0, NULL, 1, &barrier
        );
    }

    VK_CHECK_VOID(vkEndCommandBuffer(priv->upload_command));

    // 5. 提交命令
    VkSubmitInfo submit_info = {0};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &priv->upload_command;

    VK_CHECK_VOID(vkQueueSubmit(priv->graphics_queue, 1, &submit_info, VK_NULL_HANDLE));
    VK_CHECK_VOID(vkQueueWaitIdle(priv->graphics_queue));
}

// =====================================================================
// 【VK-R1】交换链重建（窗口 resize / OUT_OF_DATE / SUBOPTIMAL）。
// 顺序：先建新链 + 新视图 + 新帧缓冲，全部成功后才销毁旧资源；
// 任何一步失败都保留旧链继续跑（旧代码只打印一句就 return，且栅栏已被 reset
// ⇒ 下一帧 vkWaitForFences 永久阻塞——这也是"跑不起来"的必修项之一）。
// =====================================================================
static int vk_recreate_swapchain(VkRendererPriv* priv) {
    if (!priv->device || !priv->surface || !priv->render_pass) return -1;
    if (vkDeviceWaitIdle(priv->device) != VK_SUCCESS) return -1;

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof(caps));
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(priv->physical_device,
                                                  priv->surface, &caps) != VK_SUCCESS) {
        return -1;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu || extent.height == 0xFFFFFFFFu) {
        int dw = (int)priv->swapchain_extent.width;
        int dh = (int)priv->swapchain_extent.height;
        if (priv->host && priv->host->get_drawable_size) {
            priv->host->get_drawable_size(priv->host->impl, &dw, &dh);
        }
        if (dw <= 0 || dh <= 0) {
            dw = (int)priv->swapchain_extent.width;
            dh = (int)priv->swapchain_extent.height;
        }
        extent.width = (uint32_t)dw;
        extent.height = (uint32_t)dh;
        if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
        if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
        if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
        if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
    }

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
        image_count = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = priv->surface;
    ci.minImageCount = image_count;
    ci.imageFormat = priv->swapchain_format;
    ci.imageColorSpace = priv->swapchain_color_space;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    uint32_t family_indices[2] = { priv->queue_family_index, priv->present_family_index };
    if (priv->queue_family_index != priv->present_family_index) {
        ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        ci.queueFamilyIndexCount = 2;
        ci.pQueueFamilyIndices = family_indices;
    } else {
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = priv->present_mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = priv->swapchain;   // 让驱动在旧链退役前完成新链创建

    VkSwapchainKHR new_chain = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(priv->device, &ci, NULL, &new_chain) != VK_SUCCESS) {
        fprintf(stderr, "[VK] 交换链重建失败（保留旧链继续）\n");
        return -1;
    }

    uint32_t new_count = 0;
    vkGetSwapchainImagesKHR(priv->device, new_chain, &new_count, NULL);
    if (new_count == 0) {
        fprintf(stderr, "[VK] 交换链重建后没有图像\n");
        vkDestroySwapchainKHR(priv->device, new_chain, NULL);
        return -1;
    }
    VkImage* new_images = (VkImage*)malloc(new_count * sizeof(VkImage));
    VkImageView* new_views = (VkImageView*)calloc(new_count, sizeof(VkImageView));
    VkFramebuffer* new_fbs = (VkFramebuffer*)calloc(new_count, sizeof(VkFramebuffer));
    if (!new_images || !new_views || !new_fbs) {
        free(new_images); free(new_views); free(new_fbs);
        vkDestroySwapchainKHR(priv->device, new_chain, NULL);
        return -1;
    }
    vkGetSwapchainImagesKHR(priv->device, new_chain, &new_count, new_images);

    for (uint32_t i = 0; i < new_count; i++) {
        VkImageViewCreateInfo view_info;
        memset(&view_info, 0, sizeof(view_info));
        view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_info.image = new_images[i];
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = priv->swapchain_format;
        view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        view_info.subresourceRange.levelCount = 1;
        view_info.subresourceRange.layerCount = 1;
        if (vkCreateImageView(priv->device, &view_info, NULL, &new_views[i]) != VK_SUCCESS) {
            goto fail_new;
        }

        VkFramebufferCreateInfo fb_info;
        memset(&fb_info, 0, sizeof(fb_info));
        fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_info.renderPass = priv->render_pass;
        fb_info.attachmentCount = 1;
        fb_info.pAttachments = &new_views[i];
        fb_info.width = extent.width;
        fb_info.height = extent.height;
        fb_info.layers = 1;
        if (vkCreateFramebuffer(priv->device, &fb_info, NULL, &new_fbs[i]) != VK_SUCCESS) {
            goto fail_new;
        }
    }

    // 【VK-R4】新链的叠加层 framebuffer（旧链 idle 后才能销毁旧视图，故新旧并存创建）
    VkFramebuffer* new_overlay_fbs = (VkFramebuffer*)calloc(new_count, sizeof(VkFramebuffer));
    if (!new_overlay_fbs) goto fail_new;
    for (uint32_t i = 0; i < new_count; i++) {
        VkImageView att = new_views[i];
        VkFramebufferCreateInfo fi;
        memset(&fi, 0, sizeof(fi));
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fi.renderPass = priv->overlay_render_pass;
        fi.attachmentCount = 1;
        fi.pAttachments = &att;
        fi.width = extent.width;
        fi.height = extent.height;
        fi.layers = 1;
        if (vkCreateFramebuffer(priv->device, &fi, NULL, &new_overlay_fbs[i]) != VK_SUCCESS) {
            for (uint32_t j = 0; j < i; j++) {
                vkDestroyFramebuffer(priv->device, new_overlay_fbs[j], NULL);
            }
            free(new_overlay_fbs);
            goto fail_new;
        }
    }

    // 【VK-R2】按图像重建"渲染完成"信号量（与新的图像数量对齐；旧链已 idle）
    VkSemaphore* new_render_finished = (VkSemaphore*)calloc(new_count, sizeof(VkSemaphore));
    if (!new_render_finished) goto fail_new;
    VkSemaphoreCreateInfo sem_info;
    memset(&sem_info, 0, sizeof(sem_info));
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0; i < new_count; i++) {
        if (vkCreateSemaphore(priv->device, &sem_info, NULL, &new_render_finished[i]) != VK_SUCCESS) {
            for (uint32_t j = 0; j < i; j++) {
                vkDestroySemaphore(priv->device, new_render_finished[j], NULL);
            }
            free(new_render_finished);
            goto fail_new;
        }
    }

    // 新链完全就绪后再销毁旧资源（旧帧缓冲引用的旧视图必须先销毁）
    if (priv->render_finished) {
        for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
            if (priv->render_finished[i]) vkDestroySemaphore(priv->device, priv->render_finished[i], NULL);
        }
        free(priv->render_finished);
    }
    priv->render_finished = new_render_finished;
    priv->pending_present = 0;   // 旧链上的待呈现随旧链一起作废
    priv->current_frame = 0;

    if (priv->overlay_framebuffers) {
        for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
            if (priv->overlay_framebuffers[i]) {
                vkDestroyFramebuffer(priv->device, priv->overlay_framebuffers[i], NULL);
            }
        }
        free(priv->overlay_framebuffers);
    }
    priv->overlay_framebuffers = new_overlay_fbs;

    if (priv->framebuffers) {
        for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
            if (priv->framebuffers[i]) vkDestroyFramebuffer(priv->device, priv->framebuffers[i], NULL);
        }
        free(priv->framebuffers);
    }
    if (priv->swapchain_views) {
        for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
            if (priv->swapchain_views[i]) vkDestroyImageView(priv->device, priv->swapchain_views[i], NULL);
        }
        free(priv->swapchain_views);
    }
    free(priv->swapchain_images);
    if (priv->swapchain) vkDestroySwapchainKHR(priv->device, priv->swapchain, NULL);

    priv->swapchain = new_chain;
    priv->swapchain_images = new_images;
    priv->swapchain_views = new_views;
    priv->framebuffers = new_fbs;
    priv->swapchain_image_count = new_count;
    priv->swapchain_extent = extent;
    priv->swapchain_dirty = 0;

    printf("[VK] swapchain recreated %ux%u images=%u\n",
           extent.width, extent.height, new_count);
    fflush(stdout);
    return 0;

fail_new:
    for (uint32_t i = 0; i < new_count; i++) {
        if (new_fbs[i]) vkDestroyFramebuffer(priv->device, new_fbs[i], NULL);
        if (new_views[i]) vkDestroyImageView(priv->device, new_views[i], NULL);
    }
    free(new_images); free(new_views); free(new_fbs);
    vkDestroySwapchainKHR(priv->device, new_chain, NULL);
    fprintf(stderr, "[VK] 交换链重建中途失败（保留旧链继续）\n");
    return -1;
}

// 【VK-P4】视图模式：与 GL/D3D11 同语义（0=适应/1=填充/2=拉伸）。只影响视频层的
// viewport；OSD/字幕等叠加层仍按绘制区铺满。填充靠放大后的 viewport 溢出、由
// scissor 裁掉，不改变宽高比（与 GL 的 1 档一致）。
static void vk_set_view_mode(void* ctx, int mode) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv) return;
    priv->view_mode = (mode >= 0 && mode <= 2) ? mode : 0;
}

// 【VK-R7】设备丢失（TDR/驱动重置）会话内重建的前置声明（实现见 vk_destroy 之前）
static int vk_on_device_lost(VkRendererPriv* priv, const char* where, VkResult r);
static int vk_fake_fault_due(void);

// 【VK-R3】故障记录（取走即清，避免每帧重复报）
static void vk_set_fault(VkRendererPriv* priv, const char* what, int code) {
    if (!priv || priv->has_fault) return;
    snprintf(priv->fault, sizeof(priv->fault), "%s (VkResult=%d)", what, code);
    priv->has_fault = 1;
    fprintf(stderr, "[VK] 后端故障：%s\n", priv->fault);
}

static int vk_take_fault(void* ctx, char* buf, int buflen) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->has_fault) return 0;
    if (buf && buflen > 0) snprintf(buf, buflen, "%s", priv->fault);
    priv->has_fault = 0;
    priv->fault[0] = '\0';
    return 1;
}

// 【VK-R2】把上一帧真正 present 出去（render 只提交，swap 槽调用这里）。
// 返回 0=成功或无待呈现；-1=呈现失败（已尝试重建交换链）。
static int vk_present_pending(VkRendererPriv* priv) {
    if (!priv->pending_present) return 0;
    uint32_t idx = priv->pending_image_index;
    if (!priv->swapchain || idx >= priv->swapchain_image_count ||
        !priv->render_finished || !priv->render_finished[idx]) {
        priv->pending_present = 0;
        return -1;
    }

    // 【VK-R7】可控故障注入（门禁用）：第 N 次 present 直接按设备丢失处理，
    // 不进 vkQueuePresentKHR——用来验证重建路径，不需要真 TDR 硬件。
    if (vk_fake_fault_due()) {
        priv->pending_present = 0;
        fprintf(stderr, "[VK] 注入故障：按 MNP_FAKE_VK_FAULT 强制 VK_ERROR_DEVICE_LOST\n");
        if (vk_on_device_lost(priv, "注入故障（MNP_FAKE_VK_FAULT）", VK_ERROR_DEVICE_LOST) == 0)
            return 0;
        return -1;
    }

    VkPresentInfoKHR present_info;
    memset(&present_info, 0, sizeof(present_info));
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &priv->render_finished[idx];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &priv->swapchain;
    present_info.pImageIndices = &idx;

    VkResult result = vkQueuePresentKHR(priv->present_queue, &present_info);
    priv->pending_present = 0;

    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        priv->swapchain_dirty = 1;
        if (vk_recreate_swapchain(priv) != 0) {
            fprintf(stderr, "[VK] present 失配且交换链重建失败\n");
            return -1;
        }
        return 0;
    }
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST &&
            vk_on_device_lost(priv, "呈现失败（设备丢失）", result) == 0) {
            return 0;   // 会话内重建成功
        }
        fprintf(stderr, "[VK] Failed to present swapchain image (%d)\n", (int)result);
        if (result == VK_ERROR_DEVICE_LOST) vk_set_fault(priv, "呈现失败（设备丢失）", (int)result);
        return -1;
    }
    return 0;
}

// 【VK-R2】swap 槽：present 与绘制分离（与 D3D11 同契约，dump/截图在 swap 之前）
static void vk_swap(void* ctx) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->device) return;
    vk_present_pending(priv);
}

// 【渲染当前帧（只绘制并提交，不 present）】
static void vk_render(void* ctx, int x, int y, int w, int h) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    
    if (!priv->device || !priv->swapchain) return;

    // 上一帧若还没被 swap 消费，先 present 掉，保证同时在飞的呈现不超过 1 帧
    if (priv->pending_present) {
        if (vk_present_pending(priv) != 0) return;
    }

    uint32_t frame = priv->current_frame;
    VkCommandBuffer cmd = priv->command_buffer[frame];

    // 1. 等待该槽之前的帧完成
    VK_CHECK_VOID(vkWaitForFences(priv->device, 1, &priv->in_flight_fence[frame], VK_TRUE, UINT64_MAX));
    
    // 2. 获取下一个交换链图像（每槽独立的取图信号量）
    uint32_t image_index = 0;
    VkResult result = vkAcquireNextImageKHR(
        priv->device, 
        priv->swapchain, 
        UINT64_MAX, 
        priv->image_available[frame], 
        VK_NULL_HANDLE, 
        &image_index
    );
    
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        // 【VK-R1/R2】栅栏此时**不能 reset**（还没提交任何东西，reset 会让下一帧
        // vkWaitForFences 永久阻塞）；重建成功则本帧跳过，失败保留旧链继续
        priv->swapchain_dirty = 1;
        if (vk_recreate_swapchain(priv) == 0) {
            return;
        }
        fprintf(stderr, "[VK] 交换链不可用且重建失败\n");
        return;
    } else if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST &&
            vk_on_device_lost(priv, "取图失败（设备丢失）", result) == 0) {
            return;   // 会话内重建成功，本帧跳过
        }
        fprintf(stderr, "[VK] Failed to acquire swapchain image (%d)\n", (int)result);
        if (result == VK_ERROR_DEVICE_LOST) vk_set_fault(priv, "取图失败（设备丢失）", (int)result);
        return;
    }
    VK_CHECK_VOID(vkResetFences(priv->device, 1, &priv->in_flight_fence[frame]));
    
    // 3. 开始录制命令缓冲（本槽专用）
    VkCommandBufferBeginInfo begin_info = {0};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    
    VK_CHECK_VOID(vkBeginCommandBuffer(cmd, &begin_info));
    
    // 4. 转换交换链图像布局为 COLOR_ATTACHMENT_OPTIMAL
    VkImageMemoryBarrier barrier = {0};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = priv->swapchain_images[image_index];
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier
    );
    
    // 5. 开始渲染通道
    VkClearValue clear_color = {{{0.0f, 0.0f, 0.0f, 1.0f}}};
    
    VkRenderPassBeginInfo render_pass_info = {0};
    render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    render_pass_info.renderPass = priv->render_pass;
    render_pass_info.framebuffer = priv->framebuffers[image_index];
    render_pass_info.renderArea.offset.x = 0;
    render_pass_info.renderArea.offset.y = 0;
    render_pass_info.renderArea.extent = priv->swapchain_extent;
    render_pass_info.clearValueCount = 1;
    render_pass_info.pClearValues = &clear_color;
    
    vkCmdBeginRenderPass(cmd, &render_pass_info, VK_SUBPASS_CONTENTS_INLINE);
    
    // 【VK-R3】视口按视频宽高比 letterbox（与 GL/D3D11 同画面口径）：
    // 其余区域由 render pass 的 clear 填黑；负高度抵消顶点着色器里的 UV 翻转，
    // 使回读画面与 D3D11/GL 同向（Vulkan 1.1 core 支持负 viewport height）。
    int draw_video = priv->video_inited &&
                     priv->video_w > 0 && priv->video_h > 0;
    float vp_w = (float)w, vp_h = (float)h;
    float vp_x = (float)x, vp_y_top = (float)y;
    if (draw_video) {
        if (priv->view_mode == 2) {
            // 拉伸：直接铺满绘制区（与 GL/D3D11 的 stretch 同语义）
            vp_w = (float)w;
            vp_h = (float)h;
            vp_x = (float)x;
            vp_y_top = (float)y;
        } else if (priv->view_mode == 1) {
            // 填充：按 max 比例放大到覆盖绘制区，溢出由 scissor 裁掉（保持宽高比）
            float sx = (float)w / (float)priv->video_w;
            float sy = (float)h / (float)priv->video_h;
            float s = sx > sy ? sx : sy;
            vp_w = (float)priv->video_w * s;
            vp_h = (float)priv->video_h * s;
            vp_x = (float)x + ((float)w - vp_w) * 0.5f;
            vp_y_top = (float)y + ((float)h - vp_h) * 0.5f;
        } else {
            // 适应：等比缩到绘制区内，四周留黑边（letterbox）
            float sx = (float)w / (float)priv->video_w;
            float sy = (float)h / (float)priv->video_h;
            float s = sx < sy ? sx : sy;
            vp_w = (float)priv->video_w * s;
            vp_h = (float)priv->video_h * s;
            vp_x = (float)x + ((float)w - vp_w) * 0.5f;
            vp_y_top = (float)y + ((float)h - vp_h) * 0.5f;
        }
    }

    // 6. 绑定管线和描述符集（没有视频资源时不采样，避免未绑定描述符）
    if (draw_video) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, priv->pipeline);
        vkCmdBindDescriptorSets(
            cmd,
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            priv->pipeline_layout,
            0, 1, &priv->desc_set, 0, NULL
        );
        // 【VK-R5/R7】YUV→RGB 3×vec4 + HDR 降级模式 1×vec4（BT.601/709/2020 + HDR）
        vkCmdPushConstants(cmd, priv->pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, (uint32_t)sizeof(priv->pc_data), priv->pc_data);
    }
    
    // 7. 设置视口和裁剪区域
    VkViewport viewport = {0};
    viewport.x = vp_x;
    viewport.y = vp_y_top + vp_h;   // 负高度：从底边向上
    viewport.width = vp_w;
    viewport.height = -vp_h;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    
    VkRect2D scissor = {0};
    scissor.offset.x = x;
    scissor.offset.y = y;
    scissor.extent.width = w;
    scissor.extent.height = h;
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    
    // 8. 绘制全屏四边形（3个顶点）
    if (draw_video) {
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    
    vkCmdEndRenderPass(cmd);
    
    // 7. 转换图像布局为 PRESENT_SRC_KHR
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = 0;
    
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier
    );
    
    VK_CHECK_VOID(vkEndCommandBuffer(cmd));
    
    // 9. 提交命令：等待本槽取图信号量，发出**本图像**的渲染完成信号量
    if (!priv->render_finished || image_index >= priv->swapchain_image_count ||
        !priv->render_finished[image_index]) {
        fprintf(stderr, "[VK] render_finished[%u] 缺失，跳过提交\n", image_index);
        return;
    }
    VkSemaphore signal_sem = priv->render_finished[image_index];
 
    VkSubmitInfo submit_info = {0};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &priv->image_available[frame];
    VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    submit_info.pWaitDstStageMask = wait_stages;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &signal_sem;
    
    {
        VkResult sr = vkQueueSubmit(priv->graphics_queue, 1, &submit_info, priv->in_flight_fence[frame]);
        if (sr != VK_SUCCESS) {
            if (sr == VK_ERROR_DEVICE_LOST &&
                vk_on_device_lost(priv, "vkQueueSubmit 失败（设备丢失）", sr) == 0) {
                return;
            }
            vk_set_fault(priv, "vkQueueSubmit 失败", (int)sr);
            return;
        }
    }

    // 【VK-R2】不在这里 present：交给 swap 槽（dump/截图发生在 swap 之前）
    priv->pending_present = 1;
    priv->pending_image_index = image_index;
    priv->current_frame = (frame + 1) % VK_MAX_FRAMES_IN_FLIGHT;
}

// 【VK-R1】适配器名（init 成功后恒非空；init 前返回 NULL）
static const char* vk_adapter_name(void* ctx) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    return (priv && priv->adapter_name[0]) ? priv->adapter_name : NULL;
}

// =====================================================================
// 【VK-R4】叠加层：每槽独立 RGBA 纹理/描述符集；LOOP：
//   render 已画好视频（同一队列），这里再用 LOAD 型 pass 把该层 alpha 混合上去，
//   之后才 present。几何按 Renderer 给的 drawable 像素矩形（左上原点、y 向下）。
// 每层一次提交 + 等待（MVP 以正确性优先；性能优化留到收口轮评估）。
// =====================================================================
static void vk_destroy_layer(VkRendererPriv* priv, VkLayer* L) {
    if (!priv || !priv->device || !L) return;
    if (L->mapped) { vkUnmapMemory(priv->device, L->staging_mem); L->mapped = NULL; }
    if (L->view) { vkDestroyImageView(priv->device, L->view, NULL); L->view = VK_NULL_HANDLE; }
    if (L->image) { vkDestroyImage(priv->device, L->image, NULL); L->image = VK_NULL_HANDLE; }
    if (L->mem) { vkFreeMemory(priv->device, L->mem, NULL); L->mem = VK_NULL_HANDLE; }
    if (L->staging) { vkDestroyBuffer(priv->device, L->staging, NULL); L->staging = VK_NULL_HANDLE; }
    if (L->staging_mem) { vkFreeMemory(priv->device, L->staging_mem, NULL); L->staging_mem = VK_NULL_HANDLE; }
    L->cap = 0;
    L->w = L->h = 0;
    L->ready = 0;
}

static int vk_ensure_layer_texture(VkRendererPriv* priv, int slot, int w, int h) {
    VkLayer* L = &priv->layers[slot];
    if (L->image && L->w == w && L->h == h) return 0;

    vk_destroy_layer(priv, L);

    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateImage(priv->device, &ii, NULL, &L->image) != VK_SUCCESS) return -1;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(priv->device, L->image, &mr);
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_memory_type(priv->physical_device, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(priv->device, &ai, NULL, &L->mem) != VK_SUCCESS ||
        vkBindImageMemory(priv->device, L->image, L->mem, 0) != VK_SUCCESS) {
        vk_destroy_layer(priv, L);
        return -1;
    }

    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = L->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(priv->device, &vi, NULL, &L->view) != VK_SUCCESS) {
        vk_destroy_layer(priv, L);
        return -1;
    }

    size_t bytes = (size_t)w * h * 4;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(priv->device, &bi, NULL, &L->staging) != VK_SUCCESS) {
        vk_destroy_layer(priv, L);
        return -1;
    }
    vkGetBufferMemoryRequirements(priv->device, L->staging, &mr);
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_memory_type(priv->physical_device, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(priv->device, &ai, NULL, &L->staging_mem) != VK_SUCCESS ||
        vkBindBufferMemory(priv->device, L->staging, L->staging_mem, 0) != VK_SUCCESS ||
        vkMapMemory(priv->device, L->staging_mem, 0, bytes, 0, &L->mapped) != VK_SUCCESS) {
        vk_destroy_layer(priv, L);
        return -1;
    }
    L->cap = bytes;
    L->w = w;
    L->h = h;
    L->ready = 0;

    VkDescriptorImageInfo di;
    memset(&di, 0, sizeof(di));
    di.sampler = priv->yuv_sampler;
    di.imageView = L->view;
    di.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet wr;
    memset(&wr, 0, sizeof(wr));
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = L->desc;
    wr.dstBinding = 0;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &di;
    vkUpdateDescriptorSets(priv->device, 1, &wr, 0, NULL);
    return 0;
}

// 提交一段一次性命令并等到完成（用于上传/叠加层绘制；MVP 简化同步）
static int vk_submit_wait(VkRendererPriv* priv, VkCommandBuffer cmd) {
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return -1;
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (vkQueueSubmit(priv->graphics_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) {
        vk_set_fault(priv, "叠加层提交失败", -1);
        return -1;
    }
    if (vkQueueWaitIdle(priv->graphics_queue) != VK_SUCCESS) {
        vk_set_fault(priv, "叠加层等待失败", -1);
        return -1;
    }
    return 0;
}

static void vk_draw_rgba_layer(void* ctx, const unsigned char* rgba, int w, int h,
                               float x, float y, float rw, float rh, int dirty, int slot) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->device || !priv->upload_command) return;
    if (!rgba || w <= 0 || h <= 0 || rw <= 0.0f || rh <= 0.0f) return;
    if (slot < 0 || slot >= VK_MAX_LAYERS) return;
    if (!priv->overlay_pipeline || !priv->overlay_framebuffers) return;
    if (!priv->pending_present || !priv->swapchain_images) return;   // 没有可叠加的后备帧
    uint32_t idx = priv->pending_image_index;
    if (idx >= priv->swapchain_image_count || !priv->swapchain_images[idx]) return;

    if (vk_ensure_layer_texture(priv, slot, w, h) != 0) return;
    VkLayer* L = &priv->layers[slot];

    // 1. 位图有变化才重新上传（与 GL/D3D11 的脏区跳过同语义）
    if (dirty || !L->ready) {
        size_t bytes = (size_t)w * h * 4;
        if (bytes > L->cap) return;
        memcpy(L->mapped, rgba, bytes);

        VkCommandBuffer cmd = priv->upload_command;
        VkCommandBufferBeginInfo bi;
        memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return;

        VkImageMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = L->ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                               : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = L->image;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

        VkBufferImageCopy cp;
        memset(&cp, 0, sizeof(cp));
        cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cp.imageSubresource.layerCount = 1;
        cp.imageExtent.width = (uint32_t)w;
        cp.imageExtent.height = (uint32_t)h;
        cp.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(cmd, L->staging, L->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = L->image;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

        if (vk_submit_wait(priv, cmd) != 0) return;
        L->ready = 1;
    }

    // 2. 在视频画面上做一次 LOAD 型 pass，把该层 alpha 混合上去
    VkCommandBuffer cmd = priv->upload_command;
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return;

    {
        VkImageMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = priv->swapchain_images[idx];
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
    }

    VkRenderPassBeginInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = priv->overlay_render_pass;
    rp.framebuffer = priv->overlay_framebuffers[idx];
    rp.renderArea.offset.x = 0;
    rp.renderArea.offset.y = 0;
    rp.renderArea.extent = priv->swapchain_extent;
    rp.clearValueCount = 0;
    rp.pClearValues = NULL;
    vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, priv->overlay_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            priv->overlay_pipeline_layout, 0, 1, &L->desc, 0, NULL);

    VkViewport vp;
    vp.x = x;
    vp.y = y;
    vp.width = rw;
    vp.height = rh;      // 正向高度：叠加层 shader 的 UV 已是"上=0"
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc;
    int sx = (int)x < 0 ? 0 : (int)x;
    int sy = (int)y < 0 ? 0 : (int)y;
    int sw = (int)(rw + (x - (float)sx));
    int sh = (int)(rh + (y - (float)sy));
    if (sx + sw > (int)priv->swapchain_extent.width) sw = (int)priv->swapchain_extent.width - sx;
    if (sy + sh > (int)priv->swapchain_extent.height) sh = (int)priv->swapchain_extent.height - sy;
    if (sw <= 0 || sh <= 0) {
        vkCmdEndRenderPass(cmd);
        vkEndCommandBuffer(cmd);
        return;
    }
    sc.offset.x = sx;
    sc.offset.y = sy;
    sc.extent.width = (uint32_t)sw;
    sc.extent.height = (uint32_t)sh;
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);

    vk_submit_wait(priv, cmd);
}

// =====================================================================
// 【VK-R6】ASS 字幕层：与 D3D11 同口径（碎片坐标按**解码帧尺寸**归一，再乘
// drawable），先在 CPU 合成一张直通 alpha 的 RGBA 画布，再交给叠加层 slot 3。
// 为什么不逐碎片走 GPU 管线：叠加层按 slot 缓存纹理，逐碎片复用同一 slot 会在
// 下一碎片上传时覆盖前一张；CPU 合成的代价只有字幕包围盒，通常几百 KB/s。
// =====================================================================
static float vk_sub_sample(const ASS_Image* img, float tx, float ty) {
    // 双线性 + clamp（与 D3D11 的线性采样同义）
    int w = img->w, h = img->h;
    if (tx < 0.0f) tx = 0.0f;
    if (ty < 0.0f) ty = 0.0f;
    if (tx > (float)(w - 1)) tx = (float)(w - 1);
    if (ty > (float)(h - 1)) ty = (float)(h - 1);
    int x0 = (int)tx, y0 = (int)ty;
    int x1 = (x0 + 1 < w) ? x0 + 1 : x0;
    int y1 = (y0 + 1 < h) ? y0 + 1 : y0;
    float fx = tx - (float)x0, fy = ty - (float)y0;
    const unsigned char* row0 = img->bitmap + (size_t)y0 * img->stride;
    const unsigned char* row1 = img->bitmap + (size_t)y1 * img->stride;
    float c00 = (float)row0[x0], c10 = (float)row0[x1];
    float c01 = (float)row1[x0], c11 = (float)row1[x1];
    return (c00 * (1.0f - fx) + c10 * fx) * (1.0f - fy) +
           (c01 * (1.0f - fx) + c11 * fx) * fy;
}

static void vk_render_subtitles(void* ctx, void* vlist) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    ASS_Image* list = (ASS_Image*)vlist;
    if (!priv || !priv->device || !list) return;          // 没有字幕链：安静（与 GL/D3D11 同）
    if (!priv->pending_present || !priv->swapchain_images) return;
    if (priv->video_w <= 0 || priv->video_h <= 0) return;
    if (!priv->overlay_pipeline || !priv->overlay_framebuffers) return;

    int dw = (int)priv->swapchain_extent.width;
    int dh = (int)priv->swapchain_extent.height;
    if (dw < 2 || dh < 2) return;
    float sx = (float)dw / (float)priv->video_w;
    float sy = (float)dh / (float)priv->video_h;

    // 1. 包围盒：画布只覆盖有字的区域，避免整屏 RGBA 上传
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    int nimg = 0;
    for (ASS_Image* img = list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap || img->stride <= 0) continue;
        float x0 = (float)img->dst_x * sx, y0 = (float)img->dst_y * sy;
        float x1 = x0 + (float)img->w * sx, y1 = y0 + (float)img->h * sy;
        if (x0 < minx) minx = x0;
        if (y0 < miny) miny = y0;
        if (x1 > maxx) maxx = x1;
        if (y1 > maxy) maxy = y1;
        nimg++;
    }
    if (!nimg || maxx <= minx || maxy <= miny) return;

    int cx0 = (minx > 0.0f) ? (int)minx : 0;
    int cy0 = (miny > 0.0f) ? (int)miny : 0;
    int cx1 = (maxx < (float)dw) ? (int)maxx : dw;
    int cy1 = (maxy < (float)dh) ? (int)maxy : dh;
    int cw = cx1 - cx0, ch = cy1 - cy0;
    if (cw <= 0 || ch <= 0) return;

    size_t need = (size_t)cw * (size_t)ch * 4;
    if (need > priv->sub_cap) {
        unsigned char* nb = (unsigned char*)realloc(priv->sub_buf, need);
        if (!nb) return;
        priv->sub_buf = nb;
        priv->sub_cap = need;
    }
    memset(priv->sub_buf, 0, need);

    // 2. CPU 合成（按链表顺序 source-over；颜色映射与 D3D11 一致）
    int drawn = 0;
    for (ASS_Image* img = list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap || img->stride <= 0) continue;
        float rx = (float)img->dst_x * sx;
        float ry = (float)img->dst_y * sy;
        float rw = (float)img->w * sx;
        float rh = (float)img->h * sy;
        if (rw < 1.0f || rh < 1.0f) continue;

        int px0 = (int)floorf(rx), px1 = (int)ceilf(rx + rw);
        int py0 = (int)floorf(ry), py1 = (int)ceilf(ry + rh);
        if (px0 < cx0) px0 = cx0;
        if (py0 < cy0) py0 = cy0;
        if (px1 > cx1) px1 = cx1;
        if (py1 > cy1) py1 = cy1;
        if (px1 <= px0 || py1 <= py0) continue;

        float cr = (float)((img->color >> 24) & 0xFF);
        float cg = (float)((img->color >> 16) & 0xFF);
        float cb = (float)((img->color >> 8) & 0xFF);
        drawn++;

        for (int py = py0; py < py1; py++) {
            float ty = ((float)py + 0.5f - ry) / rh * (float)img->h - 0.5f;
            unsigned char* row = priv->sub_buf + ((size_t)(py - cy0) * cw) * 4;
            for (int px = px0; px < px1; px++) {
                float tx = ((float)px + 0.5f - rx) / rw * (float)img->w - 0.5f;
                float cov = vk_sub_sample(img, tx, ty) * (1.0f / 255.0f);
                if (cov < 0.01f) continue;               // 与 ps_sub 的 discard 同阈值
                unsigned char* o = row + (size_t)(px - cx0) * 4;
                float oa = (float)o[0 + 3] * (1.0f / 255.0f);
                float na = cov + oa * (1.0f - cov);
                if (na < 1e-5f) continue;
                float ws = cov / na;
                float wd = oa * (1.0f - cov) / na;      // 直通 alpha 下的 dst 权重
                o[0] = (unsigned char)(cr * ws + (float)o[0] * wd);
                o[1] = (unsigned char)(cg * ws + (float)o[1] * wd);
                o[2] = (unsigned char)(cb * ws + (float)o[2] * wd);
                o[3] = (unsigned char)(na * 255.0f + 0.5f);
            }
        }
    }
    if (!drawn) return;

    // 3. 一张图走叠加层 slot 3（与 OSD/progress/stats 的 slot 0/1/2 不冲突）
    vk_draw_rgba_layer(priv, priv->sub_buf, cw, ch, (float)cx0, (float)cy0,
                       (float)cw, (float)ch, 1, 3);
    if (!priv->sub_logged) {
        priv->sub_logged = 1;
        printf("[VK] 字幕层：画了 %d 个碎片（%dx%d 画布），除数 %dx%d → drawable %dx%d\n",
               drawn, cw, ch, priv->video_w, priv->video_h, dw, dh);
    }
}

// =====================================================================
// 【VK-R3】截图：在 swap（present）之前把当前后备图像回读成 PPM(P6)。
// 与 D3D11/GL 同一约定：调用方保证"已 render、未 present"；Vulkan 图像行 0
// 是左上原点，因此不再逐行翻转（GL 的翻转留在 GL 后端）。
// =====================================================================
static int vk_save_screenshot(void* ctx, const char* path, int dw, int dh) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    (void)dw; (void)dh;   // 尺寸以交换链 extent 为准（drawable 可能带边框差）
    if (!priv || !priv->device || !priv->pending_present || !priv->swapchain ||
        !priv->swapchain_images || !path) {
        return -1;
    }
    uint32_t idx = priv->pending_image_index;
    if (idx >= priv->swapchain_image_count || !priv->swapchain_images[idx]) return -1;

    VkFormat fmt = priv->swapchain_format;
    int bgra = (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB);
    int rgba = (fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB);
    if (!bgra && !rgba) {
        fprintf(stderr, "[VK] 截图暂不支持交换链格式 %d（本轮只做 8-bit 四通道）\n", (int)fmt);
        return -1;
    }
    if (!priv->upload_command) return -1;

    VkExtent2D ext = priv->swapchain_extent;
    uint32_t w = ext.width, h = ext.height;
    if (w == 0 || h == 0) return -1;
    VkDeviceSize bytes = (VkDeviceSize)w * h * 4;

    // 回读是诊断路径：允许一次全量等待，保证 render 提交已真正执行完
    if (vkDeviceWaitIdle(priv->device) != VK_SUCCESS) return -1;

    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(priv->device, &bi, NULL, &buf) != VK_SUCCESS) return -1;

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(priv->device, buf, &mr);
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_memory_type(priv->physical_device, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (ai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(priv->device, &ai, NULL, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(priv->device, buf, NULL);
        return -1;
    }
    if (vkBindBufferMemory(priv->device, buf, mem, 0) != VK_SUCCESS) {
        vkFreeMemory(priv->device, mem, NULL);
        vkDestroyBuffer(priv->device, buf, NULL);
        return -1;
    }

    VkCommandBuffer cmd = priv->upload_command;
    VkCommandBufferBeginInfo begin;
    memset(&begin, 0, sizeof(begin));
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) goto fail_res;

    {
        VkImageMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = priv->swapchain_images[idx];
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }

    {
        VkBufferImageCopy region;
        memset(&region, 0, sizeof(region));
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = w;
        region.imageExtent.height = h;
        region.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(cmd, priv->swapchain_images[idx],
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    }

    {
        VkImageMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;   // 还原，后面的 present 才能用
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = priv->swapchain_images[idx];
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = 0;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) goto fail_res;
    {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (vkQueueSubmit(priv->graphics_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) goto fail_res;
        if (vkQueueWaitIdle(priv->graphics_queue) != VK_SUCCESS) goto fail_res;
    }

    {
        void* mapped = NULL;
        if (vkMapMemory(priv->device, mem, 0, bytes, 0, &mapped) != VK_SUCCESS) goto fail_res;
        FILE* fp = fopen(path, "wb");
        if (!fp) {
            vkUnmapMemory(priv->device, mem);
            goto fail_res;
        }
        fprintf(fp, "P6\n%u %u\n255\n", w, h);
        const unsigned char* base = (const unsigned char*)mapped;
        for (uint32_t y = 0; y < h; y++) {
            const unsigned char* row = base + (size_t)y * w * 4;
            for (uint32_t x = 0; x < w; x++) {
                const unsigned char* px = row + (size_t)x * 4;
                unsigned char rgb[3];
                if (bgra) { rgb[0] = px[2]; rgb[1] = px[1]; rgb[2] = px[0]; }
                else      { rgb[0] = px[0]; rgb[1] = px[1]; rgb[2] = px[2]; }
                fwrite(rgb, 1, 3, fp);
            }
        }
        fclose(fp);
        vkUnmapMemory(priv->device, mem);
    }
    vkFreeMemory(priv->device, mem, NULL);
    vkDestroyBuffer(priv->device, buf, NULL);
    return 0;

fail_res:
    vkFreeMemory(priv->device, mem, NULL);
    vkDestroyBuffer(priv->device, buf, NULL);
    return -1;
}

// 【VK-P1】合成栅格：Windows 上与 GL/D3D11 共用 DWM 合成周期（win_vsync_trace.cpp
// 的 mnp_win_vsync_ns）——它描述的是**合成节拍**，与渲染 API 无关，不需要
// VK_KHR_present_wait，也不受 MAILBOX/FIFO 呈现模式影响；查询失败仍返回 0
// （契约允许，管线退回音频时钟睡）。
static long long vk_vsync_ns(void* ctx) {
    (void)ctx;
#ifdef _WIN32
    return mnp_win_vsync_ns(NULL);
#else
    return 0;
#endif
}

// 【清理资源】
// 【VK-R7】设备级/实例级全量拆除（会话内重建与最终销毁共用）：
// 保留 CPU 侧 sub_buf / host / 尺寸 / hdr_logged / recover_count，其余句柄清零。
static void vk_teardown_device(VkRendererPriv* priv) {
    if (!priv) return;

    void* keep_host = priv->host;
    int keep_w = priv->width, keep_h = priv->height;
    int keep_hdr = priv->hdr_logged, keep_rc = priv->recover_count;
    unsigned char* keep_sub = priv->sub_buf;
    size_t keep_sub_cap = priv->sub_cap;
    int keep_sub_logged = priv->sub_logged;
    
    // 等待设备空闲
    if (priv->device) {
        vkDeviceWaitIdle(priv->device);
        
        // 清理同步对象（每槽/每图像各一份）
        for (int i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
            if (priv->image_available[i]) vkDestroySemaphore(priv->device, priv->image_available[i], NULL);
            if (priv->in_flight_fence[i]) vkDestroyFence(priv->device, priv->in_flight_fence[i], NULL);
        }
        if (priv->render_finished) {
            for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
                if (priv->render_finished[i]) vkDestroySemaphore(priv->device, priv->render_finished[i], NULL);
            }
            free(priv->render_finished);
        }
        
        // 清理命令缓冲
        if (priv->command_pool) vkDestroyCommandPool(priv->device, priv->command_pool, NULL);
        
        // 清理渲染管线
        if (priv->pipeline) vkDestroyPipeline(priv->device, priv->pipeline, NULL);
        if (priv->pipeline_layout) vkDestroyPipelineLayout(priv->device, priv->pipeline_layout, NULL);
        if (priv->vert_shader) vkDestroyShaderModule(priv->device, priv->vert_shader, NULL);
        if (priv->frag_shader) vkDestroyShaderModule(priv->device, priv->frag_shader, NULL);
        
        // 【VK-R4】清理叠加层资源
        for (int i = 0; i < VK_MAX_LAYERS; i++) {
            vk_destroy_layer(priv, &priv->layers[i]);
        }
        if (priv->overlay_pipeline) vkDestroyPipeline(priv->device, priv->overlay_pipeline, NULL);
        if (priv->overlay_pipeline_layout) vkDestroyPipelineLayout(priv->device, priv->overlay_pipeline_layout, NULL);
        if (priv->overlay_vert) vkDestroyShaderModule(priv->device, priv->overlay_vert, NULL);
        if (priv->overlay_frag) vkDestroyShaderModule(priv->device, priv->overlay_frag, NULL);
        if (priv->overlay_desc_pool) vkDestroyDescriptorPool(priv->device, priv->overlay_desc_pool, NULL);
        if (priv->overlay_desc_layout) vkDestroyDescriptorSetLayout(priv->device, priv->overlay_desc_layout, NULL);
        if (priv->overlay_framebuffers) {
            for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
                if (priv->overlay_framebuffers[i]) {
                    vkDestroyFramebuffer(priv->device, priv->overlay_framebuffers[i], NULL);
                }
            }
            free(priv->overlay_framebuffers);
        }
        if (priv->overlay_render_pass) vkDestroyRenderPass(priv->device, priv->overlay_render_pass, NULL);

        // 清理 RenderPass 和 Framebuffers
        if (priv->render_pass) vkDestroyRenderPass(priv->device, priv->render_pass, NULL);
        if (priv->framebuffers) {
            for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
                if (priv->framebuffers[i]) vkDestroyFramebuffer(priv->device, priv->framebuffers[i], NULL);
            }
            free(priv->framebuffers);
        }
        
        // 清理描述符
        if (priv->desc_pool) vkDestroyDescriptorPool(priv->device, priv->desc_pool, NULL);
        if (priv->desc_layout) vkDestroyDescriptorSetLayout(priv->device, priv->desc_layout, NULL);
        
        // 清理 YUV 纹理与 staging（统一走惰性资源的释放路径）
        vk_destroy_video_resources(priv);
        if (priv->yuv_sampler) vkDestroySampler(priv->device, priv->yuv_sampler, NULL);
        
        // 清理交换链
        if (priv->swapchain_views) {
            for (uint32_t i = 0; i < priv->swapchain_image_count; i++) {
                if (priv->swapchain_views[i]) vkDestroyImageView(priv->device, priv->swapchain_views[i], NULL);
            }
            free(priv->swapchain_views);
        }
        if (priv->swapchain_images) {
            free(priv->swapchain_images);
        }
        if (priv->swapchain) vkDestroySwapchainKHR(priv->device, priv->swapchain, NULL);
        
        // 清理设备
        vkDestroyDevice(priv->device, NULL);
    }
    
    // 清理实例和表面
    if (priv->instance) {
        if (priv->surface) vkDestroySurfaceKHR(priv->instance, priv->surface, NULL);
        vkDestroyInstance(priv->instance, NULL);
    }

    // 句柄全量清零（重建时不能复用悬空值），CPU 侧状态原样带回
    memset(priv, 0, sizeof(*priv));
    priv->host = (MnpGlHost*)keep_host;
    priv->width = keep_w;
    priv->height = keep_h;
    priv->hdr_logged = keep_hdr;
    priv->recover_count = keep_rc;
    priv->sub_buf = keep_sub;
    priv->sub_cap = keep_sub_cap;
    priv->sub_logged = keep_sub_logged;
}

// 【VK-R7】故障注入：MNP_FAKE_VK_FAULT=N ⇒ 第 N 次 present 起强制一次
// VK_ERROR_DEVICE_LOST（只触发一次），用于不需要真 TDR 的会话内重建门禁。
static int vk_fake_fault_due(void) {
    static int countdown = -1;
    if (countdown < 0) {
        const char* s = getenv("MNP_FAKE_VK_FAULT");
        countdown = (s && s[0]) ? atoi(s) : 0;
        if (countdown <= 0) countdown = -1;   // 未设置/<=0：永不触发
    }
    if (countdown > 0 && --countdown == 0) return 1;
    return 0;
}

// 【VK-R7】设备丢失：会话内重建（销毁并重建 instance/surface/device/交换链/管线）。
// 返回 0=重建成功，调用方可继续本会话；-1=失败（已记 fault）。
static int vk_recover_device(VkRendererPriv* priv, const char* why) {
    if (!priv || !priv->device) return -1;
    fprintf(stderr, "[VK] 设备丢失（%s）⇒ 会话内重建（MNP_VK_RECOVER=1）\n", why);
    fflush(stderr);
    void* host = priv->host;
    int w = priv->width, h = priv->height;
    vk_teardown_device(priv);   // 保留 host/尺寸/hdr_logged/recover_count
    priv->recover_count++;
    if (vk_init(priv, host, w, h) != 0) {
        snprintf(priv->fault, sizeof(priv->fault), "设备重建失败（%s）", why);
        priv->has_fault = 1;
        fprintf(stderr, "[VK] 设备重建失败 ⇒ 上报后端故障，由上层终止会话\n");
        return -1;
    }
    priv->has_fault = 0;
    priv->fault[0] = '\0';
    printf("[VK] 设备重建完成（第 %d 次，%s）\n", priv->recover_count, why);
    fflush(stdout);
    return 0;
}

// 【VK-R7】设备丢失统一入口：MNP_VK_RECOVER=0 / 重建失败 / 次数超限 ⇒ 记 fault 返回 -1
// （=旧行为：上层取到 fault 后终止会话）。
static int vk_on_device_lost(VkRendererPriv* priv, const char* where, VkResult r) {
    if (r != VK_ERROR_DEVICE_LOST) return -1;
    if (!vk_env_on("MNP_VK_RECOVER", 1)) {
        vk_set_fault(priv, where, (int)r);
        return -1;
    }
    if (priv->recover_count >= 3) {
        vk_set_fault(priv, "设备丢失重建次数超限（3）", (int)r);
        return -1;
    }
    return vk_recover_device(priv, where) == 0 ? 0 : -1;
}

// 【清理资源】
static void vk_destroy(void* ctx) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv) return;
    vk_teardown_device(priv);
    free(priv->sub_buf);   // 【VK-R6】字幕合成画布
    free(priv);
    printf("[VK] Destroyed\n");
}

// 【获取后端名称】
static const char* vk_get_name(void) {
    return "Vulkan";
}

// 【工厂函数】创建 Vulkan 后端实例
GpuApi* gpu_api_create_vk(void) {
    // 【#92 修改211】同 gl_renderer：零初始化，未实现的槽必须是 NULL 而不是垃圾
    GpuApi* api = (GpuApi*)calloc(1, sizeof(GpuApi));
    if (!api) return NULL;
    
    VkRendererPriv* priv = (VkRendererPriv*)calloc(1, sizeof(VkRendererPriv));
    if (!priv) {
        free(api);
        return NULL;
    }
    
    api->init = vk_init;
    api->upload_frame = vk_upload_frame;
    api->render = vk_render;
    api->destroy = vk_destroy;
    api->get_name = vk_get_name;
    api->ensure_config = NULL;           // 【方案1】Vulkan 后端暂不支持（零拷贝仅 GL）
    api->get_video_textures = NULL;
    api->set_colorspace = NULL;          // 【P2.2】Vulkan 后端暂不支持色彩管理
    api->set_view_mode = vk_set_view_mode;   // 【VK-P4】三档取景（适应/填充/拉伸）
    api->save_screenshot = vk_save_screenshot;   // 【VK-R3】swap 前回读 PPM
    api->set_render_scale = NULL;        // 【P4.1】Vulkan 后端暂不支持降分辨率
    api->set_tonemap_peak = NULL;        // 【P2.2】Vulkan 后端暂不支持 tone mapping 峰值
    api->interop_present = NULL;         // 【蓝图 P 项】D3D11VA 零拷贝仅 GL 后端
    api->present_hw_frame = NULL;        // 【R-P2b】同 API 直采仅 D3D11 后端
    api->adapter_name = vk_adapter_name;   // 【VK-R1】选卡后可观测（日志/门禁）
    api->swap = vk_swap;                 // 【VK-R2】present 与绘制分离，走 swap 槽
    api->take_fault = vk_take_fault;     // 【VK-R3】设备丢失/提交失败明确上报
    api->vsync_ns = vk_vsync_ns;         // 【VK-R3】0 = 本后端不知道（契约允许）
    api->draw_rgba_layer = vk_draw_rgba_layer;   // 【VK-R4】叠加层 alpha 混合
    api->render_subtitles = vk_render_subtitles; // 【VK-R6】ASS 字幕层（CPU 合成 → slot 3）
    api->priv = priv;
    
    return api;
}
