#ifndef AUDIO_PACKET_QUEUE_H
#define AUDIO_PACKET_QUEUE_H

#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <chrono>

extern "C" {
    #include <libavcodec/avcodec.h>
}

namespace jishi { namespace audio {

/**
 * 音频包队列 - 用于 demux 线程和音频解码线程之间的通信
 * 线程安全，有容量上限防止内存泄漏
 */
class AudioPacketQueue {
public:
    AudioPacketQueue(size_t max_size = 50);
    ~AudioPacketQueue();
    
    // 推入音频包（会复制数据）
    void push(AVPacket* pkt);
    // 【复审修复】背压推入：队列满时等待消费（abort 为真立即放弃）。
    // 超时仍满 ⇒ 可见地丢最旧包（消费端停摆时的安全阀，不再静默丢）。
    // 返回 false = 未入队（已放弃/关闭/分配失败），调用方照常 unref 原包。
    bool pushBlocking(AVPacket* pkt, const std::function<bool()>& abort,
                      int timeout_ms = 2000);
    
    // 弹出音频包（阻塞等待直到有数据或超时）
    // 返回 true 表示成功获取包，false 表示超时或队列已关闭
    bool pop(AVPacket* pkt, int timeout_ms = 100);
    
    // 清空队列
    void clear();
    
    // 获取队列大小
    size_t size();
    
    // 关闭队列（通知等待的消费者）
    void close();

    // 换源复用：清空并解除 close（仅在线程全部 join 后调用）
    void reopen();
    
    // 是否已关闭
    bool isClosed() const { return closed_; }

    // 【回归】安全阀触发次数：消费端停摆导致"丢最旧包"的累计计数。
    // 正常播放（含暂停/seek 循环）必须保持 0；测试用它做硬判据。
    uint64_t overflowDrops() const {
        return overflow_drops_.load(std::memory_order_relaxed);
    }

private:
    std::queue<AVPacket*> queue_;
    std::mutex mutex_;
    std::condition_variable cv_not_empty_;
    std::condition_variable cv_not_full_;
    size_t max_size_;
    std::atomic<bool> closed_{false};
    std::atomic<uint64_t> overflow_drops_{0};   // 【回归】安全阀丢包计数
    // 本实例限流状态（受 mutex_ 保护，禁止函数级 static 跨实例共享导致竞争与串扰）
    long long reported_drops_ = 0;
    std::chrono::steady_clock::time_point next_overflow_log_{};
};

}} // namespace jishi::audio

#endif // AUDIO_PACKET_QUEUE_H
