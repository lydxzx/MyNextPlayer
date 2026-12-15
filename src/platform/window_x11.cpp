// =====================================================================
// 【平台原生化窗口层】X11 + GLX 窗口系统实现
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

#include "core/embedded_font.h"
#include "core/config/mnp_env.h"   // 开关统一入口（MNP_X11_GL）
#include "platform/platform_window.h"
#include "platform/window_common.h"
#include "platform/window_icon.h"
#include "platform/window_x11_egl.h"
#include "util/log.h"

#ifdef MNP_HAVE_XFT
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cctype>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#ifdef MNP_HAVE_XFT
#include <X11/Xft/Xft.h>
#include <fontconfig/fontconfig.h>
#endif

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
        case XK_grave: return MnpKey::Backquote;   // ` 对齐 Win32 OEM_3 / SDL_BACKQUOTE
        default: break;
    }
    // ~（XK_F1=0xffbe 连续）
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
        // 正常噪音进 debug：默认级别不落控制台，仍进环形缓冲备取证
        MNP_LOGD_ERR("Window", "x11.error kind=benign text=\"%s\" req=%d minor=%d",
                     buf, (int)ev->request_code, (int)ev->minor_code);
    } else {
        MNP_LOGW_ERR("Window", "x11.error kind=other text=\"%s\" req=%d minor=%d",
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

// 引导文案的字体选择。
//
// Xft 路径（现代发行版只有 Xft/fontconfig 字体，核心字体 X 字体名基本为空）：
// 不满足于"系统里有中文字体"，而是拿**实际要画的文本**去核对字形覆盖——
// fontconfig 候选按 zh-cn 排序后逐个检查，第一个覆盖全部码点的才采用。
// 缺任一字形就返回 nullptr，调用方退回英文，绝不让 X 画出方块。
#ifdef MNP_HAVE_XFT
// 把内嵌字体挂进当前 fontconfig 配置，供"系统字体覆盖不住"时兜底。
// 字体字节来自二进制本身：先写进 memfd（只存在于内核内存，不落盘，也不产生
// 任何外部 .ttf 依赖），再把 /proc/self/fd/N 交给 FcConfigAppFontAddFile。
// fd 故意不关——Xft 真正打开字形时还会按 FC_FILE 再读一次，关掉就成了悬垂路径。
// 返回 false 表示本机拿不到 memfd 或注册失败：此时保持"只用系统字体"，
// 引导文案仍可走核心字体/英文，不引入外部字体依赖。
bool registerEmbeddedFontWithFontconfig() {
    static int state = 0;  // 0=未尝试 1=已注册 -1=不可用
    if (state != 0) return state > 0;
    state = -1;
    const unsigned char* bytes = jishi::font::embeddedFontData();
    const std::size_t size = jishi::font::embeddedFontSize();
    if (!bytes || size == 0) return false;
    if (!FcInit()) return false;
#if defined(SYS_memfd_create)
    const int fd = (int)syscall(SYS_memfd_create, "mnp-embedded-font",
                                1u /* MFD_CLOEXEC */);
#else
    const int fd = -1;
#endif
    if (fd < 0) return false;
    std::size_t off = 0;
    while (off < size) {
        const ssize_t n = write(fd, bytes + off, size - off);
        if (n <= 0) {
            close(fd);
            return false;
        }
        off += (std::size_t)n;
    }
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    FcConfig* cfg = FcConfigGetCurrent();
    if (!cfg || !FcConfigAppFontAddFile(cfg, (const FcChar8*)path)) {
        close(fd);
        return false;
    }
    state = 1;
    return true;
}

// 按文本逐码点核对覆盖，挑第一个能全画出来的字体。
// allow_embedded=false 时跳过内嵌字族：系统字体永远先选，内嵌只在系统字体
// 覆盖不住时才参与，避免把用户装的好字体顶掉。
XftFont* sortAndOpenFont(Display* dpy, const char* utf8, double px,
                         bool allow_embedded) {
    if (!dpy || !utf8 || !*utf8) return nullptr;
    FcPattern* pat = FcPatternCreate();
    if (!pat) return nullptr;
    FcPatternAddString(pat, FC_FAMILY, (const FcChar8*)"sans");
    FcPatternAddString(pat, FC_LANG, (const FcChar8*)"zh-cn");
    FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
    FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
    FcPatternAddDouble(pat, FC_PIXEL_SIZE, px);
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    // trim=false：保留完整排序，好让"CJK 字形排在后面的系统字体"也能被看到
    FcFontSet* set = FcFontSort(nullptr, pat, FcFalse, nullptr, &res);
    FcPatternDestroy(pat);
    if (!set) return nullptr;

    const int len = (int)std::strlen(utf8);
    XftFont* found = nullptr;
    for (int i = 0; i < set->nfont && !found; ++i) {
        if (!allow_embedded) {
            FcChar8* fam = nullptr;
            if (FcPatternGetString(set->fonts[i], FC_FAMILY, 0, &fam) ==
                    FcResultMatch &&
                fam && std::strcmp((const char*)fam,
                                   jishi::font::embeddedFontFamily()) == 0) {
                continue;  // 系统字体优先：这一轮不选内嵌字体
            }
        }
        FcCharSet* cs = nullptr;
        if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &cs) !=
                FcResultMatch ||
            !cs) {
            continue;
        }
        bool covered = true;
        const FcChar8* p = (const FcChar8*)utf8;
        int left = len;
        while (left > 0) {
            FcChar32 cp = 0;
            const int used = FcUtf8ToUcs4(p, &cp, left);
            if (used <= 0) {
                covered = false;
                break;
            }
            if (cp != '\n' && cp != '\r' && cp != '\t' &&
                !FcCharSetHasChar(cs, cp)) {
                covered = false;
                break;
            }
            p += used;
            left -= used;
        }
        if (!covered) continue;
        // FcFontSort 返回的是字体自身的 pattern，**不含**查询侧的尺寸等属性；
        // 直接交给 XftFontOpenPattern 会因缺 FC_PIXEL_SIZE 打开失败。补上再开。
        FcPattern* copy = FcPatternDuplicate(set->fonts[i]);
        if (!copy) continue;
        FcPatternDel(copy, FC_PIXEL_SIZE);
        FcPatternAddDouble(copy, FC_PIXEL_SIZE, px);
        // XftFontOpenPattern 接管 pattern 所有权
        found = XftFontOpenPattern(dpy, copy);
    }
    FcFontSetDestroy(set);
    return found;
}

