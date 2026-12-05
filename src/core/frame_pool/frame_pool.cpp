#include "frame_pool.h"

namespace jishi { namespace core {

FramePool::FramePool(size_t capacity) : capacity_(capacity) {
    free_list_.reserve(capacity);
}

FramePool::~FramePool() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (AVFrame* f : owned_) {
        if (f) {
            av_frame_free(&f);
        }
    }
    owned_.clear();
    free_list_.clear();
}

AVFrame* FramePool::acquire() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!free_list_.empty()) {
        AVFrame* frame = free_list_.back();
        free_list_.pop_back();
        reuse_hits_.fetch_add(1, std::memory_order_relaxed);
        return frame;
    }
    AVFrame* frame = av_frame_alloc();
    if (frame) {
        owned_.insert(frame);
        alloc_calls_.fetch_add(1, std::memory_order_relaxed);
    }
    return frame;
}

void FramePool::release(AVFrame* frame) {
    if (!frame) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (owned_.count(frame)) {
        av_frame_unref(frame);
        free_list_.push_back(frame);
    } else {
        // 非池帧（如 hw 传输新分配的 CPU 帧）：彻底释放，避免泄漏
        av_frame_free(&frame);
    }
}

size_t FramePool::poolSize() {
    std::lock_guard<std::mutex> lock(mutex_);
    return owned_.size();
}

size_t FramePool::freeCount() {
    std::lock_guard<std::mutex> lock(mutex_);
    return free_list_.size();
}

}} // namespace jishi::core
