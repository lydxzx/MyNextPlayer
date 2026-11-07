#ifndef SUBTITLE_TRACK_H
#define SUBTITLE_TRACK_H

#include "subtitle/subtitle_event.h"
#include <vector>
#include <string>

namespace jishi { namespace subtitle {

// 字幕轨道（包含多个字幕事件）
class SubtitleTrack {
public:
    SubtitleTrack() = default;
    explicit SubtitleTrack(const std::string& name) : name_(name) {}
    
    // 添加字幕事件
    void addEvent(const SubtitleEvent& event);
    
    // 获取指定时间点的字幕（返回 nullptr 表示无字幕）
    const SubtitleEvent* getCurrent(double timestamp) const;
    
    // 清空所有字幕
    void clear();
    
    // 获取字幕数量
    size_t size() const { return events_.size(); }
    
    // 获取轨道名称
    const std::string& getName() const { return name_; }
    void setName(const std::string& name) { name_ = name; }
    
    // 检查是否有字幕
    bool isEmpty() const { return events_.empty(); }

private:
    std::string name_;
    std::vector<SubtitleEvent> events_;
};

}}

#endif