// 两轮选字：先只用系统字体（内嵌字族被跳过），全部覆盖不了才把内嵌字体
// 注册进 fontconfig 再来一轮——顺序固定为"系统优先、内嵌兜底"。
XftFont* openFontForUtf8(Display* dpy, const char* utf8, double px) {
    XftFont* found = sortAndOpenFont(dpy, utf8, px, false);
    if (found) return found;
    if (!registerEmbeddedFontWithFontconfig()) return nullptr;
    return sortAndOpenFont(dpy, utf8, px, true);
}
#else
// 未编 Xft 时的核心字体探测：XCreateFontSet 会把"没有字体能覆盖的字符集"
// 填进 missing_charset_list，非空即说明中文会退化成方块。
// C/POSIX locale 下 XFontSet 只要求 ISO8859-1，缺字符集列表恒空 ⇒ 探测不可信，
// 直接判否（宁可英文）。
XFontSet createCjkFontSet(Display* dpy) {
    if (!dpy || !XSupportsLocale()) return nullptr;
    const char* loc = std::setlocale(LC_CTYPE, nullptr);
    if (!loc || std::strcmp(loc, "C") == 0 || std::strcmp(loc, "POSIX") == 0) {
        return nullptr;
    }
    char** missing = nullptr;
    int n_missing = 0;
    char* def_str = nullptr;
    XFontSet fs = XCreateFontSet(dpy, "-*-*-*-*-*-*-*-*-*-*-*-*-*,*",
                                 &missing, &n_missing, &def_str);
    bool ok = false;
    if (fs && n_missing == 0) {
        XRectangle ink{0, 0, 0, 0}, logi{0, 0, 0, 0};
        ok = Xutf8TextExtents(fs, "中文", -1, &ink, &logi) > 0;
    }
    if (missing) XFreeStringList(missing);
    if (def_str) XFree(def_str);
    if (fs && !ok) {
        XFreeFontSet(dpy, fs);
        fs = nullptr;
    }
    return fs;
}
#endif

}  // namespace

// 供工厂/宿主在开窗之前询问：本机能不能把这段文本逐字画出来。
bool mnpX11CanRenderCjk(const char* sample_utf8) {
    if (!sample_utf8 || !*sample_utf8) return false;
    Display* d = XOpenDisplay(nullptr);
    if (!d) return false;
#ifdef MNP_HAVE_XFT
    XftFont* f = openFontForUtf8(d, sample_utf8, 20.0);
    const bool ok = (f != nullptr);
    if (f) XftFontClose(d, f);
#else
    XFontSet fs = createCjkFontSet(d);
    const bool ok = (fs != nullptr);
    if (fs) XFreeFontSet(d, fs);
#endif
    XCloseDisplay(d);
    return ok;
}

class X11WindowSystem : public IWindowSystem {
public:
    X11WindowSystem() {
        // 多线程安全（渲染线程 poll/swap；探测在 load 线程）——幂等
        XInitThreads();
    }
    ~X11WindowSystem() override { destroyWindow(); }

    const char* name() const override {
        // 带上真实 GL 后端，日志/回归能直接看出走的是 EGL 还是回退 GLX。
        if (gl_backend_ == GlBackend::Egl) return "x11-egl";
        if (gl_backend_ == GlBackend::Glx) return "x11-glx";
        return "x11";
    }

