// =====================================================================
// 【平台原生化窗口层】SDL2 兜底窗口系统
//
// 把现有 SDL 建窗/事件/swap 全量包进 IWindowSystem：
//   - MNP_WINDOW=sdl 显式选择；native 编译/运行期不可用时自动回落
//   - 事件翻译 SDL_Event → MnpEvent（与 X11/Win32 翻译同表语义）
//   - 行为与改造前 SDL 主路径逐项对齐（门禁基线不受影响）
// =====================================================================

#include "platform/platform_window.h"
#include "platform/window_common.h"
#include "util/log.h"
#if !defined(_WIN32)
#include "platform/window_icon.h"
#endif

#include <cstdio>
#include <cstring>
#include <vector>

#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>
#ifdef _WIN32
#include <SDL2/SDL_syswm.h>   // SDL 窗口也要能交出 HWND（D3D11 建交换链用）
#endif

namespace jishi { namespace platform {

namespace {

// 键码翻译：SDL_Keycode → MnpKey（未修饰基础键码语义，与 X11 index-0 对齐）
MnpKey sdlKeysymToMnpKey(SDL_Keycode ks) {
    switch (ks) {
        case SDLK_LEFT: return MnpKey::Left;
        case SDLK_RIGHT: return MnpKey::Right;
        case SDLK_UP: return MnpKey::Up;
        case SDLK_DOWN: return MnpKey::Down;
        case SDLK_SPACE: return MnpKey::Space;
        case SDLK_ESCAPE: return MnpKey::Escape;
        case SDLK_TAB: return MnpKey::Tab;
        case SDLK_BACKSPACE: return MnpKey::Backspace;
        case SDLK_RETURN: return MnpKey::Enter;
        case SDLK_HOME: return MnpKey::Home;
        case SDLK_END: return MnpKey::End;
        case SDLK_INSERT: return MnpKey::Insert;
        case SDLK_DELETE: return MnpKey::Delete;
        case SDLK_PAGEUP: return MnpKey::PageUp;
        case SDLK_PAGEDOWN: return MnpKey::PageDown;
        case SDLK_LEFTBRACKET: return MnpKey::LeftBracket;
        case SDLK_RIGHTBRACKET: return MnpKey::RightBracket;
        case SDLK_PERIOD: return MnpKey::Period;
        case SDLK_COMMA: return MnpKey::Comma;
        case SDLK_MINUS: return MnpKey::Minus;
        case SDLK_PLUS: return MnpKey::Plus;
        case SDLK_EQUALS: return MnpKey::Equals;
        case SDLK_SLASH: return MnpKey::Slash;
        case SDLK_BACKSLASH: return MnpKey::Backslash;
        case SDLK_SEMICOLON: return MnpKey::Semicolon;
        case SDLK_QUOTE: return MnpKey::Quote;
        case SDLK_HASH: return MnpKey::Hash;
        default: break;
    }
    if (ks >= SDLK_F1 && ks <= SDLK_F12) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::F1) + (ks - SDLK_F1));
    }
    if (ks >= SDLK_a && ks <= SDLK_z) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::A) + (ks - SDLK_a));
    }
    if (ks >= SDLK_0 && ks <= SDLK_9) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::Num0) + (ks - SDLK_0));
    }
    return MnpKey::Unknown;
}

