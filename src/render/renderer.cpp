#include "renderer.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "util/mnp_home.h"   // mnp_temp_dir()：帧转储临时目录的唯一入口

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>            // gpuPathActive() 里的 strcmp
#include "pipeline/startup_probe.h"  // 【启动分段计时】
#include "render/gl_overlay.h"       // 覆盖层/探测入口的声明收在一处
#include "render/render_backend.h"   // "哪个后端在合成"的唯一判据
#include "render/color_map.h"        // AVFrame 色彩标记 → MNP_CSP/RANGE/TRC 纯映射
#ifdef _WIN32
#include "video/out/win_vsync_trace.h"   // GL/Vulkan 的 [MNPPRES] 与 [MNPVBLK]
#endif

#include <iostream>
#include <vector>
#include <cstdint>  // intptr_t（D3D11 slice 序号擦除）

#ifndef _WIN32
#include <sys/stat.h>   // chmod：帧转储只给属主读写
#include <dlfcn.h>      // GLX 上下文判定（libGL.so.1）
#endif

extern "C" {
    #include <libavutil/pixdesc.h>
    #include <libavutil/frame.h>
    #include <libavutil/hwcontext.h>
    #include <libswscale/swscale.h>
    #include <SDL2/SDL_opengl.h>
}

#include "../core/decoder/cuda_gfx.h"
#include "platform/key_map.h"   // SW 兜底 SDL keysym → MnpKey 同表翻译
#ifndef _WIN32
#include "../video/out/vaapi_egl.h"   // 【VAAPI 零拷贝】DRM_PRIME → EGLImage → GL 纹理
#endif

namespace jishi { namespace render {

// 色彩标记纯映射已抽到 render/color_map.h（mapColorSpace/mapColorRange/mapColorTRC），
// 供逻辑单测直含；本文件各帧上传点按原名调用。

// 逐帧重复的错误限流（AGENTS 规则 4/7）：同一失败首 3 条照发，其后每 30s
// 发一条带 suppressed=N 的摘要（sws 建失败会按帧重试）。
struct FrameErrGate {
    int shown = 0, sup = 0;
    unsigned long long last_ms = 0;
    // 返回 true=本条要发；*sup_out 为该条要带的 suppressed 计数（首 3 条恒 0）。
    bool pass(int* sup_out) {
        const unsigned long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (shown < 3) {
            ++shown;
            last_ms = now;
            *sup_out = 0;
            return true;
        }
        if (now - last_ms >= 30000) {
            last_ms = now;
            *sup_out = sup;
            sup = 0;
            return true;
        }
        ++sup;
        *sup_out = -1;
        return false;
    }
};

Renderer::Renderer() {
    // 8bit 三平面直传默认关：保持旧 U/V 交错 NV12 路径，
    // 不擅自改默认；MNP_8BIT_3PLANE=1 才启用三平面直传（A/B 数据见
    // OPTIMIZATION_RECORD）。
    const char* e8 = mnp_env("MNP_8BIT_3PLANE");
    yuv8_3plane_ = (e8 && e8[0] && e8[0] != '0');
    MNP_LOGD_ERR("Renderer", "upload.8bit_path mode=%s",
                 yuv8_3plane_ ? "direct_3plane_MNP_8BIT_3PLANE_1"
                              : "interleaved_nv12_default");

    // 【反证钩子】渲染失败注入：让 render() 对每一帧都回报"没上屏"，
    // 用来证明呈现计数与"0 帧呈现"判据能判负。默认关，零行为变化。
    const char* irf = mnp_env("MNP_INJECT_RENDER_FAIL");
    inject_render_fail_ = irf && irf[0] && strcmp(irf, "0") != 0;
}

Renderer::~Renderer() {
    cleanup();
}

bool Renderer::init(int width, int height, const char* title) {
    width_ = width;
    height_ = height;

    // 检查是否使用 GPU 渲染（通过环境变量；先于建窗——桌面尺寸来源不同）
    // 判据收进 include/render/render_backend.h（同一句话原来抄了四份且互不一致）
    const bool want_gl = jishi::render::renderBackendIsGl();
    // D3D11 后端 = 解码与渲染同一个 API。它同样是"GPU 合成路径"
    //（要原生窗口、要自己 present、不吃 SDL），所以复用 use_gpu_ 这条支路，
    // 只把"要不要建 WGL 上下文"和"帧交给谁"两件事分开。
    use_d3d11_ = jishi::render::renderBackendIsD3D11();
    // Vulkan 与 D3D11 同形：原生窗口、自己 present、不吃 SDL/GL 上下文。
    use_vk_ = jishi::render::renderBackendIsVk();
    use_gpu_ = want_gl || use_d3d11_ || use_vk_;
    const char* backend_env = jishi::render::renderBackendEnv();
    MNP_LOGD_OUT("Diag", "Renderer init: backend_env=%s, use_gpu_=%d",
                 backend_env ? backend_env : "NULL", use_gpu_);

    // GL 模式：窗口+GL 上下文由窗口系统创建（MNP_WINDOW=native|sdl）
    if (use_gpu_) {
        ws_.reset(jishi::platform::createWindowSystem());
        if (!ws_) {
            MNP_LOGE_ERR("Renderer", "window.system_unavailable");
            return false;
        }
        MNP_LOGD_OUT("Renderer", "window backend: %s (MNP_WINDOW=%s)", ws_->name(),
                     mnp_env("MNP_WINDOW") ? mnp_env("MNP_WINDOW") : "(default)");
    }

    // 计算实际窗口尺寸：不超过桌面可用区域（例如 4K 视频在 1080p 屏幕上
    // 若按原始分辨率建窗，窗口会超出屏幕，标题栏按钮跑到屏幕外）。
    // 保持视频宽高比，等比缩放到桌面约 90% 以内；小视频不受影响。
    int desk_w = 0, desk_h = 0;
    if (use_gpu_ && ws_) {
        desk_w = ws_->desktopWidth();
        desk_h = ws_->desktopHeight();
    } else {
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
            desk_w = dm.w;
            desk_h = dm.h;
        }
    }
    int win_w = width;
    int win_h = height;
    if (desk_w > 0 && desk_h > 0) {
        float max_w = desk_w * 0.9f;
        float max_h = desk_h * 0.9f;
        if (width > max_w || height > max_h) {
            float scale = max_w / (float)width;
            float sy = max_h / (float)height;
            if (sy < scale) scale = sy;
            win_w = ((int)(width * scale)) & ~1;   // 取偶数，避免奇数尺寸
            win_h = ((int)(height * scale)) & ~1;
        }
    }

    // 【门禁确定性】MNP_FIXED_WINDOW：像素 dump 类门禁（MNP_DUMP_FRAME）依赖
    // "窗口 framebuffer 尺寸 = --width/--height"。带 SDL_WINDOW_RESIZABLE 的
    // 窗口在 Wayland/WSLg 下可能被合成器或桌面侧操作一次性改大（实测连跑中
    // 960x540 窗口被最大化成 1908x987：帧 1-5 viewport 正常、帧 40 dump 已
    // 变大，全程无任何代码内 resize——p2.5c 飘红根因）。设 MNP_FIXED_WINDOW=1
    // 时创建不带 RESIZABLE 的窗口：合成器/用户都无法改变 drawable 尺寸，
    // dump 尺寸恒定；门禁内不传该变量则行为不变。
    const char* fixed_env = mnp_env("MNP_FIXED_WINDOW");
    bool fixed_window = fixed_env && fixed_env[0] && strcmp(fixed_env, "0") != 0;

