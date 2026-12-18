#ifndef MNP_VIDEO_OUT_VK_ACQUIRE_ACTION_H
#define MNP_VIDEO_OUT_VK_ACQUIRE_ACTION_H
// vkAcquireNextImageKHR 的结果处置分类 —— 从 vk_renderer.c 的 vk_render 抽出，
// 抽出来的唯一理由是它能把"这张图到底取到没有"钉死
// （tests/test_vk_acquire_action.cpp，logic 秒级，不需要 Vulkan 设备）。
//
// 为什么 SUBOPTIMAL 不能和 OUT_OF_DATE 一起当失败：
//   · VK_ERROR_OUT_OF_DATE_KHR：**没有**取到图，image_available[frame] 没有被
//     signal ⇒ cancel 本帧 + 重建交换链，干净。
//   · VK_SUBOPTIMAL_KHR：**图已经取到了**，image_available[frame] 已经被 signal，
//     只是链的尺寸/朝向已不理想（窗口 resize 后最常见的一条）。把它当失败丢掉，
//     这张图既没画也没 present，而二值信号量留在 signal 态没人消费；下一帧再拿
//     同一个信号量去 acquire 就是"对已 signal 的二值信号量再 signal"——规范禁止
//     （校验层 VUID-vkAcquireNextImageKHR-semaphore-01286），真机表现为校验报错、
//     部分驱动直接卡住。vk_recreate_swapchain 只重建 render_finished，不碰
//     image_available，所以"重建交换链"也救不回这个信号量。
//   正确处置：SUBOPTIMAL 照常画完并 present；present 侧的
//   SUBOPTIMAL/OUT_OF_DATE 分支会在消费掉 render_finished 之后重建交换链
//   （见 vk_present_pending），这条路径本来就已经存在。
//
// 三个结果码写死成宏是为了让 logic 单测不引 vulkan.h；vk_renderer.c 在
// #define MNP_VK_ACQUIRE_ACTION_VERIFY 之后包含本头，header 会把它们与真实
// VK_* 值逐一对上（数值漂移 = 编译失败）。
#define MNP_VK_RESULT_SUCCESS 0
#define MNP_VK_RESULT_SUBOPTIMAL 1000001003     // VK_SUBOPTIMAL_KHR
#define MNP_VK_RESULT_ERROR_OUT_OF_DATE (-1000001004)  // VK_ERROR_OUT_OF_DATE_KHR
#define MNP_VK_RESULT_ERROR_DEVICE_LOST (-4)    // VK_ERROR_DEVICE_LOST

#ifdef MNP_VK_ACQUIRE_ACTION_VERIFY
#include <vulkan/vulkan.h>
// MSVC 的 C 前端不认 _Static_assert（C2059），用"负长度数组"做编译期比对：
// 任一数值漂移 ⇒ typedef 长度 -1 ⇒ 编译失败。
typedef char mnp_vk_assert_success[(int)VK_SUCCESS == MNP_VK_RESULT_SUCCESS ? 1 : -1];
typedef char mnp_vk_assert_suboptimal[(int)VK_SUBOPTIMAL_KHR == MNP_VK_RESULT_SUBOPTIMAL ? 1 : -1];
typedef char mnp_vk_assert_out_of_date[(int)VK_ERROR_OUT_OF_DATE_KHR == MNP_VK_RESULT_ERROR_OUT_OF_DATE ? 1 : -1];
typedef char mnp_vk_assert_device_lost[(int)VK_ERROR_DEVICE_LOST == MNP_VK_RESULT_ERROR_DEVICE_LOST ? 1 : -1];
#endif

typedef enum {
    MNP_VK_ACQ_CONTINUE = 0,   // 图已在手：照常录命令并 present（含 SUBOPTIMAL）
    MNP_VK_ACQ_RETRY = 1,      // 没取到图、链已过期：cancel 本帧 + 重建交换链
    MNP_VK_ACQ_DEVICE_LOST = 2,// 设备丢失：走会话内重建，本帧跳过
    MNP_VK_ACQ_FATAL = 3       // 其它错误：记故障并丢帧
} MnpVkAcquireAction;

static inline MnpVkAcquireAction mnpVkAcquireAction(int result) {
    if (result == MNP_VK_RESULT_SUCCESS) return MNP_VK_ACQ_CONTINUE;
    // 图已在手（image_available 已 signal）：照常画完并 present，不丢帧
    if (result == MNP_VK_RESULT_SUBOPTIMAL) return MNP_VK_ACQ_CONTINUE;
    if (result == MNP_VK_RESULT_ERROR_OUT_OF_DATE) return MNP_VK_ACQ_RETRY;
    if (result == MNP_VK_RESULT_ERROR_DEVICE_LOST) return MNP_VK_ACQ_DEVICE_LOST;
    return MNP_VK_ACQ_FATAL;
}

#endif  // MNP_VIDEO_OUT_VK_ACQUIRE_ACTION_H