// SDL 事件 → MnpEvent 翻译（三后端统一语义）
bool translateSdlEvent(const SDL_Event& ev, MnpEvent& out) {
    switch (ev.type) {
        case SDL_QUIT:
            out.type = MnpEventType::Quit;
            return true;
        case SDL_DROPFILE:
            // SDL 每次事件带一条路径；调用方负责 SDL_free(ev.drop.file)。
            out.type = MnpEventType::DropFile;
            out.drop_path = ev.drop.file ? ev.drop.file : "";
            if (ev.drop.file) SDL_free(ev.drop.file);
            return true;
        case SDL_WINDOWEVENT:
            switch (ev.window.event) {
                case SDL_WINDOWEVENT_EXPOSED:
                case SDL_WINDOWEVENT_RESTORED:
                    out.type = MnpEventType::Redraw;
                    return true;
                case SDL_WINDOWEVENT_SIZE_CHANGED:
                    out.type = MnpEventType::Resize;
                    out.window_w = ev.window.data1;
                    out.window_h = ev.window.data2;
                    return true;
                case SDL_WINDOWEVENT_FOCUS_GAINED:
                    out.type = MnpEventType::FocusGained;
                    return true;
                case SDL_WINDOWEVENT_FOCUS_LOST:
                    out.type = MnpEventType::FocusLost;
                    return true;
                case SDL_WINDOWEVENT_CLOSE:
                    // WM_DELETE_WINDOW / WM_CLOSE 的 SDL 对应：窗口管理器请求关窗。
                    out.type = MnpEventType::Quit;
                    return true;
                default:
                    return false;
            }
        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            MnpKey k = sdlKeysymToMnpKey(ev.key.keysym.sym);
            if (k == MnpKey::Unknown) return false;  // 未知键不上抛（与 X11 对齐）
            out.type = (ev.type == SDL_KEYDOWN) ? MnpEventType::KeyDown
                                                : MnpEventType::KeyUp;
            out.key = k;
            return true;
        }
        case SDL_MOUSEBUTTONDOWN:
            // 等价 Win32 SetCapture / X11 ButtonPress 隐式抓取：按住拖出窗口后
            // 松手的 ButtonUp 仍回送本窗，避免拖拽态卡死（U1 第三实例）。
            // 平台不支持时 SDL_CaptureMouse 返回 -1，静默降级回无捕获旧行为。
            SDL_CaptureMouse(SDL_TRUE);
            out.type = MnpEventType::MouseButtonDown;
            out.mouse_button = ev.button.button;
            out.mouse_x = (float)ev.button.x;
            out.mouse_y = (float)ev.button.y;
            return true;
        case SDL_MOUSEBUTTONUP:
            SDL_CaptureMouse(SDL_FALSE);
            out.type = MnpEventType::MouseButtonUp;
            out.mouse_button = ev.button.button;
            out.mouse_x = (float)ev.button.x;
            out.mouse_y = (float)ev.button.y;
            return true;
        case SDL_MOUSEMOTION:
            out.type = MnpEventType::MouseMove;
            out.mouse_x = (float)ev.motion.x;
            out.mouse_y = (float)ev.motion.y;
            return true;
        case SDL_MOUSEWHEEL: {
            out.type = MnpEventType::MouseWheel;
            out.wheel_y = ev.wheel.y;
            out.wheel_x = ev.wheel.x;   // 【复检】水平轴（与 Win32/X11 翻译对齐）
            // wheel.x/y 是滚动增量而非光标坐标；取真实指针位置，对齐 X11 口径，
            // 避免把 ±1 的增量写进命中测试用的 mouse_x/y。
            int wx = 0, wy = 0;
            SDL_GetMouseState(&wx, &wy);
            out.mouse_x = (float)wx;
            out.mouse_y = (float)wy;
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

class SdlWindowSystem : public IWindowSystem {
public:
    SdlWindowSystem() {
        // 懒初始化（main.cpp 不再无条件 SDL_Init；音频仍由 AudioOutput 懒开）
        Uint32 init = SDL_WasInit(SDL_INIT_VIDEO | SDL_INIT_AUDIO);
        if ((init & SDL_INIT_VIDEO) == 0 ||
            (init & SDL_INIT_AUDIO) == 0) {
            if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_VIDEO) < 0) {
                MNP_LOGE_ERR("Window", "sdl.init.failed err=%s", SDL_GetError());
            }
        }
    }
    ~SdlWindowSystem() override { destroyWindow(); }

    const char* name() const override { return "sdl"; }

    bool createWindow(const WindowConfig& cfg) override {
        if (window_) return true;
        Uint32 flags = SDL_WINDOW_SHOWN | SDL_WINDOW_ALLOW_HIGHDPI;
        if (cfg.hidden) {
            flags = SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN;
        } else if (cfg.deferShow) {
            // 首帧就绪前不显示，避免看到未初始化表面
            flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI;
        }
        if (cfg.gl) flags |= SDL_WINDOW_OPENGL;
        if (cfg.resizable && !cfg.hidden) flags |= SDL_WINDOW_RESIZABLE;

        if (cfg.gl) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, cfg.gl_major);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, cfg.gl_minor);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                                SDL_GL_CONTEXT_PROFILE_CORE);
        }
        window_ = SDL_CreateWindow(cfg.title, SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED,
                                   cfg.width > 0 ? cfg.width : 960,
                                   cfg.height > 0 ? cfg.height : 540, flags);
        if (!window_) {
            MNP_LOGE_ERR("Window", "window.create.failed step=sdl_create_window err=%s",
                         SDL_GetError());
            return false;
        }
        if (cfg.gl) {
            gl_ctx_ = SDL_GL_CreateContext(window_);
            if (!gl_ctx_) {
                MNP_LOGE_ERR("Window", "sdl.gl_context.failed err=%s",
                             SDL_GetError());
                SDL_DestroyWindow(window_);
                window_ = nullptr;
                return false;
            }
        }
