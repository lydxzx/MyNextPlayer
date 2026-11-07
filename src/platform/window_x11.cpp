// =====================================================================
// 【蓝图 K 项：平台原生化窗口层】X11 + GLX 窗口系统实现
//
// 对标 mpv video/out/x11_common.c 的"够用子集"：
//   - XCreateWindow + GLX 3.3 Core（glXCreateContextAttribsARB，缺 ARB 时
//     回退 glXCreateNewContext 兼容上下文）
//   - XPending 非阻塞事件泵 → MnpEvent 翻译（XLookupKeysym index 0 =
//     未修饰基础键码，与 SDL sym 语义对齐）
//   - EWMH 全屏（_NET_WM_STATE_FULLSCREEN client message）
//   - _NET_WM_BYPASS_COMPOSITOR（低延迟预留位，全屏时自动 1）
//   - PBuffer GL 3.3 探测（替换 main.cpp 的 SDL 测试窗口）
//
// 诚实边界（K 项）：XDND 拖放、多显示器热插拔、RandR 分辨率切换、IME、
// 分数缩放 DPI = 后续轮次；本轮 drawable 尺寸 = 窗口几何（无缩放）。
// =====================================================================

#if !defined(_WIN32)

#include "platform/platform_window.h"
#include "util/log.h"

#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>

namespace jishi { namespace platform {

namespace {

// ---- 键码翻译：X11 keysym → MnpKey（未修饰基础键码语义） ----
MnpKey keysymToMnpKey(KeySym ks) {
    switch (ks) {
        case XK_Left: return MnpKey::Left;
        case XK_Right: return MnpKey::Right;
        case XK_Up: return MnpKey::Up;
        case XK_Down: return MnpKey::Down;
        case XK_space: return MnpKey::Space;
        case XK_Escape: return MnpKey::Escape;
        case XK_Tab: return MnpKey::Tab;
        case XK_BackSpace: return MnpKey::Backspace;
        case XK_Return: return MnpKey::Enter;
        case XK_Home: return MnpKey::Home;
        case XK_End: return MnpKey::End;
        case XK_Insert: return MnpKey::Insert;
        case XK_Delete: return MnpKey::Delete;
        case XK_Page_Up: return MnpKey::PageUp;
        case XK_Page_Down: return MnpKey::PageDown;
        case XK_bracketleft: return MnpKey::LeftBracket;
        case XK_bracketright: return MnpKey::RightBracket;
        case XK_period: return MnpKey::Period;
        case XK_comma: return MnpKey::Comma;
        case XK_minus: return MnpKey::Minus;
        case XK_plus: return MnpKey::Plus;
        case XK_equal: return MnpKey::Equals;
        case XK_slash: return MnpKey::Slash;
        case XK_backslash: return MnpKey::Backslash;
        case XK_semicolon: return MnpKey::Semicolon;
        case XK_quotedbl: return MnpKey::Quote;
        case XK_apostrophe: return MnpKey::Apostrophe;
        default: break;
    }
    // F1~F12（XK_F1=0xffbe 连续）
    if (ks >= XK_F1 && ks <= XK_F12) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::F1) + (ks - XK_F1));
    }
    // 字母 a~z（0x61~0x7a，index 0 键码为小写基础键）
    if (ks >= XK_a && ks <= XK_z) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::A) + (ks - XK_a));
    }
    // 数字 0~9（0x30~0x39）
    if (ks >= XK_0 && ks <= XK_9) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::Num0) + (ks - XK_0));
    }
    return MnpKey::Unknown;
}

uint64_t steadyMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Xlib 错误分级（进程全局 handler，Xlib 无 per-Display 版本）：
//  · BadWindow/BadMatch 是全屏 toggle/EWMH 交互的正常噪音 → debug 级
//  · 其余错误（BadAlloc/驱动侧）→ 可见告警，错误现场经 XGetErrorText
// 返回 0 吞掉：播放器场景吞掉比崩溃好（注释保留旧语义：现场已打日志）。
int x11ErrorHandler(Display* dpy, XErrorEvent* ev) {
    char buf[128];
    XGetErrorText(dpy, ev->error_code, buf, sizeof(buf));
    if (ev->error_code == BadWindow || ev->error_code == BadMatch) {
        fprintf(stderr, "[Window] X error (benign): %s (req=%d minor=%d)\n",
                buf, (int)ev->request_code, (int)ev->minor_code);
    } else {
        fprintf(stderr, "[Window] X error: %s (req=%d minor=%d)\n",
                buf, (int)ev->request_code, (int)ev->minor_code);
    }
    return 0;
}

