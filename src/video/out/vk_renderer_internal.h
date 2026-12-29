#ifndef MNP_VK_RENDERER_INTERNAL_H
#define MNP_VK_RENDERER_INTERNAL_H

// Vulkan 后端跨 TU 私有定义：初始化与运行期渲染共用，不对外安装。
#include <stddef.h>
#include <stdio.h>
#include <vulkan/vulkan.h>
#include "platform/mnp_gl_host.h"

// 两个 TU 共用同一份错误检查，避免拆分时复制日志点。
#define VK_CHECK(x) do { \
    VkResult err = x; \
    if (err) { \
        fprintf(stderr, "[VK] Vulkan error: %d at %s:%d\n", err, __FILE__, __LINE__); \
        return -1; \
    } \
} while (0)

// 同时在飞的帧数（2 = 双缓冲；每槽独立的命令缓冲/栅栏/取图信号量）
#define VK_MAX_FRAMES_IN_FLIGHT 2
// 叠加层槽：OSD/字幕/控制栏/频谱（与 Renderer 的 anchor 一一对应）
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
    int ready;                // 已提交上传（布局为 SHADER_READ_ONLY）
    VkDescriptorSet desc;     // 该槽专属描述符集
} VkLayer;

// Vulkan 上下文私有数据
typedef struct {
    VkInstance instance;              // Vulkan 实例
    VkPhysicalDevice physical_device; // 物理设备
    VkDevice device;                  // 逻辑设备
    VkQueue graphics_queue;           // 图形队列
    uint32_t queue_family_index;      // 队列族索引
    // 呈现队列族（可与 graphics 不同；同族时共用同一个 VkQueue）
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

    // 叠加层：独立 render pass（LOAD 保留视频画面）+ alpha 混合管线
    VkRenderPass overlay_render_pass;
    VkDescriptorSetLayout overlay_desc_layout;
    VkDescriptorPool overlay_desc_pool;
    VkPipelineLayout overlay_pipeline_layout;
    VkPipeline overlay_pipeline;
    VkShaderModule overlay_vert;
    VkShaderModule overlay_frag;
    VkFramebuffer* overlay_framebuffers;   // 与 overlay_render_pass 配套（不可复用视频 pass 的）
    // 每帧每槽独立纹理/staging/描述符，帧槽 fence 完成后才复用。
    VkLayer layers[VK_MAX_FRAMES_IN_FLIGHT][VK_MAX_LAYERS];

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
    // 每帧一条主命令缓冲：上传、视频、全部覆盖层共用，swap 时统一提交。
    VkCommandBuffer command_buffer[VK_MAX_FRAMES_IN_FLIGHT];
    int frame_recording;
    int frame_failed;

    // 同步对象
    VkSemaphore image_available[VK_MAX_FRAMES_IN_FLIGHT];
    // 按交换链图像各一条"渲染完成"信号量：上一条 present 未消费完时，
    // 不得再次 signal 同一条信号量（旧实现单条信号量在飞会被校验层判错）。
    VkSemaphore* render_finished;
    VkFence in_flight_fence[VK_MAX_FRAMES_IN_FLIGHT];
    VkFence screenshot_fence;   // 诊断回读专用，不阻塞正常呈现路径
    uint32_t current_frame;
    uint32_t pending_frame;
    uint32_t frame_video_used;
    uint32_t frame_layers_used;

    // render 只记录，swap 统一提交并 present（截图可提前提交，但仍在 present 前回读）
    int pending_present;
    uint32_t pending_image_index;

    // 后端故障（设备移除/TDR/提交失败）→ 上层明确报错退出
    char fault[128];
    int has_fault;

    int width;                         // 窗口绘制宽
    int height;                        // 窗口绘制高
    int view_mode;                     // 0=适应 1=填充 2=拉伸（与 GL/D3D11 同语义）

    // 视频资源按**视频帧尺寸**惰性创建（不能拿窗口尺寸建）
    int video_inited;
    int video_ready;                    // 上传命令已提交，图像布局为 SHADER_READ_ONLY
    int video_last_use_frame;           // 含 -1；重建资源前等待最后一次采样
    int video_w, video_h, video_fmt;   // 当前已创建资源的视频口径
    int video_planes;                  // 源输入平面数：2=双平面(NV12/P010) 3=YUV420P；GPU 纹理恒 3 张
    int video_ten_bit;                 // 1=R16_UNORM（P010/YUV420P10）
    int video_stride[3];               // 源平面行字节数（上传时按紧凑 staging 逐行拷）
    size_t staging_bytes[3];           // staging 实际容量（越界检查用）
    // 推送常量 4×vec4：前 3 组=YUV→RGB（xyz=系数, w=偏移），
    // 第 4 组=tm（x=0 SDR / 1 PQ / 2 HLG，y/z/w 预留）。每次上传按帧标记重算。
    float pc_data[16];

    // ASS 字幕：碎片先 CPU 合成成一张 RGBA，再走叠加层 slot 3
    unsigned char* sub_buf;
    size_t sub_cap;
    int sub_logged;

    // HDR 降级：源 TRC=PQ/HLG 时一律 tone map→SDR（8-bit 交换链）；
    // 能力探测只用于日志自证（HD 630 上实际走哪条）。
    int hdr_logged;            // 只刷一次降级说明
    int swapchain_ten_bit;     // 表面是否提供 10-bit 格式（A2B10G10R10）
    int has_hdr_metadata;      // VK_EXT_hdr_metadata
    int has_swapchain_colorspace;  // VK_EXT_swapchain_colorspace（HDR10 色彩空间枚举）

    // 设备丢失：会话内重建（MNP_VK_RECOVER，默认开；最多 3 次/会话）
    int recover_count;
} VkRendererPriv;

// 定义在 vk_init.c；首次初始化与设备恢复共用。
int vk_init(void* ctx, void* gl_host, int width, int height);

#endif  // MNP_VK_RENDERER_INTERNAL_H