#if !defined(_WIN32)
        if (!cfg.hidden) applyWindowIcon();
#endif
        if (cfg.hint && *cfg.hint) setHintText(cfg.hint);
        return true;
    }

#if !defined(_WIN32)
    // 窗口/任务栏图标：SDL 各后端（X11/Wayland）都吃 SDL_SetWindowIcon，
    // 像素来自二进制内嵌的 256px PNG。SDL 会在调用时拷贝像素，这里用完即释放。
    void applyWindowIcon() {
        int w = 0, h = 0;
        std::vector<unsigned char> rgba;
        if (!embeddedWindowIcon(&w, &h, &rgba) || w <= 0 || h <= 0) return;
        SDL_Surface* icon = SDL_CreateRGBSurfaceWithFormatFrom(
            rgba.data(), w, h, 32, w * 4, SDL_PIXELFORMAT_RGBA32);
        if (!icon) return;
        SDL_SetWindowIcon(window_, icon);
        SDL_FreeSurface(icon);
    }
#endif

    // SDL 后端没有字体栈：引导文字挂在标题栏（保留产品名）。窗口内文字
    // 在 native 后端（Win32/X11）实现；这里如实降级，不假装画出来了。
    void setHintText(const char* text) override {
        if (!window_) return;
        if (text && *text) {
            // 分隔符用 ASCII "-"：SDL/X11 在标题含非 ASCII 时只更新 WM_NAME、
            // 不更新 _NET_WM_NAME，窗口管理器仍显示旧标题（实测 WSLg/Weston）。
            const std::string t = std::string("MyNextPlayer - ") + text;
            SDL_SetWindowTitle(window_, t.c_str());
        } else {
            SDL_SetWindowTitle(window_, "MyNextPlayer");
        }
    }

    void destroyWindow() override {
        if (gl_ctx_) {
            SDL_GL_DeleteContext(gl_ctx_);
            gl_ctx_ = nullptr;
        }
        if (window_) {
            SDL_DestroyWindow(window_);
            window_ = nullptr;
        }
    }

    bool isOpen() const override { return window_ != nullptr; }

    bool pollEvent(MnpEvent& out) override {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (translateSdlEvent(ev, out)) return true;
        }
        return false;
    }

    // 【复检·输入延迟】单线程路径：渲染循环与 SDL 视频同线程，Pump 后查
    // 全类型事件即可（SDL 窗口后端不支持 拆分，无跨线程顾虑）。
    bool hasPendingEvents() override {
        if (!window_) return false;
        SDL_PumpEvents();
        return SDL_HasEvents(SDL_FIRSTEVENT, SDL_LASTEVENT) == SDL_TRUE;
    }

    void makeCurrent() override {
        if (!window_ || !gl_ctx_) return;
        // 【定位】失败不再静默：上下文仍"current 在别的线程"时 SDL 会返回 -1，
        // 此后本线程所有 GL 调用都是无上下文空转（glGenTextures 返回 0 且不报错），
        // 表现是视频层根本不显示 + 每帧误判重建纹理。静默 = 最难查的一类缺陷。
        if (SDL_GL_MakeCurrent(window_, gl_ctx_) != 0) {
            // 只告警一次：失败后本线程 GL 调用全部空转，同线程后续调用只会
            // 重复同一失败（无新信息），靠调用方 ensureGlCurrent 换线程纠正。
            static bool warned = false;
            if (!warned) {
                warned = true;
                MNP_LOGW_ERR("Window",
                             "sdl.make_current.failed err=%s "
                             "reason=context_bound_to_creator_thread",
                             SDL_GetError());
            }
        }
    }

    void swapBuffers() override {
        if (window_ && gl_ctx_) SDL_GL_SwapWindow(window_);
    }

    void setSwapInterval(int interval) override {
        if (SDL_GL_SetSwapInterval(interval) < 0) {
            MNP_LOGW_ERR("Window", "sdl.swap_interval.failed interval=%d err=%s",
                         interval, SDL_GetError());
        }
    }

    void* getProcAddress(const char* name) override {
        return name ? (void*)SDL_GL_GetProcAddress(name) : nullptr;
    }

    void getSize(int* w, int* h) override {
        if (!window_) {
            if (w) *w = 0;
            if (h) *h = 0;
            return;
        }
        SDL_GetWindowSize(window_, w, h);
    }

    void getDrawableSize(int* w, int* h) override {
        if (!window_) {
            if (w) *w = 0;
            if (h) *h = 0;
            return;
        }
        SDL_GL_GetDrawableSize(window_, w, h);
    }

    // 首帧就绪后显示窗口（幂等）
    void showWindow() override {
        if (window_) SDL_ShowWindow(window_);
    }

    void setFullscreen(bool fullscreen) override {
        if (!window_) return;
        SDL_SetWindowFullscreen(window_,
                                fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    }

    // 【复检】窗口实际全屏状态：管线 F 键 toggle 以此为准（对照 Win32/X11 覆盖），
    // 基类默认 false 会导致全屏后无法再退出。
    bool isFullscreen() const override {
        return window_ &&
               (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
    }

    // 【全屏光标自动隐藏】SDL 兜底路径同语义；SDL 内部自带状态缓存
    void setCursorVisible(bool visible) override {
        SDL_ShowCursor(visible ? SDL_ENABLE : SDL_DISABLE);
    }

    int desktopWidth() override {
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0) return dm.w;
        return 0;
    }

    int desktopHeight() override {
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.h > 0) return dm.h;
        return 0;
    }

    uint64_t ticksMs() override { return (uint64_t)SDL_GetTicks(); }
    void delayMs(int ms) override { SDL_Delay(ms); }

    // GL 3.3 探测（与旧 main.cpp 测试窗口同款：1x1 隐藏窗 + 上下文）
    bool probeGl33() override {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_Window* w = SDL_CreateWindow("GPU Probe", SDL_WINDOWPOS_CENTERED,
                                         SDL_WINDOWPOS_CENTERED, 1, 1,
                                         SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
        if (!w) return false;
        bool ok = false;
        SDL_GLContext ctx = SDL_GL_CreateContext(w);
        if (ctx) {
            const char* ver = (const char*)glGetString(GL_VERSION);
            int major = 0, minor = 0;
            if (mnpParseMajorMinor(ver, &major, &minor)) {
                ok = (major > 3 || (major == 3 && minor >= 3));
                MNP_LOGI_OUT("Window", "gl.probe.done version=%d.%d driver=\"%s\" result=%s",
                             major, minor, ver, ok ? "ok" : "too_old");
            }
            SDL_GL_DeleteContext(ctx);
        }
        SDL_DestroyWindow(w);
        return ok;
    }

    void fillGlHost(MnpGlHost* host) override {
        host->impl = this;
        host->swap = &trampSwap;
        host->set_swap_interval = &trampInterval;
        host->get_drawable_size = &trampDrawable;
        host->get_proc_address = &trampProc;
        host->make_current = &trampCurrent;
#ifdef _WIN32
        // D3D11 后端要用 HWND 建交换链。以前只有 Win32 原生窗口交得出，SDL 这条路
        // 交 0 ⇒ 默认后端在 MNP_WINDOW=sdl 上永远初始化失败（产品每次先失败一次再静默回退
        // gl，注入类测试则直接 load 失败）。SDL 本来就持有这个 HWND，取出来即可。
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (window_ && SDL_GetWindowWMInfo(window_, &info) &&
            info.subsystem == SDL_SYSWM_WINDOWS) {
            host->native_handle = (void*)info.info.win.window;
        } else {
            MNP_LOGW_ERR("Window",
                         "sdl.wm_info.unavailable err=%s action=native_handle_zero",
                         SDL_GetError());
        }
#endif
    }

private:
    static void trampSwap(void* impl) {
        static_cast<SdlWindowSystem*>(impl)->swapBuffers();
    }
    static void trampInterval(void* impl, int i) {
        static_cast<SdlWindowSystem*>(impl)->setSwapInterval(i);
    }
    static void trampDrawable(void* impl, int* w, int* h) {
        static_cast<SdlWindowSystem*>(impl)->getDrawableSize(w, h);
    }
    static void* trampProc(void* impl, const char* n) {
        return static_cast<SdlWindowSystem*>(impl)->getProcAddress(n);
    }
    static void trampCurrent(void* impl) {
        static_cast<SdlWindowSystem*>(impl)->makeCurrent();
    }

    SDL_Window* window_ = nullptr;
    SDL_GLContext gl_ctx_ = nullptr;
};

IWindowSystem* makeSdlWindowSystem() {
    return new SdlWindowSystem();
}

} } // namespace jishi::platform
