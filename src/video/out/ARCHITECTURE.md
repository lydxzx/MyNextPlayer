# GPU 渲染后端架构

## 后端与选择

项目支持三个 GPU 后端：

| 后端 | 平台 | 呈现方式 | 主要实现 |
|---|---|---|---|
| OpenGL | Windows/Linux | 窗口系统 `SwapBuffers` | `gl_renderer.c`、`gl_video_pass.c`、`gl_overlay_gl.c` |
| D3D11 | Windows | 后端交换链 `Present` | `d3d11_renderer.cpp`、`d3d11_device.cpp`、`d3d11_video_pass.cpp` |
| Vulkan | Windows/Linux，需显式启用 | `vkQueuePresentKHR` | `vk_renderer.c`、`vk_init.c` |

`RENDER_BACKEND` 的合法值为 `gl`、`d3d11`、`vk`、`sw`；Windows 默认 D3D11，
Linux 默认 GL。Vulkan 不参与默认选择或自动回退。

## 分层

- `gpu_api.h`：C 接口与 `GpuVideoFrame`，不暴露具体图形 API 类型。
- `gpu_renderer.c`：后端工厂、初始化和统一入口。
- `Renderer`：窗口、SDL 软件路径、GPU 上传/绘制、覆盖层与截图编排。
- `AsyncPipeline`：媒体时钟、帧调度、字幕/OSD/控制条合成和呈现记账。

上传、绘制和呈现必须分开：

1. `upload_frame` 准备纹理；
2. `render` 绘制后备帧；
3. 截图/dump；
4. `swap` 或窗口 `SwapBuffers` 呈现。

任一步失败都必须向 Pipeline 返回失败，不能把黑屏或未提交的帧计为成功呈现。

## Vulkan 帧级流水

Vulkan 的视频上传、视频 pass、OSD/控制条与字幕覆盖层都追加到同一帧槽的
command buffer，`swap` 只提交一次并呈现。两个帧槽各用 fence 保护命令缓冲、
视频 staging 和覆盖层 staging，槽位复用前只等待对应 fence，不再按上传或
按覆盖层调用 `vkQueueWaitIdle`。截图会先提交完整帧并等待该帧 fence，再执行
独立回读；回读完成后才允许 present。

## 视频取景与覆盖层

三后端共用 `gpu_video_rect()` 计算适应、填充和拉伸几何。字幕坐标以解码帧为
输入，再映射到同一视频矩形；覆盖层仍使用 drawable 坐标。这样 letterbox/fill
不会导致字幕错位或落入黑边。

## 硬件解码传输

- D3D11VA→D3D11：同 API 纹理直采。
- CUDA→GL：CUDA/GL interop；失败时降级 pinned 或同步 DtoH。
- VAAPI→GL：DRM PRIME/EGLImage；不可用时同步 DtoH。
- CPU 帧：直接上传 YUV 纹理。

传输模式由渲染能力与解码后端协商，不在各后端重复实现选择策略。

## 色彩与 HDR

GL、D3D11 和 Vulkan 使用相同的 YUV→RGB、BT.2020→BT.709 与 PQ/HLG tone-map
口径。D3D11 可选择 HDR10 直通；Vulkan 当前对 HDR 源明确降级到 SDR。

## 资源与故障

纹理、PBO、交换链、命令缓冲和 fence 都由对应后端生命周期管理。上下文丢失、
设备移除或交换链重建失败必须记录明确原因；Vulkan 支持会话内设备重建，
D3D11/GL 的致命故障交由 Pipeline 终止本次会话。