    // 引导窗底色与 Win32 端 kHintBg 一致（#17181A）：窗口映射瞬间显示的就是
    // 它，而不是合成器缓存的屏幕残留。
    unsigned long hintBgPixel() {
        Colormap cmap =
            cmap_ ? cmap_ : DefaultColormap(dpy_, DefaultScreen(dpy_));
        XColor c{};
        c.red = 0x17 * 257;
        c.green = 0x18 * 257;
        c.blue = 0x1A * 257;
        c.flags = DoRed | DoGreen | DoBlue;
        if (XAllocColor(dpy_, cmap, &c)) return c.pixel;
        return BlackPixel(dpy_, DefaultScreen(dpy_));
    }

    // ---------------- 建窗 + GL 上下文 ----------------
    bool createWindow(const WindowConfig& cfg) override {
        if (win_) return true;
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) {
            MNP_LOGE_ERR("Window", "window.create.failed step=x_open_display");
            return false;
        }
        XSetErrorHandler(x11ErrorHandler);

        // ---- GL 后端：Linux 默认 EGL；EGL 初始化/上下文/表面失败才回落 GLX ----
        // 选路必须与 probeGl33 同一套判据，否则探测与实际渲染会建出不同后端。
        if (cfg.gl) {
            const char* glenv = mnp_env("MNP_X11_GL");
            const bool force_glx = glenv && std::strcmp(glenv, "glx") == 0;
            if (!force_glx) {
                egl_.reset(new X11EglBackend());
                if (egl_->init(dpy_) &&
                    egl_->createContext(cfg.gl_major, cfg.gl_minor)) {
                    vis_info_ = egl_->takeVisual();
                    gl_backend_ = GlBackend::Egl;
                    MNP_LOGI_ERR("Window", "x11.egl backend=egl info=\"%s\"",
                                 egl_->info());
                } else {
                    MNP_LOGW_ERR("Window",
                                 "x11.egl path=fallback reason=%s fallback=glx",
                                 (egl_ && egl_->error()[0]) ? egl_->error()
                                                            : "unknown");
                    egl_->destroy();
                    egl_.reset();
                }
            }
        }
        if (cfg.gl && gl_backend_ != GlBackend::Egl && !prepareGlx(cfg)) {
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

        if (!createXWindow(cfg)) return false;

        // EGL 窗口表面必须绑在"用同一 config visual 建出的窗口"上。这一步
        // 失败（驱动拒绝/visual 不匹配）同样整体回落 GLX——换 visual 只能重建窗口。
        if (gl_backend_ == GlBackend::Egl && !egl_->createWindowSurface(win_)) {
            MNP_LOGW_ERR("Window",
                         "x11.egl path=fallback reason=%s fallback=glx step=surface",
                         egl_->error());
            releaseXWindow();
            egl_->destroy();
            egl_.reset();
            gl_backend_ = GlBackend::Off;
            if (!prepareGlx(cfg) || !createXWindow(cfg)) return false;
        }
        // 映射前先落一次确定像素，避免合成器缓存映射瞬间背后的画面。
        XSetWindowBackground(dpy_, win_, hintBgPixel());
        XClearWindow(dpy_, win_);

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
        // 窗口图标：不写 _NET_WM_ICON 时任务栏/窗口列表只能用通用图标
        // （等价 Windows 侧没设 hIcon）。必须在 XMapWindow 之前写，WM 读属性
        // 的时机在映射通知之后。
        if (!cfg.hidden) applyWindowIcon();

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
        if (cfg.gl && !cfg.hidden) {
            makeCurrent();
        }
        // 引导窗没有渲染循环，映射后必须主动呈现一帧不透明底色：否则合成器
        // 会一直显示映射前的屏幕快照（桌面壁纸）。底色先于提示文字绘制，
        // 文字才不会被随后的 swap 覆盖。
        if (cfg.gl && !cfg.deferShow && !cfg.hidden) {
            glClearColor(0x17 / 255.0f, 0x18 / 255.0f, 0x1A / 255.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            swapBuffers();
            XSync(dpy_, False);
        }
        if (cfg.hint && *cfg.hint) setHintText(cfg.hint);
        return true;
    }

    // 窗口/任务栏图标：_NET_WM_ICON 的格式是一串 CARDINAL(32)——
    // 前两个元素是宽高，随后是逐像素的 ARGB（A 在高 8 位），行优先。
    // 解码失败时什么都不写，WM 仍显示通用图标，不影响启动。
    void applyWindowIcon() {
        if (!dpy_ || !win_) return;
        int w = 0, h = 0;
        std::vector<unsigned char> rgba;
        if (!embeddedWindowIcon(&w, &h, &rgba) || w <= 0 || h <= 0) return;
        std::vector<unsigned long> data;
        data.reserve(2 + (size_t)w * (size_t)h);
        data.push_back((unsigned long)w);
        data.push_back((unsigned long)h);
        for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
            data.push_back(((unsigned long)rgba[i + 3] << 24) |
                           ((unsigned long)rgba[i] << 16) |
                           ((unsigned long)rgba[i + 1] << 8) |
                           (unsigned long)rgba[i + 2]);
        }
        Atom prop = XInternAtom(dpy_, "_NET_WM_ICON", False);
        XChangeProperty(dpy_, win_, prop, XA_CARDINAL, 32, PropModeReplace,
                        (const unsigned char*)data.data(), (int)data.size());
        XFlush(dpy_);
    }