    if (use_gpu_) {
        // 【OpenGL 模式】窗口系统建窗 + 宿主包 → GPU 渲染器
        jishi::platform::WindowConfig wcfg;
        wcfg.width = win_w;
        wcfg.height = win_h;
        wcfg.title = title;
        wcfg.resizable = !fixed_window;
        wcfg.gl = !(use_d3d11_ || use_vk_);   // D3D11/Vulkan 路径不需要、也不该有 WGL 上下文
        // 默认延迟显示窗口：首帧合成并 swap 后才揭示，用户看到的第一个
        // 画面即视频本身，不再有任何空白阶段（真机实测该阶段 1.2~1.4s）。
        // 三个关闭开关，都是为了保住既有可测性而不是功能需要：
        //   MNP_EARLY_WINDOW=1  显式要求早显示
        //   MNP_FIXED_WINDOW=1  像素 dump 类门禁的既有条件
        //   MNP_DUMP_FRAME=N    帧转储本身——dump 可能取在第 1 帧，早于揭示动作，
        //                       不能依赖"窗口已显示"；21 个 dump 门禁里有 1 个
        //                       （verify_p2.1_interop_color.sh）不设 FIXED_WINDOW，
        //                       故这里按 DUMP_FRAME 一并兜住，避免逐个审计漏项。
        const char* early_env = mnp_env("MNP_EARLY_WINDOW");
        bool early_window = early_env && early_env[0] && strcmp(early_env, "0") != 0;
        const char* dump_env = mnp_env("MNP_DUMP_FRAME");
        // MNP_DUMP_PTS 是同一套 dump 机制的另一种取帧口径（按媒体时间），
        // 一样要求"别等首帧才揭示"——漏了它，pts 模式可能永远等不到揭示后的帧。
        const char* pts_env = mnp_env("MNP_DUMP_PTS");
        bool dumping = (dump_env && dump_env[0]) || (pts_env && pts_env[0]);
        wcfg.deferShow = !early_window && !fixed_window && !dumping;
        if (!ws_->createWindow(wcfg)) {
            MNP_LOGE_ERR("ERROR", "window.create_failed backend=%s", ws_->name());
            return false;
        }
        if (wcfg.deferShow) {
            win_revealed_ = false;   // 等管线首帧后 revealWindow()
        }

        MNP_LOGD_OUT("Diag", "OpenGL window created (%s), title=%s, window=%dx%d, video=%dx%d, fixed=%d",
                     ws_->name(), title, win_w, win_h, width, height, (int)fixed_window);

        memset(&gl_host_, 0, sizeof(gl_host_));   // 后端没填的槽位必须是 0，不是垃圾值
        ws_->fillGlHost(&gl_host_);
        gl_thread_ = std::this_thread::get_id();   // createWindow 已把上下文绑在本线程

        // 初始化 GPU 渲染器（gl_host = MnpGlHost*，swap/interval/drawable 由宿主提供）
        memset(&gpu_renderer_, 0, sizeof(gpu_renderer_));
        if (gpu_renderer_init(&gpu_renderer_,
                              use_d3d11_ ? "d3d11" : (use_vk_ ? "vk" : "gl"),
                              &gl_host_, width, height) != 0) {
            // 失败原因单独留一个比特：调用方据此决定"换个后端重开一次"，
            // 而不是把它和"这个文件坏了"混成同一种失败。
            renderer_init_failed_ = true;
            return false;
        }
    } else {
        // 【软件模式】创建 SDL 渲染器
        Uint32 sw_flags = SDL_WINDOW_SHOWN;
        if (!fixed_window) sw_flags |= SDL_WINDOW_RESIZABLE;
        window_ = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   win_w, win_h, sw_flags);
        if (!window_) {
            return false;
        }
        
        // 创建渲染器
        sdl_renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
        if (!sdl_renderer_) {
            return false;
        }
        
        // 设置逻辑渲染尺寸（保持宽高比，自动缩放）
        int ret = SDL_RenderSetLogicalSize(sdl_renderer_, width, height);
        if (ret != 0) {
            // Failed to set logical size
        }
        
        // 创建纹理（使用 BGR24 格式匹配 FFmpeg 输出）
        texture_ = SDL_CreateTexture(sdl_renderer_, SDL_PIXELFORMAT_BGR24,
                                     SDL_TEXTUREACCESS_STREAMING, width, height);
        if (!texture_) {
            return false;
        }
        
        // 分配 RGB 缓冲区（先转 size_t 再相乘，避免 width*height*3 的 int 溢出）
        rgb_buffer_ = new uint8_t[(size_t)width * (size_t)height * 3u];
        
        // 创建缩放上下文（YUV -> BGR）
        sws_ctx_ = sws_getContext(width, height, AV_PIX_FMT_YUV420P,
                                  width, height, AV_PIX_FMT_BGR24,
                                  SWS_BILINEAR, nullptr, nullptr, nullptr);
    }
    
    return true;
}

// GL 上下文跟随线程：渲染循环不保证跑在创建上下文的那条线程上
// （单测 std::thread 起 start()、Qt/宿主嵌入用外部上下文）。三后端的
// makeCurrent() 此前无人调用，Windows 下第一个待懒解析的 GL 入口点会经
// wglGetProcAddress 解成 NULL 再被调用 → SEGFAULT；Linux 只是画不出东西。
// 线程号相同则一个 bool 比较了事，逐帧成本可忽略。
void Renderer::ensureGlCurrent() {
    if (!use_gpu_ || !ws_) {
        return;
    }
    if (std::this_thread::get_id() == gl_thread_) {
        return;
    }
    ws_->makeCurrent();
    gl_thread_ = std::this_thread::get_id();
}

// ─────────────────────────────────────────────────────
// 覆盖层与探测入口：从调度层搬进来
//
// 搬动原则：**一行都不改语义**——原来 async_pipeline.cpp 怎么写，这里就怎么写，
// 差别只有 `renderer_.getWidth()/getHeight()` 换成了成员 `width_/height_`。
// 外层门控仍是 `getenv("RENDER_BACKEND")=="gl"`（`gpuPathActive()`），内层仍是
// `getGpuRenderer()!=nullptr`（= `use_gpu_`）与 api/priv 守卫，两者不能合并成
// 一个判断：调度层的软解分支选择依赖外层那句的原语义。
// ─────────────────────────────────────────────────────
bool Renderer::gpuPathActive() const {
    // 判据收进 render_backend.h：d3d11 也算 GPU 合成路径。为什么必须一起算：
    // 调度层拿它选 GL 分支还是 SDL 分支，若 d3d11 下判 false，暂停/单次合成会去摸
    // getSdlRenderer()（原生窗口模式下是 null）⇒ 崩在一条根本没启用的路径上。
    return jishi::render::gpuComposeActive();
}

std::string Renderer::gpuRendererName() const {
    // 改走 vtable：GL 后端给 GL_RENDERER，D3D11 后端给 IDXGIAdapter1 描述。
    // "解码卡即渲染卡"要求两端可比，不能只有 GL 一条路有名字。
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    const char* s = gpu_renderer_adapter_name(const_cast<GpuRenderer*>(gr));
    return (s && *s) ? std::string(s) : std::string();
}

bool Renderer::gpuOverlayTargetReady() const {
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    return gr && gr->api && gr->api->priv;
}

double Renderer::gpuVideoPassMs() {
    // 原来这一行是 `gl_get_video_pass_ms(gr->api->priv)`——不分后端，而 d3d11 的
    // priv 是 D3D11Backend ⇒ 拿 GL 的结构体读另一个结构体。它当时返回的 0.0 不是
    // "量出来 0ms"，是"那个偏移上恰好是零"；换一份字段顺序就会读出一个像样的假数字，
    // 而那比 0 危险得多（触发口径会拿它做除法）。现在走接口槽，槽为空即"没这能力"。
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!gr || !gr->api || !gr->api->priv || !gr->api->video_pass_ms) return -1.0;
    return gr->api->video_pass_ms(gr->api->priv);
}

double Renderer::gpuVsyncNs() {
    // 同一个三态规矩：槽不在 ⇒ -1（没这能力），槽在但返回 0 ⇒
    // 这次没问到（DWM 没给 rateRefresh）。两者都不能被调用方读成"栅格是 0"。
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!gr || !gr->api || !gr->api->priv || !gr->api->vsync_ns) return -1.0;
    return (double)gr->api->vsync_ns(gr->api->priv);
}

void Renderer::setOverlayPausedFlag(bool paused) {
    if (!gpuPathActive()) return;
    GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (gr) gpu_renderer_set_paused(gr, paused ? 1 : 0);
}

bool Renderer::drawSubtitles(void* ass_images) {
    if (!gpuPathActive()) return false;
    GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!gr || !ass_images) return false;
    gpu_renderer_render_subtitles(gr, ass_images);
    return true;
}

bool Renderer::drawOsd(unsigned char* bitmap, int bitmap_w, int bitmap_h, bool dirty) {
    if (!gpuPathActive()) return false;
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!bitmap || bitmap_w <= 0 || bitmap_h <= 0) return false;
    if (!gr || !gr->api || !gr->api->priv) return false;
    // 【性能对打】位图未变则跳过纹理重新上传；覆盖层合成走统一 C 接口（GL 分派到既有实现体）
    gpu_renderer_draw_overlay_layer(&gpu_renderer_, 0, bitmap, bitmap_w, bitmap_h,
                                   width_, height_, dirty ? 1 : 0);
    return true;
}

bool Renderer::drawProgress(unsigned char* bitmap, int bitmap_w, int bitmap_h, bool dirty) {
    if (!gpuPathActive()) return false;
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!bitmap || bitmap_w <= 0 || bitmap_h <= 0) return false;
    if (!gr || !gr->api || !gr->api->priv) return false;
    // 覆盖层合成走统一 C 接口（进度条槽位，脏区语义同上）
    gpu_renderer_draw_overlay_layer(&gpu_renderer_, 1, bitmap, bitmap_w, bitmap_h,
                                   width_, height_, dirty ? 1 : 0);
    return true;
}

bool Renderer::drawSpectrum(unsigned char* bitmap, int bitmap_w, int bitmap_h) {
    if (!gpuPathActive()) return false;
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!bitmap || bitmap_w <= 0 || bitmap_h <= 0) return false;
    if (!gr || !gr->api || !gr->api->priv) return false;
    // 频谱槽位：既有实现体每帧重传位图，dirty 恒 1（与搬之前一致）
    gpu_renderer_draw_overlay_layer(&gpu_renderer_, 2, bitmap, bitmap_w, bitmap_h,
                                   width_, height_, 1);
    return true;
}

