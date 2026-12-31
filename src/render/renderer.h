#ifndef RENDERER_H
#define RENDERER_H

#include <string>
#include <vector>

#include "common/i_renderer.h"

extern "C" {
    #include <SDL2/SDL.h>
    #include <libswscale/swscale.h>
    #include "../video/out/gpu_renderer.h"
#ifndef _WIN32
    #include "../video/out/vaapi_egl.h"   // 【VAAPI 零拷贝】导入通道句柄（Linux）
#endif
}

#include <memory>
#include <thread>   // std::thread::id 记录 GL 上下文所绑线程
#include "platform/platform_window.h"  // 窗口系统抽象

namespace jishi { namespace render {
    class Renderer : public IRenderer {
    public:
        Renderer();
        ~Renderer();
        bool init(int width, int height, const char* title) override;
        bool render(AVFrame* frame) override;   // 返回这一帧是否真的合成上屏
        void cleanup() override;

        // 覆盖层与探测入口（调度层原来直接摸 GL 私件，见
        // include/common/i_renderer.h 的说明）。实现体与搬之前的调用逐行等价。
        bool gpuPathActive() const override;
        std::string gpuRendererName() const override;
        double gpuVideoPassMs() override;
        double gpuVsyncNs() override;      // <0=没这能力，0=这次没问到
        // 本会话是否因"GPU 渲染器建不起来"而 init 失败。
        // 与"媒体文件坏了"分开：只有前者值得换个后端重开一次。
        bool initFailedForBackend() const { return renderer_init_failed_; }
        bool gpuOverlayTargetReady() const override;
        void setOverlayPausedFlag(bool paused) override;
        bool drawSubtitles(void* ass_images) override;
        bool drawOsd(unsigned char* bitmap, int bitmap_w, int bitmap_h,
                     bool dirty) override;
        bool drawProgress(unsigned char* bitmap, int bitmap_w, int bitmap_h,
                          bool dirty) override;
        bool drawSpectrum(unsigned char* bitmap, int bitmap_w, int bitmap_h) override;
        bool drawBitmapSubtitles(unsigned char* rgba, int bitmap_w, int bitmap_h,
                                 bool dirty) override;
        
        void onResize(int width, int height);
        
        SDL_Renderer* getSdlRenderer() const { return sdl_renderer_; }
        SDL_Window* getWindow() const { return window_; }

        // ── 窗口系统统一出口（GL 模式走 IWindowSystem；SW 模式 SDL 直译） ──
        // 非阻塞事件轮询（SDL_Event 不再上抛，controller 只见 MnpEvent）
        bool pollWindowEvent(jishi::platform::MnpEvent& ev);
        // 【复检·输入延迟】是否有窗口事件待处理（渲染线程分片睡眠的片间探测）：
        // GPU 路径=窗口系统 hasPendingEvents；SW 路径=SDL 直查；无窗口（headless）恒 false。
        bool hasPendingWindowEvents();
        // 交换后备缓冲（GL 模式）；返回是否成功
        bool swapWindow();

        // ── 窗口/消息泵与渲染循环解耦（仅原生 Win32 窗口后端） ──
        // 为什么：Win32 的拖动边框/标题栏由系统进入**模态 resize/move 循环**，
        // 单线程架构下整条渲染+输入处理跟着停摆（VLC/GStreamer/MPC-HC 都是
        // 独立 vout/呈现线程 + 窗口线程泵消息）。拆分后：main 只做 owner 线程
        // 的 PeekMessage/DispatchMessage，渲染循环在独立线程继续跑。
        bool supportsRenderThreadSplit() const;
        void pumpWindowEvents();          // owner 线程调用（main）
        void waitWindowEvents(int timeout_ms);
        // 宿主接管消息泵后置 true：渲染线程的 pollWindowEvent 只消费队列，
        // 绝不在非 owner 线程 DispatchMessage（Win32 窗口 API 的线程归属）。
        void setExternalEventPump(bool on) { external_event_pump_ = on; }
        // GL 上下文跨线程交接：先 release，渲染线程 start 时 take；
        // 渲染线程退出后 main 再 take 回来（cleanup/换台仍由 main 做）。
        void releaseGlCurrent();
        void takeGlCurrent();
        // 取一次后端故障（D3D11 设备移除/TDR/重置）。无故障或无此能力
        // 返回 false；有故障时 why 为原因，并已从后端取走（只报一次）。
        bool takeRenderFault(std::string& why);
        // 全屏切换（GL 模式走窗口系统；SW 模式保持 SDL）
        void setWindowFullscreen(bool fullscreen);
        // 【复检】窗口实际全屏状态（GL=窗口系统查询；SW=SDL 窗口标志）。
        // F 键 toggle 以此为准：WM 拒绝全屏/时机未到时重按可重试，
        // 不依赖管线侧的期望值。
        bool isWindowFullscreen() const;
        // 【全屏光标自动隐藏】窗口光标显隐（GL=窗口系统；SW=SDL 光标）。
        // 调用方（管线）已按圈去重，这里直接转发。
        void setWindowCursorVisible(bool visible);
        const jishi::platform::IWindowSystem* windowSystem() const { return ws_.get(); }

