#ifndef DEFERRED_FALLBACK_PACKET_H
#define DEFERRED_FALLBACK_PACKET_H

extern "C" {
#include <libavcodec/packet.h>
}

namespace jishi { namespace core {

class DeferredFallbackPacket {
public:
    DeferredFallbackPacket() = default;
    DeferredFallbackPacket(const DeferredFallbackPacket&) = delete;
    DeferredFallbackPacket& operator=(const DeferredFallbackPacket&) = delete;

    ~DeferredFallbackPacket() { reset(); }

    bool stash(AVPacket* packet) {
        if (!packet || packet_) return false;
        AVPacket* copy = av_packet_alloc();
        if (!copy || av_packet_ref(copy, packet) < 0) {
            av_packet_free(&copy);
            return false;
        }
        packet_ = copy;
        return true;
    }

    AVPacket* release() {
        AVPacket* packet = packet_;
        packet_ = nullptr;
        return packet;
    }

    void reset() {
        if (packet_) av_packet_free(&packet_);
    }

    bool empty() const { return packet_ == nullptr; }

private:
    AVPacket* packet_ = nullptr;
};

}} // namespace jishi::core

#endif
