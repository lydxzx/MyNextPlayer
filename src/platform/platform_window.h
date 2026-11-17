#ifndef MNP_PLATFORM_WINDOW_H
#define MNP_PLATFORM_WINDOW_H

// =====================================================================
// 【蓝图 K 项：平台原生化窗口层】窗口系统抽象（mpv vo 层同构）
//
// 三份实现：
//   window_x11.cpp   —— X11 + GLX（Linux，WSLg/XWayland 门禁可自动回归）
//   window_win32.cpp —— Win32 + WGL（Windows，真机人工验证）
//   window_sdl.cpp   —— SDL2 兜底（MNP_WINDOW=sdl；测试注入依赖 SDL 事件队列）
//
// 选择：MNP_WINDOW=native|sdl（2026-10-17 起默认 native；sdl 为显式兜底）。
//
// 【接口五要素（K 项立项）】建窗/事件翻译（MnpEvent）/swap + swap interval
// + 刷新率查询/HDR 元数据预留位/bypass compositor 预留位。第一轮实现子集
// （建窗/事件/swap/DPI/全屏），其余以下列接口预留：
//   - displayRefreshRate()      刷新率查询（P4.1 低延迟自定节奏 present 的前置）
//   - setHdrMetadata()          HDR 元数据（Win32 AdvancedColor swapchain；
//                               画质招牌"SDR tone mapping → 真 HDR 直通"）
//   - setBypassCompositor()     X11 _NET_WM_BYPASS_COMPOSITOR（低延迟）
// =====================================================================

#include <cstdint>
#include <string>

#include "platform/mnp_event.h"

extern "C" {
#include "platform/mnp_gl_host.h"
}

namespace jishi { namespace platform {

enum class WindowFlavor {
    NativeX11,
    NativeWin32,
    Sdl
};

// 从 MNP_WINDOW 解析（unset/无法识别 → 默认 native；sdl 需显式指定）
WindowFlavor resolveWindowFlavor();

// 编译期/运行期能力（诊断日志用）
bool nativeWindowCompiled();
bool nativeWindowSupported();   // 运行环境有可用显示连接

struct WindowConfig {
    int width = 0, height = 0;
    const char* title = "MyNextPlayer";
    bool resizable = true;
    bool gl = true;              // GL 模式：创建 GL 上下文（当前 3.3 Core）
    int gl_major = 3, gl_minor = 3;
    bool hidden = false;         // GL 探测/隐藏窗口
    // 【S2 消除首帧前空白窗】建窗时不映射/不显示，等首帧合成并 swap 后由
    // showWindow() 揭示——用户看到的第一个画面就是视频本身，而不是 1.3s 的
    // 未初始化表面（Win11 呈白 / WSLg 呈黑）。false = 行为完全不变。
    bool deferShow = false;
    // 启动引导窗口的居中提示文字（UTF-8）。nullptr = 普通播放窗口；
    // 播放器接管同一窗口前调用 setHintText(nullptr) 清掉提示。
    const char* hint = nullptr;
};

class IWindowSystem {
public:
    virtual ~IWindowSystem() = default;

    virtual bool createWindow(const WindowConfig& cfg) = 0;
    virtual void destroyWindow() = 0;
    virtual bool isOpen() const = 0;

    // 启动引导窗口：显示/清除居中提示文字（UTF-8）。默认 no-op。
    virtual void setHintText(const char* text) { (void)text; }

    // 非阻塞事件轮询；返回 false = 无事件（只消费线程安全队列，不碰窗口 API）
    virtual bool pollEvent(MnpEvent& out) = 0;

    // 【复检·输入延迟】是否有"已到达、尚未被 pollEvent 取走"的事件。
    // 渲染线程长睡前问一声：有事件就提前醒（帧压回队首，先处理输入，
    // 下一圈再睡剩余时长——due 是绝对墙钟时刻，两段睡眠拼同一目标）。
    // 语义是"提示"：允许漏报（OS 队列里还没泵进来的不算），不允许常驻
    // 误报（会拖垮节拍）。跨线程可查；默认 false = 后端无此能力。
    virtual bool hasPendingEvents() { return false; }

    // 【F2】窗口消息泵：只能在**创建窗口的 owner 线程**调用。
    // 渲染线程拆分后由 main 线程调用；SDL 兜底不支持拆分（线程亲和）。
    virtual void pumpEvents() {}

    // 【F2】owner 线程的可中断等待：有新消息立即返回，否则最多等 timeout_ms。
    // 不让 main 线程用 Sleep 轮询：Windows 默认 15.6ms 粒度会让按键/尺寸响应变钝。
    virtual void waitEvents(int timeout_ms) { delayMs(timeout_ms); }

    // 是否支持"owner 线程泵事件 + 另一个线程渲染"（Windows 原生实现为 true；
    // X11 无模态 resize 循环、SDL 线程亲和，均保持单线程旧路径）。
    virtual bool supportsEventThread() const { return false; }

    // GL 上下文操作（gl=true 且 createWindow 成功后有效）
    virtual void makeCurrent() = 0;
    // 把上下文从当前线程解绑（跨线程交接用；未建 GL 上下文时为 no-op）
    virtual void releaseCurrent() {}
    virtual void swapBuffers() = 0;
    virtual void setSwapInterval(int interval) = 0;
    virtual void* getProcAddress(const char* name) = 0;

