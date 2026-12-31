#include "gpu_api.h"
#include "vk_sub_canvas.h"   // 字幕画布包围盒（终点 ceil，纯函数可单测）
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>   // floorf/ceilf（字幕画布包围盒）
#include <time.h>

// =====================================================================
// Vulkan 呈现后端（MVP 接线中，必须显式选：--backend vk）
//
// 已完成（第1轮）：白名单/Renderer 第三路、实例+平台表面（Windows）、物理设备
// 打分选卡（优先独显；MNP_VK_DEVICE=<名字子串> 可强制）、graphics/present 队列族
// 查找（允许分离）、VK_KHR_swapchain 启用、适配器名与 Vulkan 版本可观测。
// 已知未完成：HDR（第7项）、硬解互操作/Vulkan Video（第8项，均不在本轮范围）。
// 格式与上传：NV12/NV21/P010/YUV420P10（8/10-bit、双平面去交错）、
// 紧凑 staging + bufferRowLength=0（不再按源 stride 假设容量）、色彩矩阵推送常量
// （BT.601/709/2020 × limited/full）。
// =====================================================================

// 【死命令】只能包含 Vulkan 头文件（外加宿主窗口包的 C 头、libass 的 C 头）
#include <vulkan/vulkan.h>
#include "platform/mnp_gl_host.h"
#include "video/out/win_vsync_trace.h"   // Windows 合成栅格（与 GL/D3D11 同源）
#include <ass/ass.h>   // ASS_Image（字幕碎片链表；与 D3D11/GL 同一份数据）

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

#include "vk_renderer_internal.h"
// 取图结果分类：把 SUBOPTIMAL（图已到手）与 OUT_OF_DATE（没取到图）分开。
// VERIFY 打开时 header 会把宏里的结果码与上面的真实 VK_* 值做编译期比对。
#define MNP_VK_ACQUIRE_ACTION_VERIFY 1
#include "vk_acquire_action.h"
#include "util/mnp_log_c.h"

// 同一错误状态按帧重复时的限流：首 3 条 + 状态变化立即放行 + 之后每 30s 一条摘要
// （AGENTS 规则 4）。code 变化视为状态变化；放行后由调用方清零 suppressed。
static int vk_err_should_log(int* seen, int* suppressed, time_t* last, unsigned code) {
    static unsigned last_code = 0;
    (*seen)++;
    const time_t now = time(NULL);
    if (code != last_code || *seen <= 3 || now - *last >= 30) {
        last_code = code;
        *last = now;
        return 1;
    }
    (*suppressed)++;
    return 0;
}

#define VK_CHECK_VOID(x) do { \
    VkResult err = x; \
    if (err) { \
        MNP_LOGE_ERR("VK", "vk.call_failed result=%d at=%s:%d", (int)err, __FILE__, __LINE__); \
    } \
} while (0)

// 0/1 环境开关（未设置=默认值；表见 docs/SWITCHES.md）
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
    
    MNP_LOGE_ERR("VK", "vk.memory_type_not_found");
    return UINT32_MAX;
}

// =====================================================================
// 视频资源：按视频帧尺寸/stride 惰性创建，尺寸或 stride 变化时重建。
// 旧实现拿窗口尺寸建 YUV images/staging（302x133），首帧却按 1920x1080 拷贝
// ⇒ vkCmdCopyBufferToImage 越界 ⇒ VK_ERROR_DEVICE_LOST（跑不起来的直接原因）。
// 口径：平面宽/高取 ceil（奇数尺寸不能截断）；staging 是**紧凑**尺寸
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
    priv->video_ready = 0;
    priv->video_last_use_frame = -1;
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

