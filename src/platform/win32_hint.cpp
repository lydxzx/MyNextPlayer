#include "platform/win32_hint.h"

#include "core/embedded_font.h"
#include "platform/win32_utils.h"

#include <vector>

namespace jishi {
namespace platform {

namespace {

bool gdiFontCoversText(HFONT font, const std::wstring& text) {
    if (!font || text.empty()) return false;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HGDIOBJ old = SelectObject(dc, font);
    std::vector<WORD> glyphs(text.size());
    const DWORD count = GetGlyphIndicesW(dc, text.c_str(), static_cast<int>(text.size()),
                                         glyphs.data(), GGI_MARK_NONEXISTING_GLYPHS);
    bool covered = count != GDI_ERROR;
    for (size_t i = 0; covered && i < glyphs.size(); ++i) {
        if (glyphs[i] == 0xFFFF) covered = false;
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    return covered;
}

}  // namespace

Win32HintWindow::~Win32HintWindow() {
    destroy();
}

void Win32HintWindow::setText(HWND window, const char* text) {
    text_ = utf8ToWide(text);
    if (!window) return;
    dpi_ = 0;
    ensureFonts(window);
    fit(window);
    InvalidateRect(window, nullptr, TRUE);
}

HFONT Win32HintWindow::createFont(int pixels, const std::wstring& sample) {
    LOGFONTW lf{};
    GetObjectW(GetStockObject(DEFAULT_GUI_FONT), sizeof(lf), &lf);
    lf.lfHeight = -pixels;
    lf.lfWidth = 0;
    lf.lfQuality = CLEARTYPE_QUALITY;
    HFONT system = CreateFontIndirectW(&lf);
    if (system && gdiFontCoversText(system, sample)) return system;

    const unsigned char* bytes = jishi::font::embeddedFontData();
    const size_t size = jishi::font::embeddedFontSize();
    if (bytes && size) {
        if (!font_mem_) {
            DWORD installed = 0;
            font_mem_ = AddFontMemResourceEx(const_cast<unsigned char*>(bytes),
                                             static_cast<DWORD>(size), nullptr, &installed);
        }
        if (font_mem_) {
            const std::wstring family = utf8ToWide(jishi::font::embeddedFontFamily());
            lstrcpynW(lf.lfFaceName, family.c_str(), LF_FACESIZE);
            HFONT embedded = CreateFontIndirectW(&lf);
            if (embedded && gdiFontCoversText(embedded, sample)) {
                if (system) DeleteObject(system);
                return embedded;
            }
            if (embedded) DeleteObject(embedded);
        }
    }
    return system;
}

void Win32HintWindow::ensureFonts(HWND window) {
    if (!window || text_.empty()) return;
    const int dpi = win32DpiOfWindow(window);
    if (big_ && sub_ && dpi_ == dpi) return;
    destroy();
    std::wstring main, sub;
    splitText(text_, main, sub);
    big_ = createFont(MulDiv(22, dpi, 96), text_);
    sub_ = createFont(MulDiv(13, dpi, 96), sub.empty() ? main : sub);
    dpi_ = dpi;
}

void Win32HintWindow::destroy() {
    if (big_) {
        DeleteObject(big_);
        big_ = nullptr;
    }
    if (sub_) {
        DeleteObject(sub_);
        sub_ = nullptr;
    }
    if (font_mem_) {
        RemoveFontMemResourceEx(font_mem_);
        font_mem_ = nullptr;
    }
    dpi_ = 0;
}

void Win32HintWindow::splitText(const std::wstring& text, std::wstring& main,
                                std::wstring& sub) {
    main = text;
    sub.clear();
    size_t pos = text.find(L'\n');
    size_t skip = 1;
    if (pos == std::wstring::npos) {
        pos = text.find(L"，");
        skip = 1;
    }
    if (pos == std::wstring::npos) {
        pos = text.find(L", ");
        skip = 2;
    }
    if (pos == std::wstring::npos) return;
    main = text.substr(0, pos);
    sub = text.substr(pos + skip);
    while (!sub.empty() && (sub.front() == L' ' || sub.front() == L'\t')) {
        sub.erase(sub.begin());
    }
    while (!main.empty() && main.back() == L' ') main.pop_back();
}

void Win32HintWindow::measureLines(HDC dc, HFONT big_font, HFONT sub_font,
                                   const std::wstring& main, const std::wstring& sub,
                                   int* main_w, int* main_h, int* sub_w, int* sub_h) {
    *main_w = *main_h = *sub_w = *sub_h = 0;
    HGDIOBJ old = SelectObject(dc, big_font);
    SIZE main_size{};
    if (!main.empty() &&
        GetTextExtentPoint32W(dc, main.c_str(), static_cast<int>(main.size()), &main_size)) {
        *main_w = main_size.cx;
        *main_h = main_size.cy;
    }
    SelectObject(dc, sub_font);
    SIZE sub_size{};
    if (!sub.empty() &&
        GetTextExtentPoint32W(dc, sub.c_str(), static_cast<int>(sub.size()), &sub_size)) {
        *sub_w = sub_size.cx;
        *sub_h = sub_size.cy;
    }
    SelectObject(dc, old);
}

void Win32HintWindow::fit(HWND window) {
    if (!window || text_.empty() || !big_ || !sub_) return;
    std::wstring main, sub;
    splitText(text_, main, sub);
    HDC dc = GetDC(window);
    if (!dc) return;
    int main_w = 0, main_h = 0, sub_w = 0, sub_h = 0;
    measureLines(dc, big_, sub_, main, sub, &main_w, &main_h, &sub_w, &sub_h);
    ReleaseDC(window, dc);
    const int dpi = dpi_ > 0 ? dpi_ : win32DpiOfWindow(window);
    const int margin = MulDiv(48, dpi, 96);
    const int gap = MulDiv(10, dpi, 96);
    const int need_w = (main_w > sub_w ? main_w : sub_w) + margin * 2;
    const int need_h = main_h + (sub.empty() ? 0 : gap + sub_h) + margin * 2;
    RECT client{};
    GetClientRect(window, &client);
    const int grow_w = need_w > client.right ? need_w - client.right : 0;
    const int grow_h = need_h > client.bottom ? need_h - client.bottom : 0;
    if (grow_w == 0 && grow_h == 0) return;
    RECT rect{};
    GetWindowRect(window, &rect);
    SetWindowPos(window, nullptr, rect.left - grow_w / 2, rect.top - grow_h / 2,
                 (rect.right - rect.left) + grow_w, (rect.bottom - rect.top) + grow_h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

bool Win32HintWindow::paint(HDC dc, HWND window) {
    if (!window || text_.empty() || !big_ || !sub_) return false;
    RECT rect{};
    GetClientRect(window, &rect);
    if (rect.right <= 0 || rect.bottom <= 0) return false;

    HBRUSH background = CreateSolidBrush(kWin32HintBackground);
    FillRect(dc, &rect, background);
    DeleteObject(background);

    const int dpi = dpi_ > 0 ? dpi_ : win32DpiOfWindow(window);
    const int inset = MulDiv(16, dpi, 96);
    const int gap = MulDiv(10, dpi, 96);
    const int radius = MulDiv(12, dpi, 96);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0x33, 0x37, 0x3D));
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, rect.left + inset, rect.top + inset, rect.right - inset,
              rect.bottom - inset, radius, radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);

    std::wstring main, sub;
    splitText(text_, main, sub);
    int main_w = 0, main_h = 0, sub_w = 0, sub_h = 0;
    measureLines(dc, big_, sub_, main, sub, &main_w, &main_h, &sub_w, &sub_h);
    const int block_h = main_h + (sub.empty() ? 0 : gap + sub_h);
    const int y = (rect.bottom - block_h) / 2;
    SetBkMode(dc, TRANSPARENT);
    RECT main_rect{0, y, rect.right, y + main_h};
    SelectObject(dc, big_);
    SetTextColor(dc, RGB(0xE8, 0xEA, 0xED));
    DrawTextW(dc, main.c_str(), static_cast<int>(main.size()), &main_rect,
              DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    if (!sub.empty()) {
        RECT sub_rect{0, y + main_h + gap, rect.right, y + main_h + gap + sub_h};
        SelectObject(dc, sub_);
        SetTextColor(dc, RGB(0x9A, 0xA0, 0xA6));
        DrawTextW(dc, sub.c_str(), static_cast<int>(sub.size()), &sub_rect,
                  DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    }
    return true;
}

}  // namespace platform
}  // namespace jishi
