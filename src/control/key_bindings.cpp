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

// 命令侧解析：单动作 / 命令链（';' 分隔）或带参数的单条命令。
// 成功返回 true；act 非 NONE 时表示单动作绑定，否则 chain 为待执行命令段。
bool parseBindingRest(const std::string& rest, KeyAction* out_act,
                      std::vector<std::string>* out_chain) {
    *out_act = KeyAction::NONE;
    out_chain->clear();
    const bool is_chain = rest.find(';') != std::string::npos;
    if (!is_chain) {
        *out_act = KeyBindings::parseCommand(rest);
        if (*out_act != KeyAction::NONE) return true;
    }
    if (is_chain) {
        std::stringstream ss(rest);
        std::string seg;
        while (std::getline(ss, seg, ';')) {
            seg = trim(seg);
            if (!seg.empty()) out_chain->push_back(seg);
        }
    } else {
        out_chain->push_back(rest);
    }
    if (out_chain->empty()) return false;
    for (const auto& seg : *out_chain) {
        if (KeyBindings::parseCommand(seg) != KeyAction::NONE) continue;
        if (!CommandBus::parse(seg).ok) return false;
    }
    return true;
}

// 键侧规格：单键（可能带修饰键）或 '>' 连接的多键序列（最多 4 段）。
bool parseBindingSequence(
    const std::string& spec,
    std::vector<std::pair<jishi::platform::MnpKey, unsigned>>* out) {
    out->clear();
    size_t start = 0;
    for (;;) {
        const size_t pos = spec.find('>', start);
        const std::string part =
            (pos == std::string::npos) ? spec.substr(start)
                                       : spec.substr(start, pos - start);
        jishi::platform::MnpKey k = jishi::platform::MnpKey::Unknown;
        unsigned mods = 0;
        if (!KeyBindings::parseBindingSpec(part, &k, &mods)) return false;
        out->push_back({k, mods});
        if (pos == std::string::npos) break;
        if (out->size() >= 4) return false;  // 序列上限 4 段
        start = pos + 1;
    }
    return !out->empty() && out->size() <= 4;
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
        // 右键上下文菜单自定义项：`MENU 标签 :: 命令`（标签可含空格；
        // `::` 右侧为动作名/命令总线命令/';' 命令链；最多 12 项防菜单过长）。
        if (toUpper(key_name) == "MENU") {
            const size_t sep = rest.find("::");
            if (sep == std::string::npos) {
                MNP_LOGW_ERR("Input", "binding.ignored key=MENU reason=missing_separator");
                continue;
            }
            std::string label = trim(rest.substr(0, sep));
            const std::string cmd = trim(rest.substr(sep + 2));
            if (label.empty() || cmd.empty()) {
                MNP_LOGW_ERR("Input", "binding.ignored key=MENU reason=empty_label_or_cmd");
                continue;
            }
            if (label.size() > 120) label.resize(120);
            KeyAction mact = KeyAction::NONE;
            std::vector<std::string> msegs;
            if (!parseBindingRest(cmd, &mact, &msegs)) {
                MNP_LOGW_ERR("Input", "binding.ignored key=MENU reason=invalid_command cmd=%s",
                             cmd.c_str());
                continue;
            }
            if (menu_items_.size() >= 12) {
                MNP_LOGW_ERR("Input", "binding.ignored key=MENU reason=menu_limit");
                continue;
            }
            menu_items_.push_back({std::move(label), cmd});
            bound++;
            continue;
        }
        // 鼠标手势绑定：`GESTURE_UP volume_up` / `GESTURE_LEFT seek_by -10`
        // （方向名不分大小写；命令侧与普通键绑定共用动作/命令链解析）。
        if (key_name.size() > 8 && toUpper(key_name.substr(0, 8)) == "GESTURE_") {
            const std::string dir = toUpper(key_name.substr(8));
            if (dir != "UP" && dir != "DOWN" && dir != "LEFT" && dir != "RIGHT") {
                MNP_LOGW_ERR("Input", "binding.ignored key=%s reason=bad_gesture",
                             key_name.c_str());
                continue;
            }
            KeyAction gact = KeyAction::NONE;
            std::vector<std::string> gsegs;
            if (rest.empty() || !parseBindingRest(rest, &gact, &gsegs)) {
                MNP_LOGW_ERR("Input", "binding.ignored key=%s reason=invalid_command cmd=%s",
                             key_name.c_str(), rest.c_str());
                continue;
            }
            SeqBinding gb;
            gb.action = gact;
            if (gact == KeyAction::NONE) gb.chain = std::move(gsegs);
            gesture_map_[dir] = std::move(gb);
            bound++;
            continue;
        }
        std::vector<std::pair<jishi::platform::MnpKey, unsigned>> parts;
        if (rest.empty() || !parseBindingSequence(key_name, &parts)) {
            MNP_LOGW_ERR("Input", "binding.ignored key=%s cmd=%s",
                         key_name.c_str(), rest.c_str());
            continue;
        }
        KeyAction act = KeyAction::NONE;
        std::vector<std::string> segs;
        if (!parseBindingRest(rest, &act, &segs)) {
            MNP_LOGW_ERR("Input", "binding.ignored key=%s reason=invalid_command cmd=%s",
                         key_name.c_str(), rest.c_str());
            continue;
        }
        if (parts.size() > 1) {
            // 多键序列：`g>g seek 0`（与单键绑定独立存放）
            std::vector<unsigned> seq_ids;
            seq_ids.reserve(parts.size());
            for (const auto& p : parts) seq_ids.push_back(bindingId(p.first, p.second));
            if (seq_map_.count(seq_ids)) {
                MNP_LOGW_ERR("Input", "binding.conflict key=%s old=seq new_cmd=%s",
                             key_name.c_str(), rest.c_str());
            }
            SeqBinding sb;
            sb.action = act;
            if (act == KeyAction::NONE) sb.chain = std::move(segs);
            seq_map_[std::move(seq_ids)] = std::move(sb);
            bound++;
            continue;
        }
        const unsigned id = bindingId(parts[0].first, parts[0].second);
        if (act != KeyAction::NONE) {
            // 旧路径：单动作绑定
            auto it = map_.find(id);
            if (it != map_.end() && it->second != act) {
                MNP_LOGW_ERR("Input", "binding.conflict key=%s old_cmd=%d new_cmd=%d",
                             key_name.c_str(), static_cast<int>(it->second),
                             static_cast<int>(act));
            }
            if (chains_.count(id)) {
                MNP_LOGW_ERR("Input", "binding.conflict key=%s old=chain new_cmd=%s",
                             key_name.c_str(), rest.c_str());
            }
            map_[id] = act;
            chains_.erase(id);   // last-wins：动作覆盖旧命令链
            bound++;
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

const KeyBindings::SeqBinding* KeyBindings::seqFor(
    const std::vector<unsigned>& ids) const {
    auto it = seq_map_.find(ids);
    return (it == seq_map_.end()) ? nullptr : &it->second;
}

bool KeyBindings::isSeqPrefix(const std::vector<unsigned>& ids) const {
    if (ids.empty() || seq_map_.empty()) return false;
    for (const auto& kv : seq_map_) {
        const auto& k = kv.first;
        if (k.size() <= ids.size()) continue;
        if (std::equal(ids.begin(), ids.end(), k.begin())) return true;
    }
    return false;
}

const KeyBindings::SeqBinding* KeyBindings::gestureFor(
    const std::string& dir) const {
    auto it = gesture_map_.find(dir);
    return (it == gesture_map_.end()) ? nullptr : &it->second;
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
