# GPU 渲染后端架构说明

## 📋 架构概述

本项目实现了**双 GPU 后端支持**（OpenGL + Vulkan），采用**接口+插件**模式，确保代码隔离和可扩展性。

---

## 🏗️ 核心架构

### 1. 抽象接口层 (`src/video/out/gpu_api.h`)

**职责**：定义统一的"遥控器"接口

```c
typedef struct {
    int (*init)(void* ctx, SDL_Window* window, int width, int height);
    void (*upload_frame)(void* ctx, const GpuVideoFrame* frame);
    void (*render)(void* ctx, int x, int y, int w, int h);
    void (*destroy)(void* ctx);
    const char* (*get_name)(void);
    void* priv;
} GpuApi;
```

**关键特性**：
- ✅ **零依赖**：不包含任何 OpenGL 或 Vulkan 头文件
- ✅ **纯 C 接口**：函数指针结构体
- ✅ **前向声明**：使用 `typedef struct SDL_Window SDL_Window` 避免暴露实现细节

---

### 2. 插件实现层

#### OpenGL 后端 (`src/video/out/gl_renderer.c`)

**职责**：实现 OpenGL 渲染逻辑

**包含的头文件**：
```c
#include <GL/gl.h>          // ✅ 只包含 OpenGL
#include <SDL2/SDL_opengl.h>
```

**严禁事项**：
- ❌ 严禁包含 `<vulkan/vulkan.h>`
- ❌ 严禁处理窗口创建（交给 SDL）

**核心功能**：
- YUV 纹理创建（3 个独立纹理：Y、U、V）
- GLSL 着色器编译（YUV→RGB 转换）
- 纹理上传与渲染

---

#### Vulkan 后端 (`src/video/out/vk_renderer.c`)

**职责**：实现 Vulkan 渲染逻辑

**包含的头文件**：
```c
#include <vulkan/vulkan.h>  // ✅ 只包含 Vulkan
#include <SDL2/SDL_vulkan.h>
```

**严禁事项**：
- ❌ 严禁包含 `<GL/gl.h>`
- ❌ 严禁处理窗口创建（交给 SDL）

**核心功能**（TODO）：
- Vulkan 实例与设备初始化
- 交换链创建
- YUV 纹理上传（staging buffer）
- 渲染管线与命令缓冲

---

### 3. 管理层 (`src/video/out/gpu_renderer.c`)

**职责**：根据配置选择后端，封装工厂函数

**切换逻辑**：
```c
if (strcmp(backend, "gl") == 0) {
    renderer->api = gpu_api_create_gl();
} else if (strcmp(backend, "vk") == 0) {
    renderer->api = gpu_api_create_vk();
}
```

**关键特性**：
- ✅ **单一入口**：所有后端选择逻辑集中在此
- ✅ **错误处理**：初始化失败时自动清理资源
- ✅ **统一接口**：调用者只需知道 `gpu_renderer_*` 函数

---

### 4. 应用层 (`src/main.cpp`)

**使用示例**：
```cpp
// 1. 从配置文件读取后端选择
const char* backend = config_get("vo_backend");  // "gl" 或 "vk"

// 2. 初始化 GPU 渲染器
GpuRenderer gpu_renderer;
gpu_renderer_init(&gpu_renderer, backend, window, width, height);

// 3. 主循环中上传并渲染
gpu_renderer_upload_frame(&gpu_renderer, &frame);
gpu_renderer_render(&gpu_renderer, 0, 0, width, height);

// 4. 清理资源
gpu_renderer_destroy(&gpu_renderer);
```

**严禁事项**：
- ❌ 严禁写 `if (opengl) ... else if (vulkan) ...`
- ❌ 严禁直接调用 `gpu_api_create_gl()` 或 `gpu_api_create_vk()`

---

## 🔒 架构约束（死命令）

### 1. 头文件隔离

| 文件 | 允许包含 | 严禁包含 |
|------|---------|---------|
| `gpu_api.h` | `<stddef.h>`, `<stdint.h>` | `<GL/gl.h>`, `<vulkan/vulkan.h>` |
| `gl_renderer.c` | `<GL/gl.h>` | `<vulkan/vulkan.h>` |
| `vk_renderer.c` | `<vulkan/vulkan.h>` | `<GL/gl.h>` |
| `gpu_renderer.c` | `"gpu_api.h"` | 无限制（但不应包含图形 API） |

### 2. 职责分离

- **窗口创建**：交给 SDL（`SDL_CreateWindow`）
- **视频渲染**：交给 GPU 后端（`gpu_renderer_render`）
- **OSD 渲染**：画在 GPU 渲染之上（不能侵入视频渲染代码）

### 3. 内存管理

- **工厂函数创建的实例**：调用者负责 `free()`
- **私有数据（priv）**：由后端的 `destroy()` 函数负责释放

---

## 📊 文件清单

```
src/video/out/
├── gpu_api.h              # 抽象接口定义（56 行）
├── gpu_renderer.h         # 管理层头文件（37 行）
├── gpu_renderer.c         # 管理层实现（83 行）
├── gl_renderer.c          # OpenGL 后端（224 行）
├── vk_renderer.c          # Vulkan 后端（168 行，部分 TODO）
└── example_usage.c        # 使用示例（107 行）
```

---

## 🚀 下一步工作

### Vulkan 后端完善（TODO）

当前 `vk_renderer.c` 只实现了基础框架，需要补充：

1. **物理设备选择**：选择支持图形队列的设备
2. **交换链创建**：`vkCreateSwapchainKHR`
3. **YUV 纹理上传**：
   - 创建 staging buffer
   - 复制到 device local memory
   - 绑定到 shader resource
4. **渲染管线**：
   - 顶点着色器 + 片元着色器（GLSL → SPIR-V）
   - 管线布局与描述符集
5. **命令缓冲录制**：
   - `vkBeginCommandBuffer`
   - `vkCmdDraw`
   - `vkEndCommandBuffer`

### 集成到 Pipeline

需要在 `Pipeline` 类中添加 GPU 渲染器支持：

```cpp
class Pipeline {
private:
    GpuRenderer gpu_renderer_;  // GPU 渲染器
    
public:
    bool init(const std::string& vo_backend = "gl");
    void renderFrame(const VideoFrame& frame);
};
```

---

## 🎯 架构优势

1. **可扩展性**：新增后端（如 Metal、Direct3D）只需实现 `gpu_api.h` 接口
2. **代码隔离**：OpenGL 和 Vulkan 代码完全独立，互不干扰
3. **运行时切换**：通过配置文件或命令行参数动态选择后端
4. **易于测试**：可以单独测试每个后端，不影响其他模块
5. **符合 SRP**：每个文件职责单一，没有混杂逻辑

---

## ⚠️ 注意事项

1. **Vulkan 依赖是可选的**：如果系统没有 Vulkan SDK，只会编译 OpenGL 后端
2. **OpenGL 版本要求**：需要 OpenGL 3.3+（用于 GLSL 330）
3. **性能对比**：
   - OpenGL：成熟稳定，兼容性好
   - Vulkan：更低 CPU 占用，更高性能（但实现复杂）
4. **调试难度**：Vulkan 的错误检查比 OpenGL 严格得多
