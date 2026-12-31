#ifndef JISHI_CONTROL_MEDIA_META_H
#define JISHI_CONTROL_MEDIA_META_H

// 容器章节与元数据状态（IPC `state chapters` / `state meta`）：
// 纯组装逻辑，供 logic 单测直接验证；输出单行合法 JSON。
// 元数据/章节标题来自媒体文件本身，只暴露给 127.0.0.1 行协议与进程内宿主
// （与 `state playlist` 同敏感级别），不写入日志或 diag 脱敏报告。

#include <cstdio>
#include <string>
#include <vector>

#include "control/track_list.h"

namespace jishi {
namespace control {

struct MediaChapter {
    double start = 0.0;   // 秒
    double end = 0.0;     // 秒
    std::string title;
};

struct MediaMetaPair {
    std::string key;
    std::string value;
};

inline std::string chaptersJson(const std::vector<MediaChapter>& chapters) {
    std::string out = "[";
    char num[48];
    for (size_t i = 0; i < chapters.size(); ++i) {
        if (i) out += ',';
        const auto& c = chapters[i];
        std::snprintf(num, sizeof(num), "%.3f", c.start);
        out += std::string("{\"index\":") + std::to_string(i) +
               ",\"start\":" + num;
        std::snprintf(num, sizeof(num), "%.3f", c.end);
        out += std::string(",\"end\":") + num +
               ",\"title\":\"" + trackListJsonEscape(c.title) + "\"}";
    }
    out += "]";
    return out;
}

inline std::string metadataJson(const std::vector<MediaMetaPair>& pairs) {
    std::string out = "{";
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (i) out += ',';
        out += "\"" + trackListJsonEscape(pairs[i].key) + "\":\"" +
               trackListJsonEscape(pairs[i].value) + "\"";
    }
    out += "}";
    return out;
}

}}  // namespace jishi::control

#endif  // JISHI_CONTROL_MEDIA_META_H
