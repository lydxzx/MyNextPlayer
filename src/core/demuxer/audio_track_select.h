#ifndef JISHI_DEMUXER_AUDIO_TRACK_SELECT_H
#define JISHI_DEMUXER_AUDIO_TRACK_SELECT_H

// 多音轨自动选择（纯逻辑，可单测），规格见 demuxer.cpp open()：
//   优先级：系统语言匹配（多条命中取第一条） > 容器 AV_DISPOSITION_DEFAULT 标记 > 第一条音轨。
//
// 旧实现以「选中的流索引 == first_audio」判断"无语言匹配"，语言命中的恰好是首条时
// 仍会命中回退分支被 DEFAULT 轨顶掉（优先级倒挂）。这里用显式命中位 lang_match，
// 不再用位置猜"有没有命中"。

#include <cstddef>
#include <vector>

namespace jishi {
namespace media {

// stream_indices：全部音轨的 AVStream 索引（按容器顺序）
// lang_match    ：与 stream_indices 对齐的语言命中位（越界视为未命中）
// default_pos   ：AV_DISPOSITION_DEFAULT 轨在 stream_indices 中的下标，-1=无
inline int selectAudioTrackIndex(const std::vector<int>& stream_indices,
                                 const std::vector<bool>& lang_match,
                                 int default_pos) {
    if (stream_indices.empty()) return -1;
    for (size_t i = 0; i < stream_indices.size(); ++i) {
        if (i < lang_match.size() && lang_match[i]) return stream_indices[i];
    }
    if (default_pos >= 0 && static_cast<size_t>(default_pos) < stream_indices.size()) {
        return stream_indices[static_cast<size_t>(default_pos)];
    }
    return stream_indices[0];
}

}  // namespace media
}  // namespace jishi

#endif  // JISHI_DEMUXER_AUDIO_TRACK_SELECT_H