bool Renderer::drawBitmapSubtitles(unsigned char* rgba, int bitmap_w, int bitmap_h,
                                   bool dirty) {
    if (!gpuPathActive()) return false;
    const GpuRenderer* gr = use_gpu_ ? &gpu_renderer_ : nullptr;
    if (!rgba || bitmap_w <= 0 || bitmap_h <= 0) return false;
    if (!gr || !gr->api || !gr->api->priv) return false;
    // 位图字幕层走覆盖层 slot 3（GL/D3D11/VK 三后端均已接入：全屏 RGBA）
    gpu_renderer_draw_overlay_layer(&gpu_renderer_, 3, rgba, bitmap_w, bitmap_h,
                                   width_, height_, dirty ? 1 : 0);
    return true;
}

Renderer::InteropHealth& Renderer::healthForEvent(const char* event) {
    const char* e = event ? event : "";
    if (std::strcmp(e, "cuda.interop") == 0) return cuda_health_;
    if (std::strcmp(e, "vaapi.egl") == 0) return vaapi_health_;
    if (std::strcmp(e, "d3d11.interop") == 0) return d3d11_health_;
    if (std::strcmp(e, "d3d11.direct") == 0) return direct_health_;
    return generic_health_;
}

bool Renderer::interopBrokenForFormat(int av_pix_format) const {
    if (av_pix_format == AV_PIX_FMT_CUDA) return cuda_health_.broke;
    if (av_pix_format == AV_PIX_FMT_VAAPI) return vaapi_health_.broke;
    if (av_pix_format == AV_PIX_FMT_D3D11 ||
        av_pix_format == AV_PIX_FMT_D3D11VA_VLD) {
        // D3D11 直采后端只走 direct_health_；GL 后端的 D3D11 帧只走 WGL interop。
        // 两套路径互斥，破裂标志也各管各的，避免未用路径的破裂连带触发 CPU 回读。
        return use_d3d11_ ? direct_health_.broke : d3d11_health_.broke;
    }
    return false;
}

void Renderer::noteInteropSuccess(const char* event) {
    healthForEvent(event).streak = 0;
}

// 各后端/路径独立计数：一次瞬时失败不永久降级；连续 3 次才判本路径破裂。
bool Renderer::noteInteropFailure(const char* event, const char* reason) {
    InteropHealth& h = healthForEvent(event);
    if (h.broke) return true;
    ++h.streak;
    const char* why = (reason && *reason) ? reason : "unknown";
    if (h.streak >= 3) {
        h.broke = true;
        MNP_LOGW_ERR("GL", "%s state=broken reason=%s retries=%d limit=3 "
                     "action=sync_cpu", event, why, h.streak);
        return true;
    }
    MNP_LOGW_ERR("GL", "%s state=retry reason=%s retry=%d limit=3",
                 event, why, h.streak);
    return false;
}

