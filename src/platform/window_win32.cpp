// =====================================================================
// 【蓝图 K 项：平台原生化窗口层】Win32 + WGL 窗口系统实现
//
// 对标 mpv video/out/w32_common.c 的"够用子集"：
//   - RegisterClassExW + CreateWindowExW（Unicode 宽字符标题）
//   - WGL 3.3 Core：dummy 窗口/上下文拿扩展指针（蛋鸡链）→
//     wglChoosePixelFormatARB + wglCreateContextAttribsARB
//   - PeekMessage 非阻塞泵 → MnpEvent 翻译（VK_*）
//   - WM_DROPFILES 拖放（DragQueryFileW → UTF-8）
//   - Per-Monitor V2 DPI（WM_DPICHANGED 跟随 + 可靠 drawable 尺寸）
//   - 全屏 = WS_POPUP 覆盖显示器矩形
//
// 诚实边界（K 项）：gl_renderer.c 的 GL 3.x 函数加载器（opengl32.dll 仅
// 1.1 导出，需 wglGetProcAddress 环）为独立子任务；本文件只依赖 GL 1.1
// （glGetString 探测）与 WGL，无加载器也可自洽编译。
// =====================================================================

#ifdef _WIN32

#include "core/embedded_font.h"
#include "platform/platform_window.h"
#include "platform/window_common.h"
#include "core/config/mnp_env.h"

#include <windows.h>
#include <GL/gl.h>
#include <GL/wglext.h>   // WGL 3.x 扩展（wglChoosePixelFormatARB / wglCreateContextAttribsARB）
#include <shellapi.h>    // WM_DROPFILES 拖放（DragAcceptFiles / DragQueryFileW / HDROP）

#include <cstdio>
#include <cstdlib>   // getenv（MNP_D3D11_SELFTEST 开关）
#include <cstring>

#include "render/d3d11_selftest.h"   // 【第9章 R 项 / P2a】D3D11 呈现路径自检

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((HANDLE)-4)
#endif

namespace jishi { namespace platform {

namespace {

// ---- 键码翻译：VK_* → MnpKey（未修饰基础键码语义） ----
MnpKey vkToMnpKey(WPARAM vk) {
    switch (vk) {
        case VK_LEFT: return MnpKey::Left;
        case VK_RIGHT: return MnpKey::Right;
        case VK_UP: return MnpKey::Up;
        case VK_DOWN: return MnpKey::Down;
        case VK_SPACE: return MnpKey::Space;
        case VK_ESCAPE: return MnpKey::Escape;
        case VK_TAB: return MnpKey::Tab;
        case VK_BACK: return MnpKey::Backspace;
        case VK_RETURN: return MnpKey::Enter;
        case VK_HOME: return MnpKey::Home;
        case VK_END: return MnpKey::End;
        case VK_INSERT: return MnpKey::Insert;
        case VK_DELETE: return MnpKey::Delete;
        case VK_PRIOR: return MnpKey::PageUp;
        case VK_NEXT: return MnpKey::PageDown;
        case VK_OEM_4: return MnpKey::LeftBracket;   // [
        case VK_OEM_6: return MnpKey::RightBracket;  // ]
        case VK_OEM_PERIOD: return MnpKey::Period;
        case VK_OEM_COMMA: return MnpKey::Comma;
        case VK_OEM_MINUS: return MnpKey::Minus;
        case VK_OEM_PLUS: return MnpKey::Equals;     // '='（OEM_PLUS 含 +/- 两义，取基础）
        case VK_OEM_2: return MnpKey::Slash;         // /
        case VK_OEM_5: return MnpKey::Backslash;     // '\'
        case VK_OEM_1: return MnpKey::Semicolon;     // ;
        case VK_OEM_7: return MnpKey::Apostrophe;    // '
        default: break;
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::F1) + (vk - VK_F1));
    }
    if (vk >= 'A' && vk <= 'Z') {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::A) + (vk - 'A'));
    }
    if (vk >= '0' && vk <= '9') {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::Num0) + (vk - '0'));
    }
    return MnpKey::Unknown;
}

