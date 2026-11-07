#ifndef SRT_PARSER_H
#define SRT_PARSER_H

#include "subtitle/subtitle_track.h"
#include <string>

namespace jishi { namespace subtitle {

// SRT 字幕解析器
class SrtParser {
public:
    // 从文件解析 SRT 字幕
    static bool parseFromFile(const std::string& filepath, SubtitleTrack& track);
    
    // 从字符串解析 SRT 字幕
    static bool parseFromString(const std::string& content, SubtitleTrack& track);

private:
    // 解析时间戳字符串为秒数 (格式: 00:00:01,500)
    static double parseTimestamp(const std::string& timestamp);
    
    // 去除字符串首尾空白
    static std::string trim(const std::string& str);
};

}}

#endif