bool Renderer::render(AVFrame* frame) {
    if (!frame) {
        return false;
    }
    // 【反证】注入臂：不画任何东西，明确回报"本帧未上屏"
    if (inject_render_fail_) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MNP_LOGW_ERR("Renderer", "render.inject_fail active=1 source=MNP_INJECT_RENDER_FAIL");
        }
        return false;
    }
    ensureGlCurrent();
    
    static int frame_count = 0;
    if (frame_count < 3) {
        MNP_LOGD_OUT("Renderer", "Frame %d: format=%d, width=%d, height=%d, stride=[%d,%d,%d]",
                     frame_count + 1, frame->format, frame->width, frame->height,
                     frame->linesize[0], frame->linesize[1], frame->linesize[2]);
        frame_count++;
    }
    
    if (use_gpu_) {
#ifdef _WIN32
        // ════════════════════════════════════════════════════════
        // D3D11 后端：整帧交给后端直采（帧自带的设备 +
        // 平面 SRV），不经 WGL/interop、不回读 CPU。连续 3 次失败才置降级位并
        // 跳过本帧，由管线退回 CPU 路径（与 VAAPI/CUDA/interop 失败同口径）。
        // ════════════════════════════════════════════════════════
        if (use_d3d11_ && !direct_health_.broke &&
            (frame->format == AV_PIX_FMT_D3D11 ||
             frame->format == AV_PIX_FMT_D3D11VA_VLD)) {
            // 直采路径也不经 upload_frame ⇒ 色彩标记必须由调用方显式推送。
            // 漏了这一句，后端只会用它自己的默认档（BT.709/Limited），而 601 的片子
            // 就在每一处过渡像素上差出十几个 LSB——是静默的色彩缺陷，不是缩放噪声。
            gpu_renderer_set_colorspace(&gpu_renderer_,
                                        mapColorSpace((AVColorSpace)frame->colorspace, frame->height),
                                        mapColorRange((AVColorRange)frame->color_range),
                                        mapColorTRC((AVColorTransferCharacteristic)frame->color_trc));
            if (gpu_renderer_present_hw_frame(&gpu_renderer_, frame) != 0) {
                noteInteropFailure("d3d11.direct", "present_hw_frame_failed");
                // warn 落 stdout（原 cout 口径）：比色门禁按 stdout 日志做
                // “直采失败必须缺席”的反证，换流会弱化这条判据。
                MNP_LOG_STREAM(::jishi::log::Level::Warn, ::jishi::log::Sink::Out,
                               "Renderer", "D3D11 直采失败 -> 本帧跳过，"
                               "管线按 CPU 路径降级");
                return false;
            }
            noteInteropSuccess("d3d11.direct");
            return true;
        }
#endif
        // ════════════════════════════════════════════════════════
        // 【方案1】CUDA HW 帧零拷贝路径：帧驻留 GPU，经 interop 写入 GL 纹理
        // ════════════════════════════════════════════════════════
        if (frame->format == AV_PIX_FMT_CUDA) {
            if (!uploadCudaFrameZeroCopy(frame)) {
                // 与 VAAPI 同口径：连续 3 次才判破裂（注册/映射/拷贝的瞬时
                // 失败不应一次性永久关掉零拷贝）
                const char* ireason = jishi::gfx::cuda_gfx_last_gl_interop_reason();
                const int iret = jishi::gfx::cuda_gfx_last_gl_interop_error();
                char rbuf[96];
                snprintf(rbuf, sizeof(rbuf), "%s_ret=%d",
                         ireason ? ireason : "cuda_interop", iret);
                noteInteropFailure("cuda.interop", rbuf);
                return false;  // 交给管线降级处理（本帧跳过）
            }
            noteInteropSuccess("cuda.interop");
            return gpu_renderer_render(&gpu_renderer_, 0, 0, width_, height_) == 0;
        }

#ifndef _WIN32
        // ════════════════════════════════════════════════════════
        // 【VAAPI 零拷贝】AV_PIX_FMT_VAAPI：DRM_PRIME 平面直接导入成 GL 纹理，
        // 消除每帧 av_hwframe_transfer_data 的同步回读 + CPU→GL 二次上传。
        // 失败 ⇒ 置降级位并跳过本帧，管线下一帧改走同步 DtoH（不会不可播）。
        // ════════════════════════════════════════════════════════
        if (frame->format == AV_PIX_FMT_VAAPI) {
            const int urc = uploadVaapiFrameEgl(frame);
            if (urc > 0) {
                return false;   // 帧级解码错误：丢本帧，零拷贝路径保持
            }
            if (urc < 0) {
                // 真 interop 故障：连续 3 次才判定破裂（一次瞬态失败就永久
                // 降级会把整场 4K 变成同步 DtoH，实测 50fps → 1.3fps）
                noteInteropFailure("vaapi.egl", vaapi_err_.c_str());
                return false;
            }
            noteInteropSuccess("vaapi.egl");
            return gpu_renderer_render(&gpu_renderer_, 0, 0, width_, height_) == 0;
        }
#endif

#ifdef _WIN32
        // ════════════════════════════════════════════════════════
        // D3D11VA HW 帧零拷贝路径（WGL_NV_DX_interop2）：
        // 解码纹理 GPU 内拷贝到可共享纹理 → 驱动映射 GL 纹理直接采样，
        // 消除 sync DtoH 回读 + GL 二次上传的双 12~25MB/帧 拷贝
        // ════════════════════════════════════════════════════════
        if (!use_d3d11_ &&
            (frame->format == AV_PIX_FMT_D3D11 ||
             frame->format == AV_PIX_FMT_D3D11VA_VLD)) {
            // 仅 GL 后端走 WGL interop；D3D11 直采后端（use_d3d11_）不进此分支。
            // 视频 pass 再拆两段：D3D11→GL 的 interop 拷贝 与 GL 绘制。
            // 上层 REND-TIMING 的 render= 是这两段之和（本机 1080p 约 4.0ms/帧），
            // 而 GPU 侧只占 0.55ms ⇒ 大头在 CPU 侧提交，必须先知道是哪一段。
            const auto t_c0 = std::chrono::steady_clock::now();
            if (!uploadD3D11FrameInterop(frame)) {
                // 与 VAAPI/CUDA 同口径：keyed mutex 超时、注册/映射抖动都可能是
                // 瞬时的，连续 3 次才判定 interop 破裂。
                noteInteropFailure("d3d11.interop", "upload_failed");
                return false;  // 交给管线降级处理（本帧跳过）
            }
            noteInteropSuccess("d3d11.interop");
            const auto t_c1 = std::chrono::steady_clock::now();
            const int draw_rc = gpu_renderer_render(&gpu_renderer_, 0, 0, width_, height_);
            const auto t_c2 = std::chrono::steady_clock::now();
            {
                static const bool split_dbg = jishi::log::envOn("MNP_SYNCDBG");
                static int split_n = 0;
                static double acc_copy = 0.0, acc_draw = 0.0;
                if (split_dbg) {
                    acc_copy += std::chrono::duration<double, std::milli>(t_c1 - t_c0).count();
                    acc_draw += std::chrono::duration<double, std::milli>(t_c2 - t_c1).count();
                    if (++split_n % 60 == 0) {
                        MNP_LOGD_ERR("Renderer", "interop.timing copy=%.2fms draw=%.2fms n=60",
                                     acc_copy / 60.0, acc_draw / 60.0);
                        acc_copy = 0.0; acc_draw = 0.0;
                    }
                }
            }
            return draw_rc == 0;
        }
#endif

        // 【方案1 模式1】pinned 异步帧：等待 DtoH 拷贝完成后再上传
        if (frame->opaque) {
            jishi::gfx::cuda_gfx_pinned_wait(frame->opaque);
        }

        // 【OpenGL 模式】直接上传 YUV 数据到 GPU
        GpuVideoFrame gpu_frame;
        
        static int fmt_log_count = 0;
        if (fmt_log_count < 5) {
            const char* fmt_name = av_get_pix_fmt_name((AVPixelFormat)frame->format);
            MNP_LOGD_OUT("Renderer", "GPU path: format=%d (%s), planes=[%p,%p,%p], linesize=[%d,%d,%d], %dx%d",
                   frame->format, fmt_name ? fmt_name : "UNKNOWN",
                   frame->data[0], frame->data[1], frame->data[2],
                   frame->linesize[0], frame->linesize[1], frame->linesize[2],
                   frame->width, frame->height);
            fmt_log_count++;
        }
        
        // ──────────────────────────────────────────────────────────
        // 格式判断：8-bit NV12/NV21 直通 / 10-bit P010、YUV420P10 直通/
        // 8-bit YUV420P 直通。10-bit 数据存于 16-bit 高位，GL R16/RG16 归一化采样
        // 与 8-bit 同域，shader 端无需感知位深 —— 消除原 CPU 每帧 ~1250 万像素
        // 标量降位深循环（4K 10-bit 音画失步的根因）。
        // 注：*BE 变体在 x86/ARM-LE 宿主上由解码器输出为原生 LE，实际不会出现
        // ──────────────────────────────────────────────────────────
        // 4:2:2 / 4:4:4 的软件回退：旧代码把任何未知格式都塞进
        // 下面的 YUV420P 分支——422 的 U/V 是全高、10-bit 是 16-bit 样本，按 420P
        // 8-bit 读会暗约 4 倍且红/蓝清零（实测 hdr10_pq_422_10bit：R 均值 15 vs
        // 主路径 67）。这里显式 sws 转成渲染器支持的 P010/420P（保位深，色度降
        // 到 4:2:0），再走既有分支；真正未知的格式打一行并跳过，不再静默误读。
        const AVPixelFormat src_fmt = (AVPixelFormat)frame->format;
        AVFrame* conv = nullptr;
        AVFrame* src = frame;
        const bool passthrough_fmt =
            src_fmt == AV_PIX_FMT_NV12 || src_fmt == AV_PIX_FMT_NV21 ||
            src_fmt == AV_PIX_FMT_P010LE || src_fmt == AV_PIX_FMT_P010BE ||
            src_fmt == AV_PIX_FMT_YUV420P10LE || src_fmt == AV_PIX_FMT_YUV420P10BE ||
            src_fmt == AV_PIX_FMT_YUV420P;
        if (!passthrough_fmt) {
            const bool src10 = src_fmt == AV_PIX_FMT_YUV422P10LE ||
                               src_fmt == AV_PIX_FMT_YUV444P10LE;
            const bool src8 = src_fmt == AV_PIX_FMT_YUV422P ||
                              src_fmt == AV_PIX_FMT_YUV444P;
            if (!src10 && !src8) {
                static bool unknown_logged = false;
                if (!unknown_logged) {
                    unknown_logged = true;
                    const char* nm = av_get_pix_fmt_name(src_fmt);
                    MNP_LOGW_ERR("Renderer", "upload.pixfmt_unsupported fmt=%d name=%s "
                                 "action=skip_upload", frame->format, nm ? nm : "?");
                }
                return false;
            }
            const AVPixelFormat dst_fmt = src10 ? AV_PIX_FMT_P010LE
                                                : AV_PIX_FMT_YUV420P;
            conv_sws_ctx_ = sws_getCachedContext(conv_sws_ctx_, frame->width, frame->height, src_fmt,
                                                 frame->width, frame->height, dst_fmt,
                                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
            conv = av_frame_alloc();
            if (!conv_sws_ctx_ || !conv) {
                static FrameErrGate g_sws;
                int sup = -1;
                if (g_sws.pass(&sup)) {
                    if (sup > 0) {
                        MNP_LOGE_ERR("Renderer", "conv.sws_create_failed sws=%p conv=%p "
                                     "action=skip_frame suppressed=%d",
                                     (void*)conv_sws_ctx_, (void*)conv, sup);
                    } else {
                        MNP_LOGE_ERR("Renderer", "conv.sws_create_failed sws=%p conv=%p "
                                     "action=skip_frame", (void*)conv_sws_ctx_, (void*)conv);
                    }
                }
                av_frame_free(&conv);
                return false;
            }
            conv->format = dst_fmt;
            conv->width = frame->width;
            conv->height = frame->height;
            int conv_buf_rc = av_frame_get_buffer(conv, 32);
            // 测试钩子：伪造转换帧缓冲分配失败（默认关），走既有回收分支。
            if (const char* fk = mnp_env("MNP_FAKE_CONVBUF_ALLOC_FAIL"); fk && fk[0] && fk[0] != '0') conv_buf_rc = -1;
            if (conv_buf_rc != 0) {
                static FrameErrGate g_buf;
                int sup = -1;
                if (g_buf.pass(&sup)) {
                    if (sup > 0) {
                        MNP_LOGE_ERR("Renderer", "conv.buffer_alloc_failed action=skip_frame suppressed=%d",
                                     sup);
                    } else {
                        MNP_LOGE_ERR("Renderer", "conv.buffer_alloc_failed action=skip_frame");
                    }
                }
                av_frame_free(&conv);
                return false;
            }
            sws_scale(conv_sws_ctx_, frame->data, frame->linesize, 0, frame->height,
                      conv->data, conv->linesize);
            src = conv;
            static bool conv_logged = false;
            if (!conv_logged) {
                conv_logged = true;
                const char* sn = av_get_pix_fmt_name(src_fmt);
                const char* dn = av_get_pix_fmt_name(dst_fmt);
                MNP_LOGI_ERR("Renderer", "conv.sws_activated from=%s to=%s "
                             "reason=chroma_downsample_422_444", sn ? sn : "?", dn ? dn : "?");
            }
        }
        const AVPixelFormat use_fmt = (AVPixelFormat)src->format;

        if (use_fmt == AV_PIX_FMT_NV12 || use_fmt == AV_PIX_FMT_NV21) {
            gpu_frame.planes[0] = src->data[0];
            gpu_frame.planes[1] = src->data[1];
            gpu_frame.planes[2] = nullptr;
            gpu_frame.stride[0] = src->linesize[0];
            gpu_frame.stride[1] = src->linesize[1];
            gpu_frame.stride[2] = 0;
            gpu_frame.format = (use_fmt == AV_PIX_FMT_NV21) ? MNP_PIX_FMT_NV21
                                                             : MNP_PIX_FMT_NV12;
        } else if (use_fmt == AV_PIX_FMT_P010LE || use_fmt == AV_PIX_FMT_P010BE) {
            gpu_frame.planes[0] = src->data[0];
            gpu_frame.planes[1] = src->data[1];
            gpu_frame.planes[2] = nullptr;
            gpu_frame.stride[0] = src->linesize[0];
            gpu_frame.stride[1] = src->linesize[1];
            gpu_frame.stride[2] = 0;
            gpu_frame.format = MNP_PIX_FMT_P010;
        } else if (use_fmt == AV_PIX_FMT_YUV420P10LE || use_fmt == AV_PIX_FMT_YUV420P10BE) {
            gpu_frame.planes[0] = src->data[0];
            gpu_frame.planes[1] = src->data[1];
            gpu_frame.planes[2] = src->data[2];
            gpu_frame.stride[0] = src->linesize[0];
            gpu_frame.stride[1] = src->linesize[1];
            gpu_frame.stride[2] = src->linesize[2];
            gpu_frame.format = MNP_PIX_FMT_YUV420P10;
        } else {
            // 转换后只剩 8-bit YUV420P；未知格式已在上面 return。
            const int w = src->width;
            const int h = src->height;
            const bool can_interleave =
                !yuv8_3plane_ && use_fmt == AV_PIX_FMT_YUV420P && w > 1 && h > 1 &&
                (w % 2) == 0 && (h % 2) == 0;
            if (can_interleave) {
                // 默认走旧路径：U/V 逐行交错成 NV12，
                // 与三平面直传共用同一套采样位置。拷贝量 = w * h / 2 字节。
                const int cw = w / 2;
                const int ch = h / 2;
                packed_uv_.resize((size_t)w * (size_t)ch);
                uint8_t* dst = packed_uv_.data();
                const auto t_uv0 = std::chrono::steady_clock::now();
                for (int y = 0; y < ch; ++y) {
                    const uint8_t* up =
                        src->data[1] + (long)y * (long)src->linesize[1];
                    const uint8_t* vp =
                        src->data[2] + (long)y * (long)src->linesize[2];
                    uint8_t* dp = dst + (size_t)y * (size_t)w;
                    for (int x = 0; x < cw; ++x) {
                        dp[2 * x] = up[x];
                        dp[2 * x + 1] = vp[x];
                    }
                }
                // 取数：MNP_SYNCDBG=1 时每 60 帧报一次
                // U/V 交错拷贝的纯 CPU 时间（与解码/上传分开，便于 A/B）
                static const bool uv_prof = jishi::log::envOn("MNP_SYNCDBG");
                if (uv_prof) {
                    static double uv_acc = 0.0;
                    static int uv_n = 0;
                    uv_acc += std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t_uv0)
                                  .count();
                    if (++uv_n % 60 == 0) {
                        MNP_LOGD_ERR("Renderer", "uv_interleave=%.3fms/frame (%dx%d)",
                                     uv_acc / 60.0, w, h);
                        uv_acc = 0.0;
                    }
                }
                gpu_frame.planes[0] = src->data[0];
                gpu_frame.planes[1] = dst;
                gpu_frame.planes[2] = nullptr;
                gpu_frame.stride[0] = src->linesize[0];
                gpu_frame.stride[1] = w;
                gpu_frame.stride[2] = 0;
                gpu_frame.format = MNP_PIX_FMT_NV12;
            } else {
                // MNP_8BIT_3PLANE=1 或奇数尺寸：沿用三平面原样上传
                gpu_frame.planes[0] = src->data[0];
                gpu_frame.planes[1] = src->data[1];
                gpu_frame.planes[2] = src->data[2];
                gpu_frame.stride[0] = src->linesize[0];
                gpu_frame.stride[1] = src->linesize[1];
                gpu_frame.stride[2] = src->linesize[2];
                gpu_frame.format = MNP_PIX_FMT_YUV420P;
            }
        }

        gpu_frame.width = frame->width;
        gpu_frame.height = frame->height;
        // format 已在上方各分支按实际上传格式设置（NV12/NV21 直通或 YUV420P）
        // 色彩标记：按流标记选择 YUV→RGB 矩阵与值域展开（含 TRC）
        gpu_frame.color_space = mapColorSpace((AVColorSpace)frame->colorspace, frame->height);
        gpu_frame.color_range = mapColorRange((AVColorRange)frame->color_range);
        gpu_frame.color_trc = mapColorTRC((AVColorTransferCharacteristic)frame->color_trc);
        
        // 上传帧到 GPU
        if (gpu_renderer_upload_frame(&gpu_renderer_, &gpu_frame) != 0) {
            if (conv) av_frame_free(&conv);
            return false;
        }
        
        // 渲染到屏幕
        if (gpu_renderer_render(&gpu_renderer_, 0, 0, width_, height_) != 0) {
            if (conv) av_frame_free(&conv);
            return false;
        }
        // 【复审修复】4:2:2/4:4:4 的 sws 中转帧每帧新建，此前成功路径从不释放
        // （1080p 10-bit ≈3MB/帧，长播必 OOM）
        if (conv) av_frame_free(&conv);
        return true;
    } else {
        // 【软件模式】YUV 转 RGB 后渲染
        if (!rgb_buffer_) {
            return false;
        }
        
        // 【关键修复】动态处理不同像素格式（NV12 等）
        if (!sws_ctx_ || current_src_format_ != frame->format || 
            current_sws_width_ != frame->width || current_sws_height_ != frame->height) {
            if (sws_ctx_) {
                sws_freeContext(sws_ctx_);
            }
            // 使用实际帧格式创建 SwsContext
            sws_ctx_ = sws_getContext(frame->width, frame->height, 
                                      (AVPixelFormat)frame->format,
                                      width_, height_, AV_PIX_FMT_BGR24,
                                      SWS_BILINEAR, nullptr, nullptr, nullptr);
            current_src_format_ = frame->format;
            current_sws_width_ = frame->width;
            current_sws_height_ = frame->height;
            
            if (frame_count < 3) {
                MNP_LOGD_OUT("Renderer", "Recreated SwsContext for format=%d (%dx%d -> %dx%d)",
                       frame->format, frame->width, frame->height, width_, height_);
            }
        }
        
        if (!sws_ctx_) {
            return false;
        }
        
        const uint8_t* src_data[4] = {frame->data[0], frame->data[1], frame->data[2], nullptr};
        int src_linesize[4] = {frame->linesize[0], frame->linesize[1], frame->linesize[2], 0};
        uint8_t* dst_data[1] = {rgb_buffer_};
        int dst_linesize[1] = {width_ * 3};
        
        sws_scale(sws_ctx_, src_data, src_linesize, 0, frame->height, dst_data, dst_linesize);
        
        // 更新纹理
        SDL_UpdateTexture(texture_, nullptr, rgb_buffer_, width_ * 3);
        
        // 清除屏幕
        SDL_RenderClear(sdl_renderer_);
        
        // 复制纹理到渲染器
        const bool copied = SDL_RenderCopy(sdl_renderer_, texture_, nullptr, nullptr) == 0;
        return copied;
    }
}