// 色彩标记 → 3×vec4（行 R/G/B；xyz=系数、w=偏移），与 GL/D3D11 同口径。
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

    // 上界恒 3：shader 恒三采样，双平面 V 平面由 CPU 去交错填充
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
            MNP_LOGE_ERR("VK", "vk.video_resource_failed step=create_image plane=%d w=%u h=%u", i, pw[i], ph[i]);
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
            MNP_LOGE_ERR("VK", "vk.video_resource_failed step=alloc_bind_image plane=%d", i);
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
            MNP_LOGE_ERR("VK", "vk.video_resource_failed step=create_image_view plane=%d", i);
            return -1;
        }

        // staging 改为**紧凑打包**（pw*ph*bps）：上传时逐行从源 stride 拷入，
        // 越界不再依赖"源 stride 是否小于容量"这种脆弱假设。
        VkDeviceSize buffer_size = (VkDeviceSize)pw[i] * ph[i] * (VkDeviceSize)bps;
        VkBufferCreateInfo buffer_info = {0};
        buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer_info.size = buffer_size;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(priv->device, &buffer_info, NULL, &priv->staging_buffers[i]) != VK_SUCCESS) {
            MNP_LOGE_ERR("VK", "vk.video_resource_failed step=create_staging_buffer plane=%d", i);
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
            MNP_LOGE_ERR("VK", "vk.video_resource_failed step=alloc_map_staging plane=%d", i);
            return -1;
        }
        priv->video_stride[i] = src_stride[i];
        priv->staging_bytes[i] = (size_t)buffer_size;
    }

    priv->video_w = w;
    priv->video_h = h;
    priv->video_fmt = format;
    // 记录源输入平面数（日志/状态口径）；GPU 纹理恒为 3 张（shader 恒三采样）
    priv->video_planes = plane_count;
    priv->video_ten_bit = ten_bit;
    priv->video_inited = 1;
    // 默认 BT.601 limited（首帧上传会按帧标记重算）
    vk_fill_color_rows(MNP_CSP_BT601, MNP_RANGE_LIMITED, priv->pc_data);

    vk_update_video_descriptors(priv);
    MNP_LOGI_OUT("VK", "vk.video_resources_created w=%d h=%d fmt=%d planes=%d ten_bit=%d "
                 "stride=%d,%d,%d",
                 w, h, format, plane_count, ten_bit, priv->video_stride[0],
                 priv->video_stride[1], priv->video_stride[2]);
    return 0;
}

// 帧槽命令与 staging 只能在该槽 fence 完成后复用。资源跨槽复用时，
// 调用方另外等待资源记录的最后使用帧，避免覆盖仍在被采样的纹理。
static int vk_wait_frame(VkRendererPriv* priv, int frame) {
    if (!priv || !priv->device || frame < 0 || frame >= VK_MAX_FRAMES_IN_FLIGHT ||
        !priv->in_flight_fence[frame]) return -1;
    return vkWaitForFences(priv->device, 1, &priv->in_flight_fence[frame],
                           VK_TRUE, UINT64_MAX) == VK_SUCCESS ? 0 : -1;
}

static void vk_cancel_frame(VkRendererPriv* priv) {
    if (!priv || !priv->device) return;
    if (priv->frame_recording && priv->command_buffer[priv->current_frame]) {
        vkResetCommandBuffer(priv->command_buffer[priv->current_frame], 0);
    }
    priv->frame_recording = 0;
    priv->frame_failed = 0;
    priv->frame_video_used = 0;
    priv->frame_layers_used = 0;
    priv->pending_present = 0;
}

// 【上传视频帧到 GPU 纹理】只写 staging 并追加命令，提交延迟到 swap。
static int vk_upload_frame(void* ctx, const GpuVideoFrame* frame) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;

    if (!priv->device || !frame) return -1;
    if (frame->width <= 0 || frame->height <= 0 || !frame->planes[0]) return -1;
    if (priv->pending_present || priv->frame_recording) return -1;

    // 同一帧槽复用前必须等 GPU 读完上一份 staging。
    if (vk_wait_frame(priv, (int)priv->current_frame) != 0) return -1;

    // 1. 资源口径一致性：尺寸或格式变化时重建（staging 是紧凑尺寸，不受 stride 影响）
    uint32_t pw[3], ph[3];
    vk_plane_dims(frame->width, frame->height, pw, ph);
    int need = !priv->video_inited ||
               priv->video_w != frame->width ||
               priv->video_h != frame->height ||
               priv->video_fmt != frame->format;
    if (need) {
        if (priv->video_last_use_frame >= 0 &&
            priv->video_last_use_frame != (int)priv->current_frame &&
            vk_wait_frame(priv, priv->video_last_use_frame) != 0) return -1;
        if (vk_create_video_resources(priv, frame->width, frame->height,
                                      frame->format, frame->stride) != 0) {
            return -1;
        }
    }

    VkCommandBuffer cmd = priv->command_buffer[priv->current_frame];
    VkCommandBufferBeginInfo begin_info = {0};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) return -1;
    priv->frame_recording = 1;
    priv->frame_failed = 0;
    priv->frame_video_used = 0;
    priv->frame_layers_used = 0;
    if (!priv->video_inited) return -1;

    // 2. 色彩矩阵随帧标记更新（不重建资源）；第 4 组推送常量是 HDR 降级模式
    vk_fill_color_rows(frame->color_space, frame->color_range, priv->pc_data);
    priv->pc_data[12] = priv->pc_data[13] = priv->pc_data[14] = priv->pc_data[15] = 0.0f;
    if (frame->color_trc == MNP_TRC_PQ || frame->color_trc == MNP_TRC_HLG) {
        // 本后端只有 8-bit BGRA8 交换链、且未接 VK_EXT_hdr_metadata 直通：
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
                MNP_LOGW_ERR("VK", "vk.hdr_degrade trc=%s swapchain=B8G8R8A8_UNORM "
                             "tenbit_format=%s ext_hdr_metadata=%s action=tone_map_to_sdr",
                             trc, priv->swapchain_ten_bit ? "yes" : "no",
                             priv->has_hdr_metadata ? "yes" : "no");
            } else {
                MNP_LOGW_ERR("VK", "vk.hdr_direct_output trc=%s reason=MNP_VK_HDR_DEGRADE_0 "
                             "note=colors_will_be_wrong", trc);
            }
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
            static int seen = 0, sup = 0; static time_t last = 0;
            if (vk_err_should_log(&seen, &sup, &last, (unsigned)src_row[1])) {
                MNP_LOGW_ERR("VK", "vk.chroma_upload_skipped stride=%zu needed=%u "
                             "action=skip_frame_chroma seen=%d suppressed=%d",
                             src_row[1], (unsigned)pw[1] * (unsigned)bps * 2, seen, sup);
                sup = 0;
            }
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

    // 4. 追加上传命令：紧凑 staging → device images（bufferRowLength=0 表示紧密排列）
    for (int i = 0; i < 3; i++) {
        VkImageMemoryBarrier barrier = {0};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = priv->video_ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                              : VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = priv->yuv_images[i];
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = priv->video_ready ? VK_ACCESS_SHADER_READ_BIT : 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

        vkCmdPipelineBarrier(
            cmd,
            priv->video_ready ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                              : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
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
                cmd,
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
            cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, NULL, 0, NULL, 1, &barrier
        );
    }

    priv->video_last_use_frame = (int)priv->current_frame;
    priv->frame_video_used = 1;
    return 0;
}

