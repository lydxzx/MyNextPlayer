#include "video/VideoFrameQueue.h"

#include <algorithm>   // ageStats 取中位数
#include <unordered_set>  // heldBytes 去重（MNP_MEM_DIAG 取证）

VideoFrameQueue::VideoFrameQueue(size_t capacity)
    : capacity_(capacity) {
    // 池容量 = 队列上限 + 2（last_video_frame 暂存 + 丢帧余量）
    pool_ = std::make_unique<jishi::core::FramePool>(capacity_ + 2);
}

VideoFrameQueue::~VideoFrameQueue() {
    close();
    clear();
}

void VideoFrameQueue::push(AVFrame* frame) {
    if (!frame) return;
    // 入队时刻在**函数入口**取：这是解码侧把帧交出来的瞬间，驻留延迟的起点
    const auto t_in = std::chrono::steady_clock::now();

    std::unique_lock<std::mutex> lock(mutex_);
    
    // 背压：满则阻塞生产者，直到有空位 / 队列关闭 / 发生 clear（epoch 变化）。
    // 阻塞期间跨越 clear 的帧必须丢弃——它属于 seek/flush 前的旧坐标系。
    const uint64_t epoch0 = epoch_;
    cv_not_full_.wait(lock, [&] {
        return closed_ || epoch_ != epoch0 || queue_.size() < capacity_;
    });
    if (closed_ || epoch_ != epoch0) {
        lock.unlock();
        av_frame_free(&frame);
        return;
    }
    
    // 从池取外壳并 move_ref（所有权转移，无引用计数操作、无数据拷贝）
    AVFrame* pooled = pool_->acquire();
    if (pooled) {
        av_frame_move_ref(pooled, frame);
        queue_.push_back(pooled);
        stamp_.push_back(t_in);     // 与 queue_ 一一对应
    }
    
    // move 后原 frame 为空壳，释放其结构体
    av_frame_free(&frame);
    
    // 通知等待的消费者
    cv_not_empty_.notify_one();
}

AVFrame* VideoFrameQueue::pop(uint64_t* epoch) {
    AVFrame* frame = nullptr;
    double age_ms = -1.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (epoch) *epoch = epoch_;   // 本次 pop 的坐标系（pushFront 守卫用；空返回时写出无害）
        if (queue_.empty()) {
            return nullptr;
        }
        frame = queue_.front();
        queue_.pop_front();
        // 【T4-②】驻留延迟：pop 与"呈现"在同一个渲染圈里，差一个合成耗时；
        // 口径如实写成"解码交帧→渲染取走"，不冒充采集→显示端到端。
        if (!stamp_.empty()) {
            const auto t_in = stamp_.front();
            stamp_.pop_front();
            age_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t_in).count();
        }
    }
    if (age_ms >= 0.0) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++age_n_;
        age_sum_ms_ += age_ms;
        if (age_ms > age_max_ms_) age_max_ms_ = age_ms;
        if (age_samples_.size() < kAgeSamples) age_samples_.push_back(age_ms);
    }
    // 腾出一个空位 → 唤醒可能阻塞在 push 的生产者
    cv_not_full_.notify_one();
    return frame;
}

void VideoFrameQueue::pushFront(AVFrame* frame, uint64_t epoch_at_pop) {
    if (!frame) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // pop 之后发生过 clear()/seek（epoch 变化）或队列已 close：这帧属于
        // 旧坐标系/残帧，直接归还池，绝不压回（seek 后闪一帧残画的来源）
        if (closed_ || epoch_ != epoch_at_pop) {
            pool_->release(frame);
            return;
        }
        queue_.push_front(frame);
        // 原入队时刻已被 pop 计走、无法还原，补"现在"：驻留统计对这帧略
        // 低估（仅在睡眠被打断压回时发生，量级一帧，可接受）
        stamp_.push_front(std::chrono::steady_clock::now());
    }
    cv_not_empty_.notify_one();
}

VideoFrameQueue::AgeStats VideoFrameQueue::ageStats() {
    AgeStats s;
    std::lock_guard<std::mutex> lock(mutex_);
    s.n = age_n_;
    if (s.n == 0) return s;
    s.avg_ms = age_sum_ms_ / static_cast<double>(s.n);
    s.max_ms = age_max_ms_;
    if (!age_samples_.empty()) {
        std::vector<double> v = age_samples_;
        std::sort(v.begin(), v.end());
        s.p50_ms = v[v.size() / 2];
    }
    return s;
}

size_t VideoFrameQueue::poolAllocCalls() { return pool_->allocCalls(); }
size_t VideoFrameQueue::poolReuseHits() { return pool_->reuseHits(); }
size_t VideoFrameQueue::poolSize() { return pool_->poolSize(); }

size_t VideoFrameQueue::heldBytes() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_set<const void*> seen;
    size_t total = 0;
    for (AVFrame* f : queue_) {
        if (!f) continue;
        for (int i = 0; i < AV_NUM_DATA_POINTERS && f->buf[i]; ++i) {
            if (!seen.insert(f->buf[i]->data).second) continue;
            total += (size_t)f->buf[i]->size;
        }
    }
    return total;
}

void VideoFrameQueue::clear() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++epoch_;
        
        while (!queue_.empty()) {
            AVFrame* frame = queue_.front();
            queue_.pop_front();
            if (frame) {
                pool_->release(frame);
            }
        }
        // 【T4-②】时间戳与队列同步清空：留着旧起点会让 seek 之后的第一帧
        // 报出"驻留 = 跨越 seek 的时长"这种荒谬数字
        stamp_.clear();
    }
    
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

void VideoFrameQueue::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        ++epoch_;
    }
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

void VideoFrameQueue::reopen() {
    clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = false;
    }
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

size_t VideoFrameQueue::size() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

AVFrame* VideoFrameQueue::front() {
    std::lock_guard<std::mutex> lock(mutex_);
    
    if (queue_.empty()) {
        return nullptr;
    }
    
    return queue_.front();
}

void VideoFrameQueue::setCapacity(size_t cap) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        capacity_ = cap;
        
        // 如果新容量小于当前大小，丢弃超出部分
        while (queue_.size() > capacity_) {
            AVFrame* oldest = queue_.front();
            queue_.pop_front();
            if (oldest) {
                pool_->release(oldest);
            }
            // stamp_ 与 queue_ 一一对应：丢最旧帧必须同步丢其时间戳，
            // 否则错位后 pop 取到的是更早被丢帧的 t_in，驻留统计从此失真
            //（HW 表面池收紧队列[修改350]必经此路径，错位会持续到下次 clear）
            if (!stamp_.empty()) {
                stamp_.pop_front();
            }
        }
    }
    // 容量变化可能腾出空位 → 唤醒阻塞在 push 的生产者
    cv_not_full_.notify_all();
}

AVFrame* VideoFrameQueue::acquireFrame() {
    return pool_->acquire();
}

void VideoFrameQueue::releaseFrame(AVFrame* frame) {
    pool_->release(frame);
}
