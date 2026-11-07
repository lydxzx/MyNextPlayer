#include "gpu_renderer.h"
#include "core/config/mnp_env.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// 【初始化 GPU 渲染器】
int gpu_renderer_init(GpuRenderer* renderer, const char* backend,
                      void* gl_host, int width, int height) {
    if (!renderer || !backend || !gl_host) {
        return -1;
    }
    
    memset(renderer, 0, sizeof(GpuRenderer));
    
    // 【切换逻辑】根据配置选择后端
    if (strcmp(backend, "gl") == 0 || strcmp(backend, "opengl") == 0) {
        renderer->api = gpu_api_create_gl();
        if (!renderer->api) {
            fprintf(stderr, "[Renderer] Failed to create OpenGL backend\n");
            return -1;
        }
    } else if (strcmp(backend, "d3d11") == 0 || strcmp(backend, "direct3d11") == 0) {
        // 【第9章 R 项 / P2b】解码与渲染同一个 API：不再需要跨 API 共享
        renderer->api = gpu_api_create_d3d11();
        if (!renderer->api) {
            fprintf(stderr, "[Renderer] D3D11 backend unavailable "
                            "(non-Windows, or device/shader setup failed)\n");
            return -1;
        }
    } else if (strcmp(backend, "vk") == 0 || strcmp(backend, "vulkan") == 0) {
        renderer->api = gpu_api_create_vk();
        if (!renderer->api) {
            fprintf(stderr, "[Renderer] Failed to create Vulkan backend\n");
            return -1;
        }
    } else {
        fprintf(stderr, "[Renderer] Unknown backend: %s (use 'gl' / 'd3d11' / 'vk')\n", backend);
        return -1;
    }
    
    printf("[Renderer] Using backend: %s\n", renderer->api->get_name());
    
    // 调用后端的 init 函数（gl_host = MnpGlHost*）
    int ret = renderer->api->init(renderer->api->priv, gl_host, width, height);
    if (ret != 0) {
        fprintf(stderr, "[Renderer] Backend initialization failed\n");
        renderer->api->destroy(renderer->api->priv);
        free(renderer->api);
        renderer->api = NULL;
        return -1;
    }
    
    renderer->initialized = 1;
    return 0;
}

// 【上传视频帧】
void gpu_renderer_upload_frame(GpuRenderer* renderer, const GpuVideoFrame* frame) {
    if (!renderer || !renderer->initialized || !renderer->api) {
        return;
    }
    
    renderer->api->upload_frame(renderer->api->priv, frame);
}

// 【渲染到屏幕】
void gpu_renderer_render(GpuRenderer* renderer, int x, int y, int w, int h) {
    if (!renderer || !renderer->initialized || !renderer->api) {
        return;
    }
    
    renderer->api->render(renderer->api->priv, x, y, w, h);
}

// 【OpenGL 字幕支持】渲染字幕到屏幕
void gpu_renderer_render_subtitles(GpuRenderer* renderer, void* ass_image_list) {
    if (!renderer || !renderer->initialized || !renderer->api) {
        return;
    }
    
    if (renderer->api->render_subtitles) {
        renderer->api->render_subtitles(renderer->api->priv, ass_image_list);
    }
}

// 【修复 2：设置暂停状态】
void gpu_renderer_set_paused(GpuRenderer* renderer, int paused) {
    if (!renderer || !renderer->initialized || !renderer->api) {
        return;
    }

    if (renderer->api->set_paused) {
        renderer->api->set_paused(renderer->api->priv, paused);
    }
}

// 【方案1：确保纹理配置】
void gpu_renderer_ensure_config(GpuRenderer* renderer, int w, int h, int two_plane, int ten_bit, int uv_swap) {
    if (!renderer || !renderer->initialized || !renderer->api || !renderer->api->ensure_config) {
        return;
    }

    renderer->api->ensure_config(renderer->api->priv, w, h, two_plane, ten_bit, uv_swap);
}

// 【方案1：获取视频平面纹理 ID】
void gpu_renderer_get_video_textures(GpuRenderer* renderer, unsigned int* y, unsigned int* uv,
                                     unsigned int* u, unsigned int* v) {
    if (!renderer || !renderer->initialized || !renderer->api || !renderer->api->get_video_textures) {
        if (y) *y = 0;
        if (uv) *uv = 0;
        if (u) *u = 0;
        if (v) *v = 0;
        return;
    }

    renderer->api->get_video_textures(renderer->api->priv, y, uv, u, v);
}