    // 启动引导：照 Win32 端的排版画——一句话拆主/副两行（22px/13px，行距
    // 10px）居中成块，外圈内缩 16px 的 1px 圆角描边，配色取同一组值。
    // 画之前先按**实际文本**找字体：找到才画；找不到且文本是纯 ASCII 才退回
    // 核心字体；两者都不行就什么都不画。缺字形时绝不交给 X 去画方块。
    void setHintText(const char* text) override {
        hint_ = (text && *text) ? text : "";
        if (hint_.empty()) {
            if (dpy_ && win_) {
                XClearWindow(dpy_, win_);
                XFlush(dpy_);
            }
            return;
        }
        redrawHint();
    }
    void redrawHint() {
        if (!dpy_ || !win_ || hint_.empty()) return;
        XClearWindow(dpy_, win_);
        drawHintFrame();
#ifdef MNP_HAVE_XFT
        // 每帧重开字体：引导窗只在启动期画一次，没必要为省这点开销寄存
        // XftFont 生命周期（窗口重建/DPI 变化时寄存反而容易漏释放）。
        std::string main, sub;
        splitHintLines(hint_, main, sub);
        XftFont* main_font = openFontForUtf8(dpy_, main.c_str(), 22.0);
        XftFont* sub_font = (main_font && !sub.empty())
                                ? openFontForUtf8(dpy_, sub.c_str(), 13.0)
                                : nullptr;
        if (main_font) {
            drawHintXft(main_font, sub_font, main, sub);
        } else if (!hasNonAscii()) {
            drawHintCoreFont();
        }
        if (sub_font) XftFontClose(dpy_, sub_font);
        if (main_font) XftFontClose(dpy_, main_font);
#else
        ensureHintGc();
        if (!hint_fs_tried_) {
            hint_fs_ = createCjkFontSet(dpy_);
            hint_fs_tried_ = true;
        }
        if (hint_fs_) {
            XRectangle ink{0, 0, 0, 0}, logi{0, 0, 0, 0};
            const int tw = Xutf8TextExtents(hint_fs_, hint_.c_str(),
                                            (int)hint_.size(), &ink, &logi);
            const int x = (tw > 0 && win_w_ > tw) ? (win_w_ - tw) / 2 : 10;
            Xutf8DrawString(dpy_, win_, hint_fs_, hint_gc_, x, win_h_ / 2,
                            hint_.c_str(), (int)hint_.size());
        } else if (!hasNonAscii()) {
            drawHintCoreFont();
        }
#endif
        XFlush(dpy_);
    }

    // 一句话拆两档（与 Win32 splitHintText 同规则）：优先换行，其次中文逗号，
    // 最后英文逗号+空格；没有分隔符就一行。
    static void splitHintLines(const std::string& t, std::string& main,
                               std::string& sub) {
        main = t;
        sub.clear();
        std::string::size_type pos = t.find('\n');
        std::string::size_type skip = 1;
        if (pos == std::string::npos) {
            pos = t.find("，");
            skip = 3;  // UTF-8 全角逗号 3 字节
        }
        if (pos == std::string::npos) {
            pos = t.find(", ");
            skip = 2;
        }
        if (pos == std::string::npos) return;
        main = t.substr(0, pos);
        sub = t.substr(pos + skip);
        while (!sub.empty() && (sub.front() == ' ' || sub.front() == '\t'))
            sub.erase(sub.begin());
        while (!main.empty() && main.back() == ' ') main.pop_back();
    }

    // 拖放区域暗示：与 Win32 一致，内缩 16px、圆角 12px、1px #33373D。
    void drawHintFrame() {
        GC gc = ensureHintGc();
        if (!gc) return;
        XSetForeground(dpy_, gc, allocRgb(0x33, 0x37, 0x3D));
        const int inset = 16, radius = 12, d = radius * 2;
        const int l = inset, t = inset;
        const int r = win_w_ - inset - 1, b = win_h_ - inset - 1;
        XDrawLine(dpy_, win_, gc, l + radius, t, r - radius, t);
        XDrawLine(dpy_, win_, gc, l + radius, b, r - radius, b);
        XDrawLine(dpy_, win_, gc, l, t + radius, l, b - radius);
        XDrawLine(dpy_, win_, gc, r, t + radius, r, b - radius);
        XDrawArc(dpy_, win_, gc, l, t, d, d, 90 * 64, 90 * 64);
        XDrawArc(dpy_, win_, gc, r - d, t, d, d, 0, 90 * 64);
        XDrawArc(dpy_, win_, gc, l, b - d, d, d, 180 * 64, 90 * 64);
        XDrawArc(dpy_, win_, gc, r - d, b - d, d, d, 270 * 64, 90 * 64);
        // 描边改过前景色，画完恢复成文字用的白色（无 Xft 的兜底路径共用 GC）。
        XSetForeground(dpy_, gc, WhitePixel(dpy_, DefaultScreen(dpy_)));
    }

