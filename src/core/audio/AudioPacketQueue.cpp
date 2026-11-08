#include "AudioPacketQueue.h"
#include "util/log.h"

namespace jishi { namespace audio {

AudioPacketQueue::AudioPacketQueue(size_t max_size) : max_size_(max_size) {
}

AudioPacketQueue::~AudioPacketQueue() {
    clear();
}

void AudioPacketQueue::push(AVPacket* pkt) {
    // 兼容旧调用：不等待；满时由 pushBlocking 的 0ms 超时分支可见地丢最旧包
    pushBlocking(pkt, nullptr, 0);
}

bool AudioPacketQueue::pushBlocking(AVPacket* pkt,
                                    const std::function<bool()>& abort,
                                    int timeout_ms) {
    if (!pkt) return false;
    std::unique_lock<std::mutex> lock(mutex_);
    bool dropped_oldest = false;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (!closed_ && queue_.size() >= max_size_) {
        if (abort && abort()) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // 安全阀：消费端停摆超过 timeout_ms，不能让 demux 永久互锁。
            // 丢弃最旧包但**必须说出来**（旧实现静默丢，等于内容缺口无从解释）。
            AVPacket* oldest = queue_.front();
            queue_.pop();
            if (oldest) av_packet_free(&oldest);
            overflow_drops_.fetch_add(1, std::memory_order_relaxed);
            dropped_oldest = true;
            break;
        }
        // 【2026-11-05 seek 取证】10ms 轮询让"队列满时投递的 seek 请求"平均
        // 白等 5ms（实测 req->consume p50 20ms）。这里只影响满队列时的等待
        // 粒度，不改变背压语义（abort 谓词/安全阀/超时都原样）。
        cv_not_full_.wait_for(lock, std::chrono::milliseconds(10));
    }
    if (closed_) {
        return false;
    }
    AVPacket* cloned = av_packet_alloc();
    if (!cloned) return false;
    if (av_packet_ref(cloned, pkt) < 0) {
        av_packet_free(&cloned);
        return false;
    }
    queue_.push(cloned);
    cv_not_empty_.notify_one();

    // 取证放在解锁之后：旧实现在持锁段里 std::cerr 写盘，拉长了 demux 的
    // 持锁时间。连续溢出按 30s 摘要，禁止逐包刷屏。
    if (dropped_oldest) {
        static long long s_reported = 0;
        static std::chrono::steady_clock::time_point s_next_log{};
        const long long dropped_total =
            overflow_drops_.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        if (s_reported == 0 || now >= s_next_log) {
            lock.unlock();   // 先解锁再写日志：取证不许拉长背压锁的持有时间
            MNP_LOGW_ERR("Audio",
                         "audio.queue.overflow max=%lld waited_ms=%d "
                         "dropped_total=%lld suppressed=%lld",
                         (long long)max_size_, timeout_ms, dropped_total,
                         dropped_total - s_reported -
                             (s_reported == 0 ? 0 : 1));
            s_reported = dropped_total;
            s_next_log = now + std::chrono::seconds(30);
        } else {
            lock.unlock();
        }
    }
    return true;
}

bool AudioPacketQueue::pop(AVPacket* pkt, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    
    // 等待直到有数据或超时
    if (queue_.empty()) {
        if (timeout_ms > 0) {
            cv_not_empty_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] {
                return !queue_.empty() || closed_;
            });
        }
        
        if (queue_.empty()) {
            return false;  // 超时或已关闭
        }
    }
    
    AVPacket* front_pkt = queue_.front();
    queue_.pop();
    
    // 移动数据包内容
    av_packet_move_ref(pkt, front_pkt);
    av_packet_free(&front_pkt);
    cv_not_full_.notify_one();
    return true;
}

void AudioPacketQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    
    while (!queue_.empty()) {
        AVPacket* pkt = queue_.front();
        queue_.pop();
        if (pkt) {
            av_packet_free(&pkt);
        }
    }
    
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

size_t AudioPacketQueue::size() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void AudioPacketQueue::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

void AudioPacketQueue::reopen() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!queue_.empty()) {
            AVPacket* p = queue_.front();
            queue_.pop();
            av_packet_free(&p);
        }
        closed_ = false;
    }
    cv_not_empty_.notify_all();
    cv_not_full_.notify_all();
}

}} // namespace jishi::audio
