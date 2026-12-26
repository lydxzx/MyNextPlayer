#include "srt_parser.h"
#include <fstream>
#include <sstream>
#include <cctype>
#include <cstdio>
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

bool SrtParser::parseFromString(const std::string& raw_content, SubtitleTrack& track) {
    std::string content = raw_content;
    // UTF-8 BOM 在首个序号行前，必须先剥掉；否则首行不是纯数字，首条字幕丢失。
    if (content.size() >= 3 &&
        (unsigned char)content[0] == 0xEF && (unsigned char)content[1] == 0xBB &&
        (unsigned char)content[2] == 0xBF) {
        content.erase(0, 3);
    }
    std::istringstream stream(content);
    std::string line;

    auto isNumberLine = [](const std::string& s) {
        if (s.empty()) return false;
        for (char c : s) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        }
        return true;
    };
    auto skipBlockTail = [&]() {
        std::string skip;
        while (std::getline(stream, skip)) {
            if (trim(skip).empty()) break;
        }
    };

    while (std::getline(stream, line)) {
        std::string l = trim(line);
        if (l.empty()) continue;

        std::string timeline = l;
        if (l.find("-->") == std::string::npos) {
            // 序号行后必须是时间轴；缺失/非数字行不是新块起点，跳到空行再续。
            if (!isNumberLine(l)) {
                skipBlockTail();
                continue;
            }
            if (!std::getline(stream, timeline)) break;
            timeline = trim(timeline);
            if (timeline.find("-->") == std::string::npos) {
                skipBlockTail();
                continue;
            }
        }

        size_t arrow_pos = timeline.find("-->");
        std::string start_str = trim(timeline.substr(0, arrow_pos));
        std::string end_str = trim(timeline.substr(arrow_pos + 3));
        // 时间码后可带坐标等尾随字段，但时间字段本身必须严格完整。
        size_t end_sp = end_str.find_first_of(" \t");
        if (end_sp != std::string::npos) end_str = end_str.substr(0, end_sp);

        double start_time = parseTimestamp(start_str);
        double end_time = parseTimestamp(end_str);
        if (start_time < 0 || end_time < 0 || end_time < start_time) {
            // 坏块整块跳过直到空行，防止正文中的纯数字行被误当成下一块序号。
            skipBlockTail();
            continue;
        }

        std::string text;
        std::string text_line;
        while (std::getline(stream, text_line)) {
            text_line = trim(text_line);
            if (text_line.empty()) break;
            if (!text.empty()) text += "\n";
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

    return !track.isEmpty();
}

double SrtParser::parseTimestamp(const std::string& timestamp) {
    // 严格格式: HH:MM:SS,mmm 或 HH:MM:SS.mmm；拒绝负号、越界、尾随垃圾。
    if (timestamp.empty() ||
        !std::isdigit(static_cast<unsigned char>(timestamp[0]))) {
        return -1.0;
    }
    long long hours = 0, minutes = 0, seconds = 0, milliseconds = 0;
    char colon1 = 0, colon2 = 0, sep = 0;
    int consumed = 0;
    const int n = sscanf(timestamp.c_str(), "%lld%c%lld%c%lld%c%lld%n",
                         &hours, &colon1, &minutes, &colon2, &seconds, &sep,
                         &milliseconds, &consumed);
    if (n != 7 || consumed != static_cast<int>(timestamp.size())) {
        return -1.0;
    }
    if (colon1 != ':' || colon2 != ':' || (sep != ',' && sep != '.')) {
        return -1.0;
    }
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
