#ifndef GPU_API_H
#define GPU_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 【前向声明】避免暴露具体实现细节
typedef struct SDL_Renderer SDL_Renderer;

// GL 宿主包（窗口+上下文归 IWindowSystem 所有）：
// init 第二参改为 void* gl_host（MnpGlHost*，src/platform/mnp_gl_host.h）。
// 像素格式/上下文/swap 全由宿主提供，GPU 后端不再触碰 SDL。

// 【像素格式常量】YUV420P/NV12/NV21 数值沿用 FFmpeg AVPixelFormat（历史约定）
// 【10-bit 直通】新增格式使用独立 ID 段：FFmpeg 枚举数值随版本与条件编译（如 FF_API_XVMC）
// 变化不可依赖，由 C++ 侧（renderer.cpp）显式映射 AVPixelFormat → MNP 格式
#define MNP_PIX_FMT_YUV420P 0   // 三平面 8-bit
#define MNP_PIX_FMT_NV12    23  // 两平面：Y + UV 交错（U 在前）
#define MNP_PIX_FMT_NV21    24  // 两平面：Y + UV 交错（V 在前）
#define MNP_PIX_FMT_P010        1000  // 两平面 10-bit：Y + UV 交错，采样在 16-bit 高 10 位（R16 + RG16）
#define MNP_PIX_FMT_YUV420P10   1001  // 三平面 10-bit planar（R16 × 3）

// YUV→RGB 转换矩阵选择（与 FFmpeg AVColorSpace 解耦的稳定 ID）
#define MNP_CSP_BT601   0   // BT.601 / smpte170m / bt470bg（SD 惯例）
#define MNP_CSP_BT709   1   // BT.709（HD 惯例）
#define MNP_CSP_BT2020  2   // BT.2020 NCL（UHD/HDR 容器惯例）
// 像素值域
#define MNP_RANGE_LIMITED 0  // tv/MPEG：Y[16,235] UV[16,240]
// 传递函数（HDR tone mapping 判定）
#define MNP_TRC_SDR  0       // SDR（gamma 2.2/BT.1886 惯例，直通）
#define MNP_TRC_PQ   1       // SMPTE ST 2084（HDR10）
#define MNP_TRC_HLG  2       // ARIB STD-B67（HLG）
#define MNP_RANGE_FULL    1  // full/JPEG：Y[0,255] UV[0,255]

// 【视频帧数据结构】YUV 格式
typedef struct {
    uint8_t* planes[3];     // Y, U, V 平面指针
    int stride[3];          // 每行字节数
    int width;              // 视频宽度
    int height;             // 视频高度
    int format;             // 像素格式（AV_PIX_FMT_YUV420P 等）
    int color_space;        // MNP_CSP_*（由 renderer.cpp 按 AVFrame 标记映射）
    int color_range;        // MNP_RANGE_*
    int color_trc;          // MNP_TRC_*（HDR tone mapping 判定）
} GpuVideoFrame;

typedef struct {
    float x, y, w, h;       // 视频显示矩形，可为负/超出 drawable（fill 裁剪）
    float u0, v0, u1, v1;   // 与显示矩形对应的源 UV 窗口
} GpuVideoRect;

// 三后端唯一的视频取景几何：0=适应，1=填充，2=拉伸。
static inline GpuVideoRect gpu_video_rect(float dx, float dy,
                                          float dw, float dh,
                                          float vw, float vh, int mode) {
    GpuVideoRect r = {dx, dy, dw, dh, 0.0f, 0.0f, 1.0f, 1.0f};
    if (vw <= 0.0f || vh <= 0.0f || dw <= 0.0f || dh <= 0.0f) return r;
    if (mode == 2) return r;
    const float sx = dw / vw;
    const float sy = dh / vh;
    const float s = mode == 1 ? (sx > sy ? sx : sy) : (sx < sy ? sx : sy);
    r.w = vw * s;
    r.h = vh * s;
    r.x = dx + (dw - r.w) * 0.5f;
    r.y = dy + (dh - r.h) * 0.5f;
    if (mode == 1) {
        const float visible_w = dw / s;
        const float visible_h = dh / s;
        r.u0 = (vw - visible_w) * 0.5f / vw;
        r.v0 = (vh - visible_h) * 0.5f / vh;
        r.u1 = 1.0f - r.u0;
        r.v1 = 1.0f - r.v0;
    }
    return r;
}

// 视频显示缩放比（显示像素 / 源像素），从取景几何 gpu_video_rect 导出。
// fit/fill 两轴同一个等比 s（等比缩放）；stretch（mode 2）各轴独立 = 目标/源。
// GL 侧 lanczos 核宽与 linear-light 判据吃这个值；D3D11 侧的等价量是
// vw/(video_w*uvwin_w) 与 vh/(video_h*uvwin_h)，两者同源同值。
// 守卫口径与 gpu_video_rect 一致：尺寸非正 ⇒ (1,1)（不做缩放）。
static inline void gpu_video_scale(float dw, float dh, float vw, float vh, int mode,
                                   float* out_x, float* out_y) {
    float sx = 1.0f, sy = 1.0f;
    if (dw > 0.0f && dh > 0.0f && vw > 0.0f && vh > 0.0f) {
        GpuVideoRect r = gpu_video_rect(0.0f, 0.0f, dw, dh, vw, vh, mode);
        sx = r.w / vw;
        sy = r.h / vh;
    }
    if (out_x) *out_x = sx;
    if (out_y) *out_y = sy;
}

