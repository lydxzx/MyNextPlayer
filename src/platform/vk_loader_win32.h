#ifndef MNP_VK_LOADER_WIN32_H
#define MNP_VK_LOADER_WIN32_H

// =====================================================================
// Windows：exe 自带的 vulkan-1.dll 释放器
//
// 交付物是单文件 exe：vulkan-1.dll 在构建期作为 RCDATA 编进可执行文件，
// 启动早期释放到本进程专属的随机子目录，用绝对路径 LoadLibraryW 加载，
// 并在打开文件时就打上"关闭即删除"标记，进程退出不留残留。
//
// 失败不阻断启动：链接侧保留 /DELAYLOAD:vulkan-1.dll，释放/加载失败时
// 仍会回退系统 loader；系统也没有 loader 的机器只损失 VK 后端，
// D3D11/OpenGL 路径不受影响。
// =====================================================================

#ifdef _WIN32

namespace jishi { namespace platform {

// 释放并加载内嵌 vulkan-1.dll。返回 true 表示内嵌 loader 已就绪；
// false 表示释放/加载失败（原因已按日志契约输出，调用方无需再判）。
bool preloadEmbeddedVulkanLoader();

// 测试观测（P2-S5 重入守卫）：是否已成功内嵌加载、进入次数、模块句柄。
bool vkLoaderEmbeddedLoaded();
int vkLoaderPreloadEntryCount();
void* vkLoaderEmbeddedModuleHandle();

}}  // namespace jishi::platform

#endif /* _WIN32 */

#endif /* MNP_VK_LOADER_WIN32_H */