    // 尺寸（逻辑 / Drawable=像素，后者含 DPI 缩放）
    virtual void getSize(int* w, int* h) = 0;
    virtual void getDrawableSize(int* w, int* h) = 0;

    // 全屏（桌面分辨率级；X11=_NET_WM_STATE_FULLSCREEN，Win32=WS_POPUP 覆盖）
    virtual void setFullscreen(bool fullscreen) = 0;
    // 【复检】窗口**实际**全屏状态。F 键 toggle 以此为准：
    //  · Win32：applyFullscreen 成功才翻标志（owner 线程异步生效后可查）
    //  · X11：EWMH 是请求不是命令，此值反映 _NET_WM_STATE 校验结果
    //  · SDL：SDL_GetWindowFlags
    // 默认 false——未覆盖的后端语义为"无全屏能力"，isFullscreen 恒 false。
    virtual bool isFullscreen() const { return false; }

    // 【全屏光标自动隐藏】显示/隐藏窗口光标（X11=空光标挂载；SDL=SDL_ShowCursor；
    // Win32=ShowCursor 计数、投递到 owner 线程执行并在销毁前恢复）。
    // 管线层按圈收敛并去重后才下发，实现侧仍做一层幂等；不支持的后端保持默认 no-op。
    virtual void setCursorVisible(bool visible) { (void)visible; }

    // 配合 WindowConfig.deferShow 使用：首帧就绪后把窗口显示出来。
    // 默认 no-op——未实现该能力的后端（或未设 deferShow 时）行为零变化。
    virtual void showWindow() {}

    // 桌面尺寸（建窗等比缩放依据；失败返回 0）
    virtual int desktopWidth() = 0;
    virtual int desktopHeight() = 0;

    // 【预留位】刷新率查询（Hz，0=未知）
    virtual float displayRefreshRate() { return 0.0f; }

    // 【预留位】HDR 元数据（Win32 AdvancedColor；当前 SDR tone mapping 不用）
    virtual bool setHdrMetadata(float max_cll, float max_fall) { return false; }

    // 【预留位】合成器绕过（X11 _NET_WM_BYPASS_COMPOSITOR；低延迟模式用）
    virtual void setBypassCompositor(bool bypass) { (void)bypass; }

    // 【蓝图 P 项 / P2.1 Windows】WGL_NV_DX_interop2 能力（D3D11VA→GL 零拷贝
    // 互操作前提）。仅 Win32 实现覆盖：建 GL 上下文时经 wglGetExtensionsStringARB
    // 探测并存成员（探测点见 window_win32.cpp createWglContext 尾部）；
    // 管线 load 阶段据此协商 transfer mode（interop=2 / sync=0）。
    virtual bool hasWglDxInterop() const { return false; }

    // 【第9章 R 项】原生窗口句柄（Win32=HWND，X11=Window id，SDL 兜底返回 nullptr）。
    // 为什么接口里要有它：D3D11 渲染后端的交换链必须挂在**同一个窗口**上
    // （`CreateSwapChainForHwnd`），而后端拿不到窗口系统的私有成员；用 void* 擦除
    // 句柄类型，避免这个跨平台头去 include windows.h。
    // 返回 nullptr 表示"该平台/该后端给不出原生句柄" ⇒ 调用方据此关掉 D3D11 路径
    // （能力门控，而不是猜）。
    virtual void* nativeHandle() const { return nullptr; }

    // 墙钟毫秒/睡眠（synchronizer 与管线节流共用语义；毫秒）
    virtual uint64_t ticksMs() = 0;
    virtual void delayMs(int ms) = 0;

    // GL 3.3 能力探测（隐藏窗口/上下文自建自清理；替换 main.cpp 测试窗口）
    virtual bool probeGl33() = 0;

    // 填充 C 侧宿主包（gl_renderer.c 消费；基类统一 trampoline）
    virtual void fillGlHost(MnpGlHost* host) = 0;

    virtual const char* name() const = 0;
};

// 工厂：按 MNP_WINDOW 选择；native 编译期不支持或运行期无显示 → 自动落 Sdl
// （并打日志）。返回堆对象，调用方 delete。
IWindowSystem* createWindowSystem();

// 【启动引导窗→播放器交接】把已建好的窗口交给下一次 createWindowSystem()：
// 播放器内核建 Renderer 时取走同一实例，createWindow() 因窗口已存在直接复用，
// 从而"拖入文件后在同一窗口内起播"，不关窗再开窗。
void offerWindowSystem(IWindowSystem* ws);

// 引导文字能力：平台后端能否把 sample_utf8 这段文本**逐字**画出来。
// 传样本而不是布尔"支持中文"，是因为缺字形的表现是方块——只有确认每个
// 码点都有字形才算能画。判否时调用方必须退回纯 ASCII。
bool platformCanRenderCjk(const char* sample_utf8);

// 各实现构造函数（window_*.cpp 提供；跨 TU 工厂路由用）
IWindowSystem* makeSdlWindowSystem();
#if !defined(_WIN32)
IWindowSystem* makeX11WindowSystem();
#endif
#if defined(_WIN32)
IWindowSystem* makeWin32WindowSystem();
#endif

}} // namespace jishi::platform

#endif // MNP_PLATFORM_WINDOW_H
