// 控制命令总线实现：纯字符串解析，无任何运行时依赖（可独立单测）
#include "command_bus.h"

#include <cctype>
#include <cmath>
#include <cstdlib>

namespace jishi {
namespace control {

namespace {

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) b++;
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

// 取首个 token，余串去前导空白
std::string takeToken(const std::string& s, std::string* rest) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) {
        if (rest) rest->clear();
        return "";
    }
    size_t e = s.find_first_of(" \t", b);
    std::string tok = (e == std::string::npos) ? s.substr(b) : s.substr(b, e - b);
    if (rest) {
        if (e == std::string::npos) rest->clear();
        else {
            size_t r = s.find_first_not_of(" \t", e);
            *rest = (r == std::string::npos) ? std::string() : s.substr(r);
        }
    }
    return tok;
}

bool parseDouble(const std::string& s, double* out) {
    if (s.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    *out = v;
    return true;
}

}  // namespace

ParsedCommand CommandBus::parse(const std::string& line) {
    ParsedCommand pc;
    std::string s = trim(line);
    if (s.empty()) return pc;

    std::string rest;
    std::string cmd = takeToken(s, &rest);

    struct Entry { const char* name; ParsedCommand::Type type; bool needs_arg; };
    static const Entry kTable[] = {
        {"play",        ParsedCommand::Type::PLAY,        false},
        {"pause",       ParsedCommand::Type::PAUSE,       false},
        {"toggle",      ParsedCommand::Type::TOGGLE,      false},
        {"quit",        ParsedCommand::Type::QUIT,        false},
        {"seek",        ParsedCommand::Type::SEEK,        true },
        {"seek_by",     ParsedCommand::Type::SEEK_BY,     true },
        {"volume",      ParsedCommand::Type::VOLUME,      true },
        {"speed",       ParsedCommand::Type::SPEED,       true },
        {"screenshot",  ParsedCommand::Type::SCREENSHOT,  false},
        {"fullscreen",  ParsedCommand::Type::FULLSCREEN,  false},
        {"view_mode",   ParsedCommand::Type::VIEW_MODE,   false},
        {"sub_toggle",  ParsedCommand::Type::SUB_TOGGLE,  false},
        {"sub_track",   ParsedCommand::Type::SUB_TRACK,   false},
        {"audio_track", ParsedCommand::Type::AUDIO_TRACK, false},
        {"sub_track_set",   ParsedCommand::Type::SUB_TRACK_SET,   true },
        {"audio_track_set", ParsedCommand::Type::AUDIO_TRACK_SET, true },
        {"audio_delay",     ParsedCommand::Type::AUDIO_DELAY,     true },
        {"audio_delay_by",  ParsedCommand::Type::AUDIO_DELAY_BY,  true },
        {"sub_delay",       ParsedCommand::Type::SUB_DELAY,       true },
        {"sub_delay_by",    ParsedCommand::Type::SUB_DELAY_BY,    true },
        {"sub_scale",       ParsedCommand::Type::SUB_SCALE,       true },
        {"sub_outline",     ParsedCommand::Type::SUB_OUTLINE,     true },
        {"sub_color",       ParsedCommand::Type::SUB_COLOR,       true },
        {"sub_font",        ParsedCommand::Type::SUB_FONT,        true },
        {"frame_step",  ParsedCommand::Type::FRAME_STEP,  false},
        {"ab_loop",     ParsedCommand::Type::AB_LOOP,     false},
        {"next",        ParsedCommand::Type::NEXT,        false},
        {"prev",        ParsedCommand::Type::PREV,        false},
        {"osd",         ParsedCommand::Type::OSD,         true },
        // 【蓝牙/多端点实开暴露的缺口】键位表里有 audio_device/audio_device_next
        // （A 键能用），文本命令表里却没有 ⇒ IPC/Qt/插件能列出设备、能查当前设备，
        // 却换不了设备。补齐：具名选择 + 循环切换。
        {"audio_device",       ParsedCommand::Type::AUDIO_DEVICE,      true },
        {"audio_device_default", ParsedCommand::Type::AUDIO_DEVICE_DEFAULT, false},
        {"audio_device_next",  ParsedCommand::Type::AUDIO_DEVICE_NEXT, false},
        // 拖放的文本命令对等物：IPC/插件也能往播放列表里加歌（把拖放接进
        // 播放列表时，两条路径必须共用同一个 sink，否则只有 GUI 能用）。
        {"loadfile",           ParsedCommand::Type::LOADFILE,          true },
        {"diag_export",        ParsedCommand::Type::DIAG_EXPORT,        false },
        // 播放列表运行时管理（媒体层闭环；宿主注入 sink 后生效）
        {"playlist_add",       ParsedCommand::Type::PLAYLIST_ADD,      true },
        {"playlist_insert",    ParsedCommand::Type::PLAYLIST_INSERT,   true },
        {"playlist_remove",    ParsedCommand::Type::PLAYLIST_REMOVE,   true },
        {"playlist_play",      ParsedCommand::Type::PLAYLIST_PLAY,     true },
        {"playlist_clear",     ParsedCommand::Type::PLAYLIST_CLEAR,    false},
        {"playlist_shuffle",   ParsedCommand::Type::PLAYLIST_SHUFFLE,  false},
        {"playlist_sort",      ParsedCommand::Type::PLAYLIST_SORT,     false},
        {"playlist_repeat",    ParsedCommand::Type::PLAYLIST_REPEAT,   false},
        {"playlist_save",      ParsedCommand::Type::PLAYLIST_SAVE,     false},
        {"playlist_load",      ParsedCommand::Type::PLAYLIST_LOAD,     true },
        {"chapter_next",       ParsedCommand::Type::CHAPTER_NEXT,      false},
        {"chapter_prev",       ParsedCommand::Type::CHAPTER_PREV,      false},
        {"chapter_seek",       ParsedCommand::Type::CHAPTER_SEEK,      true },
    };

    for (const Entry& e : kTable) {
        if (cmd != e.name) continue;
        pc.type = e.type;
        if (e.needs_arg) {
            if (e.type == ParsedCommand::Type::OSD ||
                e.type == ParsedCommand::Type::AUDIO_DEVICE ||
                e.type == ParsedCommand::Type::LOADFILE ||
                e.type == ParsedCommand::Type::PLAYLIST_ADD ||
                e.type == ParsedCommand::Type::PLAYLIST_LOAD ||
                e.type == ParsedCommand::Type::PLAYLIST_INSERT ||
                e.type == ParsedCommand::Type::SUB_SCALE ||
                e.type == ParsedCommand::Type::SUB_OUTLINE ||
                e.type == ParsedCommand::Type::SUB_COLOR ||
                e.type == ParsedCommand::Type::SUB_FONT) {
                // 这几条的参数是**原文**（文本/设备名/文件路径可能含空格与 `{}:` 等符号），
                // 不能走数字解析；空参数一律拒。设备名与路径要精确匹配 ⇒ 去尾空白。
                if (rest.empty()) return pc;
                pc.str = (e.type == ParsedCommand::Type::OSD) ? rest : trim(rest);
            } else {
                if (!parseDouble(trim(rest), &pc.arg)) return pc;  // 缺参数/非法数字
            }
        }
        // 范围校验：外部控制接口（C ABI/IPC/Python）须在解析层即拒，
        // 不能依赖执行层钳位——否则客户端无法感知"值被改"。
        // 执行层仍保留钳位作为防御（键位路径不受影响）。
        if (e.type == ParsedCommand::Type::VOLUME) {
            if (pc.arg < 0.0 || pc.arg > 150.0) return pc;   // 0..150（>100 为 boost）
        } else if (e.type == ParsedCommand::Type::SPEED) {
            if (pc.arg < 0.25 || pc.arg > 4.0) return pc;    // 0.25..4
        } else if (e.type == ParsedCommand::Type::SEEK) {
            if (pc.arg < 0.0) return pc;                     // 绝对秒不可为负
        } else if (e.type == ParsedCommand::Type::SUB_TRACK_SET ||
                   e.type == ParsedCommand::Type::AUDIO_TRACK_SET) {
            // 选择下标必须是整数；字幕 -1 表示关闭，音轨不得为负。
            const double min_idx = (e.type == ParsedCommand::Type::SUB_TRACK_SET) ? -1.0 : 0.0;
            if (pc.arg < min_idx || pc.arg > 10000.0 ||
                pc.arg != std::floor(pc.arg)) return pc;
        } else if (e.type == ParsedCommand::Type::AUDIO_DELAY ||
                   e.type == ParsedCommand::Type::AUDIO_DELAY_BY ||
                   e.type == ParsedCommand::Type::SUB_DELAY ||
                   e.type == ParsedCommand::Type::SUB_DELAY_BY) {
            if (pc.arg < -10.0 || pc.arg > 10.0) return pc;
        } else if (e.type == ParsedCommand::Type::SUB_SCALE ||
                   e.type == ParsedCommand::Type::SUB_OUTLINE) {
            // 支持 reset/default 回落 env/config；其余在解析层完成范围校验。
            if (pc.str == "reset" || pc.str == "default") {
                pc.str.clear();
            } else {
                if (!parseDouble(pc.str, &pc.arg)) return pc;
                if (e.type == ParsedCommand::Type::SUB_SCALE &&
                    (pc.arg < 0.1 || pc.arg > 5.0)) return pc;
                if (e.type == ParsedCommand::Type::SUB_OUTLINE &&
                    (pc.arg < 0.0 || pc.arg > 10.0)) return pc;
            }
        } else if (e.type == ParsedCommand::Type::SUB_COLOR) {
            auto isHex = [](const std::string& s) {
                for (char c : s) {
                    if (!std::isxdigit((unsigned char)c)) return false;
                }
                return true;
            };
            if (pc.str == "reset" || pc.str == "default") {
                pc.str.clear();
            } else if (!((pc.str.size() == 6 && isHex(pc.str)) ||
                         (pc.str.size() >= 8 && pc.str.size() <= 10 &&
                          pc.str[0] == '&' && (pc.str[1] == 'H' || pc.str[1] == 'h') &&
                          (pc.str.size() - 2 == 6 || pc.str.size() - 2 == 8) &&
                          isHex(pc.str.substr(2))))) {
                return pc;
            }
        } else if (e.type == ParsedCommand::Type::SUB_FONT) {
            if (pc.str == "reset" || pc.str == "default") {
                pc.str.clear();
            } else if (pc.str.empty() || pc.str.size() > 256) {
                return pc;
            }
        }
        // screenshot 可选参数："[png|jpg|ppm] [video|window]"
        // 存进 pc.str 供执行层解析；无参时保持空串（读配置/环境默认）。
        if (e.type == ParsedCommand::Type::SCREENSHOT && !rest.empty()) {
            std::string mode_rest, extra;
            const std::string fmt = takeToken(rest, &mode_rest);
            if (fmt != "ppm" && fmt != "png" && fmt != "jpg" && fmt != "jpeg") return pc;
            const std::string mode = takeToken(mode_rest, &extra);
            if (!mode.empty() && mode != "video" && mode != "window") return pc;
            pc.str = fmt + "|" + mode;
        }
        // 播放列表命令参数语义（媒体层闭环）：
        //   add/insert: str = "url[|title]"（insert 首参为下标）；原文保留空格。
        //   remove/play: arg = 下标（整数）。shuffle: arg = 种子（0=按时间）。
        //   repeat: 无参 arg=-1（循环切换）；off/list/one → 0/1/2。
        //   save: 无参 str 为空（默认 ~/.mnp_media_list）；load: str 必填。
        if (e.type == ParsedCommand::Type::PLAYLIST_INSERT) {
            std::string url_rest;
            const std::string idx_tok = takeToken(rest, &url_rest);
            double idx = 0.0;
            if (!parseDouble(idx_tok, &idx) || idx < 0.0 || idx > 1000000.0 ||
                idx != std::floor(idx)) return pc;
            pc.arg = idx;
            pc.str = trim(url_rest);
            if (pc.str.empty()) return pc;
        } else if (e.type == ParsedCommand::Type::PLAYLIST_REMOVE ||
                   e.type == ParsedCommand::Type::PLAYLIST_PLAY) {
            if (pc.arg < 0.0 || pc.arg > 1000000.0 || pc.arg != std::floor(pc.arg)) return pc;
        } else if (e.type == ParsedCommand::Type::PLAYLIST_SHUFFLE) {
            if (!rest.empty()) {
                double seed = 0.0;
                if (!parseDouble(trim(rest), &seed) || seed < 0.0 ||
                    seed > 4294967295.0 || seed != std::floor(seed)) return pc;
                pc.arg = seed;
            }
        } else if (e.type == ParsedCommand::Type::PLAYLIST_SORT) {
            // 当前媒体层按 URL 升序；允许显式 "url" 便于未来扩展时保持协议兼容。
            const std::string m = trim(rest);
            if (!m.empty() && m != "url") return pc;
        } else if (e.type == ParsedCommand::Type::PLAYLIST_REPEAT) {
            if (rest.empty()) {
                pc.arg = -1.0;
            } else {
                const std::string m = trim(rest);
                if (m == "off") pc.arg = 0.0;
                else if (m == "list") pc.arg = 1.0;
                else if (m == "one") pc.arg = 2.0;
                else return pc;
            }
        } else if (e.type == ParsedCommand::Type::PLAYLIST_SAVE && !rest.empty()) {
            pc.str = trim(rest);
        } else if (e.type == ParsedCommand::Type::CHAPTER_SEEK) {
            if (pc.arg < 0.0 || pc.arg > 100000.0 || pc.arg != std::floor(pc.arg)) return pc;
        }
        pc.ok = true;
        return pc;
    }
    return pc;  // 未知命令：type=NONE, ok=false
}

}  // namespace control
}  // namespace jishi
