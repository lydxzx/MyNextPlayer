#ifndef MNP_KEY_MAP_H
#define MNP_KEY_MAP_H

// =====================================================================
// 跨后端共用的键码语义表（SDL keysym → MnpKey）
//
// 同一张物理键在 Win32 / SDL / X11 三侧必须映射到同一个内部键名：
//   ` ' → Apostrophe；` " → Quote；` ` ~ ` → Backquote；`= +` → Equals；
//   小键盘 `+` → Plus；`- _` → Minus。
// 本头只放纯映射（无状态、无 IO），供 window_sdl.cpp 主路径与
// renderer.cpp SW 兜底路径共用，避免两条 SDL 翻译路径分叉。
// =====================================================================

#include "platform/mnp_event.h"

extern "C" {
#include <SDL2/SDL.h>
}

namespace jishi { namespace platform {

inline MnpKey sdlKeyToMnpKey(SDL_Keycode ks) {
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
        case SDLK_KP_PLUS: return MnpKey::Plus;    // 小键盘 +（头注三侧对齐契约）
        case SDLK_KP_MINUS: return MnpKey::Minus;  // 小键盘 -
        case SDLK_EQUALS: return MnpKey::Equals;
        case SDLK_SLASH: return MnpKey::Slash;
        case SDLK_BACKSLASH: return MnpKey::Backslash;
        case SDLK_SEMICOLON: return MnpKey::Semicolon;
        case SDLK_QUOTE: return MnpKey::Apostrophe;    // ' 对齐 Win32 OEM_7 / XK_apostrophe
        case SDLK_QUOTEDBL: return MnpKey::Quote;      // " 对齐 XK_quotedbl
        case SDLK_BACKQUOTE: return MnpKey::Backquote; // `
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

}} // namespace jishi::platform

#endif // MNP_KEY_MAP_H
