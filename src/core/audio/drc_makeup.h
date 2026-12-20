#ifndef JISHI_AUDIO_DRC_MAKEUP_H
#define JISHI_AUDIO_DRC_MAKEUP_H

// 动态压缩器自动补偿增益（makeup）纯逻辑，规格见 include/audio/DynamicsCompressor.h：
//   - makeup：阈值相关自动补偿（threshold 越低补得越多），上限 +12dB
// 经验公式：makeup = |threshold| * (1 - 1/ratio) * 0.5（被压掉的电平补回一半），
// 钳到 [0, +12] dB；ratio=1 不压缩也就不补偿。阈值/比率先与 setParams 同样钳位。

#include <algorithm>
#include <cmath>

namespace jishi {
namespace audio {

inline float drcAutoMakeupDb(float threshold_db, float ratio) {
    const float t = std::min(-0.5f, std::max(-60.f, threshold_db));
    const float r = std::min(20.f, std::max(1.f, ratio));
    const float m = std::fabs(t) * (1.f - 1.f / r) * 0.5f;
    if (!(m > 0.f)) return 0.f;  // ratio=1 时不补偿
    return std::min(12.f, m);
}

}  // namespace audio
}  // namespace jishi

#endif  // JISHI_AUDIO_DRC_MAKEUP_H