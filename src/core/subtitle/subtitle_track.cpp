#include "subtitle/subtitle_track.h"

#include <algorithm>

namespace jishi { namespace subtitle {

void SubtitleTrack::addEvent(const SubtitleEvent& event) {
    // 常见场景按时间顺序追加：尾插 O(1)；乱序时二分定位插入点保持稳定有序。
    if (events_.empty() || events_.back().start_time <= event.start_time) {
        events_.push_back(event);
        return;
    }
    auto pos = std::upper_bound(
        events_.begin(), events_.end(), event.start_time,
        [](double ts, const SubtitleEvent& e) { return ts < e.start_time; });
    events_.insert(pos, event);
}

const SubtitleEvent* SubtitleTrack::getCurrent(double timestamp) const {
    // 二分上界找到所有 start_time <= timestamp 的候选区间，再取第一条仍在显示区间的；
    // 相比全量线性扫描，无命中且事件间隔稀疏时可提前排除后半段（尾部开始晚的必不含）。
    if (events_.empty()) return nullptr;
    const auto upper = std::upper_bound(
        events_.begin(), events_.end(), timestamp,
        [](double ts, const SubtitleEvent& e) { return ts < e.start_time; });
    for (auto it = events_.begin(); it != upper; ++it) {
        if (it->contains(timestamp)) return &(*it);
    }
    return nullptr;
}

std::vector<SubtitleEvent> SubtitleTrack::getEventsAt(double timestamp) const {
    std::vector<SubtitleEvent> out;
    if (events_.empty()) return out;
    const auto upper = std::upper_bound(
        events_.begin(), events_.end(), timestamp,
        [](double ts, const SubtitleEvent& e) { return ts < e.start_time; });
    for (auto it = events_.begin(); it != upper; ++it) {
        if (it->contains(timestamp)) out.push_back(*it);
    }
    return out;
}

void SubtitleTrack::clear() {
    events_.clear();
}

}}