// 【P2.2：设置色彩空间/值域/传递函数】
void gpu_renderer_set_colorspace(GpuRenderer* renderer, int color_space, int color_range,
                                 int color_trc) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->set_colorspace) {
        return;
    }

    renderer->api->set_colorspace(renderer->api->priv, color_space, color_range, color_trc);
}

// 【P4.1：设置降分辨率除数（0=关 2=半分辨率）】
void gpu_renderer_set_render_scale(GpuRenderer* renderer, int divisor) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->set_render_scale) {
        return;
    }

    renderer->api->set_render_scale(renderer->api->priv, divisor);
}

// 【修改263】能力查询：槽为空 = 这个后端没实现（D3D11/Vulkan）
int gpu_renderer_render_scale_supported(GpuRenderer* renderer) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->render_scale_supported) {
        return 0;
    }
    return renderer->api->render_scale_supported(renderer->api->priv);
}

// 【P2.2：设置 tone mapping 源峰值】
void gpu_renderer_set_tonemap_peak(GpuRenderer* renderer, float peak) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->set_tonemap_peak) {
        return;
    }

    renderer->api->set_tonemap_peak(renderer->api->priv, peak);
}

// 【P3.1：设置窗口缩放模式】
void gpu_renderer_set_view_mode(GpuRenderer* renderer, int mode) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->set_view_mode) {
        return;
    }

    renderer->api->set_view_mode(renderer->api->priv, mode);
}

// 【P3.1：截图（PPM）】
int gpu_renderer_save_screenshot(GpuRenderer* renderer, const char* path, int w, int h) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->save_screenshot || !path) {
        return -1;
    }

    return renderer->api->save_screenshot(renderer->api->priv, path, w, h);
}

// 【蓝图 P 项：D3D11VA interop 零拷贝】（后端不支持时返回 -1，调用方降级）
// 【第9章 R 项 / P2b】同 API 直采：整帧（AVFrame*）交给后端，由后端自己从
// hw_frames_ctx 取设备与纹理切片。返回 0=已呈现；-1=该后端不支持或失败。
int gpu_renderer_present_hw_frame(GpuRenderer* renderer, void* av_frame) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->present_hw_frame) {
        return -1;
    }
    return renderer->api->present_hw_frame(renderer->api->priv, av_frame);
}

// 【R-P2b】后端自带呈现（D3D11 交换链）；后端没这一槽就什么都不做
void gpu_renderer_swap(GpuRenderer* renderer) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->swap) {
        return;
    }
    renderer->api->swap(renderer->api->priv);
}

int gpu_renderer_take_fault(GpuRenderer* renderer, char* buf, int buflen) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->take_fault || !renderer->api->priv) {
        return 0;
    }
    return renderer->api->take_fault(renderer->api->priv, buf, buflen);
}

// 【R-P3a】覆盖层位图（OSD/进度条/频谱）。后端没这一槽 ⇒ 什么都不做
void gpu_renderer_draw_rgba_layer(GpuRenderer* renderer, const unsigned char* rgba,
                                  int w, int h, float x, float y, float rw, float rh,
                                  int dirty, int slot) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->draw_rgba_layer) {
        return;
    }
    renderer->api->draw_rgba_layer(renderer->api->priv, rgba, w, h, x, y, rw, rh, dirty, slot);
}

// 渲染侧适配器名（管线"解码卡即渲染卡"校验要两端可比）；拿不到返回空串，**不给 NULL**
const char* gpu_renderer_adapter_name(GpuRenderer* renderer) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->adapter_name) {
        return "";
    }
    const char* s = renderer->api->adapter_name(renderer->api->priv);
    return s ? s : "";
}

int gpu_renderer_interop_present(GpuRenderer* renderer, void* d3d11_texture,
                                 int slice_index, int w, int h, int ten_bit) {
    if (!renderer || !renderer->initialized || !renderer->api ||
        !renderer->api->interop_present) {
        return -1;
    }

    return renderer->api->interop_present(renderer->api->priv, d3d11_texture,
                                          slice_index, w, h, ten_bit);
}

// 【清理资源】
void gpu_renderer_destroy(GpuRenderer* renderer) {
    if (!renderer || !renderer->api) {
        return;
    }
    
    if (renderer->initialized) {
        renderer->api->destroy(renderer->api->priv);
    }
    
    free(renderer->api);
    renderer->api = NULL;
    renderer->initialized = 0;
    
    const char* lv = mnp_env("MNP_LOG_LEVEL");
    const char* sd = mnp_env("MNP_SYNCDBG");
    if ((lv && lv[0]) || (sd && sd[0] && sd[0] != '0')) {
        if ((lv && lv[0] == 'd') || (sd && sd[0] && sd[0] != '0'))
            printf("[Renderer] Destroyed\n");
    }
}
