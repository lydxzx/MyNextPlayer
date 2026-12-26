#include "srt_parser.h"
#include "util/utf8_file.h"
#include <fstream>
#include <sstream>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <vector>

namespace jishi { namespace subtitle {

bool SrtParser::parseFromFile(const std::string& filepath, SubtitleTrack& track) {
    std::ifstream file = jishi::util::openIfstreamUtf8(filepath, std::ios::in | std::ios::binary);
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

    auto isNumberLine = [](const std::string& s) {
        if (s.empty()) return false;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
        }
        return true;
    };

    // 按空行切块解析（SRT 块边界以空行为准）：
    // 每块独立判定序号行（可选）/时间轴行/正文；坏块只丢本块，绝不跨空行吞掉下一块，
    // 也不存在“序号行后紧跟空行导致后续合法块被跳过循环吞掉”的问题。
    std::vector<std::string> block;
    block.reserve(8);
    auto flushBlock = [&]() {
        if (block.empty()) return;
        std::vector<std::string> lines;
        lines.reserve(block.size());
        for (const auto& b : block) {
            if (!trim(b).empty()) lines.push_back(b);
        }
        block.clear();
        if (lines.empty()) return;

        size_t tc_idx = 0;
        if (isNumberLine(trim(lines[0]))) {
            if (lines.size() < 2) return;
            tc_idx = 1;
        }
        const std::string timeline = trim(lines[tc_idx]);
        const size_t arrow_pos = timeline.find("-->");
        if (arrow_pos == std::string::npos) return;

        const std::string start_str = trim(timeline.substr(0, arrow_pos));
        std::string end_str = trim(timeline.substr(arrow_pos + 3));
        // 时间轴允许空白分隔的显示坐标；黏连在数字后的垃圾由严格时间解析拒绝。
        const size_t end_sp = end_str.find_first_of(" \t");
        if (end_sp != std::string::npos) end_str = end_str.substr(0, end_sp);

        const double start_time = parseTimestamp(start_str);
        const double end_time = parseTimestamp(end_str);
        if (start_time < 0 || end_time < 0 || end_time < start_time) return;

        std::string text;
        for (size_t i = tc_idx + 1; i < lines.size(); ++i) {
            const std::string text_line = trim(lines[i]);
            if (text_line.empty()) continue;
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
    };

    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        if (trim(line).empty()) flushBlock();
        else block.push_back(line);
    }
    flushBlock();
    return !track.isEmpty();
}

double SrtParser::parseTimestamp(const std::string& timestamp) {
    // 严格 ASCII 数字段：HH:MM:SS,mmm（毫秒允许 1~3 位并按位补齐到毫秒）。
    // 拒绝 +/- 号、内部空格（如 00:+1:02、00:00:01, 500）、尾随垃圾与超宽字段，
    // 不用 sscanf %lld（会吞前导空白和 + 号且溢出属于 UB）。
    const std::string t = trim(timestamp);
    if (t.empty() || t[0] < '0' || t[0] > '9') return -1.0;

    size_t p = 0;
    auto readDigits = [&](size_t min_d, size_t max_d, long long* out,
                          int* n_read) -> bool {
        const size_t start = p;
        long long v = 0;
        while (p < t.size() && t[p] >= '0' && t[p] <= '9') {
            if (p - start >= max_d) return false;   // 位数超上限直接拒绝
            v = v * 10 + (t[p] - '0');
            ++p;
        }
        const int n = static_cast<int>(p - start);
        if (n < min_d || n > max_d) return false;
        *out = v;
        if (n_read) *n_read = n;
        return true;
    };
    auto eatChar = [&](char c) -> bool {
        if (p >= t.size() || t[p] != c) return false;
        ++p;
        return true;
    };

    long long h = 0, m = 0, s = 0, ms = 0;
    int ms_digits = 0;
    if (!readDigits(1, 6, &h, nullptr) || !eatChar(':')) return -1.0;
    if (!readDigits(2, 2, &m, nullptr) || !eatChar(':')) return -1.0;
    if (!readDigits(2, 2, &s, nullptr)) return -1.0;
    if (p >= t.size() || (t[p] != ',' && t[p] != '.')) return -1.0;
    ++p;
    if (!readDigits(1, 3, &ms, &ms_digits) || p != t.size()) return -1.0;
    if (m < 0 || m >= 60 || s < 0 || s >= 60 || ms < 0 || ms >= 1000) return -1.0;

    if (ms_digits == 1) ms *= 100;        // ,5   -> 500ms
    else if (ms_digits == 2) ms *= 10;    // ,50  -> 500ms
    return static_cast<double>(h) * 3600.0 + static_cast<double>(m) * 60.0 +
           static_cast<double>(s) + static_cast<double>(ms) / 1000.0;
}

std::string SrtParser::trim(const std::string& str) {
    size_t start = str.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    
    size_t end = str.find_last_not_of(" \t\r\n");
    return str.substr(start, end - start + 1);
}

}}