    // 取一个 RGB 像素：22/13px 字号与外圈描边都从这里取色。
    unsigned long allocRgb(int r, int g, int b) {
        Colormap cmap =
            cmap_ ? cmap_ : DefaultColormap(dpy_, DefaultScreen(dpy_));
        XColor c{};
        c.red = (unsigned short)(r * 257);
        c.green = (unsigned short)(g * 257);
        c.blue = (unsigned short)(b * 257);
        c.flags = DoRed | DoGreen | DoBlue;
        if (XAllocColor(dpy_, cmap, &c)) return c.pixel;
        return WhitePixel(dpy_, DefaultScreen(dpy_));
    }

#ifdef MNP_HAVE_XFT
    // 主句 #E8EAED、副句 #9AA0A6，两行居中成块。Xft 只管字形光栅化，
    // 颜色/绘制目标由 XRender 合成到窗口。
    void drawHintXft(XftFont* main_font, XftFont* sub_font,
                     const std::string& main, const std::string& sub) {
        const int scr = DefaultScreen(dpy_);
        Visual* vis = vis_info_ ? vis_info_->visual : DefaultVisual(dpy_, scr);
        Colormap cmap = cmap_ ? cmap_ : DefaultColormap(dpy_, scr);
        XftDraw* draw = XftDrawCreate(dpy_, win_, vis, cmap);
        if (!draw) return;
        XftColor c_main{}, c_sub{};
        XRenderColor rm{0xE8 * 257, 0xEA * 257, 0xED * 257, 0xffff};
        XRenderColor rs{0x9A * 257, 0xA0 * 257, 0xA6 * 257, 0xffff};
        const bool ok_main = XftColorAllocValue(dpy_, vis, cmap, &rm, &c_main);
        const bool ok_sub =
            sub_font && XftColorAllocValue(dpy_, vis, cmap, &rs, &c_sub);
        const int gap = 10;
        const int main_h = main_font->ascent + main_font->descent;
        const int sub_h = sub_font ? sub_font->ascent + sub_font->descent : 0;
        const int block_h = main_h + (sub_h > 0 ? gap + sub_h : 0);
        const int top = (win_h_ - block_h) / 2;
        if (ok_main) {
            XGlyphInfo ext{};
            XftTextExtentsUtf8(dpy_, main_font, (const FcChar8*)main.c_str(),
                               (int)main.size(), &ext);
            const int tw = (int)ext.xOff;
            const int x = (win_w_ > tw) ? (win_w_ - tw) / 2 : 10;
            XftDrawStringUtf8(draw, &c_main, main_font, x,
                              top + main_font->ascent,
                              (const FcChar8*)main.c_str(), (int)main.size());
            XftColorFree(dpy_, vis, cmap, &c_main);
        }
        if (ok_sub) {
            XGlyphInfo ext{};
            XftTextExtentsUtf8(dpy_, sub_font, (const FcChar8*)sub.c_str(),
                               (int)sub.size(), &ext);
            const int tw = (int)ext.xOff;
            const int x = (win_w_ > tw) ? (win_w_ - tw) / 2 : 10;
            XftDrawStringUtf8(draw, &c_sub, sub_font, x,
                              top + main_h + gap + sub_font->ascent,
                              (const FcChar8*)sub.c_str(), (int)sub.size());
            XftColorFree(dpy_, vis, cmap, &c_sub);
        }
        XftDrawDestroy(draw);
    }
#endif

    // 引导文字的 GC：显式取白色前景。XCreateGC 的默认前景是像素 0（黑），
    // 而引导窗映射后是确定的深灰底（CWBackPixel + 首帧底色），不设前景会
    // 画出"黑底黑字"——文字确实画了，但用户只看到一块空白窗。
    GC ensureHintGc() {
        if (hint_gc_) return hint_gc_;
        hint_gc_ = XCreateGC(dpy_, win_, 0, nullptr);

        if (hint_gc_) {
            XSetForeground(dpy_, hint_gc_,
                           WhitePixel(dpy_, DefaultScreen(dpy_)));
        }
        return hint_gc_;
    }

    // 纯 ASCII 兜底（核心字体，任何 X 服务器都有 "fixed"）。
    void drawHintCoreFont() {
        ensureHintGc();
        if (!hint_font_) hint_font_ = XLoadQueryFont(dpy_, "fixed");
        if (hint_font_) XSetFont(dpy_, hint_gc_, hint_font_->fid);
        const int tw = hint_font_
                           ? XTextWidth(hint_font_, hint_.c_str(),
                                        (int)hint_.size())
                           : (int)hint_.size() * 6;
        const int x = (win_w_ - tw) / 2 > 0 ? (win_w_ - tw) / 2 : 10;
        XDrawString(dpy_, win_, hint_gc_, x, win_h_ / 2, hint_.c_str(),
                    (int)hint_.size());
    }
    bool hasNonAscii() const {
        for (unsigned char c : hint_) {
            if (c >= 0x80) return true;
        }
        return false;
    }