void Renderer::onResize(int width, int height) {
    // SDL_RenderSetLogicalSize 已经处理了自动缩放
}

// ─────────────────────────────────────────────────────
// 降分辨率渲染（GL 路径：视频 pass → 半分辨率 FBO → blit 放大）
// ─────────────────────────────────────────────────────
void Renderer::setRenderScale(int divisor) {
    if (divisor < 0) divisor = 0;
    if (divisor > 4) divisor = 4;
    // [263] Backends without render_scale must not pretend: do not store the divisor.
    if (divisor != 0 && !renderScaleSupported()) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MNP_LOGW_ERR("Renderer", "render_scale.unsupported divisor=%d action=ignored",
                         divisor);
        }
        return;
    }
    render_scale_ = divisor;
    if (use_gpu_) {
        gpu_renderer_set_render_scale(&gpu_renderer_, divisor);
    }
}

bool Renderer::renderScaleSupported() const {
    if (!use_gpu_) return false;
    return gpu_renderer_render_scale_supported(
               const_cast<GpuRenderer*>(&gpu_renderer_)) != 0;
}

// ─────────────────────────────────────────────────────
// 窗口缩放模式与截图
// ─────────────────────────────────────────────────────
void Renderer::setViewMode(int mode) {
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    view_mode_ = mode;
    if (use_gpu_) {
        gpu_renderer_set_view_mode(&gpu_renderer_, mode);
    }
}

void Renderer::setTonemapPeak(float peak) {
    if (use_gpu_) {
        gpu_renderer_set_tonemap_peak(&gpu_renderer_, peak);
    }
}

bool Renderer::saveScreenshot(const std::string& path) {
    if (!use_gpu_) {
        return false;  // SW 路径截图后续支持
    }
    // 【修复】GL 模式窗口归窗口系统所有（window_ 为 null）——drawable
    // 尺寸经 IWindowSystem 查询（DPI 缩放由窗口系统负责）。SW 模式无截图。
    int w = 0, h = 0;
    if (ws_) {
        ws_->getDrawableSize(&w, &h);
    } else if (window_) {
        SDL_GL_GetDrawableSize(window_, &w, &h);
    }
    if (w <= 0 || h <= 0) {
        return false;
    }
    return gpu_renderer_save_screenshot(&gpu_renderer_, path.c_str(), w, h) == 0;
}

