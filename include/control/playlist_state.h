#ifndef JISHI_CONTROL_PLAYLIST_STATE_H
#define JISHI_CONTROL_PLAYLIST_STATE_H

// 播放列表运行时状态（IPC `state playlist` / 嵌入宿主 queryState）：
// 纯组装逻辑，供 logic 单测直接验证；输出单行合法 JSON。
//
// 注意：items 含 URL 原文（宿主需要用它 loadfile/切台），与 track_list 不同，
// 本状态**不做脱敏**——它只暴露给 127.0.0.1 行协议与进程内宿主（可信通道），
// 与 loadfile/媒体层 C API 同敏感级别；不得写入日志或 diag 脱敏报告。

#include <string>
#include <vector>

#include "control/track_list.h"

namespace jishi {
namespace control {

struct PlaylistEntryView {
    int index = -1;
    std::string title;   // 展示标题（#EXTINF 或 basename）
    std::string url;     // 原文 URL/路径
};

inline std::string playlistJson(int count, int current, const char* repeat,
                                const std::vector<PlaylistEntryView>& items) {
    std::string out = "{\"count\":" + std::to_string(count) +
                      ",\"current\":" + std::to_string(current) +
                      ",\"repeat\":\"" + (repeat ? repeat : "off") + "\",\"items\":[";
    bool first = true;
    for (const auto& e : items) {
        if (!first) out += ',';
        first = false;
        out += "{\"index\":" + std::to_string(e.index) +
               ",\"title\":\"" + trackListJsonEscape(e.title) +
               "\",\"url\":\"" + trackListJsonEscape(e.url) + "\"}";
    }
    out += "]}";
    return out;
}

// "url|title" 拆分：首个 '|' 后为标题（可含空格）；无 '|' 时标题为空串。
inline void splitUrlTitle(const std::string& raw, std::string* url, std::string* title) {
    const size_t bar = raw.find('|');
    if (bar == std::string::npos) {
        if (url) *url = raw;
        if (title) title->clear();
        return;
    }
    if (url) *url = raw.substr(0, bar);
    if (title) *title = raw.substr(bar + 1);
}

}}  // namespace jishi::control

#endif  // JISHI_CONTROL_PLAYLIST_STATE_H
