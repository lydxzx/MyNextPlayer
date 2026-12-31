#ifndef JISHI_CONTROL_TRACK_LIST_H
#define JISHI_CONTROL_TRACK_LIST_H

// 轨道清单状态（IPC `state track_list` / 嵌入宿主 queryState）：
// 纯组装逻辑，供 logic 单测直接验证；输出单行合法 JSON，UTF-8 原名保留，
// 控制字符与引号/反斜杠按 JSON 规则转义，保证行协议不被截断或注坏。
//
// 字段：
//   audio[]          = 音轨列表（index 为 0..n-1 的选择下标，name 为轨道描述）
//   audio_active     = 当前音轨下标（-1=无音轨）
//   subtitle[]       = 外挂字幕列表（index 为 0..n-1 的选择下标，name 为文件名）
//   subtitle_active  = 当前字幕下标（-1=关闭字幕）

#include <string>
#include <vector>

namespace jishi {
namespace control {

inline std::string trackListJsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0xF];
                    out += kHex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

inline std::string trackListJson(const std::vector<std::string>& audio_names,
                                 int audio_active,
                                 const std::vector<std::string>& subtitle_names,
                                 int subtitle_active) {
    std::string out = "{\"audio\":[";
    for (size_t i = 0; i < audio_names.size(); ++i) {
        if (i) out += ',';
        out += "{\"index\":" + std::to_string(i) +
               ",\"name\":\"" + trackListJsonEscape(audio_names[i]) + "\"}";
    }
    out += "],\"audio_active\":" + std::to_string(audio_active) +
           ",\"subtitle\":[";
    for (size_t i = 0; i < subtitle_names.size(); ++i) {
        if (i) out += ',';
        out += "{\"index\":" + std::to_string(i) +
               ",\"name\":\"" + trackListJsonEscape(subtitle_names[i]) + "\"}";
    }
    out += "],\"subtitle_active\":" + std::to_string(subtitle_active) + "}";
    return out;
}

}}  // namespace jishi::control

#endif  // JISHI_CONTROL_TRACK_LIST_H