// =====================================================================
// 交换链重建（窗口 resize / OUT_OF_DATE / SUBOPTIMAL）。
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
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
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
    // 测试钩子：伪造重建交换链失败（默认关），强制走 fail_new 中途回收路径。
    VkResult rc_new = VK_SUCCESS;
    if (vk_env_on("MNP_FAKE_VK_SWAPCHAIN_FAIL", 0)) {
        rc_new = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    } else {
        rc_new = vkCreateSwapchainKHR(priv->device, &ci, NULL, &new_chain);
    }
    if (rc_new != VK_SUCCESS) {
        MNP_LOGE_ERR("VK", "vk.swapchain_recreate_failed step=create_swapchain rc=%d action=keep_old",
                     (int)rc_new);
        return -1;
    }

    uint32_t new_count = 0;
    vkGetSwapchainImagesKHR(priv->device, new_chain, &new_count, NULL);
    if (new_count == 0) {
        MNP_LOGE_ERR("VK", "vk.swapchain_recreate_failed step=get_images reason=no_images");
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

    // 新链的叠加层 framebuffer（旧链 idle 后才能销毁旧视图，故新旧并存创建）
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
            new_overlay_fbs = NULL;
            goto fail_new;
        }
    }

    // 按图像重建"渲染完成"信号量（与新的图像数量对齐；旧链已 idle）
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
            new_render_finished = NULL;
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

    MNP_LOGI_OUT("VK", "vk.swapchain_recreated w=%u h=%u images=%u",
                 extent.width, extent.height, new_count);
    return 0;

fail_new:
    for (uint32_t i = 0; i < new_count; i++) {
        if (new_fbs[i]) vkDestroyFramebuffer(priv->device, new_fbs[i], NULL);
        if (new_views[i]) vkDestroyImageView(priv->device, new_views[i], NULL);
        if (new_overlay_fbs && new_overlay_fbs[i]) {
            vkDestroyFramebuffer(priv->device, new_overlay_fbs[i], NULL);
        }
        if (new_render_finished && new_render_finished[i]) {
            vkDestroySemaphore(priv->device, new_render_finished[i], NULL);
        }
    }
    free(new_images); free(new_views); free(new_fbs);
    free(new_overlay_fbs); free(new_render_finished);
    vkDestroySwapchainKHR(priv->device, new_chain, NULL);
    MNP_LOGE_ERR("VK", "vk.swapchain_recreate_failed step=rebuild_resources action=keep_old");
    return -1;
}

// 视图模式：与 GL/D3D11 同语义（0=适应/1=填充/2=拉伸）。只影响视频层的
// viewport；OSD/字幕等叠加层仍按绘制区铺满。填充靠放大后的 viewport 溢出、由
// scissor 裁掉，不改变宽高比（与 GL 的 1 档一致）。
static void vk_set_view_mode(void* ctx, int mode) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv) return;
    priv->view_mode = (mode >= 0 && mode <= 2) ? mode : 0;
}