// 【GPU API 抽象接口】统一的"遥控器"
typedef struct {
    // 初始化 GPU 上下文（gl_host = MnpGlHost*，窗口+GL 上下文宿主包）
    // 返回 0 表示成功，负数表示失败
    int (*init)(void* ctx, void* gl_host, int width, int height);
    
    // 上传视频帧到 GPU 纹理。0=成功，负数=失败
    int (*upload_frame)(void* ctx, const GpuVideoFrame* frame);
    
    // 渲染当前帧（**只绘制，不呈现**——见下面 swap 的约定）。0=成功，负数=失败
    int (*render)(void* ctx, int x, int y, int w, int h);
    
    // 【OpenGL 字幕支持】渲染字幕到屏幕
    void (*render_subtitles)(void* ctx, void* ass_image_list);
    
    // 【修复】设置暂停状态（控制清屏行为）
    void (*set_paused)(void* ctx, int paused);

    // 【方案1】确保纹理配置（w/h/平面布局），必要时重建纹理与 PBO
    // two_plane: 1=双平面, 0=YUV420P 三平面(R8×3)
    // ten_bit: 1=P010(YUV10 双平面 R16+RG16)/YUV420P10 三平面 R16，0=8-bit
    // 10-bit interop：双平面+ten_bit=1 → R16+RG16（CUDA D2A 按 16-bit 拷入）
    void (*ensure_config)(void* ctx, int w, int h, int two_plane, int ten_bit, int uv_swap);

    // 【方案1】获取视频平面纹理 ID（y/uv/u/v，未创建的为 0）
    void (*get_video_textures)(void* ctx, unsigned int* y, unsigned int* uv,
                               unsigned int* u, unsigned int* v);

    // 设置当前帧的色彩空间/值域/传递函数（interop 零拷贝路径不经
    // upload_frame，由调用方显式推送；uniform 在下次 render 时生效）
    void (*set_colorspace)(void* ctx, int color_space, int color_range, int color_trc);

    // 窗口缩放模式：0=适应(letterbox) 1=填充(裁剪溢出) 2=拉伸(忽略宽高比)
    void (*set_view_mode)(void* ctx, int mode);

    // tone mapping 源峰值（MaxCLL/203，SDR 白=1 的倍数；0=按 TRC 默认）
    void (*set_tonemap_peak)(void* ctx, float peak);

    // 同 API 直采：把解码器自己的 D3D11 纹理交给后端，
    // 后端用**帧自带的设备**（AVFrame->hw_frames_ctx）建平面 SRV 直接采样，
    // 全程不碰 WGL/GL、不做跨 API 共享、不回读 CPU。
    // 参数是擦成 void* 的 AVFrame*（C 头不 include avcodec 只为拿这一个指针，
    // 擦除更省事，也和上面的 interop_present 同风格）。
    // 返回 0=已呈现；-1=失败（调用方置降级标志，交给管线退回 CPU 路径）。
    int (*present_hw_frame)(void* ctx, void* av_frame);

    // 渲染侧适配器的名字（GL 路径=GL_RENDERER，D3D11 路径=IDXGIAdapter1 描述）。
    // 管线的「解码卡即渲染卡」能力门控两端都要能问出这个名字，
    // 否则它只能靠 GL 词汇，第二条后端就没法参加同一个判断。
    const char* (*adapter_name)(void* ctx);

    // 合成栅格周期（纳秒/帧），0 = 这个后端不知道。
    // 只给**问出来的**值，不给标称值：#103 之后要把"每帧停几个 vsync"变成确定排布，
    // 用错栅格（例如把 59.94 当 60）会把不规则性自己造出来。NULL 槽 = 无此能力
    // （与 present_hw_frame 一样按"槽为空即不支持"处理；表是 calloc 建的，#92）。
    long long (*vsync_ns)(void* ctx);

    // 视频 pass 的 **GPU 实测耗时**（ms）。三个取值口径必须分清，否则
    // "量不到"与"量到 0"在日志里长得一样（这就是 d3d11 臂 gpums 恒 0.0 的成因）：
    //   < 0  这个后端不提供该能力（槽为 NULL，或探测过确实不可用）
    //   = 0  能力可用，但还没有回收到的样本（查询结果滞后几帧）
    //   > 0  最近若干个已完成查询的滑动均值
    // GL 用 GL_ARB_timer_query，D3D11 用 ID3D11Query 时间戳 + disjoint，两边报的是
    // **同一个统计量**（8 槽环、0.7/0.3 滑动均值），否则"谁快"比的不是同一件事。
    double (*video_pass_ms)(void* ctx);

    // 自适应降分辨率渲染除数：0=关（原生分辨率），2=半分辨率
    // （视频 pass 渲染到半分辨率 FBO 再 blit 放大；字幕/OSD/进度不受影响）
    void (*set_render_scale)(void* ctx, int divisor);
    // 这个后端是否真的实现了 render_scale。NULL = 没实现
    // （D3D11/Vulkan 的空槽）；上层据此关闭自适应，避免"OSD 说降了、画面没降"。
    int (*render_scale_supported)(void* ctx);

    // 截图：把当前后备帧存为 PPM。调用方需在 swap 前调用，
    // 并传入 drawable 尺寸（GL 上下文可能不在当前线程 current，
    // SDL_GL_GetCurrentWindow 不可靠；由持有窗口的 Renderer 提供）
    int (*save_screenshot)(void* ctx, const char* path, int drawable_w, int drawable_h);

    // D3D11VA interop 零拷贝（WGL_NV_DX_interop2）：
    // 传入解码器 D3D11 array 纹理（ID3D11Texture2D*，经 void* 擦除）与 slice 序号，
    // 后端完成"GPU 内拷贝到可共享纹理 + GL 注册 + keyed mutex 锁定"，随后调用方
    // 直接 render() 采样；返回 0 成功 / -1 失败（调用方 setTransferMode(0) 走
    // 同步 CPU 回读降级）。非 Windows / 非 GL 后端恒为 NULL（调用方判空）。
    int (*interop_present)(void* ctx, void* d3d11_texture, int slice_index,
                           int w, int h, int ten_bit);

    // 呈现（present）与绘制**分开**的后端实现这个槽。0=成功，负数=失败。
    // 管线约定：截图/像素 dump 都发生在 swap 之前（内容才有效）。GL 路径的 present
    // 由窗口系统（WGL SwapBuffers）完成 ⇒ 这里恒 NULL；D3D11 的交换链归后端，
    // 绘制时必须把 Present 攒到这里，由调用方在 dump/截图之后统一触发。
    int (*swap)(void* ctx);

    // 取一次后端故障（设备移除/TDR/重置）。返回 1 表示有故障并把原因
    // 写进 buf（取走后清零，避免每帧重复报）；0 = 当前无故障。NULL 槽 = 后端不提供
    // （GL/Vulkan 走窗口系统，故障由各自路径处理）。上层据此**明确报错退出**，
    // 而不是让 Present 的错误被丢掉后画面静默冻结。
    int (*take_fault)(void* ctx, char* buf, int buflen);

    // 把一张 RGBA8 位图按 alpha 混合叠在当前画面上（**不 present**）。
    // 矩形由调用方以 **drawable 像素、左上原点、浮点** 给出：几何只有一份口径，
    // 两条后端才谈得上"逐层比色"。GL 后端此槽恒 NULL（它沿用 gl_render_osd/
    // progress/spectrum 自己的 NDC 数学，一行不动，避免把 21 个像素门禁拖进来）。
    // dirty=0 = 位图内容与上次相同，后端可跳过上传（与 GL 的脏区跳过同语义）。
    // slot = 层的身份（0=OSD 1=进度条 2=频谱…）：后端按 slot 各存一份纹理与脏标志。
    //        不这么做的话 OSD(640x60) 与进度条(640x10) 交替出现会**每帧重建两张纹理**
    //        ——GL 侧本来就是每层一个 static 纹理，这里跟它对齐。
    void (*draw_rgba_layer)(void* ctx, const unsigned char* rgba, int w, int h,
                            float x, float y, float rw, float rh, int dirty, int slot);

    // 【覆盖层合成】把一张 UI 位图（OSD 顶栏 / 进度条 / 频谱）按各后端自有几何叠到
    // 当前画面（**不 present**）。与 draw_rgba_layer 的区别：几何口径留给后端自己
    // （GL 沿用自身 NDC 数学；像素式由 D3D11/VK overlay 壳各自按同一公式自算），调用方只给位图与
    // 窗口客户区尺寸。slot: 0=OSD 顶栏 1=进度条 2=频谱（与 draw_rgba_layer 同族编号）。
    // bitmap=RGBA8；video_w/video_h=窗口客户区尺寸；dirty=0 位图未变可跳过重上传
    // （频谱槽恒 1，后端内部忽略）。NULL 槽 = 后端未实现（上层什么都不做）。
    void (*draw_overlay_layer)(void* ctx, int slot, const unsigned char* bitmap,
                               int bitmap_w, int bitmap_h, int video_w, int video_h,
                               int dirty);

    // 清理资源
    void (*destroy)(void* ctx);
    
    // 获取后端名称（用于日志）
    const char* (*get_name)(void);
    
    // 私有数据指针（由具体实现管理）
    void* priv;
} GpuApi;

// 【工厂函数】创建具体的 GPU 后端实例
// 调用者负责调用 api->destroy() 和 free(api)
GpuApi* gpu_api_create_gl(void);   // OpenGL 后端
GpuApi* gpu_api_create_vk(void);   // Vulkan 后端
GpuApi* gpu_api_create_d3d11(void); // Direct3D11 后端（仅 Windows；其它平台返回 NULL）

#ifdef __cplusplus
}
#endif

#endif // GPU_API_H
