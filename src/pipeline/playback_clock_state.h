#ifndef PLAYBACK_CLOCK_STATE_H
#define PLAYBACK_CLOCK_STATE_H

#include <atomic>

namespace jishi {
namespace pipeline {

struct PlaybackClockState {
    mutable std::atomic<double> last_rel{-1.0};
    mutable std::atomic<long long> last_ms{0};
    mutable std::atomic<bool> stalled{false};
    mutable std::atomic<bool> guard_off{false};
};

}  // namespace pipeline
}  // namespace jishi

#endif