// ─────────────────────────────────────────────────────
// 帧转储：MNP_DUMP_FRAME=N 时把第 N 帧写成 PPM（比色用）；
// MNP_DUMP_PTS=T 改成"第一个**相对时间**≥T 秒的媒体帧"（跨后端比色必需，见下面注释）
// 在 SDL_GL_SwapWindow 之前调用（后缓冲仍有效）；GL 原点在左下，
// 写 PPM 时逐行翻转。仅 GPU 路径有效。
// ─────────────────────────────────────────────────────
void Renderer::dumpFrameIfNeeded(double frame_pts, double frame_rel) {
    if (!use_gpu_) {
        return;
    }
    // 锚定轴=相对首个视频 PTS 的时间（字幕/OSD/进度都在这条轴上）。
    // 调用方给不出相对时间时（<0）退回原始 PTS——MP4 片源两者本来只差几十毫秒。
    const double anchor = frame_rel >= 0.0 ? frame_rel : frame_pts;
    static int dump_target = -2;   // -2=未初始化 -1=禁用
    static double pts_target = -1.0;   // MNP_DUMP_PTS，<0=未启用
    static bool pts_fired = false;
    static int frame_counter = 0;
    if (dump_target == -2) {
        const char* env = mnp_env("MNP_DUMP_FRAME");
        dump_target = env ? atoi(env) : -1;
        const char* pe = mnp_env("MNP_DUMP_PTS");
        pts_target = pe ? atof(pe) : -1.0;
    }
    // 两种取帧口径：圈数（历史）与媒体时间（跨后端比色必需）。
    // 两臂速度天然不同（直采比 interop 快），按圈数取必然落到不同媒体帧
    //（本机实测同圈数 pts=1.966667 vs 2.166667），逐位比对必然失败并被误读成
    // 色彩缺陷；按 pts 锚定才保证两臂是同一帧。文件名标签：圈数用 N，
    // pts 模式用 round(T*1e6)（外部可预测）。
    int dump_tag;
    if (pts_target >= 0.0) {
        // 没锚到就不转储（含 pts 无效=调用方给 -1 的情况）：门禁会因"NO DUMP"
        // 红掉——不能拿任意帧冒充指定帧。
        if (pts_fired || anchor < pts_target) {
            return;
        }
        pts_fired = true;
        dump_tag = (int)(pts_target * 1000000.0 + 0.5);
    } else {
        if (dump_target < 0) {
            return;
        }
        if (++frame_counter != dump_target) {
            return;
        }
        dump_tag = dump_target;
    }
    
    // 【修复】GL 模式窗口归窗口系统所有（window_ 为 null）——drawable
    // 尺寸经 IWindowSystem 查询。旧代码 SDL_GL_GetDrawableSize(nullptr) 得
    // 0×0 → 提前 return → dump 文件永不生成（4 个像素门禁全红的根因）
    int w = 0, h = 0;
    if (ws_) {
        ws_->getDrawableSize(&w, &h);
    } else if (window_) {
        SDL_GL_GetDrawableSize(window_, &w, &h);
    }
    if (w <= 0 || h <= 0) {
        return;
    }

    if (use_vk_) {
        // 与 D3D11 同约定：后端自己在 swap 之前回读当前后备图像
        //（vk 路径没有 GL 上下文，不能落到下面的 glReadPixels）。
        char vpath[256];
        // 临时目录统一走 mnp_temp_dir()：原先三处各自 getenv("TEMP") 且
        // Windows/POSIX 分支各写一遍，运行期每次转储都要重新读环境变量。
        snprintf(vpath, sizeof(vpath), "%s/mnp_frame_%d.ppm", mnp_temp_dir(), dump_tag);
        if (gpu_renderer_save_screenshot(&gpu_renderer_, vpath, w, h) != 0) {
            MNP_LOGE_ERR("Renderer", "dump.readback_failed backend=vk path=%s action=no_dump", vpath);
            return;
        }
#ifndef _WIN32
        chmod(vpath, 0600);   // 转储是画面内容，只给属主读写
#endif
        MNP_LOGI_OUT("Renderer", "dumped frame %d pts=%.6f rel=%.6f -> %s (%dx%d)",
                     dump_tag, frame_pts, frame_rel, vpath, w, h);
        return;
    }

    if (use_d3d11_) {
        // D3D11 后端：本线程没有 GL 上下文，glReadPixels 读到的只会是垃圾。
        // 像素由后端自己回读后备帧（同一约定：swap 之前取；D3D 回读本来就是左上原点，
        // 与下面 GL 路径逐行翻转后的 PPM 同口径）。文件名与日志行格式完全复用，
        // 比色门禁不必区分两条路。
        char dpath[256];
        snprintf(dpath, sizeof(dpath), "%s/mnp_frame_%d.ppm", mnp_temp_dir(), dump_tag);
        if (gpu_renderer_save_screenshot(&gpu_renderer_, dpath, w, h) != 0) {
            MNP_LOGE_ERR("Renderer", "dump.readback_failed backend=d3d11 path=%s action=no_dump",
                         dpath);
            return;
        }
#ifndef _WIN32
        chmod(dpath, 0600);   // 转储是画面内容，只给属主读写
#endif
        MNP_LOGI_OUT("Renderer", "dumped frame %d pts=%.6f rel=%.6f -> %s (%dx%d)",
                     dump_tag, frame_pts, frame_rel, dpath, w, h);
        return;
    }
    
    std::vector<uint8_t> pixels((size_t)w * h * 3);
    // 【修复】奇数窗口宽时行字节数 (w*3) 不满足 GL 默认 4 字节对齐，
    // glReadPixels 会按对齐补写 → 越界堆溢出（free(): invalid next size）。
    // 显式 1 字节对齐 + 用后恢复。
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    
    char path[256];
    // 【Windows 适配】原路径硬编码 /tmp/，在 Windows 下 fopen 必失败 →
    // dump 文件永不生成（表现为"帧转储功能在 Windows 上失效"）。
    // 现统一由 mnp_temp_dir() 决定（Windows TEMP/TMP→"."，POSIX /tmp）。
    snprintf(path, sizeof(path), "%s/mnp_frame_%d.ppm", mnp_temp_dir(), dump_tag);
    FILE* f = fopen(path, "wb");
    if (!f) {
        MNP_LOGE_ERR("Renderer", "dump.open_failed path=%s", path);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    // 翻转行序（GL 左下原点 → PPM 左上原点）
    for (int y = h - 1; y >= 0; y--) {
        fwrite(pixels.data() + (size_t)y * w * 3, 1, (size_t)w * 3, f);
    }
    fclose(f);
#ifndef _WIN32
    chmod(path, 0600);   // 转储是画面内容，只给属主读写
#endif
    MNP_LOGI_OUT("Renderer", "dumped frame %d pts=%.6f rel=%.6f -> %s (%dx%d)",
                 dump_tag, frame_pts, frame_rel, path, w, h);
}

// ─────────────────────────────────────────────────────
// 【方案1】load 阶段探测 CUDA-GL interop（GL 上下文当前，主线程调用）
// 用一次性 4x4 探测纹理验证 cuGraphicsGLRegisterImage 是否可用
// ─────────────────────────────────────────────────────
bool Renderer::probeCudaInterop() {
    // vk 路径没有 GL 上下文：不能做 GL 纹理注册探测（帧走 CPU 上传）
    if (!use_gpu_ || use_vk_) return false;
    mnpStartupProbeTick("cuda_interop_probe_enter");
    GLuint probe_tex = 0;
    glGenTextures(1, &probe_tex);
    glBindTexture(GL_TEXTURE_2D, probe_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 4, 4, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    bool ok = jishi::gfx::cuda_gfx_probe_gl_interop(probe_tex, GL_TEXTURE_2D);
    glDeleteTextures(1, &probe_tex);
    mnpStartupProbeTick("cuda_interop_probe_done");
    return ok;
}

// ─────────────────────────────────────────────────────
// 【方案1】CUDA HW 帧（AV_PIX_FMT_CUDA）零拷贝上传：
// 确保 GL 纹理为 NV12 配置 → 注册为 CUDA 资源 → 设备内存直接拷入纹理
// ─────────────────────────────────────────────────────
bool Renderer::uploadCudaFrameZeroCopy(AVFrame* frame) {
    if (!frame->hw_frames_ctx) return false;
    AVHWFramesContext* fw = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    // interop 零拷贝扩展到 10-bit：NV12(R8+RG8) 与 P010(R16+RG16) 双平面直通
    bool is_p010 = (fw->sw_format == AV_PIX_FMT_P010LE || fw->sw_format == AV_PIX_FMT_P010BE);
    if (fw->sw_format != AV_PIX_FMT_NV12 && !is_p010) return false;

    // 确保 GL 侧纹理为对应位深双平面配置（首次或配置变化时重建）
    const int ten_bit = is_p010 ? 1 : 0;
    if (frame->width != interop_cfg_w_ || frame->height != interop_cfg_h_ ||
        ten_bit != interop_cfg_10bit_) {
        // 配置变化 ⇒ 下面 ensure_config 会删旧纹理。旧纹理上还挂着 CUDA 资源时
        // 直接删会让驱动持有失效的 GL 对象（换分辨率切台时崩溃/挂死）。
        jishi::gfx::cuda_gfx_interop_invalidate();
        interop_cfg_w_ = frame->width;
        interop_cfg_h_ = frame->height;
        interop_cfg_10bit_ = ten_bit;
    }
    gpu_renderer_ensure_config(&gpu_renderer_, frame->width, frame->height, 1, ten_bit, 0);

    unsigned tex_y = 0, tex_uv = 0, tex_u = 0, tex_v = 0;
    gpu_renderer_get_video_textures(&gpu_renderer_, &tex_y, &tex_uv, &tex_u, &tex_v);
    if (!tex_y || !tex_uv) return false;

    // 纹理 ID / 尺寸 / CUDA 上下文任一变化都要重注册
    if (!jishi::gfx::cuda_gfx_interop_registered(tex_y, tex_uv, frame->width, frame->height)) {
        if (!jishi::gfx::cuda_gfx_interop_register(tex_y, tex_uv, frame->width, frame->height)) {
            return false;
        }
    }
    // interop 路径不经 upload_frame，显式推送色彩参数（render 时生效）
    gpu_renderer_set_colorspace(&gpu_renderer_,
                                mapColorSpace((AVColorSpace)frame->colorspace, frame->height),
                                mapColorRange((AVColorRange)frame->color_range),
                                mapColorTRC((AVColorTransferCharacteristic)frame->color_trc));
    return jishi::gfx::cuda_gfx_interop_copy(frame);
}

#ifndef _WIN32
// 当前线程的 GL 上下文是否来自 GLX。Mesa 的 GLX 上下文虽然 advertise
// GL_OES_EGL_image，但消费 libEGL 创建的 EGLImage 会在驱动内部崩溃（实测
// glEGLImageTargetTexture2DOES 处 SIGSEGV，不是可捕获的 GL 错误）。因此
// VAAPI 直通只在 EGL 上下文下启用；GLX 必须在此处提前拒绝，保证安全回退。
static bool currentGlContextIsGlx() {
    void* h = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return false;
    typedef void* (*PFN_glXGetCurrentContext)(void);
    PFN_glXGetCurrentContext fn =
        (PFN_glXGetCurrentContext)dlsym(h, "glXGetCurrentContext");
    const bool glx = (fn && fn() != nullptr);
    dlclose(h);
    return glx;
}
#endif

// ─────────────────────────────────────────────────────
// 【VAAPI 零拷贝】load 阶段探测：EGL dma-buf 导入 + GL_OES_EGL_image + VA 导出入口。
// 探测失败 = 本机/本驱动不支持，解码器保持同步 DtoH；不影响可播性。
// ─────────────────────────────────────────────────────
#ifndef _WIN32
bool Renderer::probeVaapiEglInterop() {
    if (!use_gpu_ || use_vk_ || use_d3d11_) return false;
    if (vaapi_egl_) return true;
    ensureGlCurrent();   // 探测要查 GL 扩展、且后续绑定要求上下文在当前线程
    if (currentGlContextIsGlx()) {
        MNP_LOGW_ERR("GL", "vaapi.egl probe=fail reason=glx_frontend_unsupported");
        return false;
    }
    mnpStartupProbeTick("vaapi_egl_probe_enter");
    vaapi_egl_ = mnp_vaapi_egl_create();
    mnpStartupProbeTick("vaapi_egl_probe_done");
    return vaapi_egl_ != nullptr;
}

// ─────────────────────────────────────────────────────
// 【VAAPI 零拷贝】HW 帧（AV_PIX_FMT_VAAPI）直采：
// vaExportSurfaceHandle(DRM_PRIME_2) → EGLImage → glEGLImageTargetTexture2DOES，
// 帧全程留在显存，不再 av_hwframe_transfer_data。NV12(R8+RG88) / P010(R16+GR16)。
// ─────────────────────────────────────────────────────
int Renderer::uploadVaapiFrameEgl(AVFrame* frame) {
    if (!vaapi_egl_ || !frame->hw_frames_ctx) return -1;
    AVHWFramesContext* fw = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    const bool is_p010 = (fw->sw_format == AV_PIX_FMT_P010LE ||
                          fw->sw_format == AV_PIX_FMT_P010BE);
    if (fw->sw_format != AV_PIX_FMT_NV12 && !is_p010) return -1;

    gpu_renderer_ensure_config(&gpu_renderer_, frame->width, frame->height, 1,
                               is_p010 ? 1 : 0, 0);

    unsigned tex_y = 0, tex_uv = 0, tex_u = 0, tex_v = 0;
    gpu_renderer_get_video_textures(&gpu_renderer_, &tex_y, &tex_uv, &tex_u, &tex_v);
    if (!tex_y || !tex_uv) return -1;

    // interop 路径不经 upload_frame，显式推送色彩参数（与 CUDA 路径同口径）
    gpu_renderer_set_colorspace(&gpu_renderer_,
                                mapColorSpace((AVColorSpace)frame->colorspace, frame->height),
                                mapColorRange((AVColorRange)frame->color_range),
                                mapColorTRC((AVColorTransferCharacteristic)frame->color_trc));

    // 帧级解码错误的取证计数（跨调用保持）：首次 + 每 30s 摘要 + 恢复闭环，
    // 同因连续出现时逐帧刷屏会把真正的故障淹掉。
    static long long s_bad_total = 0;      // 本进程累计
    static long long s_bad_episode = 0;    // 本次连续故障段内的帧数
    static long long s_bad_logged = 0;     // 本段内已记到第几帧
    static std::chrono::steady_clock::time_point s_bad_last{};
    static std::chrono::steady_clock::time_point s_episode_begin{};

    char err[192] = { 0 };
    const auto bind_t0 = std::chrono::steady_clock::now();
    const int brc = mnp_vaapi_egl_bind(vaapi_egl_, frame, tex_y, tex_uv,
                                       frame->width, frame->height, is_p010 ? 1 : 0,
                                       err, (int)sizeof(err));
    if (brc != 0) {
        vaapi_err_ = err[0] ? err : "unknown";
        if (brc == MNP_VAAPI_EGL_FRAME_BAD) {
            // 帧级解码错误：本帧丢弃即可，绝不标记 interop 破裂
            ++s_bad_total;
            ++s_bad_episode;
            const auto now = std::chrono::steady_clock::now();
            if (s_bad_episode == 1) s_episode_begin = now;
            if (s_bad_episode == 1 ||
                std::chrono::duration_cast<std::chrono::seconds>(now - s_bad_last)
                        .count() >= 30) {
                MNP_LOGW_ERR("GL", "vaapi.egl frame_bad state=%s reason=%s "
                             "frames=%lld total=%lld suppressed=%lld",
                             s_bad_episode == 1 ? "begin" : "ongoing",
                             vaapi_err_.c_str(), s_bad_episode, s_bad_total,
                             s_bad_episode - s_bad_logged - 1 < 0
                                 ? 0 : s_bad_episode - s_bad_logged - 1);
                s_bad_logged = s_bad_episode;
                s_bad_last = now;
            }
            return 1;
        }
        const int elapsed_ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - bind_t0).count();
        MNP_LOGD_ERR("GL", "vaapi.egl bind_failed reason=%s elapsed_ms=%d",
                     vaapi_err_.c_str(), elapsed_ms);
        return -1;
    }
    // 恢复闭环：单帧闪断只留 begin 一条；连续多帧或持续 ≥1s 时补 end，
    // 抖动流（一帧坏一帧好）不会刷屏。
    if (s_bad_episode > 0) {
        const auto now = std::chrono::steady_clock::now();
        const long long span_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - s_episode_begin).count();
        if (s_bad_episode >= 2 || span_ms >= 1000) {
            MNP_LOGI_ERR("GL", "vaapi.egl frame_bad state=end frames=%lld total=%lld "
                         "span_ms=%lld",
                         s_bad_episode, s_bad_total, span_ms);
        }
        s_bad_episode = 0;
        s_bad_logged = 0;
    }
    static bool logged_ok = false;
    if (!logged_ok) {
        logged_ok = true;
        MNP_LOGI_ERR("GL", "vaapi.egl path=zero-copy surface=%s info=\"%s\"",
                     is_p010 ? "P010" : "NV12", mnp_vaapi_egl_info(vaapi_egl_));
    }
    return 0;
}
#endif  // !_WIN32