// 设备丢失（TDR/驱动重置）会话内重建的前置声明（实现见 vk_destroy 之前）
static int vk_on_device_lost(VkRendererPriv* priv, const char* where, VkResult r);
static int vk_fake_fault_due(void);

// 故障记录（取走即清，避免每帧重复报）
static void vk_set_fault(VkRendererPriv* priv, const char* what, int code) {
    if (!priv || priv->has_fault) return;
    snprintf(priv->fault, sizeof(priv->fault), "%s (VkResult=%d)", what, code);
    priv->has_fault = 1;
    MNP_LOGE_ERR("VK", "vk.fault what=%s", priv->fault);
}

static int vk_take_fault(void* ctx, char* buf, int buflen) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->has_fault) return 0;
    if (buf && buflen > 0) snprintf(buf, buflen, "%s", priv->fault);
    priv->has_fault = 0;
    priv->fault[0] = '\0';
    return 1;
}

// 正常路径每帧只提交一次：上传、视频和所有覆盖层已追加到同一 command buffer。
// fence 同时保护命令缓冲、视频 staging 和本帧使用过的 layer staging。
static int vk_submit_frame(VkRendererPriv* priv) {
    if (!priv || !priv->pending_present || !priv->frame_recording) return 0;
    if (priv->frame_failed) {
        vk_cancel_frame(priv);
        return -1;
    }

    uint32_t frame = priv->pending_frame;
    VkCommandBuffer cmd = priv->command_buffer[frame];
    uint32_t idx = priv->pending_image_index;
    if (!cmd || !priv->render_finished || idx >= priv->swapchain_image_count ||
        !priv->render_finished[idx]) {
        vk_cancel_frame(priv);
        return -1;
    }

    // 覆盖层 pass 保持 COLOR_ATTACHMENT；全部合成完成后只做一次 present 布局转换。
    VkImageMemoryBarrier barrier = {0};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = priv->swapchain_images[idx];
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        vk_cancel_frame(priv);
        return -1;
    }

    VkSemaphore signal_sem = priv->render_finished[idx];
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

    VkResult sr = vkQueueSubmit(priv->graphics_queue, 1, &submit_info,
                                priv->in_flight_fence[frame]);
    if (sr != VK_SUCCESS) {
        priv->frame_recording = 0;
        priv->pending_present = 0;
        if (sr == VK_ERROR_DEVICE_LOST &&
            vk_on_device_lost(priv, "帧提交失败（设备丢失）", sr) == 0) return -1;
        // 未入队的提交不会 signal fence；恢复可复用槽，避免下一帧永久等待。
        vkResetCommandBuffer(cmd, 0);
        vkResetFences(priv->device, 1, &priv->in_flight_fence[frame]);
        vk_set_fault(priv, "帧提交失败", (int)sr);
        return -1;
    }

    priv->frame_recording = 0;
    if (priv->frame_video_used) priv->video_ready = 1;
    for (int i = 0; i < VK_MAX_LAYERS; i++) {
        if (priv->frame_layers_used & (1u << i)) {
            priv->layers[frame][i].ready = 1;
        }
    }
    priv->frame_video_used = 0;
    priv->frame_layers_used = 0;
    priv->current_frame = (frame + 1) % VK_MAX_FRAMES_IN_FLIGHT;
    return 0;
}

// 把上一帧真正 present 出去（render/覆盖层只记录，swap 统一提交后调用）。
static int vk_present_pending(VkRendererPriv* priv) {
    if (!priv->pending_present) return 0;
    if (vk_submit_frame(priv) != 0) return -1;
    uint32_t idx = priv->pending_image_index;
    if (!priv->swapchain || idx >= priv->swapchain_image_count ||
        !priv->render_finished || !priv->render_finished[idx]) {
        priv->pending_present = 0;
        return -1;
    }

    // 可控故障注入（门禁用）：第 N 次 present 直接按设备丢失处理，
    // 不进 vkQueuePresentKHR——用来验证重建路径，不需要真 TDR 硬件。
    if (vk_fake_fault_due()) {
        priv->pending_present = 0;
        MNP_LOGE_ERR("VK", "vk.fault_injected hook=MNP_FAKE_VK_FAULT code=VK_ERROR_DEVICE_LOST");
        if (vk_on_device_lost(priv, "注入故障（MNP_FAKE_VK_FAULT）", VK_ERROR_DEVICE_LOST) == 0)
            return -1;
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
            static int seen = 0, sup = 0; static time_t last = 0;
            if (vk_err_should_log(&seen, &sup, &last, (unsigned)result)) {
                MNP_LOGE_ERR("VK", "vk.present_failed reason=out_of_date "
                             "step=recreate_swapchain seen=%d suppressed=%d", seen, sup);
                sup = 0;
            }
            return -1;
        }
        return -1;
    }
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST &&
            vk_on_device_lost(priv, "呈现失败（设备丢失）", result) == 0) {
            return -1;   // 会话内重建成功，但本帧未呈现
        }
        {
            static int seen = 0, sup = 0; static time_t last = 0;
            if (vk_err_should_log(&seen, &sup, &last, (unsigned)result)) {
                MNP_LOGE_ERR("VK", "vk.present_failed result=%d seen=%d suppressed=%d",
                             (int)result, seen, sup);
                sup = 0;
            }
        }
        if (result == VK_ERROR_DEVICE_LOST) vk_set_fault(priv, "呈现失败（设备丢失）", (int)result);
        return -1;
    }
    return 0;
}

