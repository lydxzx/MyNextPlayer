#include "subtitle/subtitle_track.h"
#include <algorithm>

namespace jishi { namespace subtitle {

void SubtitleTrack::addEvent(const SubtitleEvent& event) {
    events_.push_back(event);
}

const SubtitleEvent* SubtitleTrack::getCurrent(double timestamp) const {
    // 线性搜索（字幕数量通常不多，性能可接受）
    for (const auto& event : events_) {
        if (event.contains(timestamp)) {
            return &event;
        }
    }
    return nullptr;
}

void SubtitleTrack::clear() {
    events_.clear();
}

}}
