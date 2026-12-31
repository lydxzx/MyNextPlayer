#include "control/key_bindings.h"
#include "core/config/mnp_env.h"
#include "core/plugin/command_bus.h"
#include "util/log.h"
#include "util/mnp_home.h"
#include "util/utf8_file.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace jishi {
namespace control {

using jishi::platform::MnpKey;  // 键码表内简写

namespace {

// 名称 → MnpKey（覆盖播放控制常用键；平台无关键码）
struct KeyNameEntry { const char* name; jishi::platform::MnpKey code; };

const KeyNameEntry kKeyNames[] = {
    {"SPACE", MnpKey::Space}, {"ENTER", MnpKey::Enter}, {"RETURN", MnpKey::Enter},
    {"ESC", MnpKey::Escape}, {"ESCAPE", MnpKey::Escape}, {"TAB", MnpKey::Tab},
    {"BS", MnpKey::Backspace}, {"BACKSPACE", MnpKey::Backspace},
    {"UP", MnpKey::Up}, {"DOWN", MnpKey::Down}, {"LEFT", MnpKey::Left}, {"RIGHT", MnpKey::Right},
    {"PGUP", MnpKey::PageUp}, {"PGDN", MnpKey::PageDown},
    {"PAGEUP", MnpKey::PageUp}, {"PAGEDOWN", MnpKey::PageDown},
    {"HOME", MnpKey::Home}, {"END", MnpKey::End},
    {"INSERT", MnpKey::Insert}, {"DEL", MnpKey::Delete}, {"DELETE", MnpKey::Delete},
    {"F1", MnpKey::F1}, {"F2", MnpKey::F2}, {"F3", MnpKey::F3}, {"F4", MnpKey::F4},
    {"F5", MnpKey::F5}, {"F6", MnpKey::F6}, {"F7", MnpKey::F7}, {"F8", MnpKey::F8},
    {"F9", MnpKey::F9}, {"F10", MnpKey::F10}, {"F11", MnpKey::F11}, {"F12", MnpKey::F12},
    {"LBRACKET", MnpKey::LeftBracket}, {"RBRACKET", MnpKey::RightBracket},
    {"[", MnpKey::LeftBracket}, {"]", MnpKey::RightBracket},
    {"PERIOD", MnpKey::Period}, {".", MnpKey::Period},
    {"COMMA", MnpKey::Comma}, {",", MnpKey::Comma},
    {"MINUS", MnpKey::Minus}, {"-", MnpKey::Minus},
    {"PLUS", MnpKey::Plus}, {"EQUALS", MnpKey::Equals}, {"=", MnpKey::Equals},
    {"SLASH", MnpKey::Slash}, {"/", MnpKey::Slash},
    {"BACKSLASH", MnpKey::Backslash}, {"SEMICOLON", MnpKey::Semicolon},
    {"QUOTE", MnpKey::Quote}, {"APOSTROPHE", MnpKey::Apostrophe},
    {"BACKQUOTE", MnpKey::Backquote}, {"`", MnpKey::Backquote}
};

struct CmdEntry { const char* name; KeyAction action; };

const CmdEntry kCommands[] = {
    {"quit", KeyAction::QUIT},
    {"play_pause", KeyAction::PLAY_PAUSE},
    {"pause", KeyAction::PLAY_PAUSE},
    {"seek_back", KeyAction::SEEK_BACK},
    {"seek_forward", KeyAction::SEEK_FWD},
    {"seek_fwd", KeyAction::SEEK_FWD},
    {"volume_up", KeyAction::VOLUME_UP},
    {"volume_down", KeyAction::VOLUME_DOWN},
    {"mute", KeyAction::MUTE},
    {"subtitle_toggle", KeyAction::SUB_TOGGLE},
    {"sub_toggle", KeyAction::SUB_TOGGLE},
    {"subtitle_track", KeyAction::SUB_TRACK},
    {"sub_track", KeyAction::SUB_TRACK},
    {"audio_track", KeyAction::AUDIO_TRACK},
    {"fullscreen", KeyAction::FULLSCREEN},
    {"view_mode", KeyAction::VIEW_MODE},
    {"screenshot", KeyAction::SCREENSHOT},
    {"speed_down", KeyAction::SPEED_DOWN},
    {"speed_up", KeyAction::SPEED_UP},
    {"frame_step", KeyAction::FRAME_STEP},
    {"ab_loop", KeyAction::AB_LOOP},
    {"playlist_next", KeyAction::ITEM_NEXT},
    {"item_next", KeyAction::ITEM_NEXT},
    {"playlist_prev", KeyAction::ITEM_PREV},
    {"item_prev", KeyAction::ITEM_PREV},
    {"audio_device", KeyAction::AUDIO_DEVICE},      // 
    {"audio_device_next", KeyAction::AUDIO_DEVICE},
    {"audio_delay_up", KeyAction::AUDIO_DELAY_UP},
    {"audio_delay_down", KeyAction::AUDIO_DELAY_DOWN},
    {"diag_export", KeyAction::DIAG_EXPORT},
    {"diag_report", KeyAction::DIAG_EXPORT}
};

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) {
        return "";
    }
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string toUpper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::toupper(c); });
    return s;
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

}  // namespace

