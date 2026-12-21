#include "platform/win32_utils.h"

#include <chrono>

namespace jishi {
namespace platform {

std::wstring utf8ToWide(const char* text) {
    if (!text || !*text) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (length <= 0) return {};
    std::wstring out(static_cast<size_t>(length - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, &out[0], length);
    return out;
}

std::string wideToUtf8(const wchar_t* text, int length) {
    if (!text || length <= 0) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, length, &out[0], bytes, nullptr, nullptr);
    return out;
}

uint64_t steadyMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

int win32DpiOfWindow(HWND window) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const auto get_dpi = reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (get_dpi && window) {
        const UINT dpi = get_dpi(window);
        if (dpi) return static_cast<int>(dpi);
    }
    HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
    if (monitor) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static const auto get_monitor_dpi = reinterpret_cast<GetDpiForMonitorFn>(
            GetProcAddress(GetModuleHandleW(L"shcore.dll"), "GetDpiForMonitor"));
        UINT dpi_x = 0, dpi_y = 0;
        if (get_monitor_dpi &&
            SUCCEEDED(get_monitor_dpi(monitor, 0, &dpi_x, &dpi_y)) && dpi_x) {
            return static_cast<int>(dpi_x);
        }
    }
    HDC dc = GetDC(nullptr);
    const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? dpi : 96;
}

MnpKey vkToMnpKey(WPARAM key) {
    switch (key) {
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
        case VK_OEM_4: return MnpKey::LeftBracket;
        case VK_OEM_6: return MnpKey::RightBracket;
        case VK_OEM_PERIOD: return MnpKey::Period;
        case VK_OEM_COMMA: return MnpKey::Comma;
        case VK_OEM_MINUS: return MnpKey::Minus;
        // VK_OEM_PLUS(0xBB) 物理就是顶排 `=/+` 键（不是小键盘加号），映射 Equals；
        // 小键盘加号只来自 VK_ADD(0x6B) → Plus。
        case VK_OEM_PLUS: return MnpKey::Equals;
        case VK_OEM_2: return MnpKey::Slash;
        case VK_OEM_5: return MnpKey::Backslash;
        case VK_OEM_1: return MnpKey::Semicolon;
        case VK_OEM_7: return MnpKey::Apostrophe;
        case VK_OEM_3: return MnpKey::Backquote;    // ` ~
        case VK_OEM_102: return MnpKey::Backslash; // ISO 102 键（\ |）
        case VK_ADD: return MnpKey::Plus;          // 小键盘 +
        case VK_SUBTRACT: return MnpKey::Minus;    // 小键盘 -（与 SDL SDLK_KP_MINUS 对齐）
        default: break;
    }
    if (key >= VK_F1 && key <= VK_F12) {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::F1) + (key - VK_F1));
    }
    if (key >= 'A' && key <= 'Z') {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::A) + (key - 'A'));
    }
    if (key >= '0' && key <= '9') {
        return static_cast<MnpKey>(static_cast<int>(MnpKey::Num0) + (key - '0'));
    }
    return MnpKey::Unknown;
}

}  // namespace platform
}  // namespace jishi
