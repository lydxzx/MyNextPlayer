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

// 单个流的可展示信息（demuxer 从容器枚举；type: video/audio/subtitle/...）
struct StreamInfoView {
    int index = -1;               // 容器流索引
    std::string type;             // video / audio / subtitle / data
    std::string codec;            // 编解码器名
    std::string language;         // 元数据 language；无 = "und"
    int width = 0, height = 0;    // 视频专属
    double fps = 0.0;             // 视频专属
    int sample_rate = 0;          // 音频专属
    int channels = 0;             // 音频专属
    bool is_default = false;      // AV_DISPOSITION_DEFAULT
};

inline std::string streamsJson(const std::vector<StreamInfoView>& streams) {
    auto i2s = [](long long v) { return std::to_string(v); };
    std::string out = "[";
    for (size_t i = 0; i < streams.size(); ++i) {
        if (i) out += ',';
        const auto& s = streams[i];
        out += std::string("{\"index\":") + i2s(s.index) +
               ",\"type\":\"" + trackListJsonEscape(s.type) +
               "\",\"codec\":\"" + trackListJsonEscape(s.codec) +
               "\",\"language\":\"" + trackListJsonEscape(s.language) + "\"";
        if (s.type == "video") {
            char num[32];
            std::snprintf(num, sizeof(num), "%.3f", s.fps);
            out += std::string(",\"width\":") + i2s(s.width) +
                   ",\"height\":" + i2s(s.height) +
                   ",\"fps\":" + num;
        } else if (s.type == "audio") {
            out += std::string(",\"sample_rate\":") + i2s(s.sample_rate) +
                   ",\"channels\":" + i2s(s.channels);
        }
        if (s.is_default) out += ",\"default\":true";
        out += "}";
    }
    out += "]";
    return out;
}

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