    // 首帧就绪后映射窗口（幂等）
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
        if (egl_) {
            // EGL：surface/context/display 一起回收（surface 引用 X 窗口，
            // 必须先于 XDestroyWindow；vaapi 导入通道已在 Renderer::cleanup
            // 先行销毁，这里的 terminate 不会把别人的显示关掉）。
            egl_->destroy();
            egl_.reset();
            gl_backend_ = GlBackend::Off;
        }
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
            XFree(vis_info_);       // glXGetVisualFromFBConfig/XGetVisualInfo 分配
            vis_info_ = nullptr;
        }
        // fbc_ 不可释放：
        //   glXChooseFBConfig 返回 GLXFBConfig*（句柄数组），数组本体由本方
        //   XFree(configs) 释放（见 chooseFbConfig）；而数组元素 configs[0]
        //   指向驱动自有记录 __GLXFBConfigRec（本环境 240B），所有权归 libGL，
        //   随 XCloseDisplay 由 mesa 释放。此前 destroyWindow 对它 XFree()
        //   → 与 mesa 的释放撞车 → 自然 EOF teardown 必现
        //   "double free or corruption (!prev)"（崩在 XCloseDisplay 内）。
        //   同类陷阱在 probeGl33 内已有注释，本处此前漏改。
        fbc_ = nullptr;
        // 引导文字资源：GC/字体都绑在 dpy_ 上，必须早于 XCloseDisplay 释放
        if (hint_gc_) {
            XFreeGC(dpy_, hint_gc_);
            hint_gc_ = nullptr;
        }
        if (hint_font_) {
            XFreeFont(dpy_, hint_font_);
            hint_font_ = nullptr;
        }
#ifndef MNP_HAVE_XFT
        if (hint_fs_) {
            XFreeFontSet(dpy_, hint_fs_);
            hint_fs_ = nullptr;
        }
        hint_fs_tried_ = false;
