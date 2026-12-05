#ifndef SUBTITLE_EVENT_H
#define SUBTITLE_EVENT_H

#include <string>

namespace jishi { namespace subtitle {

// 单个字幕事件
struct SubtitleEvent {
    double start_time = 0.0;  // 开始时间（秒）
    double end_time = 0.0;    // 结束时间（秒）
    std::string text;         // 字幕文本（支持多行，用 \n 分隔）
    
    // 检查时间点是否在该字幕范围内
    bool contains(double timestamp) const {
        return timestamp >= start_time && timestamp <= end_time;
    }
};

}}

#endif