// ---- XDND（任务3）：拖放 URI → 本地路径（file://）或原样 URL ----
std::string xdndDecodePath(const std::string& raw) {
    std::string s = raw;
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    if (s.empty()) return "";
    if (s.rfind("file://", 0) == 0) {
        s = s.substr(7);
        size_t slash = s.find('/');
        if (slash == std::string::npos) return "";
        std::string host = s.substr(0, slash);
        if (!host.empty() && host != "localhost") return "";  // 远程挂载不处理
        s = s.substr(slash);
    }
    // http/https 原样保留（播放器支持网络源）；纯路径（text/plain）同权处理
    // percent-decode（file:// 与 URL 均可含 %XX）
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit((unsigned char)s[i + 1]) &&
            std::isxdigit((unsigned char)s[i + 2])) {
            out.push_back((char)std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

}  // namespace

class X11WindowSystem : public IWindowSystem {
public:
    X11WindowSystem() {
        // 多线程安全（渲染线程 poll/swap；探测在 load 线程）——幂等
        XInitThreads();
    }
    ~X11WindowSystem() override { destroyWindow(); }

    const char* name() const override { return "x11"; }

    // ---------------- 建窗 + GL 上下文 ----------------
    bool createWindow(const WindowConfig& cfg) override {
        if (win_) return true;
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) {
            fprintf(stderr, "[Window] XOpenDisplay failed\n");
            return false;
        }
        XSetErrorHandler(x11ErrorHandler);

        // GLX 1.3+（FBConfig）
        int glx_major = 0, glx_minor = 0;
        if (!glXQueryVersion(dpy_, &glx_major, &glx_minor) ||
            (glx_major < 1 || (glx_major == 1 && glx_minor < 3))) {
            fprintf(stderr, "[Window] GLX %d.%d < 1.3 required\n", glx_major,
                    glx_minor);
            return false;
        }

        if (cfg.gl && !chooseFbConfig()) {
            fprintf(stderr, "[Window] no suitable GLX FBConfig\n");
            return false;
        }

        int scr = DefaultScreen(dpy_);
        int sw = DisplayWidth(dpy_, scr);
        int sh = DisplayHeight(dpy_, scr);
        int w = cfg.width > 0 ? cfg.width : 960;
        int h = cfg.height > 0 ? cfg.height : 540;
        if (!cfg.hidden && sw > 0 && sh > 0 && (w > sw || h > sh)) {
            // 视频大于桌面：等比缩到 90%（与旧 SDL 路径同规则）
            float scale = (float)sw * 0.9f / (float)w;
            float sy = (float)sh * 0.9f / (float)h;
            if (sy < scale) scale = sy;
            w = ((int)(w * scale)) & ~1;
            h = ((int)(h * scale)) & ~1;
        }
        win_w_ = w;
        win_h_ = h;

        XSetWindowAttributes swa;
        memset(&swa, 0, sizeof(swa));
        swa.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                         KeyReleaseMask | FocusChangeMask | ButtonPressMask |
                         ButtonReleaseMask | PointerMotionMask;
        swa.background_pixmap = None;
        swa.border_pixel = 0;

        Window root = DefaultRootWindow(dpy_);
        if (cfg.gl && fbc_) {
            swa.colormap = cmap_ = XCreateColormap(dpy_, root, vis_info_->visual,
                                                   AllocNone);
            swa.override_redirect = cfg.hidden ? True : False;
            win_ = XCreateWindow(dpy_, root, (sw - w) / 2, (sh - h) / 2, w, h, 0,
                                 vis_info_->depth, InputOutput,
                                 vis_info_->visual,
                                 CWEventMask | CWColormap | CWBorderPixel |
                                     CWOverrideRedirect,
                                 &swa);
        } else {
            win_ = XCreateSimpleWindow(dpy_, root, (sw - w) / 2, (sh - h) / 2, w,
                                       h, 0, 0, BlackPixel(dpy_, scr));
            XSelectInput(dpy_, win_, swa.event_mask);
        }
        if (!win_) {
            fprintf(stderr, "[Window] XCreateWindow failed\n");
            return false;
        }

        // 关窗协议（WM_DELETE_WINDOW → Quit 事件）
        Atom del = XInternAtom(dpy_, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(dpy_, win_, &del, 1);
        wm_delete_atom_ = del;
        wm_protocols_atom_ = XInternAtom(dpy_, "WM_PROTOCOLS", False);

        // 【任务3】XDND 拖放接收登记（协议版本 5；隐藏探测窗不需要）
        if (!cfg.hidden) {
            xdndInitAtoms();
            long ver = 5;
            XChangeProperty(dpy_, win_, a_xdnd_aware_, XA_ATOM, 32,
                            PropModeReplace, (const unsigned char*)&ver, 1);
        }

        XStoreName(dpy_, win_, cfg.title ? cfg.title : "MyNextPlayer");
        // UTF-8 标题（EWMH，任务栏/合成器优先读）
        {
            Atom utf8 = XInternAtom(dpy_, "UTF8_STRING", False);
            Atom net_name = XInternAtom(dpy_, "_NET_WM_NAME", False);
            const char* t = cfg.title ? cfg.title : "MyNextPlayer";
            XChangeProperty(dpy_, win_, net_name, utf8, 8, PropModeReplace,
                            (const unsigned char*)t, (int)strlen(t));
        }

        if (cfg.gl && !createGlContext(cfg)) {
            return false;
        }

        // deferShow：留到首帧 swap 后由 showWindow() 映射，避免用户看到
        // 未映射/未初始化表面（WSLg 上表现为 ~1.3s 黑窗）
        if (!cfg.hidden && !cfg.deferShow) {
            XMapWindow(dpy_, win_);
            XFlush(dpy_);
            // 等 MapNotify（上限 ~200ms），避免首帧打在未映射窗口
            for (int i = 0; i < 20; ++i) {
                if (XPending(dpy_)) {
                    XEvent ev;
                    XNextEvent(dpy_, &ev);
                    if (ev.type == MapNotify) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        // 上下文绑定与映射解耦：延迟显示时也必须绑好，否则首帧无处可画
        if (gl_ctx_ && !cfg.hidden) {
            glXMakeCurrent(dpy_, win_, gl_ctx_);
        }
        return true;
    }

    // 【S2】首帧就绪后映射窗口（幂等）
    void showWindow() override {
        if (!dpy_ || !win_) return;
        XMapWindow(dpy_, win_);
        XRaiseWindow(dpy_, win_);
        XSetInputFocus(dpy_, win_, RevertToParent, CurrentTime);
        XFlush(dpy_);
    }

    void destroyWindow() override {
        if (!dpy_) return;
        // GLX 标准拆卸序（mpv/glfw 同款）：
        //   ① 解绑（必须在销毁 context/drawable 之前，否则驱动侧悬垂引用）
        //   ② 销毁 context（其仍引用 drawable，故须先于窗口）
        //   ③ 销毁 drawable（X 窗口）与 colormap
        //   ④ 释放本方分配的 XVisualInfo，最后 XCloseDisplay
        if (gl_ctx_) {
            glXMakeCurrent(dpy_, None, nullptr);
        }
        if (pbuf_) {
            glXDestroyPbuffer(dpy_, pbuf_);
            pbuf_ = 0;
        }
        if (gl_ctx_) {
            glXDestroyContext(dpy_, gl_ctx_);
            gl_ctx_ = nullptr;
        }
        if (win_) {
            XDestroyWindow(dpy_, win_);
            win_ = 0;
        }
        if (cmap_) {
            XFreeColormap(dpy_, cmap_);
            cmap_ = 0;
        }
        if (vis_info_) {
            XFree(vis_info_);       // glXGetVisualFromFBConfig 分配，属本方
            vis_info_ = nullptr;
        }
        // 【修改73 根因修复】fbc_ 不可释放：
        //   glXChooseFBConfig 返回 GLXFBConfig*（句柄数组），数组本体由本方
        //   XFree(configs) 释放（见 chooseFbConfig）；而数组元素 configs[0]
        //   指向驱动自有记录 __GLXFBConfigRec（本环境 240B），所有权归 libGL，
        //   随 XCloseDisplay 由 mesa 释放。此前 destroyWindow 对它 XFree()
        //   → 与 mesa 的释放撞车 → 自然 EOF teardown 必现
        //   "double free or corruption (!prev)"（崩在 XCloseDisplay 内）。
        //   同类陷阱在 probeGl33 内已有注释，本处此前漏改。
        fbc_ = nullptr;
        XCloseDisplay(dpy_);
        dpy_ = nullptr;
    }

    bool isOpen() const override { return win_ != 0; }

    // ---------------- 事件泵 ----------------
    bool hasPendingEvents() override {
        // 【复检·输入延迟】单线程直译路径：待上抛队列 + X 服务端队列一起查
        //（XPending 非阻塞、与 pollEvent 同一探测手段；无显示/窗口时恒无事件）
        if (!dpy_ || !win_) return false;
        if (!ev_pending_.empty()) return true;
        return XPending(dpy_) > 0;
    }
    bool pollEvent(MnpEvent& out) override {
        if (!dpy_ || !win_) return false;
        // 【任务3】XDND selection 解码出的 DropFile 待上抛队列优先排空
        if (!ev_pending_.empty()) {
            out = ev_pending_.front();
            ev_pending_.erase(ev_pending_.begin());
            return true;
        }
        while (XPending(dpy_)) {
            XEvent ev;
            XNextEvent(dpy_, &ev);
            switch (ev.type) {
                case ClientMessage: {
                    Atom mt = ev.xclient.message_type;
                    // ---- XDND 协议消息（任务3）----
                    if (mt == a_xdnd_enter_) {
                        xdnd_src_ = (Window)ev.xclient.data.l[0];
                        xdnd_version_ = (int)(ev.xclient.data.l[1] >> 24);
                        xdnd_types_.clear();
                        // 最多 3 个类型原子在 l[2..4]；更多在源窗口 XdndTypeList
                        bool more = (ev.xclient.data.l[1] & 1) != 0;
                        for (int i = 2; i <= 4 && !more; ++i) {
                            Atom t = (Atom)ev.xclient.data.l[i];
                            if (t) xdnd_types_.push_back(t);
                        }
                        if (more) xdndReadTypeList();
                        xdndChooseTarget();
                        xdnd_active_ = !xdnd_types_.empty() &&
                                       xdnd_target_ != 0;
                        break;
                    }
                    if (mt == a_xdnd_position_) {
                        // 应答 XdndStatus：接受拖放（矩形全窗 + XdndActionCopy）
                        if (xdnd_active_) {
                            XEvent st;
                            memset(&st, 0, sizeof(st));
                            st.xclient.type = ClientMessage;
                            st.xclient.display = dpy_;
                            st.xclient.window = xdnd_src_;
                            st.xclient.message_type = a_xdnd_status_;
                            st.xclient.format = 32;
                            st.xclient.data.l[0] = (long)win_;
                            st.xclient.data.l[1] = 3;  // bit0=接受 bit1=继续要 Position
                            st.xclient.data.l[2] = 0;
                            st.xclient.data.l[3] = 0;
                            st.xclient.data.l[4] = (long)a_xdnd_action_copy_;
                            XSendEvent(dpy_, xdnd_src_, False, NoEventMask, &st);
                            XFlush(dpy_);
                        }
                        break;
                    }
                    if (mt == a_xdnd_drop_) {
                        if (xdnd_active_ && xdnd_target_ != 0) {
                            // 请求选区数据（XdndSelection → SelectionNotify）
                            XConvertSelection(dpy_, a_xdnd_selection_,
                                              xdnd_target_, a_xdnd_selection_,
                                              win_, CurrentTime);
                        } else {
                            xdndSendFinished(false);
                            xdndReset();
                        }
                        break;
                    }
                    if (mt == a_xdnd_leave_) {
                        xdndReset();
                        break;
                    }
                    // ---- WM_DELETE_WINDOW（WM_PROTOCOLS 协议消息 → Quit）----
                    if (mt == wm_protocols_atom_ &&
                        (Atom)ev.xclient.data.l[0] == wm_delete_atom_) {
                        out.type = MnpEventType::Quit;
                        return true;
                    }
                    break;
                }
                case SelectionNotify: {
                    // 【任务3】拖放选区数据到达 → 解码 URI 列表 → DropFile 事件
                    if (ev.xselection.property == a_xdnd_selection_) {
                        Atom type = 0;
                        int fmt = 0;
                        unsigned long n = 0, bytes = 0;
                        unsigned char* data = nullptr;
                        XGetWindowProperty(dpy_, win_, a_xdnd_selection_, 0,
                                           (1L << 20), True, AnyPropertyType,
                                           &type, &fmt, &n, &bytes, &data);
                        if (data && fmt == 8 && n > 0) {
                            const std::string body((const char*)data, n);
                            size_t pos = 0;
                            while (pos < body.size()) {
                                size_t nl = body.find('\n', pos);
                                std::string line = body.substr(
                                    pos, (nl == std::string::npos ? body.size()
                                                                  : nl) - pos);
                                pos = (nl == std::string::npos) ? body.size()
                                                                : nl + 1;
                                std::string p = xdndDecodePath(line);
                                if (p.empty()) continue;
                                MnpEvent drop;
                                drop.type = MnpEventType::DropFile;
                                drop.drop_path = p;
                                ev_pending_.push_back(drop);
                            }
                            printf("[Window] drop: %zu item(s)\n",
                                   ev_pending_.size());
                        }
                        if (data) XFree(data);
                        xdndSendFinished(!ev_pending_.empty());
                        xdndReset();
                        if (!ev_pending_.empty()) {
                            out = ev_pending_.front();
                            ev_pending_.erase(ev_pending_.begin());
                            return true;
                        }
                    }
                    break;
                }
                case DestroyNotify:
                    out.type = MnpEventType::Quit;
                    return true;
                case ConfigureNotify: {
                    int w = ev.xconfigure.width, h = ev.xconfigure.height;
                    // 【复检·resize 合并】拖动时 WM 以 ~60Hz 连发 ConfigureNotify，
                    // 逐条上抛 = 每条触发一次 GL 表面重建。排空队列里排队的
                    // ConfigureNotify 取最新几何，只上抛一条。只合并同类事件，
                    // 键鼠/暴露等不许吞。
                    while (XPending(dpy_)) {
                        XEvent nx;
                        XPeekEvent(dpy_, &nx);
                        if (nx.type != ConfigureNotify) break;
                        XNextEvent(dpy_, &nx);
                        w = nx.xconfigure.width;
                        h = nx.xconfigure.height;
                    }
                    if (w != win_w_ || h != win_h_) {
                        win_w_ = w;
                        win_h_ = h;
                        out.type = MnpEventType::Resize;
                        out.window_w = w;
                        out.window_h = h;
                        return true;
                    }
                    break;
                }
                case Expose:
                    if (ev.xexpose.count == 0) {
                        out.type = MnpEventType::Redraw;
                        return true;
                    }
                    break;
                case FocusIn:
                    out.type = MnpEventType::FocusGained;
                    return true;
                case FocusOut:
                    out.type = MnpEventType::FocusLost;
                    return true;
                case KeyPress:
                case KeyRelease: {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    MnpKey k = keysymToMnpKey(ks);
                    if (k == MnpKey::Unknown) break;  // 未知键不上抛
                    out.type = (ev.type == KeyPress) ? MnpEventType::KeyDown
                                                     : MnpEventType::KeyUp;
                    out.key = k;
                    return true;
                }
                case ButtonPress:
                case ButtonRelease: {
                    unsigned b = ev.xbutton.button;
                    // 【复检】Button4/5=竖直滚轮；6/7=水平滚轮是事实标准，但
                    // X.h 只定义到 Button5 —— 此处用字面量（XInput2 前的传统编码，
                    // 与 Win32 WM_MOUSEHWHEEL 对齐：6=左 7=右）。平滑滚动需
                    // XInput2——边界已登记
                    if (b >= Button4 && b <= 7) {
                        if (ev.type != ButtonPress) break;
                        out.type = MnpEventType::MouseWheel;
                        if (b == Button4) out.wheel_y = 1;
                        else if (b == Button5) out.wheel_y = -1;
                        else if (b == 6) out.wheel_x = -1;
                        else out.wheel_x = 1;
                        out.mouse_x = (float)ev.xbutton.x;
                        out.mouse_y = (float)ev.xbutton.y;
                        return true;
                    }
                    if (b >= 1 && b <= 3) {
                        out.type = (ev.type == ButtonPress)
                                       ? MnpEventType::MouseButtonDown
                                       : MnpEventType::MouseButtonUp;
                        out.mouse_button = (int)b;
                        out.mouse_x = (float)ev.xbutton.x;
                        out.mouse_y = (float)ev.xbutton.y;
                        return true;
                    }
                    break;
                }
                case MotionNotify:
                    out.type = MnpEventType::MouseMove;
                    out.mouse_x = (float)ev.xmotion.x;
                    out.mouse_y = (float)ev.xmotion.y;
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    // ---------------- GL 上下文操作 ----------------
    void makeCurrent() override {
        if (dpy_ && gl_ctx_) glXMakeCurrent(dpy_, win_, gl_ctx_);
    }

    void swapBuffers() override {
        if (dpy_ && gl_ctx_ && win_) glXSwapBuffers(dpy_, win_);
    }

    void setSwapInterval(int interval) override {
        if (!dpy_) return;
        // EXT（按 drawable）→ MESA（按当前上下文）；都没有 = 无 vsync 控制
        using PFN_glXSwapIntervalEXT = void (*)(Display*, GLXDrawable, int);
        auto ext = (PFN_glXSwapIntervalEXT)glXGetProcAddress(
            (const GLubyte*)"glXSwapIntervalEXT");
        if (ext) {
            ext(dpy_, win_, interval);
            return;
        }
        using PFN_glXSwapIntervalMESA = int (*)(int);
        auto mesa = (PFN_glXSwapIntervalMESA)glXGetProcAddress(
            (const GLubyte*)"glXSwapIntervalMESA");
        if (mesa) {
            mesa(interval);
            return;
        }
        fprintf(stderr, "[Window] no swap interval extension (vsync not set)\n");
    }

    void* getProcAddress(const char* name) override {
        if (!name) return nullptr;
        return (void*)glXGetProcAddress((const GLubyte*)name);
    }

    // ---------------- 尺寸 / 全屏 / 桌面 ----------------
    void getSize(int* w, int* h) override {
        if (w) *w = win_w_;
        if (h) *h = win_h_;
    }

    void getDrawableSize(int* w, int* h) override {
        // X11 无分数 DPI（本轮），drawable = 窗口几何
        if (w) *w = win_w_;
        if (h) *h = win_h_;
    }

    void setFullscreen(bool fullscreen) override {
        if (!dpy_ || !win_) return;
        // 【复检】幂等判断用**实际状态**而非缓存：EWMH 全屏是"请求"不是
        // "命令"（WM 可拒绝 / 裸 X 无 WM），乐观置位会在请求失败时卡死状态。
        if (fullscreen == queryFullscreen()) {
            fullscreen_ = fullscreen;
            return;
        }
        Atom net_state = XInternAtom(dpy_, "_NET_WM_STATE", False);
        Atom net_full = XInternAtom(dpy_, "_NET_WM_STATE_FULLSCREEN", False);
        XEvent xev;
        memset(&xev, 0, sizeof(xev));
        xev.type = ClientMessage;
        xev.xclient.window = win_;
        xev.xclient.message_type = net_state;
        xev.xclient.format = 32;
        xev.xclient.data.l[0] = fullscreen ? 1 : 0;  // _NET_WM_STATE_ADD/REMOVE
        xev.xclient.data.l[1] = (long)net_full;
        xev.xclient.data.l[2] = 0;
        xev.xclient.data.l[3] = 1;  // source indication: normal app
        XSendEvent(dpy_, DefaultRootWindow(dpy_), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &xev);
        // 【五项细控制之一】bypass compositor：全屏时绕过合成器（低延迟）
        setBypassCompositor(fullscreen);
        XFlush(dpy_);
        // 【复检】请求后校验实际状态：XSync 等 server 收完这批请求，WM 处理
        // _NET_WM_STATE 后回写属性。未确认时只告警一次（可能裸 X/WM 拒绝），
        // isFullscreen() 保持真值——上层 F 键按实际状态 toggle，重按可重试。
        XSync(dpy_, False);
        fullscreen_ = queryFullscreen();
        if (fullscreen_ != fullscreen && !fs_warned_) {
            fprintf(stderr,
                    "[Window] EWMH fullscreen %s not confirmed by WM "
                    "(no WM / refused?) — F retries against actual state\n",
                    fullscreen ? "request" : "exit");
            fs_warned_ = true;
        }
    }

    bool isFullscreen() const override { return fullscreen_; }

    // 查询 _NET_WM_STATE 里是否含 _NET_WM_STATE_FULLSCREEN（WM 回写的实际状态）
    bool queryFullscreen() {
        if (!dpy_ || !win_) return false;
        Atom net_state = XInternAtom(dpy_, "_NET_WM_STATE", False);
        Atom net_full = XInternAtom(dpy_, "_NET_WM_STATE_FULLSCREEN", False);
        Atom actual_type = None;
        int fmt = 0;
        unsigned long n = 0, rest = 0;
        unsigned char* data = nullptr;
        bool fs = false;
        if (XGetWindowProperty(dpy_, win_, net_state, 0, 1024, False, XA_ATOM,
                               &actual_type, &fmt, &n, &rest,
                               &data) == Success &&
            data) {
            Atom* atoms = (Atom*)data;
            for (unsigned long i = 0; i < n; i++) {
                if (atoms[i] == net_full) {
                    fs = true;
                    break;
                }
            }
            XFree(data);
        }
        return fs;
    }

    void setBypassCompositor(bool bypass) override {
        if (!dpy_ || !win_) return;
        Atom prop = XInternAtom(dpy_, "_NET_WM_BYPASS_COMPOSITOR", False);
        long val = bypass ? 1 : 0;
        XChangeProperty(dpy_, win_, prop, XA_CARDINAL, 32, PropModeReplace,
                        (const unsigned char*)&val, 1);
    }

    int desktopWidth() override {
        return dpy_ ? DisplayWidth(dpy_, DefaultScreen(dpy_)) : 0;
    }

    int desktopHeight() override {
        return dpy_ ? DisplayHeight(dpy_, DefaultScreen(dpy_)) : 0;
    }

    // ---------------- 时钟 ----------------
    uint64_t ticksMs() override { return steadyMs(); }
    void delayMs(int ms) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    // ---------------- GL 3.3 探测（PBuffer，不建可见窗口） ----------------
    bool probeGl33() override {
        Display* dpy = XOpenDisplay(nullptr);
        if (!dpy) return false;
        bool ok = false;
        GLXFBConfig fbc = nullptr;
        GLXFBConfig* configs = nullptr;  // fbc 指向其中元素 → 数组最后统一释放
        GLXContext ctx = nullptr;
        GLXPbuffer pb = 0;
        do {
            int vis_attr[] = {GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE,
                              GLX_WINDOW_BIT | GLX_PBUFFER_BIT, GLX_RENDER_TYPE,
                              GLX_RGBA_BIT, GLX_DOUBLEBUFFER, True, None};
            int n = 0;
            configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), vis_attr, &n);
            if (!configs || n < 1) break;
            fbc = configs[0];
            using PFN_CreateCtx = GLXContext (*)(Display*, GLXFBConfig,
                                                 GLXContext, Bool, const int*);
            auto create_attribs =
                (PFN_CreateCtx)glXGetProcAddress(
                    (const GLubyte*)"glXCreateContextAttribsARB");
            if (create_attribs) {
                int ctx_attr[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 3,
                                  GLX_CONTEXT_MINOR_VERSION_ARB, 3,
                                  GLX_CONTEXT_PROFILE_MASK_ARB,
                                  GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None};
                ctx = create_attribs(dpy, fbc, nullptr, True, ctx_attr);
            }
            if (!ctx) {
                // 老驱动：兼容上下文兜底（版本串仍可判 3.3）
                ctx = glXCreateNewContext(dpy, fbc, GLX_RGBA_TYPE, nullptr, True);
            }
            if (!ctx) break;

            int pb_attr[] = {GLX_PBUFFER_WIDTH, 32, GLX_PBUFFER_HEIGHT, 32, None};
            pb = glXCreatePbuffer(dpy, fbc, pb_attr);
            if (!pb || !glXMakeContextCurrent(dpy, pb, pb, ctx)) break;

            const char* ver = (const char*)glGetString(GL_VERSION);
            int major = 0, minor = 0;
            if (ver && sscanf(ver, "%d.%d", &major, &minor) == 2) {
                ok = (major > 3 || (major == 3 && minor >= 3));
                MNP_LOGD_OUT("Window", "probe: OpenGL %d.%d (%s) -> %s", major,
                             minor, ver, ok ? "OK" : "too old");
            }
            glXMakeContextCurrent(dpy, None, None, nullptr);
        } while (false);
        if (pb) glXDestroyPbuffer(dpy, pb);
        if (ctx) glXDestroyContext(dpy, ctx);
        // fbc 指向 configs 数组元素——只能释放数组本体（XFree(fbc) 是
        // 内部指针释放，"double free or corruption (!prev)" 实测踩坑）
        if (configs) XFree(configs);
        XCloseDisplay(dpy);
        return ok;
    }

    // ---------------- C 宿主包 ----------------
    void fillGlHost(MnpGlHost* host) override {
        host->impl = this;
        host->swap = &trampSwap;
        host->set_swap_interval = &trampInterval;
        host->get_drawable_size = &trampDrawable;
        host->get_proc_address = &trampProc;
        host->make_current = &trampCurrent;
    }

private:
    static void trampSwap(void* impl) {
        static_cast<X11WindowSystem*>(impl)->swapBuffers();
    }
    static void trampInterval(void* impl, int i) {
        static_cast<X11WindowSystem*>(impl)->setSwapInterval(i);
    }
    static void trampDrawable(void* impl, int* w, int* h) {
        static_cast<X11WindowSystem*>(impl)->getDrawableSize(w, h);
    }
    static void* trampProc(void* impl, const char* n) {
        return static_cast<X11WindowSystem*>(impl)->getProcAddress(n);
    }
    static void trampCurrent(void* impl) {
        static_cast<X11WindowSystem*>(impl)->makeCurrent();
    }

    bool chooseFbConfig() {
        int attr[] = {GLX_X_RENDERABLE, True,
                      GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
                      GLX_RENDER_TYPE, GLX_RGBA_BIT,
                      GLX_DOUBLEBUFFER, True,
                      GLX_RED_SIZE, 8,
                      GLX_GREEN_SIZE, 8,
                      GLX_BLUE_SIZE, 8,
                      GLX_DEPTH_SIZE, 24,
                      None};
        int n = 0;
        GLXFBConfig* configs = glXChooseFBConfig(dpy_, DefaultScreen(dpy_), attr, &n);
        if (!configs || n < 1) {
            if (configs) XFree(configs);
            return false;
        }
        // 【修改73 所有权约定】configs 是句柄数组：数组本体归本方（XFree 释放），
        // 元素 configs[0] 指向驱动自有的 __GLXFBConfigRec，随 XCloseDisplay 由
        // mesa 释放 → 本方只能"取句柄值"再释放数组，绝不可 XFree(fbc_)。
        fbc_ = configs[0];  // 取首个（驱动默认最优；不做多样本评分）
        XFree(configs);
        vis_info_ = glXGetVisualFromFBConfig(dpy_, fbc_);
        return vis_info_ != nullptr;
    }

    bool createGlContext(const WindowConfig& cfg) {
        using PFN_CreateCtx =
            GLXContext (*)(Display*, GLXFBConfig, GLXContext, Bool, const int*);
        auto create_attribs =
            (PFN_CreateCtx)glXGetProcAddress((const GLubyte*)"glXCreateContextAttribsARB");
        if (create_attribs) {
            int ctx_attr[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, cfg.gl_major,
                              GLX_CONTEXT_MINOR_VERSION_ARB, cfg.gl_minor,
                              GLX_CONTEXT_PROFILE_MASK_ARB,
                              GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None};
            gl_ctx_ = create_attribs(dpy_, fbc_, nullptr, True, ctx_attr);
        }
        if (!gl_ctx_) {
            fprintf(stderr, "[Window] attribs context failed, fallback compat\n");
            gl_ctx_ = glXCreateNewContext(dpy_, fbc_, GLX_RGBA_TYPE, nullptr, True);
        }
        if (!gl_ctx_) {
            fprintf(stderr, "[Window] GLX context creation failed\n");
            return false;
        }
        wm_delete_atom_ = XInternAtom(dpy_, "WM_DELETE_WINDOW", False);
        return true;
    }

    // ---------------- XDND 接收（任务3）----------------
    void xdndInitAtoms() {
        a_xdnd_aware_ = XInternAtom(dpy_, "XdndAware", False);
        a_xdnd_enter_ = XInternAtom(dpy_, "XdndEnter", False);
        a_xdnd_position_ = XInternAtom(dpy_, "XdndPosition", False);
        a_xdnd_status_ = XInternAtom(dpy_, "XdndStatus", False);
        a_xdnd_leave_ = XInternAtom(dpy_, "XdndLeave", False);
        a_xdnd_drop_ = XInternAtom(dpy_, "XdndDrop", False);
        a_xdnd_finished_ = XInternAtom(dpy_, "XdndFinished", False);
        a_xdnd_selection_ = XInternAtom(dpy_, "XdndSelection", False);
        a_xdnd_type_list_ = XInternAtom(dpy_, "XdndTypeList", False);
        a_xdnd_action_copy_ = XInternAtom(dpy_, "XdndActionCopy", False);
        a_uri_list_ = XInternAtom(dpy_, "text/uri-list", False);
        a_text_plain_ = XInternAtom(dpy_, "text/plain", False);
        a_utf8_string_ = XInternAtom(dpy_, "UTF8_STRING", False);
    }

    // 类型协商：源支持集中选首个可用目标（uri-list > plain > UTF8 > STRING）
    void xdndChooseTarget() {
        xdnd_target_ = 0;
        const Atom wanted[] = {a_uri_list_, a_text_plain_, a_utf8_string_,
                               XA_STRING};
        for (Atom w : wanted) {
            for (Atom t : xdnd_types_) {
                if (t == w) {
                    xdnd_target_ = t;
                    return;
                }
            }
        }
    }

    void xdndReadTypeList() {
        Atom type = 0;
        int fmt = 0;
        unsigned long n = 0, bytes = 0;
        unsigned char* data = nullptr;
        XGetWindowProperty(dpy_, xdnd_src_, a_xdnd_type_list_, 0, (1L << 12),
                           False, XA_ATOM, &type, &fmt, &n, &bytes, &data);
        if (data && fmt == 32 && n > 0) {
            Atom* atoms = (Atom*)data;
            for (unsigned long i = 0; i < n; ++i) {
                if (atoms[i]) xdnd_types_.push_back(atoms[i]);
            }
        }
        if (data) XFree(data);
        xdnd_active_ = !xdnd_types_.empty();
    }

    void xdndSendFinished(bool accepted) {
        if (!dpy_ || !xdnd_src_) return;
        XEvent st;
        memset(&st, 0, sizeof(st));
        st.xclient.type = ClientMessage;
        st.xclient.display = dpy_;
        st.xclient.window = xdnd_src_;
        st.xclient.message_type = a_xdnd_finished_;
        st.xclient.format = 32;
        st.xclient.data.l[0] = (long)win_;
        st.xclient.data.l[1] = accepted ? 1 : 0;
        st.xclient.data.l[2] = accepted ? (long)a_xdnd_action_copy_ : 0;
        XSendEvent(dpy_, xdnd_src_, False, NoEventMask, &st);
        XFlush(dpy_);
    }

    void xdndReset() {
        xdnd_src_ = 0;
        xdnd_types_.clear();
        xdnd_target_ = 0;
        xdnd_active_ = false;
    }

    Display* dpy_ = nullptr;
    Window win_ = 0;
    GLXFBConfig fbc_ = nullptr;
    XVisualInfo* vis_info_ = nullptr;
    Colormap cmap_ = 0;
    GLXContext gl_ctx_ = nullptr;
    GLXPbuffer pbuf_ = 0;
    Atom wm_delete_atom_ = 0;
    Atom wm_protocols_atom_ = 0;
    int win_w_ = 0, win_h_ = 0;
    bool fullscreen_ = false;
    bool fs_warned_ = false;  // 【复检】EWMH 全屏未确认告警只打一次

    // ---- XDND 状态机（任务3）----
    Atom a_xdnd_aware_ = 0, a_xdnd_enter_ = 0, a_xdnd_position_ = 0;
    Atom a_xdnd_status_ = 0, a_xdnd_leave_ = 0, a_xdnd_drop_ = 0;
    Atom a_xdnd_finished_ = 0, a_xdnd_selection_ = 0, a_xdnd_type_list_ = 0;
    Atom a_xdnd_action_copy_ = 0, a_uri_list_ = 0, a_text_plain_ = 0;
    Atom a_utf8_string_ = 0;
    Window xdnd_src_ = 0;
    Atom xdnd_target_ = 0;
    int xdnd_version_ = 0;
    bool xdnd_active_ = false;
    std::vector<Atom> xdnd_types_;
    std::vector<MnpEvent> ev_pending_;  // DropFile 解码后待上抛
};

IWindowSystem* makeX11WindowSystem() {
    return new X11WindowSystem();
}

} } // namespace jishi::platform

#endif // !_WIN32