jishi::platform::MnpKey KeyBindings::parseKeyName(const std::string& name) {
    std::string n = toUpper(trim(name));
    if (n.empty()) {
        return jishi::platform::MnpKey::Unknown;
    }
    for (const auto& e : kKeyNames) {
        if (n == e.name) {
            return e.code;
        }
    }
    // 单字符键：字母/数字直接映射
    if (n.size() == 1) {
        char c = n[0];
        if (c >= 'A' && c <= 'Z') {
            return (jishi::platform::MnpKey)((int)jishi::platform::MnpKey::A + (c - 'A'));
        }
        if (c >= '0' && c <= '9') {
            return (jishi::platform::MnpKey)((int)jishi::platform::MnpKey::Num0 + (c - '0'));
        }
    }
    return jishi::platform::MnpKey::Unknown;
}

KeyAction KeyBindings::parseCommand(const std::string& cmd) {
    std::string c = toLower(trim(cmd));
    if (c.empty()) {
        return KeyAction::NONE;
    }
    for (const auto& e : kCommands) {
        if (c == e.name) {
            return e.action;
        }
    }
    return KeyAction::NONE;
}

std::string KeyBindings::defaultPath() {
    const char* env = mnp_env("MNP_INPUT_CONF");
    if (env && env[0]) {
        return std::string(env);
    }
    const std::string home = jishi::util::homeDirUtf8();
    if (home.empty()) {
        return "";
    }
    return home + "/.jishi_player_input.conf";
}

