#ifndef SUBTITLE_MANAGER_H
#define SUBTITLE_MANAGER_H

#include "subtitle/subtitle_track.h"
#include "core/subtitle/srt_parser.h"
#include <vector>
#include <memory>
#include <string>

namespace jishi { namespace subtitle {

// 字幕管理器（管理多个字幕轨道）
class SubtitleManager {
public:
    SubtitleManager();
    ~SubtitleManager();
    
    // 加载外部字幕文件（SRT 格式）
    bool loadSubtitleFile(const std::string& filepath);
    
    // 获取当前时间点的字幕文本（返回 nullptr 表示无字幕）
    const SubtitleEvent* getCurrentSubtitle(double timestamp) const;
    
    // 切换字幕轨道（-1 表示关闭字幕）
    void switchTrack(int track_index);
    
    // 显示/隐藏字幕
    void setShow(bool show) { show_ = show; }
    bool isShow() const { return show_; }
    
    // 获取当前轨道索引
    int getCurrentTrackIndex() const { return current_track_index_; }
    
    // 获取轨道数量
    size_t getTrackCount() const { return tracks_.size(); }
    
    // 清空所有字幕
    void clear();

private:
    std::vector<std::unique_ptr<SubtitleTrack>> tracks_;
    int current_track_index_ = -1;  // -1 表示无字幕
    bool show_ = true;
};

}}

#endif