// 首帧就绪后揭示窗口（跨平台）。幂等：未延迟或已揭示时直接返回。
void Renderer::revealWindow() {
    if (win_revealed_) return;
    win_revealed_ = true;
    mnpStartupProbeTick("window_revealed");
    if (ws_) ws_->showWindow();
}

#ifdef _WIN32
// ─────────────────────────────────────────────────────
// D3D11VA interop 零拷贝支持探测
// （load 阶段协商用：窗口系统建 GL 上下文时的 WGL_NV_DX_interop2 探测结果）
// ─────────────────────────────────────────────────────
bool Renderer::d3d11InteropAvailable() const {
    return use_gpu_ && ws_ && ws_->hasWglDxInterop();
}

// ─────────────────────────────────────────────────────
// D3D11VA HW 帧（AV_PIX_FMT_D3D11）零拷贝上传：
// data[0]=ID3D11Texture2D*（array 纹理）、data[1]=slice 序号；
// 经 gpu_renderer interop_present 完成 D3D 半边拷贝 + WGL 注册 + 锁定，
// 失败返回 false 交管线降级（setTransferMode(0) 同步 CPU 回读）
// ─────────────────────────────────────────────────────
bool Renderer::uploadD3D11FrameInterop(AVFrame* frame) {
    if (!frame->hw_frames_ctx) return false;
    AVHWFramesContext* fw = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    // interop 零拷贝支持 8-bit NV12 与 10-bit P010（与 CUDA 路径同域）
    bool is_p010 = (fw->sw_format == AV_PIX_FMT_P010LE || fw->sw_format == AV_PIX_FMT_P010BE);
    if (fw->sw_format != AV_PIX_FMT_NV12 && !is_p010) return false;

    // interop 路径不经 upload_frame，显式推送色彩参数（render 时生效）
    gpu_renderer_set_colorspace(&gpu_renderer_,
                                mapColorSpace((AVColorSpace)frame->colorspace, frame->height),
                                mapColorRange((AVColorRange)frame->color_range),
                                mapColorTRC((AVColorTransferCharacteristic)frame->color_trc));
    void* tex = (void*)frame->data[0];
    int slice = (int)(intptr_t)frame->data[1];
    return gpu_renderer_interop_present(&gpu_renderer_, tex, slice,
                                        frame->width, frame->height,
                                        is_p010 ? 1 : 0) == 0;
}
#endif