// swap 槽：present 与绘制分离（与 D3D11 同契约，dump/截图在 swap 之前）
static int vk_swap(void* ctx) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->device) return -1;
    return vk_present_pending(priv);
}

// 【渲染当前帧（只绘制并提交，不 present）】
static int vk_render(void* ctx, int x, int y, int w, int h) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    
    if (!priv->device || !priv->swapchain) return -1;

    // 上一帧若还没被 swap 消费，先 present 掉，保证同时在飞的呈现不超过 1 帧
    if (priv->pending_present) {
        if (vk_present_pending(priv) != 0) return -1;
    }

    uint32_t frame = priv->current_frame;
    VkCommandBuffer cmd = priv->command_buffer[frame];
    int recording_upload = priv->frame_recording;

    // 1. 等待该槽之前的帧完成；上传命令已开始录制时只追加取图后的视频 pass。
    if (!recording_upload && vk_wait_frame(priv, (int)frame) != 0) return -1;
    uint32_t image_index = 0;
    VkResult result = vkAcquireNextImageKHR(
        priv->device, 
        priv->swapchain, 
        UINT64_MAX, 
        priv->image_available[frame], 
        VK_NULL_HANDLE, 
        &image_index
    );
    
    // 处置见 vk_acquire_action.h：SUBOPTIMAL 时图已经在手（image_available[frame]
    // 已被 signal），必须照常画完并 present —— 当成取图失败会把一个已 signal 的
    // 二值信号量留在原地，下一帧再拿它 acquire 就是非法操作，而重建交换链只重建
    // render_finished、救不回它。链已过期这件事由 present 侧统一处理。
    const MnpVkAcquireAction acq = mnpVkAcquireAction((int)result);
    if (acq == MNP_VK_ACQ_RETRY) {
        // 尚未提交，不能重置已等待的 fence；丢弃本帧未提交的上传命令。
        if (recording_upload) vk_cancel_frame(priv);
        priv->swapchain_dirty = 1;
        if (vk_recreate_swapchain(priv) == 0) {
            return -1;
        }
        {
            static int seen = 0, sup = 0; static time_t last = 0;
            if (vk_err_should_log(&seen, &sup, &last, (unsigned)result)) {
                MNP_LOGE_ERR("VK", "vk.acquire_failed reason=out_of_date "
                             "step=recreate_swapchain seen=%d suppressed=%d", seen, sup);
                sup = 0;
            }
        }
        return -1;
    } else if (acq != MNP_VK_ACQ_CONTINUE) {
        if (acq == MNP_VK_ACQ_DEVICE_LOST &&
            vk_on_device_lost(priv, "取图失败（设备丢失）", result) == 0) {
            return -1;   // 会话内重建成功，本帧跳过
        }
        {
            static int seen = 0, sup = 0; static time_t last = 0;
            if (vk_err_should_log(&seen, &sup, &last, (unsigned)result)) {
                MNP_LOGE_ERR("VK", "vk.acquire_failed result=%d seen=%d suppressed=%d",
                             (int)result, seen, sup);
                sup = 0;
            }
        }
        if (acq == MNP_VK_ACQ_DEVICE_LOST) vk_set_fault(priv, "取图失败（设备丢失）", (int)result);
        return -1;
    }
    if (vkResetFences(priv->device, 1, &priv->in_flight_fence[frame]) != VK_SUCCESS) {
        if (recording_upload) vk_cancel_frame(priv);
        return -1;
    }

    // 3. 无上传时从本帧槽的命令缓冲开始；有上传则继续追加。
    if (!recording_upload) {
        VkCommandBufferBeginInfo begin_info = {0};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) return -1;
        priv->frame_recording = 1;
        priv->frame_failed = 0;
    }
    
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
    
    // 视口按视频宽高比 letterbox（与 GL/D3D11 同画面口径）：
    // 其余区域由 render pass 的 clear 填黑；负高度抵消顶点着色器里的 UV 翻转，
    // 使回读画面与 D3D11/GL 同向（Vulkan 1.1 core 支持负 viewport height）。
    int draw_video = priv->frame_video_used && priv->video_inited &&
                     priv->video_w > 0 && priv->video_h > 0;
    GpuVideoRect rect = gpu_video_rect((float)x, (float)y, (float)w, (float)h,
                                       (float)priv->video_w, (float)priv->video_h,
                                       priv->view_mode);
    float vp_w = rect.w, vp_h = rect.h;
    float vp_x = rect.x, vp_y_top = rect.y;

    // 6. 绑定管线和描述符集（没有视频资源时不采样，避免未绑定描述符）
    if (draw_video) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, priv->pipeline);
        vkCmdBindDescriptorSets(
            cmd,
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            priv->pipeline_layout,
            0, 1, &priv->desc_set, 0, NULL
        );
        // YUV→RGB 3×vec4 + HDR 降级模式 1×vec4（BT.601/709/2020 + HDR）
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

    // 覆盖层继续使用同一命令缓冲；swap 时统一转 present 布局并提交。
    priv->pending_present = 1;
    priv->pending_frame = frame;
    priv->pending_image_index = image_index;
    return 0;
}