#endif
        // 光标资源绑在 dpy_ 上，必须早于 XCloseDisplay 释放
        if (hidden_cursor_ != None) {
            XFreeCursor(dpy_, hidden_cursor_);
            hidden_cursor_ = None;
        }
        cursor_hidden_ = false;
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
                    if (ev.xselection.property != a_xdnd_selection_) {
                        // 目标被拒 / 选区转换失败（property=None）：仍按协议回
                        // XdndFinished(false) 并复位，避免源窗口挂等 Finished。
                        xdndSendFinished(false);
                        xdndReset();
                        break;
                    }
                    {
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
                            MNP_LOGI_OUT("Window", "xdnd.drop items=%zu",
                                         ev_pending_.size());
                        }
                        if (data) XFree(data);
                    }
                    xdndSendFinished(!ev_pending_.empty());
                    xdndReset();
                    if (!ev_pending_.empty()) {
                        out = ev_pending_.front();
                        ev_pending_.erase(ev_pending_.begin());
                        return true;
                    }
                    break;
                }
                case DestroyNotify:
                    if (ev.xdestroywindow.window != win_) break;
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
                        redrawHint();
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
                case MappingNotify:
                    // 键盘映射（布局/键位）运行期变更后必须刷新 Xlib 内部表，
                    // 否则 XLookupKeysym 一直按旧映射翻译键码。
                    XRefreshKeyboardMapping(&ev.xmapping);
                    break;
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
                    // 合并同一批积压的移动事件：只保留最新位置。每个 MouseMove
                    // 都会触发控制栏布局/命中测试，1000Hz 鼠标 + 4K 下是纯浪费；
                    // 只吞 MotionNotify，不越过按钮/键/关闭事件。
                    {
                        XEvent next;
                        while (win_ && XCheckTypedWindowEvent(dpy_, win_, MotionNotify, &next)) {
                            out.mouse_x = (float)next.xmotion.x;
                            out.mouse_y = (float)next.xmotion.y;
                        }
                    }
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    // ---------------- GL 上下文操作 ----------------
    // 后端在 createWindow 时定档（EGL 默认 / GLX 回退），这里只做分派；
    // 未建 GL 的场景（D3D11/Vulkan 后端）gl_backend_ 为 None，全部 no-op。
    void makeCurrent() override {
        if (gl_backend_ == GlBackend::Egl) {
            egl_->makeCurrent();
        } else if (dpy_ && gl_ctx_) {
            glXMakeCurrent(dpy_, win_, gl_ctx_);
        }
    }

    void swapBuffers() override {
        if (gl_backend_ == GlBackend::Egl) {
            egl_->swapBuffers();
        } else if (dpy_ && gl_ctx_ && win_) {
            glXSwapBuffers(dpy_, win_);
        }
    }

    void setSwapInterval(int interval) override {
        if (gl_backend_ == GlBackend::Egl) {
            egl_->setSwapInterval(interval);
            return;
        }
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
        MNP_LOGW_ERR("Window", "glx.swap_interval.unavailable action=vsync_unset");
    }

    void* getProcAddress(const char* name) override {
        if (!name) return nullptr;
        if (gl_backend_ == GlBackend::Egl) return egl_->getProcAddress(name);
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
        if (fullscreen == queryFullscreen()) return;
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
        // 【全屏单按生效】EWMH 回写是异步的：WM 收到 ClientMessage 后才改
        // _NET_WM_STATE，此刻（乃至 XSync 后）查询拿到的都是旧值。绝不能拿
        // 这次查询的结果当状态缓存——旧实现回写缓存后，下一次 F 读到旧值、
        // 被幂等检查吞掉，用户要按两次才切换。isFullscreen() 改为每次实时
        // 查询（按键频率的 round-trip 开销可忽略），本函数不再维护状态缓存。
    }

    // 实时查询 _NET_WM_STATE 里是否含 _NET_WM_STATE_FULLSCREEN（WM 回写的
    // 实际状态）。F 键 toggle 以此为准：WM 异步回写期间按键能拿到最新值，
    // 不会拿陈旧缓存把 toggle 算反。
    bool isFullscreen() const override { return queryFullscreen(); }

    bool queryFullscreen() const {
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

    // ---------------- 光标（全屏无操作自动隐藏） ----------------
    // 挂 1x1 全透明空光标 = "隐藏"；XUndefineCursor 恢复系统光标 = "显示"。
    // 调用方（管线）按圈收敛并去重，这里再按当前挂载状态幂等一次。
    void setCursorVisible(bool visible) override {
        if (!dpy_ || !win_) return;
        if (visible) {
            if (!cursor_hidden_) return;
            cursor_hidden_ = false;
            XUndefineCursor(dpy_, win_);
        } else {
            if (cursor_hidden_) return;
            if (!ensureHiddenCursor()) return;
            cursor_hidden_ = true;
            XDefineCursor(dpy_, win_, hidden_cursor_);
        }
        XFlush(dpy_);
    }

    bool ensureHiddenCursor() {
        if (hidden_cursor_ != None) return true;
        // 1x1 全 0 位图做源与蒙版 + 黑色占位色 → 完全透明的空光标
        // （mpv vo_x11 / XScreenSaver 同款手法；X11 无原生"隐藏光标"API）
        static const unsigned char kZeroBits[2] = {0};
        Pixmap mask = XCreateBitmapFromData(dpy_, win_,
                                            (const char*)kZeroBits, 1, 1);
        if (!mask) return false;
        Pixmap src = XCreateBitmapFromData(dpy_, win_,
                                           (const char*)kZeroBits, 1, 1);
        XColor black;
        memset(&black, 0, sizeof(black));
        bool ok = false;
        if (src) {
            hidden_cursor_ = XCreatePixmapCursor(dpy_, src, mask, &black,
                                                 &black, 0, 0);
            ok = hidden_cursor_ != None;
            XFreePixmap(dpy_, src);
        }
        XFreePixmap(dpy_, mask);
        return ok;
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
    // 探测必须与实际渲染同后端：默认 EGL pbuffer；EGL 连上下文都建不起来时
    // 才探测 GLX（此时 createWindow 也会同样回落，两边判据一致）。
    bool probeGl33() override {
        Display* dpy = XOpenDisplay(nullptr);
        if (!dpy) return false;

        const char* glenv = mnp_env("MNP_X11_GL");
        const bool force_glx = glenv && std::strcmp(glenv, "glx") == 0;
        if (!force_glx) {
            X11EglBackend egl;
            const bool setup = egl.init(dpy) && egl.createContext(3, 3) &&
                               egl.createPbufferSurface(32, 32);
            if (setup) {
                egl.makeCurrent();
                const bool ok = logProbeVersion("egl");
                egl.destroy();
                XCloseDisplay(dpy);
                return ok;
            }
            MNP_LOGD_OUT("Window", "x11.egl probe=fallback reason=%s fallback=glx",
                         egl.error()[0] ? egl.error() : "unknown");
            egl.destroy();
        }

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

            ok = logProbeVersion("glx");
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

    // 读当前上下文的 GL 版本并判定是否 >= 3.3（探测日志的唯一出处）。
    static bool logProbeVersion(const char* backend) {
        const char* ver = (const char*)glGetString(GL_VERSION);
        int major = 0, minor = 0;
        if (!mnpParseMajorMinor(ver, &major, &minor)) return false;
        const bool ok = (major > 3 || (major == 3 && minor >= 3));
        MNP_LOGD_OUT("Window", "probe: OpenGL %d.%d (%s) -> %s backend=%s",
                     major, minor, ver, ok ? "OK" : "too old", backend);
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

    // GLX 回退准备：版本门槛 + FBConfig（含 visual）+ 3.3 Core 上下文。
    // 上下文不依赖窗口，因此能在建窗之前完成——EGL 中途失败时可直接换后端重建。
    bool prepareGlx(const WindowConfig& cfg) {
        int glx_major = 0, glx_minor = 0;
        if (!glXQueryVersion(dpy_, &glx_major, &glx_minor) ||
            (glx_major < 1 || (glx_major == 1 && glx_minor < 3))) {
            MNP_LOGE_ERR("Window",
                         "window.create.failed step=glx_version version=%d.%d required=1.3",
                         glx_major, glx_minor);
            return false;
        }
        if (!chooseFbConfig()) {
            MNP_LOGE_ERR("Window", "window.create.failed step=glx_fbconfig");
            return false;
        }
        if (!createGlContext(cfg)) return false;
        gl_backend_ = GlBackend::Glx;
        return true;
    }

    // 按已选定的 visual（EGL config 的 native visual 或 GLX FBConfig 的 visual）
    // 建 X 窗口。EGL 回落 GLX 时需要重建窗口，故独立成函数。
    bool createXWindow(const WindowConfig& cfg) {
        int scr = DefaultScreen(dpy_);
        int sw = DisplayWidth(dpy_, scr);
        int sh = DisplayHeight(dpy_, scr);
        XSetWindowAttributes swa;
        memset(&swa, 0, sizeof(swa));
        swa.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                         KeyReleaseMask | FocusChangeMask | ButtonPressMask |
                         ButtonReleaseMask | PointerMotionMask;
        // 必须给窗口一个确定的底色：background_pixmap=None 时，窗口在映射
        // 瞬间的内容是"未定义"的，Deepin 等合成器会把映射前该区域的屏幕画面
        // （桌面壁纸/背后窗口）缓存成窗口内容，表现为"窗口截到桌面背景"。
        // GL 路径同样要设，首帧渲染会自然覆盖它。
        swa.background_pixel = hintBgPixel();
        swa.border_pixel = 0;

        Window root = DefaultRootWindow(dpy_);
        if (cfg.gl && vis_info_) {
            swa.colormap = cmap_ = XCreateColormap(dpy_, root, vis_info_->visual,
                                                   AllocNone);
            swa.override_redirect = cfg.hidden ? True : False;
            win_ = XCreateWindow(dpy_, root, (sw - win_w_) / 2,
                                 (sh - win_h_) / 2, win_w_, win_h_, 0,
                                 vis_info_->depth, InputOutput,
                                 vis_info_->visual,
                                 CWEventMask | CWColormap | CWBorderPixel |
                                     CWOverrideRedirect | CWBackPixel,
                                 &swa);
        } else {
            win_ = XCreateSimpleWindow(dpy_, root, (sw - win_w_) / 2,
                                       (sh - win_h_) / 2, win_w_, win_h_, 0, 0,
                                       hintBgPixel());
            XSelectInput(dpy_, win_, swa.event_mask);
        }
        if (!win_) {
            MNP_LOGE_ERR("Window", "window.create.failed step=x_create_window");
            return false;
        }
        return true;
    }

    // 丢弃窗口与 visual（不关 display）：EGL -> GLX 后端切换时重建窗口用。
    void releaseXWindow() {
        if (win_) {
            XDestroyWindow(dpy_, win_);
            win_ = 0;
        }
        if (cmap_) {
            XFreeColormap(dpy_, cmap_);
            cmap_ = 0;
        }
        if (vis_info_) {
            XFree(vis_info_);
            vis_info_ = nullptr;
        }
        fbc_ = nullptr;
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
        // configs 是句柄数组：数组本体归本方（XFree 释放），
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
            MNP_LOGW_ERR("Window", "glx.context path=fallback step=attribs_arb fallback=compat");
            gl_ctx_ = glXCreateNewContext(dpy_, fbc_, GLX_RGBA_TYPE, nullptr, True);
        }
        if (!gl_ctx_) {
            MNP_LOGE_ERR("Window", "window.create.failed step=glx_context");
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
    // GL 后端定档：Linux 默认 EGL，初始化/上下文/窗口表面任一失败回落 GLX。
    enum class GlBackend { Off, Egl, Glx };
    GlBackend gl_backend_ = GlBackend::Off;
    std::unique_ptr<X11EglBackend> egl_;
    GLXFBConfig fbc_ = nullptr;
    XVisualInfo* vis_info_ = nullptr;
    Colormap cmap_ = 0;
    GLXContext gl_ctx_ = nullptr;
    GLXPbuffer pbuf_ = 0;
    Atom wm_delete_atom_ = 0;
    Atom wm_protocols_atom_ = 0;
    int win_w_ = 0, win_h_ = 0;
    std::string hint_;              // 启动引导文字（空=无提示）
    GC hint_gc_ = nullptr;
    XFontStruct* hint_font_ = nullptr;   // 纯 ASCII 兜底（Xft 找不到字体时）
#ifndef MNP_HAVE_XFT
    XFontSet hint_fs_ = nullptr;         // 覆盖中文的核心字体集（未编 Xft 时用）
    bool hint_fs_tried_ = false;
#endif
    // ---- 光标（全屏无操作自动隐藏）----
    Cursor hidden_cursor_ = None;   // 1x1 透明空光标（懒创建，随 display 释放）
    bool cursor_hidden_ = false;    // 当前是否已挂空光标（幂等去重）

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
