#ifndef AUDIO_GATE_STATE_H
#define AUDIO_GATE_STATE_H

#include <atomic>
#include <cstdint>

extern "C" {
#include <libavutil/avutil.h>
}

namespace jishi {
namespace pipeline {

struct AudioGateState {
    std::atomic<double> first_pts{AV_NOPTS_VALUE};
    std::atomic<uint64_t> landing_gen{0};
    std::atomic<long long> first_audio_ms{0};
    std::atomic<bool> present_pending{false};
    std::atomic<long long> pending_since_ms{0};
    std::atomic<int64_t> presenting_frame_pts{AV_NOPTS_VALUE};
    std::atomic<long long> delay_since_ms{0};
    std::atomic<long long> arm_ms{0};
    std::atomic<long long> armed_since_ms{0};
};

}  // namespace pipeline
}  // namespace jishi

#endif