        // 【消除首帧前空白窗】配合 WindowConfig.deferShow：窗口建好后先不
        // 显示，首帧合成并 swap 之后由管线揭示。跨平台（三后端各自实现，
        // IWindowSystem 默认 no-op）。幂等，未延迟时调用无副作用。
        void revealWindow();
        // 是否仍在等待揭示（兜底用：首帧迟迟不来时也要让窗口出现）
        bool windowDeferred() const { return !win_revealed_; }

        // 【方案1】CUDA 零拷贝支持
        bool probeCudaInterop();            // load 阶段探测 CUDA-GL interop（GL 上下文当前）
        // 是否仍有任一路径处于 interop 破裂状态（仅诊断/换源日志用，不参与选路）。
        bool anyInteropBroken() const {
            return cuda_health_.broke || vaapi_health_.broke ||
                   d3d11_health_.broke || direct_health_.broke ||
                   generic_health_.broke;
        }
        // 管线运行期是否需要把该 HW 帧降级为 CPU 传输：按当前渲染后端实际使用的
        // 路径判定（use_d3d11_ 直采后端看 direct_health_，GL 后端看 d3d11_health_），
        // 不被未使用路径的破裂标志连带污染。
        bool interopBrokenForFormat(int av_pix_format) const;
#ifndef _WIN32
        // 【VAAPI 零拷贝】load 阶段探测 EGL dma-buf 导入能力（GL 上下文当前）。
        // 失败只表示"不支持"，解码器继续走同步 DtoH，不影响可播性。
        bool probeVaapiEglInterop();
        bool vaapiEglReady() const { return vaapi_egl_ != nullptr; }
#endif
        // 渲染后端是否为 D3D11（管线据此决定传输模式 3 与日志措辞）
        bool usingD3D11() const { return use_gpu_ && use_d3d11_; }
        // 换文件时复位。此前 interop_broke_ 只置 true、无人复位 ⇒
        // 一次瞬时失败（驱动抖动/显存压力）就让**整个进程余生**都走 CPU 回读，
        // 而 D3D11VA 的回读是 25~43ms/帧。只在 load() 复位（每片一次），
        // 不在帧内或 seek 时复位 ⇒ 不会出现单文件内的每帧重试风暴。
        void resetInteropHealth() {
            cuda_health_ = InteropHealth{};
            vaapi_health_ = InteropHealth{};
            d3d11_health_ = InteropHealth{};
            direct_health_ = InteropHealth{};
            generic_health_ = InteropHealth{};
        }
#ifdef _WIN32
        // D3D11VA interop 零拷贝（WGL_NV_DX_interop2）
        // load 阶段协商用：窗口系统建上下文时的 WGL_NV_DX_interop2 探测结果
        bool d3d11InteropAvailable() const;
#endif

        int getWidth() const { return width_; }
        // 覆盖层布局坐标系 = drawable（物理客户区）。窗口缩放/最大化
        // 后由管线把这对值同步到新的 drawable，控制栏/OSD 按 1:1 重新排版；
        // 视频尺寸只由 frame 宽高参与取景，与这套坐标系无关。
        void setLayoutSize(int w, int h) {
            if (w > 0 && h > 0) { width_ = w; height_ = h; }
        }
        // 窗口 drawable 尺寸（鼠标坐标空间）；无窗口系统时回落渲染尺寸
        void getDrawableSize(int* w, int* h) const {
            if (ws_) { ws_->getDrawableSize(w, h); return; }
            if (w) *w = width_;
            if (h) *h = height_;
        }
        int getHeight() const { return height_; }
        