// 适配器名（init 成功后恒非空；init 前返回 NULL）
static const char* vk_adapter_name(void* ctx) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    return (priv && priv->adapter_name[0]) ? priv->adapter_name : NULL;
}

// 叠加层与视频共用同一队列、同一帧命令缓冲。只有 staging 内容和 GPU 图像
// 需要跨帧保护；LOAD pass 之间保持 COLOR_ATTACHMENT，不再逐层提交/等待。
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

static int vk_ensure_layer_texture(VkRendererPriv* priv, VkLayer* L, int w, int h) {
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

static void vk_layer_failed(VkRendererPriv* priv, const char* reason, int code) {
    priv->frame_failed = 1;
    vk_set_fault(priv, reason, code);
}

static void vk_draw_rgba_layer(void* ctx, const unsigned char* rgba, int w, int h,
                               float x, float y, float rw, float rh, int dirty, int slot) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !priv->device || !priv->command_buffer[priv->current_frame]) return;
    if (!rgba || w <= 0 || h <= 0 || rw <= 0.0f || rh <= 0.0f) return;
    if (slot < 0 || slot >= VK_MAX_LAYERS) return;
    if (!priv->overlay_pipeline || !priv->overlay_framebuffers) return;
    if (!priv->pending_present || !priv->frame_recording || !priv->swapchain_images) return;
    uint32_t idx = priv->pending_image_index;
    if (idx >= priv->swapchain_image_count || !priv->swapchain_images[idx]) return;
    VkLayer* L = &priv->layers[priv->current_frame][slot];
    // 一个槽每帧只录一次；下一帧槽复用前，render/upload 已等待其 fence。
    if (priv->frame_layers_used & (1u << slot)) return;

    if (vk_ensure_layer_texture(priv, L, w, h) != 0) {
        vk_layer_failed(priv, "叠加层纹理创建失败", -1);
        return;
    }

    // 1. 位图有变化才重新上传（与 GL/D3D11 的脏区跳过同语义）
    if (dirty || !L->ready) {
        size_t bytes = (size_t)w * h * 4;
        if (bytes > L->cap) return;
        memcpy(L->mapped, rgba, bytes);

        VkCommandBuffer cmd = priv->command_buffer[priv->current_frame];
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
        b.srcAccessMask = L->ready ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, L->ready ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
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

        // ready 在整帧成功提交后才置位；首次上传使用 UNDEFINED。
    }

    // 2. 在视频画面上追加一次 LOAD 型 pass，把该层 alpha 混合上去
    priv->frame_layers_used |= (1u << slot);
    VkCommandBuffer cmd = priv->command_buffer[priv->current_frame];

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
        return;
    }
    sc.offset.x = sx;
    sc.offset.y = sy;
    sc.extent.width = (uint32_t)sw;
    sc.extent.height = (uint32_t)sh;
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

