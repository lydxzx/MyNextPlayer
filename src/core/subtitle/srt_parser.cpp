#include "srt_parser.h"
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <iostream>

namespace jishi { namespace subtitle {

bool SrtParser::parseFromFile(const std::string& filepath, SubtitleTrack& track) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
        return false;
    }
    
    std::stringstream buffer;
    buffer << file.rdbuf();
    file.close();
    
    return parseFromString(buffer.str(), track);
}

bool SrtParser::parseFromString(const std::string& content, SubtitleTrack& track) {
    std::istringstream stream(content);
    std::string line;
    
    while (std::getline(stream, line)) {
        line = trim(line);
        
        // 跳过空行和序号行
        if (line.empty()) continue;
        
        // 尝试解析序号（纯数字行）
        bool is_number = true;
        for (char c : line) {
            // 负 char 直接传给 cctype 是 UB，必须先转 unsigned char。
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                is_number = false;
                break;
            }
        }
        if (is_number) {
            // 读取时间轴行
            std::string timeline;
            if (!std::getline(stream, timeline)) break;
            
            // 解析时间轴: 00:00:01,500 --> 00:00:03,200
            size_t arrow_pos = timeline.find("-->");
            if (arrow_pos == std::string::npos) continue;
            
            std::string start_str = trim(timeline.substr(0, arrow_pos));
            std::string end_str = trim(timeline.substr(arrow_pos + 3));
            
            double start_time = parseTimestamp(start_str);
            double end_time = parseTimestamp(end_str);
            
            if (start_time < 0 || end_time < 0) continue;
            // 结束时间早于开始时间：整条拒绝，不写入轨道（不影响其它条）。
            if (end_time < start_time) continue;
            
            // 读取字幕文本（直到空行）
            std::string text;
            std::string text_line;
            while (std::getline(stream, text_line)) {
                text_line = trim(text_line);
                if (text_line.empty()) break;
                
                if (!text.empty()) {
                    text += "\n";
                }
                text += text_line;
            }
            
            if (!text.empty()) {
                SubtitleEvent event;
                event.start_time = start_time;
                event.end_time = end_time;
                event.text = text;
                track.addEvent(event);
            }
        }
    }
    
    return !track.isEmpty();
}

double SrtParser::parseTimestamp(const std::string& timestamp) {
    // 格式: HH:MM:SS,mmm
    int hours = 0, minutes = 0, seconds = 0, milliseconds = 0;
    
    char colon1, colon2;
    char comma_or_dot;
    
    std::istringstream ss(timestamp);
    ss >> hours >> colon1 >> minutes >> colon2 >> seconds >> comma_or_dot >> milliseconds;
    
    if (ss.fail()) {
        return -1.0;
    }

    // 负号前置检测：`-00:00:01` 这种 -00 经 istream 往返会丢符号，必须看原文。
    if (!timestamp.empty() && timestamp[0] == '-') return -1.0;

    // 范围校验：负值 / 分≥60 / 秒≥60 / 毫秒≥1000 一律判解析失败（返回 -1.0，
    // 上层据此跳过该条）。小时不设上限（超长字段由分/秒/毫秒越界拦截）。
    if (hours < 0 || minutes < 0 || seconds < 0 || milliseconds < 0) return -1.0;
    if (minutes >= 60) return -1.0;
    if (seconds >= 60) return -1.0;
    if (milliseconds >= 1000) return -1.0;

    return hours * 3600.0 + minutes * 60.0 + seconds + milliseconds / 1000.0;
}

std::string SrtParser::trim(const std::string& str) {
    size_t start = str.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    
    size_t end = str.find_last_not_of(" \t\r\n");
    return str.substr(start, end - start + 1);
}

}}