        // MNP_DUMP_FRAME=N：将第 N 帧（含字幕/OSD 合成后）转储为
        // /tmp/mnp_frame_N.ppm，供 bench/verify_p2.2*.sh 比色验证。
        // frame_pts：该帧的**容器原始**媒体时间（秒，<0=未知），一并写进 dump 日志行——
        // 门禁按"渲染圈数"取帧，圈数相同不代表媒体帧相同（一路丢帧就会错帧），
        // 没有这个戳就没法把"时序抖动导致的取错帧"和"真的呈现偏差"区分开。
        // frame_rel：同一帧**相对首个视频 PTS** 的时间（秒）——字幕/OSD/进度条全部走
        // 这条轴（getCurrentTime() 就是这个纪元）。MPEG-TS 夹具的首个
        // PTS 不是 0（ffmpeg 默认偏 1.4547s），所以"按原始 PTS 锚 2.6s"实际取到的是
        // 播放 1.17s 那一帧——那帧上还没有字幕，于是"字幕没上屏"被误读成渲染缺陷
        //（就是这么错的）。MNP_DUMP_PTS 因此改用 frame_rel 判定，日志同时打两个值。
        void dumpFrameIfNeeded(double frame_pts, double frame_rel);

        // 覆盖层锚点三档，**同时**就是后端里层槽位的编号（0=OSD 顶栏(左对齐)
        // 1=进度条(满宽贴底) 2=频谱(贴左下，进度条上方 14px)）——槽位按层各存一份
        // 纹理与脏标志，别再"按尺寸复用一张纹理"，那会让 OSD 与进度条交替时每帧重建纹理。
        // 像素式矩形数学由各后端壳按同一公式自算（见 d3d11/vk overlay 壳），公式必须
        // 与 GL 侧 osd/progress/spectrum 逐式相同，否则"逐层比色"量的就不是同一块像素。
        enum LayerAnchor { kLayerTop = 0, kLayerBottom = 1, kLayerBottomLeft = 2 };

        // 窗口缩放模式：0=适应 1=填充 2=拉伸（GL 路径生效）
        void setViewMode(int mode);
        int getViewMode() const { return view_mode_; }

        // tone mapping 源峰值（MaxCLL/203；0=按 TRC 默认）
        void setTonemapPeak(float peak);

        // 降分辨率渲染除数：0=关 2=半分辨率（GL 路径生效）
        void setRenderScale(int divisor);
        int getRenderScale() const { return render_scale_; }
        // 当前后端是否真的实现了 render_scale（GL=是；D3D11/Vulkan=否）
        bool renderScaleSupported() const;

