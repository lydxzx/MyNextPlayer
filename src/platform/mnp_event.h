#ifndef MNP_EVENT_H
#define MNP_EVENT_H

// =====================================================================
// 【平台原生化窗口层】平台无关事件结构
//
// 目标：SDL_Event 不再泄漏进 controller/key_bindings——三个窗口后端
// （X11+GLX / Win32+WGL / SDL 兜底）各自翻译成本结构，渲染循环与
// PlayerController 只认 MnpEvent。
// =====================================================================

#include <string>

namespace jishi { namespace platform {

enum class MnpEventType {
    // 注意：X11 的 X.h 定义了 None/Expose 宏——枚举值刻意避开这两个名字
    // （None→Empty，Expose→Redraw），防止 MnpEventType::None 在 X11 TU
    // 内被宏展开成 "0L" 的经典坑。
    Empty = 0,
    Quit,            // 关窗/系统退出（SDL_QUIT / WM_CLOSE / WM_DELETE_WINDOW）
    KeyDown,
    KeyUp,
    Resize,          // 窗口尺寸变化（window_w/window_h = 新逻辑尺寸）
    Redraw,          // 需要重绘（暴露/恢复/获焦点统一归并；X11 Expose 等）
    FocusGained,
    FocusLost,
    MouseButtonDown,
    MouseButtonUp,
    MouseMove,
    MouseWheel,
    DropFile         // 拖放文件（Win32 WM_DROPFILES；X11 XDND 后续轮次）
};

// 平台无关键码（覆盖键位表 + 默认键位用到的全集）
// 注意：None 同为 X11 宏 → MnpKey 用 Empty 表示"无键"
enum class MnpKey {
    Empty = 0, Unknown,
    Left, Right, Up, Down,
    Space, Escape, Tab, Backspace, Enter,
    Home, End, Insert, Delete, PageUp, PageDown,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    LeftBracket, RightBracket, Period, Comma, Minus, Plus, Equals,
    Slash, Backslash, Semicolon, Quote, Apostrophe, Hash,
    A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Num0, Num1, Num2, Num3, Num4, Num5, Num6, Num7, Num8, Num9,
    Backquote,          // ` ~（US OEM_3 / SDL_BACKQUOTE / XK_grave）
};

// 平台无关修饰键位（MnpEvent::mods 的位掩码；三平台翻译层各自提取）
inline constexpr unsigned MnpModNone  = 0;
inline constexpr unsigned MnpModCtrl  = 1u << 0;
inline constexpr unsigned MnpModShift = 1u << 1;
inline constexpr unsigned MnpModAlt   = 1u << 2;

struct MnpEvent {
    MnpEventType type = MnpEventType::Empty;
    MnpKey key = MnpKey::Empty;
    unsigned mods = MnpModNone;       // KeyDown/KeyUp 携带的修饰键组合
    int window_w = 0, window_h = 0;   // Resize
    float mouse_x = 0, mouse_y = 0;   // 鼠标（窗口逻辑坐标）
    int mouse_button = 0;             // 1=左 2=中 3=右
    int wheel_y = 0;                  // MouseWheel 竖直（+上 -下）
    int wheel_x = 0;                  // MouseWheel 水平（+右 -左；Win32 WM_MOUSEHWHEEL /
                                      //  X11 Button6/7 / SDL wheel.x；非歌单态=相对 seek）
    std::string drop_path;            // DropFile（UTF-8）
};

}} // namespace jishi::platform

#endif // MNP_EVENT_H