void Renderer::cleanup() {
    if (use_gpu_) {
        // 【方案1】先释放 interop 资源（GL 上下文仍有效）
        jishi::gfx::cuda_gfx_shutdown_gl();
        // 【OpenGL 模式】清理 GPU 渲染器
        gpu_renderer_destroy(&gpu_renderer_);
#ifndef _WIN32
        // 【VAAPI 零拷贝】纹理已随 gpu_renderer_destroy 释放，再拆 EGL 导入通道
        if (vaapi_egl_) {
            mnp_vaapi_egl_destroy(vaapi_egl_);
            vaapi_egl_ = nullptr;
        }
#endif
    } else {
        // 【软件模式】清理 SDL 资源
        if (rgb_buffer_) {
            delete[] rgb_buffer_;
            rgb_buffer_ = nullptr;
        }
        if (sws_ctx_) {
            sws_freeContext(sws_ctx_);
            sws_ctx_ = nullptr;
        }
        if (conv_sws_ctx_) {
            sws_freeContext(conv_sws_ctx_);
            conv_sws_ctx_ = nullptr;
        }
        if (texture_) {
            SDL_DestroyTexture(texture_);
            texture_ = nullptr;
        }
        if (sdl_renderer_) {
            SDL_DestroyRenderer(sdl_renderer_);
            sdl_renderer_ = nullptr;
        }
    }
    
    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    // 窗口系统（GL 模式窗口+上下文）销毁
    if (ws_) {
        ws_->destroyWindow();
        ws_.reset();
    }
}

// ===================================================================
// 窗口系统统一出口
// ===================================================================

bool Renderer::pollWindowEvent(jishi::platform::MnpEvent& ev) {
    if (use_gpu_ && ws_) {
        // 单线程路径：本线程就是窗口 owner，先泵消息再消费队列。
        // 拆分路径（external_event_pump_）由 main 泵，这里只 pop 队列。
        if (!external_event_pump_) ws_->pumpEvents();
        return ws_->pollEvent(ev);  // 原生后端 / SDL 兜底统一走 IWindowSystem
    }
    // SW 模式：SDL 事件直译（SW 兜底路径不动）
    SDL_Event sdl_ev;
    while (SDL_PollEvent(&sdl_ev)) {
        switch (sdl_ev.type) {
            case SDL_QUIT:
                ev.type = jishi::platform::MnpEventType::Quit;
                return true;
            case SDL_WINDOWEVENT:
                if (sdl_ev.window.event == SDL_WINDOWEVENT_EXPOSED ||
                    sdl_ev.window.event == SDL_WINDOWEVENT_RESTORED) {
                    ev.type = jishi::platform::MnpEventType::Redraw;
                    return true;
                }
                if (sdl_ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                    ev.type = jishi::platform::MnpEventType::FocusGained;
                    return true;
                }
                if (sdl_ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    ev.type = jishi::platform::MnpEventType::Resize;
                    ev.window_w = sdl_ev.window.data1;
                    ev.window_h = sdl_ev.window.data2;
                    return true;
                }
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                SDL_Keycode sym = sdl_ev.key.keysym.sym;
                // 与 window_sdl.cpp 共用 key_map.h 同一张语义表，SW 兜底不再自留子集。
                jishi::platform::MnpKey k =
                    jishi::platform::sdlKeyToMnpKey(sym);
                if (k == jishi::platform::MnpKey::Unknown) break;
                ev.type = (sdl_ev.type == SDL_KEYDOWN)
                              ? jishi::platform::MnpEventType::KeyDown
                              : jishi::platform::MnpEventType::KeyUp;
                ev.key = k;
                const unsigned m = sdl_ev.key.keysym.mod;
                ev.mods = (unsigned)((m & KMOD_CTRL) ? jishi::platform::MnpModCtrl : 0) |
                          ((m & KMOD_SHIFT) ? jishi::platform::MnpModShift : 0) |
                          ((m & KMOD_ALT) ? jishi::platform::MnpModAlt : 0);
                return true;
            }
            default:
                break;
        }
    }
    return false;
}

// 【复检·输入延迟】分片睡眠的片间事件探测：GPU 路径委托窗口系统（Win32 实现
// 只读自身原子/队列，跨线程安全；X11/SDL 单线程同线程）；SW 路径与 SDL 视频
// 同线程，直接 Pump+查；headless（无窗口）恒 false——睡满整段，保持原节拍。
bool Renderer::hasPendingWindowEvents() {
    if (use_gpu_ && ws_) return ws_->hasPendingEvents();
    if (window_) {
        SDL_PumpEvents();
        return SDL_HasEvents(SDL_FIRSTEVENT, SDL_LASTEVENT) == SDL_TRUE;
    }
    return false;
}

bool Renderer::swapWindow() {
    if (use_d3d11_) {
        // D3D11 的交换链归后端：present 必须在这里，而不是绘制里——
        // 管线约定截图/像素 dump 都在 swap 之前取（FLIP_DISCARD 的后备帧在
        // Present 之后内容未定义）。窗口系统的 swapBuffers 是 WGL 语义，走不了。
        return gpu_renderer_swap(&gpu_renderer_) == 0;
    }
    if (use_vk_) {
        // present 与绘制分离：与 D3D11 同契约，dump/截图在 swap 之前取。
        // 这里不能落到 WGL 的 swapBuffers（vk 窗口没有 GL 上下文）。
        const bool ok = gpu_renderer_swap(&gpu_renderer_) == 0;
#ifdef _WIN32
        // 与 GL 支路对称：mark 内部按三开关（MNP_PRESENT_TRACE / MNP_AVDISP /
        // MNP_PACE_PHASE_LOCK，默认开）门控，并在首次调用时一次性启动共享
        // DXGI vblank 观察线程。此前 VK 在 return 前跳过这里 ⇒ 观察线程从未
        // 启动，present_sync 的最近 vblank 恒 0，phase-lock 拿不到栅格锚点。
        mnp_win_present_trace_mark();
#endif
        return ok;
    }
    if (use_gpu_ && ws_) {
        ws_->swapBuffers();
#ifdef _WIN32
        // GL/Vulkan 的呈现取证。D3D11 已在上面 return，不会重复打两条流。
        mnp_win_present_trace_mark();
#endif
    }
    // SW 模式 present 由管线 SDL_RenderPresent 处理，此处不涉及
    return true;
}

bool Renderer::takeRenderFault(std::string& why) {
    // D3D11 的 Present 失败、GL 的 GL_CONTEXT_LOST 都由后端记一次故障；
    // 这里取走并交给管线。Vulkan 没有这个槽，返回 false。
    if (!use_gpu_) return false;
    char buf[256] = {0};
    if (!gpu_renderer_take_fault(&gpu_renderer_, buf, (int)sizeof(buf))) return false;
    why = buf;
    return true;
}

// ─────────────────────────────────────────────────────
// 渲染线程拆分：能力判据与上下交接
// 只有原生 Win32 后端声明 supportsEventThread()：X11 的 ConfigureNotify 走普通
// 事件队列、没有系统模态循环，SDL 兜底有线程亲和，两者继续走单线程旧路径。
// ─────────────────────────────────────────────────────
bool Renderer::supportsRenderThreadSplit() const {
    return use_gpu_ && ws_ && ws_->supportsEventThread();
}

void Renderer::pumpWindowEvents() {
    if (use_gpu_ && ws_) ws_->pumpEvents();
}

void Renderer::waitWindowEvents(int timeout_ms) {
    if (use_gpu_ && ws_) {
        ws_->waitEvents(timeout_ms);
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0));
}

void Renderer::releaseGlCurrent() {
    if (!use_gpu_ || !ws_) return;
    ws_->releaseCurrent();
    gl_thread_ = std::thread::id();
}

void Renderer::takeGlCurrent() {
    if (!use_gpu_ || !ws_) return;
    ws_->makeCurrent();
    gl_thread_ = std::this_thread::get_id();
}

void Renderer::setWindowFullscreen(bool fullscreen) {
    if (use_gpu_ && ws_) {
        ws_->setFullscreen(fullscreen);
        return;
    }
    if (window_) {
        SDL_SetWindowFullscreen(window_,
                                fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    }
}

bool Renderer::isWindowFullscreen() const {
    if (use_gpu_ && ws_) {
        return ws_->isFullscreen();
    }
    if (window_) {
        return (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
    }
    return false;
}

void Renderer::setWindowCursorVisible(bool visible) {
    if (use_gpu_ && ws_) {
        ws_->setCursorVisible(visible);
        return;
    }
    if (window_) {
        SDL_ShowCursor(visible ? SDL_ENABLE : SDL_DISABLE);
    }
}

}}