// 统一覆盖层合成入口（GpuApi::draw_overlay_layer 的 VK 实现）：
// 纯搬移——按 slot 把既有像素式叠加层矩形（与 renderer.cpp::layerRect 逐式相同）
// 算好后转发到既有 vk_draw_rgba_layer；混合公式 / 绘制顺序 / 几何 / 值域 /
// 脏区语义一律不动。slot: 0=OSD 顶栏 1=进度条 2=频谱（与 draw_rgba_layer 同族编号）。
static void vk_draw_overlay_layer(void* ctx, int slot, const unsigned char* bitmap,
                                  int bitmap_w, int bitmap_h, int video_w, int video_h,
                                  int dirty) {
    VkRendererPriv* priv = (VkRendererPriv*)ctx;
    if (!priv || !bitmap || bitmap_w <= 0 || bitmap_h <= 0 ||
        video_w <= 0 || video_h <= 0) return;
    int dw = (int)priv->swapchain_extent.width;
    int dh = (int)priv->swapchain_extent.height;
    if (dw < 2 || dh < 2) return;

    // 像素式矩形（drawable 像素、左上原点）：宽 = drawable_w * bw / 窗口宽，
    // 高 = drawable_h * bh / 窗口高。VK 沿用自身像素口径，不与 GL 的 NDC 数学合并。
    const float w_px = (float)dw * (float)bitmap_w / (float)video_w;
    const float h_px = (float)dh * (float)bitmap_h / (float)video_h;
    float x = 0.0f, y = 0.0f, rw = w_px, rh = h_px;
    switch (slot) {
    case 0:  // kLayerTop：OSD 顶栏贴顶
        y = 0.0f;
        break;
    case 1:  // kLayerBottom：进度条满宽贴底
        rw = (float)dw;
        y = (float)dh - h_px;
        break;
    case 2:  // kLayerBottomLeft：频谱贴左下，进度条(10)+间隙(4) 上方 14px
        y = (float)dh - h_px - (float)dh * (14.0f / (float)video_h);
        break;
    case 3:  // 位图字幕层（PGS/VobSub 合成画布）：全屏铺满 drawable（与 ASS 画布共用槽）
        rw = (float)dw;
        rh = (float)dh;
        break;
    default:
        return;
    }
    // 频谱槽既有实现每帧重传位图（dirty 恒 1），与搬之前一致。
    const int layer_dirty = (slot == 2) ? 1 : dirty;
    vk_draw_rgba_layer(ctx, bitmap, bitmap_w, bitmap_h, x, y, rw, rh, layer_dirty, slot);
}

// =====================================================================
// ASS 字幕层：与 D3D11 同口径（碎片坐标按**解码帧尺寸**归一，再乘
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
    GpuVideoRect rect = gpu_video_rect(0.0f, 0.0f, (float)dw, (float)dh,
                                       (float)priv->video_w, (float)priv->video_h,
                                       priv->view_mode);
    float sx = rect.w / (float)priv->video_w;
    float sy = rect.h / (float)priv->video_h;

    // 1. 包围盒：画布只覆盖有字的区域，避免整屏 RGBA 上传
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    int nimg = 0;
    for (ASS_Image* img = list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap || img->stride <= 0) continue;
        float x0 = rect.x + (float)img->dst_x * sx, y0 = rect.y + (float)img->dst_y * sy;
        float x1 = x0 + (float)img->w * sx, y1 = y0 + (float)img->h * sy;
        if (x0 < minx) minx = x0;
        if (y0 < miny) miny = y0;
        if (x1 > maxx) maxx = x1;
        if (y1 > maxy) maxy = y1;
        nimg++;
    }
    if (!nimg || maxx <= minx || maxy <= miny) return;

    // 旧写 cx1/cy1 = (maxx < dw) ? (int)maxx : dw —— 子像素右/下边界
    // 向零截断（100.7→100），覆盖 [100,101) 的那列/行被裁掉；改纯函数 ceil。
    int cx0, cy0, cx1, cy1;
    mnpSubCanvasRect(minx, miny, maxx, maxy, dw, dh, &cx0, &cy0, &cx1, &cy1);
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
        float rx = rect.x + (float)img->dst_x * sx;
        float ry = rect.y + (float)img->dst_y * sy;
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
        MNP_LOGD_OUT("VK", "vk.subtitle_first_draw drawn=%d canvas=%dx%d video=%dx%d drawable=%dx%d",
                     drawn, cw, ch, priv->video_w, priv->video_h, dw, dh);
    }
}

// =====================================================================
// 截图：在 swap（present）之前把当前后备图像回读成 PPM()。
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
    uint32_t frame = priv->pending_frame;
    if (frame >= VK_MAX_FRAMES_IN_FLIGHT || !priv->command_buffer[frame]) return -1;

    VkFormat fmt = priv->swapchain_format;
    int bgra = (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB);
    int rgba = (fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB);
    if (!bgra && !rgba) {
        MNP_LOGE_ERR("VK", "vk.screenshot_failed reason=swapchain_format_unsupported format=%d", (int)fmt);
        return -1;
    }
    // 先把本帧全部覆盖层提交，再只等待该帧 fence；present 仍留到 swap。
    if (vk_submit_frame(priv) != 0 || vk_wait_frame(priv, (int)frame) != 0) return -1;

    VkExtent2D ext = priv->swapchain_extent;
    uint32_t w = ext.width, h = ext.height;
    if (w == 0 || h == 0) return -1;
    VkDeviceSize bytes = (VkDeviceSize)w * h * 4;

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

    VkCommandBuffer cmd = priv->command_buffer[frame];
    VkCommandBufferBeginInfo begin;
    memset(&begin, 0, sizeof(begin));
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkResetFences(priv->device, 1, &priv->screenshot_fence) != VK_SUCCESS) goto fail_res;
    // 原帧 fence 已 signal，可安全复位同一槽的命令缓冲用于诊断回读。
    vkResetCommandBuffer(cmd, 0);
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
        if (vkQueueSubmit(priv->graphics_queue, 1, &si, priv->screenshot_fence) != VK_SUCCESS) goto fail_res;
        if (vkWaitForFences(priv->device, 1, &priv->screenshot_fence,
                            VK_TRUE, UINT64_MAX) != VK_SUCCESS) goto fail_res;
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