uint64_t steadyMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// GDI 的字形覆盖检查：GGI_MARK_NONEXISTING_GLYPHS 把字体里没有的码点映射成
// 0xFFFF。兜底判据是"这串文本能不能被这个字体逐字画出来"，不是"系统有没有
// 装字体"——系统字体再多也可能缺图标码点。
bool gdiFontCoversText(HFONT font, const std::wstring& text) {
    if (!font || text.empty()) return false;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HGDIOBJ old = SelectObject(dc, font);
    std::vector<WORD> glyphs(text.size());
    const DWORD n = GetGlyphIndicesW(dc, text.c_str(), (int)text.size(),
                                     glyphs.data(), GGI_MARK_NONEXISTING_GLYPHS);
    bool covered = (n != GDI_ERROR);
    for (size_t i = 0; covered && i < glyphs.size(); ++i) {
        if (glyphs[i] == 0xFFFF) covered = false;
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    return covered;
}

std::wstring utf8ToWide(const char* s) {
    if (!s || !*s) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

std::string wideToUtf8(const wchar_t* s, int len) {
    if (!s || len <= 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, s, len, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s, len, &out[0], n, nullptr, nullptr);
    return out;
}

const wchar_t kWndClassName[] = L"MyNextPlayerWnd";
const wchar_t kDummyClassName[] = L"MyNextPlayerDummy";
// 引导/占位阶段的深色底：窗口类背景刷与自绘用同一个色。
// 窗口类背景刷不设时，系统会在第一次绘制前露出未绘制的白面。
constexpr COLORREF kHintBg = RGB(0x17, 0x18, 0x1A);
const UINT kMsgReveal = WM_APP + 1;      // 【F2】异线程请求揭示窗口（owner 线程执行）
const UINT kMsgFullscreen = WM_APP + 2;  // 【复检】异线程请求全屏切换（owner 线程执行）
const UINT kMsgCursorVisible = WM_APP + 3;  // 【全屏光标自动隐藏】异线程请求切光标可见性

}  // namespace

class Win32WindowSystem : public IWindowSystem {
public:
    Win32WindowSystem() = default;
    ~Win32WindowSystem() override { destroyWindow(); }

    const char* name() const override { return "win32"; }

    // ---------------- 建窗 + WGL 上下文 ----------------
    bool createWindow(const WindowConfig& cfg) override {
        if (hwnd_) return true;
        ensureDpiAware();
        if (!ensureWindowClass()) return false;

        // 桌面工作区 + 等比缩放（与 SDL/X11 同规则：不超过 90%）
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int w = cfg.width > 0 ? cfg.width : 960;
        int h = cfg.height > 0 ? cfg.height : 540;
        if (!cfg.hidden && sw > 0 && sh > 0 && (w > sw || h > sh)) {
            float scale = (float)sw * 0.9f / (float)w;
            float sy = (float)sh * 0.9f / (float)h;
            if (sy < scale) scale = sy;
            w = ((int)(w * scale)) & ~1;
            h = ((int)(h * scale)) & ~1;
        }
        win_w_ = w;
        win_h_ = h;

        int x = (sw > w) ? (sw - w) / 2 : CW_USEDEFAULT;
        int y = (sh > h) ? (sh - h) / 2 : CW_USEDEFAULT;

        // 一律先建隐藏窗（不带 WS_VISIBLE）：等尺寸/字体/居中/首帧绘制全部就绪
        // 后再一次性显示，避免"创建即可见"的那段时间露出未绘制的白面或错误尺寸。
        DWORD style = cfg.hidden ? WS_OVERLAPPED : WS_OVERLAPPEDWINDOW;
        DWORD exstyle = WS_EX_APPWINDOW | WS_EX_ACCEPTFILES;

        // GL 模式须先有窗口像素格式——先建窗口，再 WGL 选格式
        hwnd_ = CreateWindowExW(exstyle, kWndClassName,
                                utf8ToWide(cfg.title).c_str(), style, x, y, w, h,
                                nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd_) {
            fprintf(stderr, "[Window] CreateWindowExW failed: %lu\n",
                    (unsigned long)GetLastError());
            return false;
        }
        dc_ = GetDC(hwnd_);  // CS_OWNDC：持久 DC（swap/makeCurrent 复用）
        owner_tid_ = GetCurrentThreadId();
        // 标题栏（ICON_BIG）与任务栏（ICON_SMALL）分别设一次：只设 BIG 时
        // 任务栏按钮仍会回落到窗口类的默认图标（系统通用图标）。
        applyWindowIcon();

        // 【第9章 R 项 / P2a】D3D11 呈现路径自检：在同一个 HWND 上建设备+交换链，
        // 画三帧已知颜色、CopyResource→Map 读回比对、Present(1,0)，然后全部释放。
        // 放在 GL 上下文创建**之前**，跑完就恢复成"这窗口还没有任何 D3D11 交换链"的状态
        // ⇒ 默认播放路径零影响；仅 MNP_D3D11_SELFTEST=1 时执行。
        {
            const char* st = mnp_env("MNP_D3D11_SELFTEST");
            if (st && st[0] && st[0] != '0') {
                mnp_d3d11_selftest_run((void*)hwnd_, w, h);
            }
        }

        if (cfg.gl && !createWglContext(cfg, false)) {
            return false;
        }
        // 引导窗是桌面级窗口：按 96 DPI 基准放大到同等观感（125% 下 960x540
        // 会显得又小又挤），再夹到工作区 90% 以内；位置保持居中。
        if (cfg.hint && *cfg.hint) {
            const int dpi = dpiOfWindow(hwnd_);
            if (dpi > 96) {
                RECT wa{};
                if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
                    const int aw = wa.right - wa.left;
                    const int ah = wa.bottom - wa.top;
                    int nw = MulDiv(w, dpi, 96);
                    int nh = MulDiv(h, dpi, 96);
                    if (aw > 0 && ah > 0) {
                        const double kx = (double)(aw * 9 / 10) / (double)nw;
                        const double ky = (double)(ah * 9 / 10) / (double)nh;
                        const double k = kx < ky ? kx : ky;
                        if (k < 1.0) {
                            nw = (int)(nw * k) & ~1;
                            nh = (int)(nh * k) & ~1;
                        }
                    }
                    RECT wr{};
                    GetWindowRect(hwnd_, &wr);
                    SetWindowPos(hwnd_, nullptr, wr.left - (nw - w) / 2,
                                 wr.top - (nh - h) / 2, nw, nh,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    win_w_ = nw;
                    win_h_ = nh;
                }
            }
        }
        if (cfg.hint && *cfg.hint) setHintText(cfg.hint);
        // 布局就绪后一次性显示：先把最终形态直接画进客户区，ShowWindow 之后
        // 第一帧就是深色 + 文字，不会出现未绘制的白面或"先小后大"的尺寸跳变。
        // deferShow（播放）路径仍然留到首帧交换后由 showWindow() 揭示。
        if (!cfg.hidden && !cfg.deferShow) {
            if (dc_) paintHint(dc_);
            ShowWindow(hwnd_, SW_SHOWNORMAL);
            UpdateWindow(hwnd_);
        }
        return true;
    }

    // 启动引导：直接在客户区自绘，播放器接管前由 main 用 nullptr 清除。
    // 旧实现用 STATIC 子窗口：先建在 (0,0) 100x100 再 MoveWindow，旧位置那
    // 100px 宽的绘制结果不会被父窗口重绘擦掉，于是左上角留着半截被裁的文字；
    // 子控件背景是系统画刷、父窗口又不擦背景，整窗是白色。自绘一次解决
    // 位置/裁切/配色，并按显示器 DPI 选字号。
    void setHintText(const char* text) override {
        hint_text_.clear();
        if (hwnd_ && text && *text) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
            if (n > 0) {
                hint_text_.assign(static_cast<size_t>(n - 1), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, text, -1, &hint_text_[0], n);
            }
        }
        if (!hwnd_) return;
        hint_dpi_ = 0;        // 强制按当前 DPI 重建字号
        ensureHintFonts();
        fitPickerToHint();    // 文字放不下就把窗口涨到放得下
        InvalidateRect(hwnd_, nullptr, TRUE);
    }

    // 主/副两档字号都按 DPI 缩放：96 DPI 下 22px / 13px。
    void ensureHintFonts() {
        if (!hwnd_ || hint_text_.empty()) return;
        const int dpi = dpiOfWindow(hwnd_);
        if (hint_big_ && hint_sub_ && hint_dpi_ == dpi) return;
        destroyHintFonts();
        std::wstring main, sub;
        splitHintText(hint_text_, main, sub);
        hint_big_ = createHintFont(MulDiv(22, dpi, 96), hint_text_);
        hint_sub_ = createHintFont(MulDiv(13, dpi, 96), sub.empty() ? main : sub);
        hint_dpi_ = dpi;
    }

    // 字体顺序不变：系统 UI 字体能画全就用系统的，画不全才注册内嵌字体兜底。
    // AddFontMemResourceEx 把二进制字节直接注册成进程私有字体——不落盘、
    // 运行时不读任何外部 .ttf；删掉安装目录里的字体文件不影响这里。
    HFONT createHintFont(int px, const std::wstring& sample) {
        LOGFONTW lf{};
        GetObjectW(GetStockObject(DEFAULT_GUI_FONT), sizeof(lf), &lf);
        lf.lfHeight = -px;
        lf.lfWidth = 0;
        lf.lfQuality = CLEARTYPE_QUALITY;
        HFONT sys = CreateFontIndirectW(&lf);
        if (sys && gdiFontCoversText(sys, sample)) return sys;
        const unsigned char* bytes = jishi::font::embeddedFontData();
        const std::size_t size = jishi::font::embeddedFontSize();
        if (bytes && size) {
            if (!hint_font_mem_) {
                DWORD installed = 0;
                hint_font_mem_ = AddFontMemResourceEx(
                    const_cast<unsigned char*>(bytes), static_cast<DWORD>(size),
                    nullptr, &installed);
            }
            if (hint_font_mem_) {
                const std::wstring family = utf8ToWide(jishi::font::embeddedFontFamily());
                lstrcpynW(lf.lfFaceName, family.c_str(), LF_FACESIZE);
                HFONT emb = CreateFontIndirectW(&lf);
                if (emb && gdiFontCoversText(emb, sample)) {
                    if (sys) DeleteObject(sys);
                    return emb;
                }
                if (emb) DeleteObject(emb);
            }
        }
        return sys;  // 内嵌字体也覆盖不了（如中文）：用系统字体，至少能画出来
    }

    void destroyHintFonts() {
        if (hint_big_) { DeleteObject(hint_big_); hint_big_ = nullptr; }
        if (hint_sub_) { DeleteObject(hint_sub_); hint_sub_ = nullptr; }
        hint_dpi_ = 0;
    }

    // 一句话拆两档：优先换行，其次中文逗号，最后英文逗号+空格。
    // "把视频文件拖到这里，或拖到程序图标上" → 主句 + 副句；没有分隔符就一行。
    static void splitHintText(const std::wstring& t, std::wstring& main, std::wstring& sub) {
        main = t;
        sub.clear();
        std::wstring::size_type pos = t.find(L'\n');
        std::wstring::size_type skip = 1;
        if (pos == std::wstring::npos) { pos = t.find(L"，"); skip = 1; }
        if (pos == std::wstring::npos) { pos = t.find(L", "); skip = 2; }
        if (pos == std::wstring::npos) return;
        main = t.substr(0, pos);
        sub = t.substr(pos + skip);
        while (!sub.empty() && (sub.front() == L' ' || sub.front() == L'\t')) sub.erase(sub.begin());
        while (!main.empty() && main.back() == L' ') main.pop_back();
    }

    // 用指定 DC 量主/副两行的像素尺寸。
    void measureHintLines(HDC dc, const std::wstring& main, const std::wstring& sub,
                          int* main_w, int* main_h, int* sub_w, int* sub_h) {
        *main_w = *main_h = *sub_w = *sub_h = 0;
        HGDIOBJ old = SelectObject(dc, hint_big_);
        SIZE ms{};
        if (!main.empty() && GetTextExtentPoint32W(dc, main.c_str(), (int)main.size(), &ms)) {
            *main_w = ms.cx;
            *main_h = ms.cy;
        }
        SelectObject(dc, hint_sub_);
        SIZE ss{};
        if (!sub.empty() && GetTextExtentPoint32W(dc, sub.c_str(), (int)sub.size(), &ss)) {
            *sub_w = ss.cx;
            *sub_h = ss.cy;
        }
        SelectObject(dc, old);
    }

    // 文字（含 DPI 缩放后的字号）比客户区大时，把窗口涨到刚好放下——不允许裁切。
    void fitPickerToHint() {
        if (!hwnd_ || hint_text_.empty() || !hint_big_ || !hint_sub_) return;
        std::wstring main, sub;
        splitHintText(hint_text_, main, sub);
        HDC dc = GetDC(hwnd_);
        if (!dc) return;
        int mw = 0, mh = 0, sw = 0, sh = 0;
        measureHintLines(dc, main, sub, &mw, &mh, &sw, &sh);
        ReleaseDC(hwnd_, dc);
        const int dpi = hint_dpi_ > 0 ? hint_dpi_ : dpiOfWindow(hwnd_);
        const int margin = MulDiv(48, dpi, 96);
        const int gap = MulDiv(10, dpi, 96);
        const int need_w = (mw > sw ? mw : sw) + margin * 2;
        const int need_h = mh + (sub.empty() ? 0 : gap + sh) + margin * 2;
        RECT cr{};
        GetClientRect(hwnd_, &cr);
        const int dw = need_w > cr.right ? need_w - cr.right : 0;
        const int dh = need_h > cr.bottom ? need_h - cr.bottom : 0;
        if (dw == 0 && dh == 0) return;
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        SetWindowPos(hwnd_, nullptr, wr.left - dw / 2, wr.top - dh / 2,
                     (wr.right - wr.left) + dw, (wr.bottom - wr.top) + dh,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // 引导阶段自绘：深色底 + 居中两档文字 + 一圈细边（拖放区域暗示）。
    // 返回 false 表示当前没有引导文字，交回渲染线程处理这次 WM_PAINT。
    bool paintHint(HDC hdc) {
        if (!hwnd_ || hint_text_.empty() || !hint_big_ || !hint_sub_) return false;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) return false;

        HBRUSH bg = CreateSolidBrush(kHintBg);
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        const int dpi = hint_dpi_ > 0 ? hint_dpi_ : dpiOfWindow(hwnd_);
        const int inset = MulDiv(16, dpi, 96);
        const int gap = MulDiv(10, dpi, 96);
        const int radius = MulDiv(12, dpi, 96);

        HPEN pen = CreatePen(PS_SOLID, 1, RGB(0x33, 0x37, 0x3D));
        HGDIOBJ old_pen = SelectObject(hdc, pen);
        HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        RoundRect(hdc, rc.left + inset, rc.top + inset, rc.right - inset,
                  rc.bottom - inset, radius, radius);
        SelectObject(hdc, old_brush);
        SelectObject(hdc, old_pen);
        DeleteObject(pen);

        std::wstring main, sub;
        splitHintText(hint_text_, main, sub);
        int mw = 0, mh = 0, sw = 0, sh = 0;
        measureHintLines(hdc, main, sub, &mw, &mh, &sw, &sh);
        const int block_h = mh + (sub.empty() ? 0 : gap + sh);
        const int y = (rc.bottom - block_h) / 2;

        SetBkMode(hdc, TRANSPARENT);
        RECT r1{0, y, rc.right, y + mh};
        SelectObject(hdc, hint_big_);
        SetTextColor(hdc, RGB(0xE8, 0xEA, 0xED));
        DrawTextW(hdc, main.c_str(), (int)main.size(), &r1,
                  DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
        if (!sub.empty()) {
            RECT r2{0, y + mh + gap, rc.right, y + mh + gap + sh};
            SelectObject(hdc, hint_sub_);
            SetTextColor(hdc, RGB(0x9A, 0xA0, 0xA6));
            DrawTextW(hdc, sub.c_str(), (int)sub.size(), &r2,
                      DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
        }
        return true;
    }

    // 窗口所在显示器的实际 DPI（Win10 1607+ 用 GetDpiForWindow，旧系统回退屏幕 DC）。
    static int dpiOfWindow(HWND h) {
        using PFN_GetDpiForWindow = UINT(WINAPI*)(HWND);
        static PFN_GetDpiForWindow fn = reinterpret_cast<PFN_GetDpiForWindow>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
        if (fn && h) {
            const UINT d = fn(h);
            if (d) return static_cast<int>(d);
        }
        // 还没显示的窗口上 GetDpiForWindow 可能返回 0：改问它所在显示器的 DPI
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY);
        if (mon) {
            using PFN_GetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            static PFN_GetDpiForMonitor fm = reinterpret_cast<PFN_GetDpiForMonitor>(
                GetProcAddress(GetModuleHandleW(L"shcore.dll"), "GetDpiForMonitor"));
            UINT dx = 0, dy = 0;
            if (fm && SUCCEEDED(fm(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx) {
                return static_cast<int>(dx);
            }
        }
        HDC dc = GetDC(nullptr);
        const int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
        if (dc) ReleaseDC(nullptr, dc);
        return d > 0 ? d : 96;
    }

    // 标题栏大图标 + 任务栏小图标都要设：只设 ICON_BIG 时任务栏仍可能是默认图标。
    void applyWindowIcon() {
        if (!hwnd_) return;
        HMODULE inst = GetModuleHandleW(nullptr);
        HICON big = LoadIconW(inst, MAKEINTRESOURCEW(101));
        HICON small = static_cast<HICON>(LoadImageW(
            inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR));
        if (big) SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
        if (small) SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small));
    }

    // 【S2】首帧就绪后揭示窗口（幂等：已显示时重复调用无副作用）
    // 【F2】拆分后首帧由渲染线程报告；ShowWindow/SetForegroundWindow 必须在
    // owner 线程执行（跨线程 SetForegroundWindow 受前台锁限制，窗口可能
    // 不激活）。异线程调用改为投递一条消息，由 owner 线程自己揭示。
    void showWindow() override {
        if (!hwnd_) return;
        if (GetCurrentThreadId() != owner_tid_) {
            PostMessageW(hwnd_, kMsgReveal, 0, 0);
            return;
        }
        revealNow();
    }

    void destroyWindow() override {
        // 内嵌字体是进程私有资源：字体对象先失效，再摘掉内存字体注册。
        destroyHintFonts();
        if (hint_font_mem_) {
            RemoveFontMemResourceEx(hint_font_mem_);
            hint_font_mem_ = nullptr;
        }
        if (gl_ctx_) {
            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(gl_ctx_);
            gl_ctx_ = nullptr;
        }
        if (hwnd_) {
            // 【全屏光标自动隐藏】销毁前恢复 ShowCursor 计数：计数是线程局部
            // 的，隐藏态若带到下一场会话（-1）会让新窗口光标一直不可见。
            // 只在确曾隐藏时 +1，配对抵消 applyCursorVisible(false) 的 -1。
            if (!cursor_visible_.load(std::memory_order_relaxed)) {
                ShowCursor(TRUE);
                cursor_visible_.store(true, std::memory_order_relaxed);
            }
            if (dc_) {
                ReleaseDC(hwnd_, dc_);
                dc_ = nullptr;
            }
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (dummy_hwnd_) {
            if (dummy_ctx_) {
                wglMakeCurrent(nullptr, nullptr);
                wglDeleteContext(dummy_ctx_);
                dummy_ctx_ = nullptr;
            }
            DestroyWindow(dummy_hwnd_);
            dummy_hwnd_ = nullptr;
        }
        // 【#65】上面两次 DestroyWindow 会走到 WndProc 的 `WM_DESTROY: PostQuitMessage(0)`
        // ——那是**我们自己拆窗口**的副作用，不是用户按了关闭。WM_QUIT 落在**线程**队列里
        // （不随窗口销毁而消失），于是同进程里的下一场会话在渲染循环第一步 handleEvents()
        // 读到它 ⇒ 被判成"用户退出"、0 帧立刻收尾（修改162 实测：首帧看门狗之后的
        // 进程内重开全是这个形状）。这里只弹掉 WM_QUIT：键鼠/resize 一概不碰，
        // 真·用户关闭发生在下一场开始之后，照样能被读到。
        {
            MSG drain;
            while (PeekMessageW(&drain, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {
            }
        }
        if (wnd_class_registered_) {
            UnregisterClassW(kWndClassName, GetModuleHandleW(nullptr));
            wnd_class_registered_ = false;
        }
        if (dummy_class_registered_) {
            UnregisterClassW(kDummyClassName, GetModuleHandleW(nullptr));
            dummy_class_registered_ = false;
        }
    }

    bool isOpen() const override { return hwnd_ != nullptr; }

    // ---------------- 事件泵（PeekMessage 非阻塞，owner 线程） ----------------
    // 【F2】消息泵与事件消费拆开：owner 线程 pumpEvents() 里做 PeekMessage/
    // DispatchMessage（模态 resize 循环会阻塞在这里），渲染线程只 poll 队列。
    void pumpEvents() override {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                // 【复检·事件完整性】Quit 走独立原子标志而非 512 上限的事件
                // 队列：置位-消费幂等，不受溢出丢新事件策略影响，永不丢失。
                quit_pending_.store(true, std::memory_order_release);
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    bool pollEvent(MnpEvent& out) override { return consumeQueuedEvent(out); }

    // 【复检·输入延迟】渲染线程睡前可查的"有活没干"：只读本窗口自身的
    // 原子/队列（Win32 消息队列线程私有，别的线程 Peek 不了——owner 线程
    // ≤4ms 一泵，泵进来就看得见，上界足够）。
    bool hasPendingEvents() override {
        if (quit_pending_.load(std::memory_order_acquire)) return true;
        if (resize_pending_.load(std::memory_order_acquire) ||
            redraw_pending_.load(std::memory_order_acquire)) {
            return true;
        }
        std::lock_guard<std::mutex> lk(ev_mu_);
        return !ev_queue_.empty();
    }

    // 【F2】owner 线程等待：消息到达即醒（模态拖拽期间由系统内部泵消息，
    // 本函数只在拖拽之外的空闲期使用）。不 PeekMessage——泵统一走 pumpEvents。
    void waitEvents(int timeout_ms) override {
        if (timeout_ms < 0) timeout_ms = 0;
        MsgWaitForMultipleObjectsEx(0, nullptr, (DWORD)timeout_ms, QS_ALLINPUT,
                                    MWMO_INPUTAVAILABLE);
    }

    bool supportsEventThread() const override { return true; }

    void releaseCurrent() override {
        if (gl_ctx_) wglMakeCurrent(nullptr, nullptr);
    }

    // ---------------- GL 上下文操作 ----------------
    void makeCurrent() override {
        if (hwnd_ && dc_ && gl_ctx_) wglMakeCurrent(dc_, gl_ctx_);
    }

    void swapBuffers() override {
        if (hwnd_ && dc_ && gl_ctx_) SwapBuffers(dc_);
    }

    void setSwapInterval(int interval) override {
        using PFN_wglSwapIntervalEXT = BOOL(WINAPI*)(int);
        auto fn = (PFN_wglSwapIntervalEXT)wglGetProcAddress("wglSwapIntervalEXT");
        if (fn) fn(interval);
    }

    void* getProcAddress(const char* name) override {
        if (!name) return nullptr;
        PROC p = wglGetProcAddress(name);
        if (p) return (void*)p;
        // 兜底：GL 1.1 及部分导出在 opengl32.dll
        static HMODULE gl32 = GetModuleHandleW(L"opengl32.dll");
        return gl32 ? (void*)GetProcAddress(gl32, name) : nullptr;
    }

    // ---------------- 尺寸 / 全屏 / 桌面 ----------------
    void getSize(int* w, int* h) override {
        if (w) *w = win_w_.load(std::memory_order_relaxed);
        if (h) *h = win_h_.load(std::memory_order_relaxed);
    }

    void getDrawableSize(int* w, int* h) override {
        // 客户区像素 = drawable（Per-Monitor V2 下 WM_SIZE 已含缩放后物理像素）
        const int cw = client_w_.load(std::memory_order_relaxed);
        const int ch = client_h_.load(std::memory_order_relaxed);
        if (w) *w = cw ? cw : win_w_.load(std::memory_order_relaxed);
        if (h) *h = ch ? ch : win_h_.load(std::memory_order_relaxed);
    }

    void setFullscreen(bool fullscreen) override {
        if (!hwnd_ || fullscreen == fullscreen_.load(std::memory_order_relaxed)) {
            return;
        }
        // 【复检·线程契约】F2：窗口样式变更归 owner 线程——跨线程
        // SetWindowLongPtr+SWP_FRAMECHANGED 会向 owner 同步发 WM_NCCALCSIZE，
        // owner 若在模态拖拽循环中行为处于未定义边缘。异线程只投递请求；
        // fullscreen_ 由 applyFullscreen **成功后**才置位（乐观置位会在
        // GetMonitorInfoW 失败时卡在"标记全屏但窗口未动"，重按 F 被
        // 幂等检查吞掉，无法重试）。
        if (GetCurrentThreadId() != owner_tid_) {
            PostMessageW(hwnd_, kMsgFullscreen, (WPARAM)fullscreen, 0);
            return;
        }
        applyFullscreen(fullscreen);
    }

    bool isFullscreen() const override {
        return fullscreen_.load(std::memory_order_relaxed);
    }

    // 【全屏光标自动隐藏】Win32 ShowCursor 是**线程局部计数器**（每线程一份，
    // 计数<0 才隐藏），且只有进程最后一个窗口销毁时系统才重置。渲染线程直接
    // 调会改到渲染线程的计数、与 owner 线程的消息泵不一致 ⇒ 统一投递到 owner
    // 线程执行；状态去重在调用方（管线 tickUiMain）与本方法各做一层。
    void setCursorVisible(bool visible) override {
        const bool applied = cursor_visible_.load(std::memory_order_relaxed);
        if (visible == applied) return;
        cursor_visible_.store(visible, std::memory_order_relaxed);
        if (!hwnd_) return;
        if (GetCurrentThreadId() == owner_tid_) {
            applyCursorVisible(visible);
        } else {
            PostMessageW(hwnd_, kMsgCursorVisible, (WPARAM)visible, 0);
        }
    }

    int desktopWidth() override { return GetSystemMetrics(SM_CXSCREEN); }
    int desktopHeight() override { return GetSystemMetrics(SM_CYSCREEN); }

    // ---------------- 时钟 ----------------
    uint64_t ticksMs() override { return steadyMs(); }
    void delayMs(int ms) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    // ---------------- GL 3.3 探测（隐藏 dummy 窗口） ----------------
    bool probeGl33() override {
        ensureDpiAware();
        if (!ensureDummyClass()) return false;
        HWND w = CreateWindowExW(0, kDummyClassName, L"probe", WS_OVERLAPPED, 0,
                                 0, 1, 1, nullptr, nullptr,
                                 GetModuleHandleW(nullptr), nullptr);
        if (!w) return false;
        HDC dc = GetDC(w);
        bool ok = false;
        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof(pfd);
        pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        pfd.iPixelType = PFD_TYPE_RGBA;
        pfd.cColorBits = 24;
        pfd.cDepthBits = 24;
        int pf = ChoosePixelFormat(dc, &pfd);
        if (pf && SetPixelFormat(dc, pf, &pfd)) {
            HGLRC ctx = wglCreateContext(dc);
            if (ctx && wglMakeCurrent(dc, ctx)) {
                const char* ver = (const char*)glGetString(GL_VERSION);
                int major = 0, minor = 0;
                if (mnpParseMajorMinor(ver, &major, &minor)) {
                    // 兼容上下文版本串即驱动上限（3.3+ 判定足够）
                    ok = (major > 3 || (major == 3 && minor >= 3));
                    printf("[Window] probe: OpenGL %d.%d (%s) -> %s\n",
                           major, minor, ver, ok ? "OK" : "too old");
                }
                wglMakeCurrent(nullptr, nullptr);
            }
            if (ctx) wglDeleteContext(ctx);
        }
        ReleaseDC(w, dc);
        DestroyWindow(w);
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
        host->native_handle = (void*)hwnd_;   // 【R 项/P2】D3D11 后端建交换链用
    }

    // 【蓝图 P 项 / P2.1 Windows】WGL_NV_DX_interop2 探测结果导出
    //（createWglContext 建正式上下文后探测存成员；管线 load 阶段消费）
    bool hasWglDxInterop() const override { return has_d3d11_interop_; }

    // 【第9章 R 项】D3D11 后端要把交换链挂在这个 HWND 上（见 IWindowSystem 注释）
    void* nativeHandle() const override { return (void*)hwnd_; }

private:
    // 【全屏光标自动隐藏】在 owner 线程改 ShowCursor 计数：只在状态变化时
    // ±1，使计数始终在 0/-1 之间（隐藏=-1、显示=0），不会因反复调用累积成
    // 正整数导致"再怎么隐藏都可见"。窗口销毁前无条件恢复一次（见 destroyWindow）。
    void applyCursorVisible(bool visible) {
        // 只在确实变化时才动计数：owner 线程收到消息晚于新一次请求时，
        // 后到消息携带的状态可能已过期（状态快照由 cursor_visible_ 持有）。
        ShowCursor(visible ? TRUE : FALSE);
    }

    // 【复检】全屏的实际动作：只在 owner 线程调用（setFullscreen 同线程直调 /
    // 异线程经 kMsgFullscreen 投递）。成功才翻 fullscreen_——失败保持原状态，
    // 下次 setFullscreen 可重试（isFullscreen 查到的是真值）。
    void applyFullscreen(bool fullscreen) {
        if (!hwnd_) return;
        if (fullscreen) {
            // 记录窗口矩形 → WS_POPUP 覆盖所在显示器
            GetWindowRect(hwnd_, &saved_rect_);
            HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi)) {
                // 取显示器失败：不改样式、不翻标志（改了样式不动窗口 = 卡在
                // "无边框非全屏"中间态，且旧实现此后无法恢复）
                fprintf(stderr,
                        "[Window] GetMonitorInfoW failed, fullscreen aborted\n");
                return;
            }
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd_, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_.store(true, std::memory_order_relaxed);
        } else {
            SetWindowLongPtrW(hwnd_, GWL_STYLE,
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            // 【复审修复】不带 SWP_NOMOVE|SWP_NOSIZE：否则 saved_rect_ 被丢弃，
            // 退出全屏后窗口停在显示器左上且仍是全屏尺寸。
            SetWindowPos(hwnd_, nullptr, saved_rect_.left, saved_rect_.top,
                         saved_rect_.right - saved_rect_.left,
                         saved_rect_.bottom - saved_rect_.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_.store(false, std::memory_order_relaxed);
        }
    }

    // 【F2】揭示窗口的实际动作：只在 owner 线程调用
    void revealNow() {
        if (!hwnd_) return;
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd_);
        SetActiveWindow(hwnd_);
    }

    static Win32WindowSystem* fromHwnd(HWND hwnd) {
        // createWindow 时 SetWindowLongPtr(GWLP_USERDATA, this)
        return (Win32WindowSystem*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }

    static void trampSwap(void* impl) {
        static_cast<Win32WindowSystem*>(impl)->swapBuffers();
    }
    static void trampInterval(void* impl, int i) {
        static_cast<Win32WindowSystem*>(impl)->setSwapInterval(i);
    }
    static void trampDrawable(void* impl, int* w, int* h) {
        static_cast<Win32WindowSystem*>(impl)->getDrawableSize(w, h);
    }
    static void* trampProc(void* impl, const char* n) {
        return static_cast<Win32WindowSystem*>(impl)->getProcAddress(n);
    }
    static void trampCurrent(void* impl) {
        static_cast<Win32WindowSystem*>(impl)->makeCurrent();
    }

    HDC getDc() const { return dc_; }

    void ensureDpiAware() {
        using PFN_SetCtx = BOOL(WINAPI*)(HANDLE);
        auto fn = (PFN_SetCtx)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                             "SetProcessDpiAwarenessContext");
        if (fn) fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    bool ensureWindowClass() {
        if (wnd_class_registered_) return true;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = &Win32WindowSystem::wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        // IDC_ARROW 是 MAKEINTRESOURCE(...) 展开的 LPSTR，LoadCursorW 要 LPCWSTR，
        // 故用宽字符资源宏（直接传 IDC_ARROW 会 C2664 类型不匹配）
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // 32512 = IDC_ARROW
        // 深色背景刷：窗口显示到首次自绘之间的这段时间由系统擦背景，
        // 用 COLOR_WINDOW（默认白）就是用户看到的白闪。
        wc.hbrBackground = CreateSolidBrush(kHintBg);
        // 图标走窗口类：不设 hIcon 时标题栏/任务栏/Alt+Tab 都显示系统通用图标。
        // 资源组 ID 101（assets/icons/jishi_player.rc）。hIconSm 用 LoadImage 指定
        // 系统小图标尺寸，让系统从图标组里挑最接近的一帧再缩放，比单独维护 16px
        // 资源稳；hInstance 必须是本模块，传 NULL 会去系统资源里找。
        HMODULE inst = GetModuleHandleW(nullptr);
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(101));
        wc.hIconSm = static_cast<HICON>(LoadImageW(
            inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR));
        wc.lpszClassName = kWndClassName;
        if (!RegisterClassExW(&wc)) {
            fprintf(stderr, "[Window] RegisterClassExW failed: %lu\n",
                    (unsigned long)GetLastError());
            return false;
        }
        wnd_class_registered_ = true;
        return true;
    }

    bool ensureDummyClass() {
        if (dummy_class_registered_) return true;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kDummyClassName;
        if (!RegisterClassExW(&wc)) return false;
        dummy_class_registered_ = true;
        return true;
    }

    // WGL 蛋鸡链：dummy 上下文拿 ARB 扩展 → 正式像素格式 + 3.3 Core 上下文
    bool createWglContext(const WindowConfig& cfg, bool /*dummy*/) {
        HDC dc = dc_;

        // ① dummy：任选像素格式建 1.1 上下文，只为拿 wglChoosePixelFormatARB
        if (!dummy_ctx_) {
            if (!ensureDummyClass()) return false;
            dummy_hwnd_ = CreateWindowExW(0, kDummyClassName, L"dummy",
                                          WS_OVERLAPPED, 0, 0, 1, 1, nullptr,
                                          nullptr, GetModuleHandleW(nullptr),
                                          nullptr);
            if (!dummy_hwnd_) return false;
            HDC ddc = GetDC(dummy_hwnd_);
            PIXELFORMATDESCRIPTOR dpfd{};
            dpfd.nSize = sizeof(dpfd);
            dpfd.nVersion = 1;
            dpfd.dwFlags =
                PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
            dpfd.iPixelType = PFD_TYPE_RGBA;
            dpfd.cColorBits = 24;
            int dpf = ChoosePixelFormat(ddc, &dpfd);
            if (!dpf || !SetPixelFormat(ddc, dpf, &dpfd)) {
                ReleaseDC(dummy_hwnd_, ddc);
                return false;
            }
            dummy_ctx_ = wglCreateContext(ddc);
            ReleaseDC(dummy_hwnd_, ddc);
            if (!dummy_ctx_) return false;
        }
        HDC ddc = GetDC(dummy_hwnd_);
        wglMakeCurrent(ddc, dummy_ctx_);
        ReleaseDC(dummy_hwnd_, ddc);

        using PFN_ChoosePF = BOOL(WINAPI*)(HDC, const int*, FLOAT*, UINT, int*,
                                           UINT*);
        using PFN_CreateCtxAttribs =
            HGLRC(WINAPI*)(HDC, HGLRC, const int*);
        auto choose_pf = (PFN_ChoosePF)wglGetProcAddress("wglChoosePixelFormatARB");
        auto create_attribs =
            (PFN_CreateCtxAttribs)wglGetProcAddress("wglCreateContextAttribsARB");
        wglMakeCurrent(nullptr, nullptr);
        if (!choose_pf || !create_attribs) {
            fprintf(stderr, "[Window] WGL ARB extensions missing\n");
            return false;
        }

        // ② 正式像素格式（硬件加速 + 双缓冲）
        int pf_attr[] = {
            WGL_DRAW_TO_WINDOW_ARB, GL_TRUE,
            WGL_SUPPORT_OPENGL_ARB, GL_TRUE,
            WGL_DOUBLE_BUFFER_ARB,  GL_TRUE,
            WGL_PIXEL_TYPE_ARB,     WGL_TYPE_RGBA_ARB,
            WGL_COLOR_BITS_ARB,     24,
            WGL_DEPTH_BITS_ARB,     24,
            0};
        int pf = 0;
        UINT matched = 0;
        if (!choose_pf(dc, pf_attr, nullptr, 1, &pf, &matched) || !pf) {
            fprintf(stderr, "[Window] wglChoosePixelFormatARB failed\n");
            return false;
        }
        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof(pfd);
        pfd.nVersion = 1;
        if (!SetPixelFormat(dc, pf, &pfd)) {
            fprintf(stderr, "[Window] SetPixelFormat failed\n");
            return false;
        }

        // ③ 3.3 Core
        int ctx_attr[] = {
            WGL_CONTEXT_MAJOR_VERSION_ARB, cfg.gl_major,
            WGL_CONTEXT_MINOR_VERSION_ARB, cfg.gl_minor,
            WGL_CONTEXT_PROFILE_MASK_ARB,  WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
            0};
        gl_ctx_ = create_attribs(dc, nullptr, ctx_attr);
        if (!gl_ctx_) {
            fprintf(stderr, "[Window] 3.3 Core context failed: %lu\n",
                    (unsigned long)GetLastError());
            return false;
        }
        wglMakeCurrent(dc, gl_ctx_);

        // ================================================================
        // 【interop 预研（P2.1 Windows 具体化）】WGL_NV_DX_interop2 能力探测
        // 零拷贝路径（D3D11VA 解码纹理直接给 GL 渲染，消除 GPU→CPU→GPU
        // 双 12~25MB/帧 拷贝——Windows 4K FPS 个位数 + 音画偏移的根治方案）
        // 的可行性前提。支持时后续实现 D3d11GlInterop 模块；不支持则保持
        // sync DtoH 回读路径（行为不变）。
        // ================================================================
        {
            using PFN_WglGetExtStr = const char*(WINAPI*)(HDC);
            auto get_ext_str =
                (PFN_WglGetExtStr)wglGetProcAddress("wglGetExtensionsStringARB");
            const char* wgl_ext = get_ext_str ? get_ext_str(dc) : nullptr;
            has_d3d11_interop_ = wgl_ext && strstr(wgl_ext, "WGL_NV_DX_interop2") != nullptr;
            printf("[GL] NV_DX_interop2: %s\n",
                   has_d3d11_interop_
                       ? "SUPPORTED (zero-copy D3D11VA path feasible)"
                       : "NOT supported (keeping sync DtoH path)");
        }
        return true;
    }

    // ---- 事件队列（owner 线程 WndProc 产出 → 渲染线程 pollEvent 消费） ----
    // 【F2】跨线程队列 + resize/redraw 合并：模态拖拽期间 Windows 会送来成百上千
    // 个 WM_SIZE/WM_PAINT，若逐条入队再全量消费，会把空格键排在队伍末尾、并让
    // 渲染线程长时间停在 handleEvents 里。尺寸只保留最新一份，重绘只保留一个标志。
    void pushEvent(const MnpEvent& ev) {
        std::lock_guard<std::mutex> lk(ev_mu_);
        if (ev_queue_.size() >= 512) {
            // 【复检·事件完整性】溢出只许挤掉一条可再生的 MouseMove。旧实现的
            // 最后兜底是无差别 pop_front()——丢的是队首，可能是 Quit/ButtonUp/
            // DropFile（"点关闭没反应"的理论路径）。挤不出 MouseMove 就丢
            // **这条新事件**并节流告警：输入洪峰里少一条采样无感，丢队首的
            // 关闭/释放不可接受。（Quit 不走本队列，见 quit_pending_。）
            if (ev.type == MnpEventType::MouseMove) return;
            auto it = std::find_if(ev_queue_.begin(), ev_queue_.end(),
                                   [](const MnpEvent& e) {
                                       return e.type == MnpEventType::MouseMove;
                                   });
            if (it != ev_queue_.end()) {
                ev_queue_.erase(it);
            } else {
                const long long now_ms = (long long)steadyMs();
                if (now_ms - ev_overflow_warn_ms_ >= 1000) {
                    ev_overflow_warn_ms_ = now_ms;
                    fprintf(stderr, "[Window] WARN: 事件队列满(512)，丢弃新事件"
                                    " type=%d（队首不受影响）\n", (int)ev.type);
                }
                return;
            }
        }
        ev_queue_.push_back(ev);
    }
    bool consumeQueuedEvent(MnpEvent& out) {
        // 【复检·事件完整性】Quit 优先于一切队列事件：关闭意图压过任何排队输入
        if (quit_pending_.exchange(false, std::memory_order_acq_rel)) {
            out = MnpEvent{};
            out.type = MnpEventType::Quit;
            return true;
        }
        {
            std::lock_guard<std::mutex> lk(ev_mu_);
            if (!ev_queue_.empty()) {
                out = ev_queue_.front();
                ev_queue_.pop_front();
                return true;
            }
        }
        if (resize_pending_.exchange(false, std::memory_order_acq_rel)) {
            out = MnpEvent{};
            out.type = MnpEventType::Resize;
            out.window_w = pending_w_.load(std::memory_order_relaxed);
            out.window_h = pending_h_.load(std::memory_order_relaxed);
            return true;
        }
        if (redraw_pending_.exchange(false, std::memory_order_acq_rel)) {
            out = MnpEvent{};
            out.type = MnpEventType::Redraw;
            return true;
        }
        return false;
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = fromHwnd(hwnd);
        switch (msg) {
            case WM_CREATE: {
                auto* cs = (CREATESTRUCTW*)lp;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
                DragAcceptFiles(hwnd, TRUE);
                return 0;
            }
            case WM_CLOSE:
                // 【复检·事件完整性】与 WM_QUIT 同一出口：独立原子标志，绝不经
                // 事件队列（队列满时"丢新事件"会连"点 X 关窗"一起丢——
                // 修改385 事故的回归点，必须独立通道）。
                if (self) self->quit_pending_.store(true, std::memory_order_release);
                return 0;  // 拦截默认 DestroyWindow（优雅退出由引擎驱动）
            case WM_SIZE:
                if (self && wp != SIZE_MINIMIZED) {
                    self->client_w_.store(LOWORD(lp), std::memory_order_relaxed);
                    self->client_h_.store(HIWORD(lp), std::memory_order_relaxed);
                    self->pending_w_.store(LOWORD(lp), std::memory_order_relaxed);
                    self->pending_h_.store(HIWORD(lp), std::memory_order_relaxed);
                    self->resize_pending_.store(true, std::memory_order_release);
                    // 提示文字按客户区居中：尺寸变了重画即可（不再移动子控件）
                    InvalidateRect(hwnd, nullptr, TRUE);
                }
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                const bool painted = self && self->paintHint(hdc);
                EndPaint(hwnd, &ps);
                if (!painted && self) {
                    self->redraw_pending_.store(true, std::memory_order_release);
                }
                return 0;
            }
            // 擦背景必须自己填深色再返回非 0：交给系统擦会用窗口类背景刷之外的
            // 默认行为，且返回 0 会让系统再擦一遍，显示瞬间闪白。
            case WM_ERASEBKGND: {
                HDC dc = reinterpret_cast<HDC>(wp);
                if (dc) {
                    RECT rc{};
                    GetClientRect(hwnd, &rc);
                    HBRUSH bg = CreateSolidBrush(kHintBg);
                    FillRect(dc, &rc, bg);
                    DeleteObject(bg);
                }
                return 1;
            }
            case WM_DPICHANGED: {
                // Per-Monitor V2：拖到不同 DPI 显示器，系统建议新矩形
                RECT* r = (RECT*)lp;
                if (r && self) {
                    SetWindowPos(hwnd, nullptr, r->left, r->top,
                                 r->right - r->left, r->bottom - r->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    // 字号按新 DPI 重建，再确认放得下
                    self->ensureHintFonts();
                    self->fitPickerToHint();
                    InvalidateRect(hwnd, nullptr, TRUE);
                }
                return 0;
            }
            case WM_KEYDOWN: {
                MnpKey k = vkToMnpKey(wp);
                if (k != MnpKey::Unknown && self) {
                    MnpEvent ev;
                    ev.type = MnpEventType::KeyDown;
                    ev.key = k;
                    self->pushEvent(ev);
                }
                return 0;
            }
            case WM_KEYUP: {
                MnpKey k = vkToMnpKey(wp);
                if (k != MnpKey::Unknown && self) {
                    MnpEvent ev;
                    ev.type = MnpEventType::KeyUp;
                    ev.key = k;
                    self->pushEvent(ev);
                }
                return 0;
            }
            case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
            case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: {
                if (self) {
                    MnpEvent ev;
                    bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                                 msg == WM_MBUTTONDOWN);
                    ev.type = down ? MnpEventType::MouseButtonDown
                                   : MnpEventType::MouseButtonUp;
                    ev.mouse_button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP)
                                          ? 1
                                          : ((msg == WM_RBUTTONDOWN ||
                                              msg == WM_RBUTTONUP)
                                                 ? 3
                                                 : 2);
                    ev.mouse_x = (float)(short)LOWORD(lp);
                    ev.mouse_y = (float)(short)HIWORD(lp);
                    self->pushEvent(ev);
                    SetCapture(hwnd);
                    if (!down) ReleaseCapture();
                }
                return 0;
            }
            case WM_MOUSEMOVE:
                if (self) {
                    MnpEvent ev;
                    ev.type = MnpEventType::MouseMove;
                    ev.mouse_x = (float)(short)LOWORD(lp);
                    ev.mouse_y = (float)(short)HIWORD(lp);
                    self->pushEvent(ev);
                }
                return 0;
            case WM_MOUSEWHEEL:
                if (self) {
                    // 【修改344】滚轮量必须累计再按 120 拆分：快速连发时系统会把
                    // 多个 notch 合并成一个 WM_MOUSEWHEEL（delta=240/360…），高分辨率
                    // 滚轮又常送 <120 的小 delta。旧实现只按正负号发 1 格 ⇒ 快滚丢格、
                    // 慢滚不动（100+ 频道列表面板体感"滚不了"）。
                    self->wheel_accum_ += (int)GET_WHEEL_DELTA_WPARAM(wp);
                    while (self->wheel_accum_ >= WHEEL_DELTA) {
                        self->wheel_accum_ -= WHEEL_DELTA;
                        MnpEvent ev;
                        ev.type = MnpEventType::MouseWheel;
                        ev.wheel_y = 1;
                        self->pushEvent(ev);
                    }
                    while (self->wheel_accum_ <= -WHEEL_DELTA) {
                        self->wheel_accum_ += WHEEL_DELTA;
                        MnpEvent ev;
                        ev.type = MnpEventType::MouseWheel;
                        ev.wheel_y = -1;
                        self->pushEvent(ev);
                    }
                }
                return 0;
            case WM_MOUSEHWHEEL:  // 0x020E：水平滚轮/触控板横滑（【复检】与 X11 Button6/7 对齐）
                if (self) {
                    // 水平滚轮低频（一次一 notch），但高分辨率触控板同样会送小
                    // delta —— 与竖直同款累计策略，行为跨轴一致
                    self->wheel_x_accum_ += (int)GET_WHEEL_DELTA_WPARAM(wp);
                    while (self->wheel_x_accum_ >= WHEEL_DELTA) {
                        self->wheel_x_accum_ -= WHEEL_DELTA;
                        MnpEvent ev;
                        ev.type = MnpEventType::MouseWheel;
                        ev.wheel_x = 1;
                        self->pushEvent(ev);
                    }
                    while (self->wheel_x_accum_ <= -WHEEL_DELTA) {
                        self->wheel_x_accum_ += WHEEL_DELTA;
                        MnpEvent ev;
                        ev.type = MnpEventType::MouseWheel;
                        ev.wheel_x = -1;
                        self->pushEvent(ev);
                    }
                }
                return 0;
            case WM_DROPFILES: {
                if (self) {
                    HDROP drop = (HDROP)wp;
                    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                    for (UINT i = 0; i < n; ++i) {
                        UINT len = DragQueryFileW(drop, i, nullptr, 0);
                        std::vector<wchar_t> buf(len + 1);
                        if (DragQueryFileW(drop, i, buf.data(), len + 1)) {
                            MnpEvent ev;
                            ev.type = MnpEventType::DropFile;
                            ev.drop_path = wideToUtf8(buf.data(), (int)len);
                            self->pushEvent(ev);
                        }
                    }
                    DragFinish(drop);
                }
                return 0;
            }
            case kMsgReveal:
                if (self) self->revealNow();
                return 0;
            case kMsgFullscreen:
                // 【复检】异线程 setFullscreen 的投递落点：owner 线程执行样式变更
                if (self) self->applyFullscreen(wp != 0);
                return 0;
            case kMsgCursorVisible:
                // 【全屏光标自动隐藏】渲染线程投递的 ShowCursor 在 owner 线程执行
                if (self) self->applyCursorVisible(wp != 0);
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    HWND hwnd_ = nullptr;
    std::wstring hint_text_;         // 启动引导文字（空 = 无提示，交给渲染线程画）
    HFONT hint_big_ = nullptr;       // 主提示字号（按 DPI 建）
    HFONT hint_sub_ = nullptr;       // 副提示字号（按 DPI 建）
    int hint_dpi_ = 0;               // 上面两个字号对应的 DPI
    HANDLE hint_font_mem_ = nullptr;  // AddFontMemResourceEx 返回的注册句柄
    HDC dc_ = nullptr;
    HGLRC gl_ctx_ = nullptr;
    DWORD owner_tid_ = 0;   // 【F2】建窗线程（消息泵/窗口 API 的 owner）
    HWND dummy_hwnd_ = nullptr;
    HGLRC dummy_ctx_ = nullptr;
    bool wnd_class_registered_ = false;
    bool dummy_class_registered_ = false;
    std::atomic<int> win_w_{0}, win_h_{0};
    std::atomic<int> client_w_{0}, client_h_{0};
    std::atomic<bool> fullscreen_{false};
    // 【全屏光标自动隐藏】期望的光标可见态（true=显示）。owner 线程改
    // ShowCursor 计数只发生在状态变化时；销毁窗口前无条件恢复为 true。
    std::atomic<bool> cursor_visible_{true};
    RECT saved_rect_{};
    bool has_d3d11_interop_ = false;  // 【蓝图 P 项】WGL_NV_DX_interop2 探测结果
    int wheel_accum_ = 0;             // 【修改344】滚轮 delta 累计（合并消息/高分辨率滚轮）
    int wheel_x_accum_ = 0;           // 【复检】水平滚轮 delta 累计（WM_MOUSEHWHEEL）
    // 【F2】owner 线程写、渲染线程读
    std::atomic<bool> resize_pending_{false}, redraw_pending_{false};
    std::atomic<int> pending_w_{0}, pending_h_{0};
    mutable std::mutex ev_mu_;
    std::deque<MnpEvent> ev_queue_;
    // 【复检·事件完整性】Quit 独立通道：WM_CLOSE/WM_QUIT → 置位，
    // consumeQueuedEvent 优先消费。幂等、不受队列溢出策略影响、永不丢失。
    std::atomic<bool> quit_pending_{false};
    // 【修改387b】事件队列溢出告警节流（原为函数级 static：多窗口实例会共享节流，
    // 改实例成员；仅 owner 线程 pushEvent 读写，无需原子）
    long long ev_overflow_warn_ms_ = -100000;
};

IWindowSystem* makeWin32WindowSystem() {
    return new Win32WindowSystem();
}

} } // namespace jishi::platform

#endif // _WIN32
