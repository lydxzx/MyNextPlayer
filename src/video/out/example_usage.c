// 【GPU 渲染器使用示例】
// 展示如何在 main.cpp 中集成 GPU 渲染后端

#include "video/out/gpu_renderer.h"
#include <SDL2/SDL.h>
#include <stdio.h>

int main_with_gpu() {
    // 1. 初始化 SDL
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        return -1;
    }
    
    // 2. 创建窗口
    SDL_Window* window = SDL_CreateWindow("GPU Renderer Test",
                                          SDL_WINDOWPOS_CENTERED,
                                          SDL_WINDOWPOS_CENTERED,
                                          1920, 1080,
                                          SDL_WINDOW_SHOWN | SDL_WINDOW_OPENGL);
    if (!window) {
        SDL_Quit();
        return -1;
    }
    
    // 3. 【切换逻辑】从配置文件或命令行参数读取后端选择
    const char* backend = "gl";  // 默认使用 OpenGL
    // 可以从配置文件读取：backend = config_get("vo_backend");
    // 或者从命令行参数：if (argc > 1) backend = argv[1];
    
    // 4. 初始化 GPU 渲染器
    GpuRenderer gpu_renderer;
    if (gpu_renderer_init(&gpu_renderer, backend, window, 1920, 1080) != 0) {
        fprintf(stderr, "Failed to initialize GPU renderer\n");
        SDL_DestroyWindow(window);
        SDL_Quit();
        return -1;
    }
    
    printf("GPU Renderer initialized with backend: %s\n", 
           gpu_renderer.api->get_name());
    
    // 5. 主循环
    int running = 1;
    SDL_Event event;
    
    while (running) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                running = 0;
            }
        }
        
        // 6. 模拟视频帧数据（实际应该从解码器获取）
        GpuVideoFrame frame;
        // frame.planes[0] = ... // Y 平面
        // frame.planes[1] = ... // U 平面
        // frame.planes[2] = ... // V 平面
        // frame.stride[0] = ...
        // frame.stride[1] = ...
        // frame.stride[2] = ...
        // frame.width = 1920;
        // frame.height = 1080;
        // frame.format = AV_PIX_FMT_YUV420P;
        
        // 7. 上传并渲染
        // gpu_renderer_upload_frame(&gpu_renderer, &frame);
        // gpu_renderer_render(&gpu_renderer, 0, 0, 1920, 1080);
        
        SDL_Delay(16);  // ~60 FPS
    }
    
    // 8. 清理资源
    gpu_renderer_destroy(&gpu_renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    
    return 0;
}

/*
【架构说明】

1. 抽象接口层（gpu_api.h）
   - 定义了统一的函数指针结构体 GpuApi
   - 完全不依赖 OpenGL 或 Vulkan 头文件
   
2. 插件实现层
   - gl_renderer.c: 只包含 <GL/gl.h>
   - vk_renderer.c: 只包含 <vulkan/vulkan.h>
   - 两者互不干扰，各自实现 gpu_api.h 的接口
   
3. 管理层（gpu_renderer.c）
   - 根据配置字符串选择后端
   - 封装了工厂函数的调用
   
4. 应用层（main.cpp）
   - 只需要知道 GpuRenderer 和 gpu_renderer_* 函数
   - 完全不知道底下是 OpenGL 还是 Vulkan
   
【严禁事项】
- ❌ 严禁在 main.cpp 里写 if (opengl) ... else if (vulkan)
- ❌ 严禁在 gl_renderer.c 里包含 vulkan.h
- ❌ 严禁在 vk_renderer.c 里包含 gl.h
- ❌ 严禁在渲染代码里处理窗口创建（交给 SDL）
- ❌ 严禁 OSD 代码侵入视频渲染（OSD 必须画在之上）
*/