// 合成栅格：Windows 上与 GL/D3D11 共用 DWM 合成周期（win_vsync_trace.cpp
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
// 设备级/实例级全量拆除（会话内重建与最终销毁共用）：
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
        if (priv->screenshot_fence) vkDestroyFence(priv->device, priv->screenshot_fence, NULL);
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
        
        // 清理叠加层资源
        for (int f = 0; f < VK_MAX_FRAMES_IN_FLIGHT; f++) {
            for (int i = 0; i < VK_MAX_LAYERS; i++) {
                vk_destroy_layer(priv, &priv->layers[f][i]);
            }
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

// 故障注入：MNP_FAKE_VK_FAULT=N ⇒ 第 N 次 present 起强制一次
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

// 设备丢失：会话内重建（销毁并重建 instance/surface/device/交换链/管线）。
// 返回 0=重建成功，调用方可继续本会话；-1=失败（已记 fault）。
static int vk_recover_device(VkRendererPriv* priv, const char* why) {
    if (!priv || !priv->device) return -1;
    MNP_LOGE_ERR("VK", "vk.device_lost where=%s action=in_session_recover", why);
    void* host = priv->host;
    int w = priv->width, h = priv->height;
    vk_teardown_device(priv);   // 保留 host/尺寸/hdr_logged/recover_count
    priv->recover_count++;
    if (vk_init(priv, host, w, h) != 0) {
        snprintf(priv->fault, sizeof(priv->fault), "设备重建失败（%s）", why);
        priv->has_fault = 1;
        MNP_LOGE_ERR("VK", "vk.recover_failed action=report_fault_terminate_session");
        return -1;
    }
    priv->has_fault = 0;
    priv->fault[0] = '\0';
    MNP_LOGI_OUT("VK", "vk.recovered count=%d where=%s", priv->recover_count, why);
    return 0;
}

// 设备丢失统一入口：MNP_VK_RECOVER=0 / 重建失败 / 次数超限 ⇒ 记 fault 返回 -1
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
    free(priv->sub_buf);   // 字幕合成画布
    free(priv);
    MNP_LOGD_OUT("VK", "vk.destroyed");
}

// 【获取后端名称】
static const char* vk_get_name(void) {
    return "Vulkan";
}

// 【工厂函数】创建 Vulkan 后端实例
GpuApi* gpu_api_create_vk(void) {
    // 同 gl_renderer：零初始化，未实现的槽必须是 NULL 而不是垃圾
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
    api->set_colorspace = NULL;          // Vulkan 后端暂不支持色彩管理
    api->set_view_mode = vk_set_view_mode;   // 三档取景（适应/填充/拉伸）
    api->save_screenshot = vk_save_screenshot;   // swap 前回读 PPM
    api->set_render_scale = NULL;        // Vulkan 后端暂不支持降分辨率
    api->set_tonemap_peak = NULL;        // Vulkan 后端暂不支持 tone mapping 峰值
    api->interop_present = NULL;         // D3D11VA 零拷贝仅 GL 后端
    api->present_hw_frame = NULL;        // 同 API 直采仅 D3D11 后端
    api->adapter_name = vk_adapter_name;   // 选卡后可观测（日志/门禁）
    api->swap = vk_swap;                 // present 与绘制分离，走 swap 槽
    api->take_fault = vk_take_fault;     // 设备丢失/提交失败明确上报
    api->vsync_ns = vk_vsync_ns;         // 0 = 本后端不知道（契约允许）
    api->draw_rgba_layer = vk_draw_rgba_layer;   // 叠加层 alpha 混合
    api->draw_overlay_layer = vk_draw_overlay_layer;  // 覆盖层合成统一入口（VK 分派到既有叠加层）
    api->render_subtitles = vk_render_subtitles; // ASS 字幕层（CPU 合成 → slot 3）
    api->priv = priv;
    
    return api;
}
