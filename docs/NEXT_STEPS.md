# 后续改造路线：Vulkan 零拷贝互操作与 Wayland 原生窗口

> 本文记录尚未落地的两项平台能力：**VK 后端零拷贝互操作** 与 **Linux Wayland 原生窗口**。
> 两项都依赖在本机当前开发环境之外的验证条件（见各节"验证前提"），因此先给出
> 已实测的能力证据、改动落点与验收口径，避免后续盲目开工。
>
> 相关背景：`docs/SWITCHES.md` 的渲染后端矩阵、`src/video/out/vk_renderer.c`、
> `src/platform/window_factory.cpp`、`src/platform/window_x11.cpp`。

## 1. VK 后端零拷贝互操作（D3D11VA → Vulkan 共享纹理）

### 现状

`vk` 渲染后端（仅 Windows，`--backend vk`）对任何 GPU 帧都**回读 CPU 再上传**
（`docs/SWITCHES.md` 渲染后端矩阵），硬解零拷贝只在 `gl`（WGL_NV_DX_interop2 /
D3D11 共享纹理）与 `d3d11`（同 API 直采）路径实现。`vk` 同时缺 HDR10 直通与
`MNP_SCALE`/`MNP_CHROMA`/`MNP_SHARP` 增强开关。

### 能力实测（2026-12-31，本机 `vulkan-1.dll`，2 个物理设备）

| 扩展 | NVIDIA GTX 1050（device 0） | Intel HD 630（device 1） |
|---|---|---|
| `VK_KHR_external_memory` / `_win32` | 有 | 有 |
| `VK_KHR_dedicated_allocation` | 有 | 有 |
| `VK_KHR_win32_keyed_mutex` | 有 | 有 |
| `VK_KHR_external_semaphore_win32` | 有 | 有 |
| `VK_KHR_sampler_ycbcr_conversion` | 有 | **无** |
| `VK_KHR_video_decode_queue/h264/h265` | 有 | 无 |
| `VK_KHR_swapchain` / `VK_KHR_timeline_semaphore` | 有 | 有 |

结论：Windows 上「D3D11VA 解出的 NV12/P010 D3D11 纹理 → Vulkan 导入采样」在
NVIDIA 设备上所需扩展齐备（含 NV12 的 `sampler_ycbcr_conversion`）；Intel 核显缺
ycbcr 扩展，需要"平面视图 + 普通采样"路径或回退 CPU 上传。Linux 侧未实测
（无 Linux/VK 环境；`VK_KHR_external_memory_fd` 等扩展须在目标机确认）。

### 改造落点（按依赖顺序）

1. **设备扩展协商**（`src/video/out/vk_init.c`）：实例/设备创建时探测并启用
   `VK_KHR_external_memory_win32`、`VK_KHR_dedicated_allocation`、
   `VK_KHR_win32_keyed_mutex`、`VK_KHR_sampler_ycbcr_conversion`（缺任一则不解锁该路径）。
2. **共享纹理导入**（`vk_renderer.c` + `d3d11_interop` 复用）：D3D11 侧创建
   `D3D11_RESOURCE_MISC_SHARED`（或 `SHARED_NTHANDLE`）纹理，Vulkan 侧用
   `VkImportMemoryWin32HandleInfoKHR` + `VkMemoryDedicatedAllocateInfo` 创建
   `VkImage`（`VK_IMAGE_TILING_OPTIMAL`），按 NV12 两平面/`sampler_ycbcr_conversion`
   或 R8/R8G8 平面描述符采样；同步用 keyed mutex 或 external semaphore。
3. **管线接缝**：`AsyncPipeline` 的硬解传输模式当前有「零拷贝槽 / CPU 回读」两态
   （见 `hw_decoder_factory.cpp` 的协商结果）；VK 后端需要注册
   `interop_present` 等价槽并让 `DecodePredictor`/`hwdec.same_adapter` 判定识别 VK 设备名。
4. **回退策略**：扩展缺失/导入失败必须**确定性回退**到现有 CPU 回读路径并打一行
   `[VK]` 告警（与 `MNP_VK_RECOVER` 同风格），不得静默降级。

### 验证前提与门禁

- 需要真实 GPU + `--backend vk --hwdec d3d11va` 桌面会话：像素比色（NV12/P010 与
  d3d11 后端对照）、零拷贝计数（`[Renderer]`/`[Decoder]` 路径标签）、`test_vkprobe`。
- 本机当前桌面会话无法把测试窗口置前（`WindowFromPoint` 非目标窗口），只能做
  离线单测与静态验证；像素级门禁须在有交互桌面的环境执行。

## 2. Linux Wayland 原生窗口

### 现状

`src/platform/window_factory.cpp` 在 Linux 仅编译 X11 原生窗口（`MNP_HAVE_X11`）与
SDL 兜底（`MNP_WINDOW=sdl`）；无 Wayland 原生实现。SDL 后端在 Wayland 合成器下
可通过 `SDL_VIDEODRIVER=wayland` 运行，但输入坐标/尺寸事件与 HiDPI 行为依赖
SDL 版本。

### 前置条件（本机不具备，需在 Linux 开发机/chroot 完成）

- 编译期依赖：`wayland-client`、`wayland-egl`、`wayland-protocols`（`xdg-shell`）、
  可选 `libdecor`（窗口边框）；CMake 检测（`find_package(PkgConfig)` + `pkg_check_modules`），
  缺失时该后端不编入、`resolveWindowFlavor` 继续回落 SDL。
- 运行期：Wayland 合成器（wlroots/GNOME/KDE）、EGL（`eglGetPlatformDisplay` +
  `EGL_PLATFORM_WAYLAND_KHR`）或 Vulkan WSI 表面。

### 改造落点

1. `src/platform/window_wayland.cpp`（新）：`IWindowSystem` 实现 —— `wl_display_connect`、
   `xdg_wm_base` 表面、`wl_egl_window`、`wl_seat` 指针/键盘（`xkbcommon` 键码映射到
   现有 `MnpKey` 表，可复用 `key_map.h` 语义）、`wl_data_device` 拖放（对齐 XDND）。
2. `window_factory.cpp`：`WAYLAND_DISPLAY` 存在且编译期支持时优先 Wayland，否则 X11，
   再否则 SDL；日志沿用 `window.backend.*` 事件。
3. `window_common.h` 的 `mnpX11CanRenderCjk` 等价物：Wayland 无 Xft，引导窗文案需
   退化英文或走 GDI/位图方案（与 SDL 分支同口径）。
4. 光标隐藏/全屏/缩放（`setHdrMetadata` 可选）按 X11 实现对齐；HiDPI 用
   `wl_surface.enter` 的 `wl_output.scale` 维护 `window_logical_*`。

### 验收口径

- Linux 构建（`MNP_BUILD_TESTS=ON`）全量 ctest 与 `bench/ci_gate.sh` 回归；
- Wayland 会话下：播放/暂停/seek/控制栏拖拽/列表面板/拖放/全屏/分辨率与 DPI 变化；
- 与 X11/SDL 三后端像素比色门禁一致（同一片源同一帧）。