        // 截图：后备帧 → PPM 文件（GL 路径，需在渲染循环中调用）
        bool saveScreenshot(const std::string& path);
    private:
        // 【方案1】HW 帧（AV_PIX_FMT_CUDA）零拷贝上传：注册 GL 纹理 + CUDA 设备拷贝
        bool uploadCudaFrameZeroCopy(AVFrame* frame);
        struct InteropHealth {
            int streak = 0;
            bool broke = false;
        };
        // 测试探针：验证各 interop 路径失败计数与破裂状态相互独立。
        friend struct InteropHealthTest;
        friend struct RendererTestAccess;   // 私有回归测试访问桥（注入窗口系统）
        // 按路径（cuda.interop / vaapi.egl / d3d11.interop / d3d11.direct）分别
        // 维护连续失败计数与破裂标志：互不连带、成功只清本路径计数。
        InteropHealth& healthForEvent(const char* event);
        bool noteInteropFailure(const char* event, const char* reason);
        void noteInteropSuccess(const char* event);
        InteropHealth cuda_health_;
        InteropHealth vaapi_health_;
        InteropHealth d3d11_health_;
        InteropHealth direct_health_;
        InteropHealth generic_health_;
#ifndef _WIN32
        // 【VAAPI 零拷贝】DRM_PRIME 平面 → EGLImage → GL 纹理（不落 CPU）
        // 返回值：0=成功；>0=帧级解码错误（丢弃本帧，interop 保持）；
        //         <0=interop 失败（计入连续失败，达阈值才判定破裂）
        int uploadVaapiFrameEgl(AVFrame* frame);
        std::string vaapi_err_;          // 最近一次绑定失败原因（日志用）
        struct VaapiEgl* vaapi_egl_ = nullptr;
#endif
#ifdef _WIN32
        // D3D11VA HW 帧（AV_PIX_FMT_D3D11）零拷贝上传：
        // GPU 内拷贝到可共享纹理 + WGL_DX 注册 + keyed mutex 锁定
        bool uploadD3D11FrameInterop(AVFrame* frame);
#endif
        SDL_Window* window_ = nullptr;
    SDL_Renderer* sdl_renderer_ = nullptr;
    SDL_Texture* texture_ = nullptr;
    // GL 模式窗口系统（X11/Win32/SDL 兜底）+ C 宿主包
    std::unique_ptr<jishi::platform::IWindowSystem> ws_;
    // GL 上下文当前绑定在哪条线程。上下文由 init() 所在线程创建并对它
    // 当前；渲染循环却可能跑在别的线程上（单测用 std::thread 起 start()、
    // Qt/宿主嵌入走外部上下文），而三后端的 makeCurrent() 此前**没有任何调用点**
    // ——Windows 下表现为：第一个待懒解析的 GL 入口点解成 NULL 并被直接调用 →
    // SEGFAULT（Linux 驱动宽容，只是画不出东西）。故在线程切换时补绑一次。
    std::thread::id gl_thread_{};
    // 默认 false：单线程旧路径由渲染循环自己泵消息（Win32 PeekMessage）；
    // main 拆分后置 true，泵迁到 owner 线程，渲染线程只消费线程安全队列。
    bool external_event_pump_ = false;
    void ensureGlCurrent();
    // true = 窗口已显示或本就不需延迟显示；延迟时由 revealWindow() 置真
    bool win_revealed_ = true;
    MnpGlHost gl_host_{};
        SwsContext* sws_ctx_ = nullptr;
        // 软件回退路径 4:2:2/4:4:4 中转用 SwsContext（成员所有：跨实例不共享，
        // cleanup 时释放）。
        SwsContext* conv_sws_ctx_ = nullptr;
        uint8_t* rgb_buffer_ = nullptr;
        // 8bit 三平面直传开关（MNP_8BIT_3PLANE，默认关）：
        // 关 = 旧路径 U/V 交错成 NV12 再上传（逐字节与旧版一致，多一次
        // ~width*height/2 的 CPU 拷贝）；开 = Y/U/V 三张 R 纹理原样直传。
        bool yuv8_3plane_ = false;
        // 【反证】MNP_INJECT_RENDER_FAIL=1：render() 恒回报"没上屏"（默认关）
        bool inject_render_fail_ = false;
        std::vector<unsigned char> packed_uv_;
        int width_ = 0;
        int height_ = 0;
        
        // 【软件模式格式跟踪】用于动态重建 SwsContext
        int current_src_format_ = -1;
        int current_sws_width_ = 0;
        int current_sws_height_ = 0;
        
        GpuRenderer gpu_renderer_;
        bool use_gpu_ = false;
        // 当前 GPU 后端是不是 D3D11（决定帧走直采还是 interop/GL）
        bool renderer_init_failed_ = false;   // 见 initFailedForBackend()
    bool use_d3d11_ = false;
        // Vulkan 呈现后端（与 D3D11 同形：原生窗口/自 present/无 GL 上下文）
        bool use_vk_ = false;
        // 上一帧零拷贝使用的纹理配置（宽/高/位深）。配置一变，gl_ensure_config
        // 会删旧纹理重建；必须在那之前注销绑定在旧纹理上的 CUDA 资源。
        int interop_cfg_w_ = -1;
        int interop_cfg_h_ = -1;
        int interop_cfg_10bit_ = -1;
        int view_mode_ = 0;           // 窗口缩放模式（0=适应 1=填充 2=拉伸）
        int render_scale_ = 0;        // 降分辨率除数（0=关 2=半分辨率）
    };
}}
#endif
