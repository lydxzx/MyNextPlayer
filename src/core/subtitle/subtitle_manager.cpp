#include "subtitle_manager.h"

namespace jishi { namespace subtitle {

SubtitleManager::SubtitleManager() {
}

SubtitleManager::~SubtitleManager() {
    clear();
}

bool SubtitleManager::loadSubtitleFile(const std::string& filepath) {
    auto track = std::make_unique<SubtitleTrack>(filepath);
    
    if (SrtParser::parseFromFile(filepath, *track)) {
        tracks_.push_back(std::move(track));
        
        // 如果是第一个字幕轨道，自动选中
        if (current_track_index_ == -1) {
            current_track_index_ = static_cast<int>(tracks_.size()) - 1;
        }
        
        return true;
    }
    
    return false;
}

const SubtitleEvent* SubtitleManager::getCurrentSubtitle(double timestamp) const {
    if (!show_ || current_track_index_ < 0 || current_track_index_ >= static_cast<int>(tracks_.size())) {
        return nullptr;
    }
    
    return tracks_[current_track_index_]->getCurrent(timestamp);
}

void SubtitleManager::switchTrack(int track_index) {
    if (track_index == -1) {
        // 关闭字幕
        current_track_index_ = -1;
    } else if (track_index >= 0 && track_index < static_cast<int>(tracks_.size())) {
        current_track_index_ = track_index;
    }
}

void SubtitleManager::clear() {
    tracks_.clear();
    current_track_index_ = -1;
}

}}
