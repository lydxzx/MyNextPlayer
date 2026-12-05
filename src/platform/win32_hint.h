#ifndef WIN32_HINT_H
#define WIN32_HINT_H

#include <windows.h>

#include <string>

namespace jishi {
namespace platform {

inline constexpr COLORREF kWin32HintBackground = RGB(0x17, 0x18, 0x1A);

class Win32HintWindow {
public:
    ~Win32HintWindow();
    void setText(HWND window, const char* text);
    void ensureFonts(HWND window);
    void fit(HWND window);
    bool paint(HDC dc, HWND window);
    void destroy();

private:
    HFONT createFont(int pixels, const std::wstring& sample);
    static void splitText(const std::wstring& text, std::wstring& main,
                          std::wstring& sub);
    static void measureLines(HDC dc, HFONT big_font, HFONT sub_font,
                             const std::wstring& main, const std::wstring& sub,
                             int* main_w, int* main_h, int* sub_w, int* sub_h);

    std::wstring text_;
    HFONT big_ = nullptr;
    HFONT sub_ = nullptr;
    int dpi_ = 0;
    HANDLE font_mem_ = nullptr;
};

}  // namespace platform
}  // namespace jishi

#endif
