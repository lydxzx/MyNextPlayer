#ifndef FRAME_POOL_H
#define FRAME_POOL_H

#include <vector>
#include <unordered_set>
#include <mutex>
#include <atomic>

extern "C" {
#include <libavutil/frame.h>
}

namespace jishi { namespace core {

/**
 * AVFrame 结构体对象池（Phase 1.1 资源瘦身）
 *
 * 复用 AVFrame 外壳，消除渲染循环中每帧 av_frame_alloc/av_frame_free churn。
 * 数据缓冲不做二次管理：release 时 av_frame_unref 将缓冲归还 FFmpeg 内部
 * buffer 池（get_buffer2 池化），外壳结构回到本池复用。
 *
 * release() 对非池帧（如 hw→CPU 传输新分配的帧）自动执行 av_frame_free，
 * 调用方无需区分帧归属，不会引入 double-free。
 *
 * 线程安全：demux/解码线程（acquire→push）与渲染线程（pop→release）并发使用。
 */
class FramePool {
public:
    explicit FramePool(size_t capacity = 48);
    ~FramePool();

    FramePool(const FramePool&) = delete;
    FramePool& operator=(const FramePool&) = delete;

    /** 获取一个未引用的空 AVFrame 外壳（池空时新分配并纳入管理） */
    AVFrame* acquire();

    /** 归还帧：池帧 unref 后回空闲列表；非池帧直接 av_frame_free */
    void release(AVFrame* frame);

    /** 已创建的池帧总数（含在用） */
    size_t poolSize();

    /** 当前可复用的空闲帧数 */
    size_t freeCount();

    /**
     * 【T4-③/#41 判据用】自报计数：Phase 1.1 那句"消除每帧 alloc/ref/free"此前
     * 没有任何计数器可证。alloc_calls 是**真的调过 av_frame_alloc 的次数**，
     * reuse_hits 是从空闲表拿的次数。判据不看"有没有分配"这种布尔，而是看
     * alloc_calls 与呈现帧数的比值：稳定态应当是"壳数≈容量、与帧数无关"。
     */
    size_t allocCalls() const { return alloc_calls_.load(std::memory_order_relaxed); }
    size_t reuseHits() const { return reuse_hits_.load(std::memory_order_relaxed); }

private:
    std::vector<AVFrame*> free_list_;
    std::unordered_set<AVFrame*> owned_;
    std::mutex mutex_;
    size_t capacity_;
    // atomic（而不是受 mutex_ 保护的普通量）：自报行可能从另一线程读，
    // 而计数只在锁内自增——这样读侧不需要锁也不会是 data race。
    std::atomic<size_t> alloc_calls_{0};
    std::atomic<size_t> reuse_hits_{0};
};

}} // namespace jishi::core

#endif // FRAME_POOL_H