bool KeyBindings::load(const std::string& path) {
    std::string p = path.empty() ? defaultPath() : path;
    if (p.empty()) {
        return false;
    }
    std::ifstream in = jishi::util::openIfstreamUtf8(p);
    if (!in.is_open()) {
        return false;  // 无绑定文件 → 保留默认键位（不报错）
    }
    std::string line;
    int bound = 0;
    while (std::getline(in, line)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#' || s[0] == ';') {
            continue;
        }
        std::istringstream iss(s);
        std::string key_name;
        if (!(iss >> key_name)) {
            continue;
        }
        std::string rest;
        std::getline(iss, rest);
        // 命令原文保留参数与空格（`seek_by 30`、`screenshot png video`）
        rest = trim(rest);
        jishi::platform::MnpKey key = jishi::platform::MnpKey::Unknown;
        unsigned mods = 0;
        if (rest.empty() || !parseBindingSpec(key_name, &key, &mods)) {
            MNP_LOGW_ERR("Input", "binding.ignored key=%s cmd=%s",
                         key_name.c_str(), rest.c_str());
            continue;
        }
        const unsigned id = bindingId(key, mods);

        KeyAction act = KeyAction::NONE;
        std::vector<std::string> segs;
        const bool is_chain = rest.find(';') != std::string::npos;
        if (!is_chain) act = parseCommand(rest);
        if (act != KeyAction::NONE) {
            // 旧路径：单动作绑定
            auto it = map_.find(id);
            if (it != map_.end() && it->second != act) {
                MNP_LOGW_ERR("Input", "binding.conflict key=%s old_cmd=%d new_cmd=%d",
                             key_name.c_str(), static_cast<int>(it->second),
                             static_cast<int>(act));
            }
            map_[id] = act;
            chains_.erase(id);   // last-wins：动作覆盖旧命令链
            bound++;
            continue;
        }
        // 命令链（';' 分隔）或带参数的单条命令：每段须为动作名或命令总线合法命令
        if (is_chain) {
            std::stringstream ss(rest);
            std::string seg;
            while (std::getline(ss, seg, ';')) {
                seg = trim(seg);
                if (!seg.empty()) segs.push_back(seg);
            }
        } else {
            segs.push_back(rest);
        }
        if (segs.empty()) {
            MNP_LOGW_ERR("Input", "binding.ignored key=%s reason=empty_chain",
                         key_name.c_str());
            continue;
        }
        bool all_ok = true;
        for (const auto& seg : segs) {
            if (parseCommand(seg) != KeyAction::NONE) continue;
            if (!CommandBus::parse(seg).ok) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) {
            MNP_LOGW_ERR("Input", "binding.ignored key=%s reason=invalid_command cmd=%s",
                         key_name.c_str(), rest.c_str());
            continue;
        }
        if (map_.count(id) || chains_.count(id)) {
            MNP_LOGW_ERR("Input", "binding.conflict key=%s old=bound new_cmd=%s",
                         key_name.c_str(), rest.c_str());
        }
        chains_[id] = std::move(segs);
        map_.erase(id);      // last-wins：命令链覆盖旧动作
        bound++;
    }
    path_ = p;
    if (bound > 0) {
        MNP_LOGI_OUT("Input", "bindings.loaded count=%d path=%s", bound, p.c_str());
    }
    return bound > 0;
}

KeyAction KeyBindings::actionFor(jishi::platform::MnpKey key, unsigned mods) const {
    if (map_.empty()) {
        return KeyAction::NONE;
    }
    auto it = map_.find(bindingId(key, mods));
    return (it == map_.end()) ? KeyAction::NONE : it->second;
}

const std::vector<std::string>* KeyBindings::chainFor(
    jishi::platform::MnpKey key, unsigned mods) const {
    auto it = chains_.find(bindingId(key, mods));
    return (it == chains_.end()) ? nullptr : &it->second;
}

bool KeyBindings::parseBindingSpec(const std::string& spec,
                                   jishi::platform::MnpKey* out_key,
                                   unsigned* out_mods) {
    if (!out_key || !out_mods || spec.empty()) return false;
    *out_key = jishi::platform::MnpKey::Unknown;
    *out_mods = 0;
    // 修饰段：Ctrl/Shift/Alt（大小写不敏感），以 '+' 连接；最后一段为键名。
    // 例：`Ctrl+Shift+Left`、`alt+q`、裸键名 `Left`。空段（`Ctrl++`）非法。
    size_t start = 0;
    bool have_key = false;
    while (start <= spec.size()) {
        size_t end = spec.find('+', start);
        if (end == std::string::npos) end = spec.size();
        const std::string seg_raw = spec.substr(start, end - start);
        std::string seg;
        for (char c : seg_raw) {
            seg.push_back((c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c);
        }
        if (seg.empty()) return false;
        if (!have_key && (seg == "CTRL" || seg == "SHIFT" || seg == "ALT")) {
            // 已解析出键名之后的段一律按键名处理（`Shift+Shift` 视为无效键名）
            if (seg == "CTRL") *out_mods |= jishi::platform::MnpModCtrl;
            else if (seg == "SHIFT") *out_mods |= jishi::platform::MnpModShift;
            else *out_mods |= jishi::platform::MnpModAlt;
        } else if (!have_key) {
            *out_key = parseKeyName(seg_raw);
            if (*out_key == jishi::platform::MnpKey::Unknown) return false;
            have_key = true;
        } else {
            return false;  // 键名后再出现段（`Left+X`）非法
        }
        if (end == spec.size()) break;
        start = end + 1;
        if (start > spec.size()) return false;  // 尾部 '+'（`Left+`）
    }
    return have_key;
}

}  // namespace control
}  // namespace jishi
