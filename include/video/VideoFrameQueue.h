#ifndef VIDEO_FRAME_QUEUE_H
#define VIDEO_FRAME_QUEUE_H

#include <deque>
#include <vector>
#include <chrono>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <cstdint>

#include "core/frame_pool/frame_pool.h"

extern "C" {
    #include <libavutil/frame.h>
}

class VideoFrameQueue {
public:
    VideoFrameQueue(size_t capacity = 30);
    ~VideoFrameQueue();

    /**
     * 推送帧到队列。队列满时阻塞生产者直到有空位（背压）。
     * 内部经 FramePool 复用 AVFrame 外壳（move_ref，零数据拷贝）
     *
     * 阻塞而非丢帧：旧实现满时丢最旧帧，扔掉的正是消费者即将显示的帧——
     * 渲染端按音频时钟等待期间生产者持续覆盖队头，每圈都取到超前约一个
     * 队列深度的帧，diff 永不收敛（实测 4K 锁死 ~3fps）。
     * close() 或阻塞期间发生 clear()（seek/flush）时丢弃该帧并立即返回。
     */
    void push(AVFrame* frame);
    
    /**
     * 从队列取出帧。如果队列为空返回 nullptr。
     * epoch（可空出参）：本次 pop 时刻队列的坐标系编号。若该帧随后要被
     * pushFront() 压回（睡眠被输入事件打断），用它在 pushFront 里守卫
     * "pop 之后发生过 clear()/seek（epoch 已变化）"——旧坐标系的帧
     * 不能进新队列。
     */
    AVFrame* pop(uint64_t* epoch = nullptr);

    /**
     * 【复检·输入延迟】把刚 pop 出的帧压回队首（睡眠被事件打断时用：
     * 帧未到期、也绝不许丢，交还队列下一圈重判）。
     * epoch_at_pop = pop 当时拿到的 epoch：与当前不一致（期间发生过
     * clear/seek）或队列已 close ⇒ 帧属旧坐标系/残帧，直接归还池、不压回
     * （否则 seek 后会闪一帧残画）。可能瞬时越过 capacity_ 一帧（pop 与
     * 压回之间生产者又入队），背压谓词 size()<capacity_ 会自行节流，无碍。
     */
    void pushFront(AVFrame* frame, uint64_t epoch_at_pop);
    
    /**
     * 获取队列前端的帧（不移除）
     */
    AVFrame* front();
    
    /**
     * 清空队列，唤醒所有等待的线程（含阻塞在 push 的生产者）。
     * 递增 epoch：阻塞跨越本次 clear 的 push 会丢弃其帧，避免把
     * seek/flush 前的旧帧塞进清空后的队列。
     */
    void clear();

    /**
     * 关闭队列：此后 push 立即丢帧返回，唤醒全部等待者。
     * 用于退出路径，防止 demux 线程阻塞在 push 上导致 join 挂死。
     */
    void close();

    // 【修改343】换源复用：清空并解除 close（仅在线程全部 join 后调用）
    void reopen();

    bool isClosed() const { return closed_; }
    
    /**
     * 获取队列大小
     */
    size_t size();

    /**
     * 获取队列容量（P2.3 动态调优后可能小于构造值）
     */
    // 【修改419】capacity_ 是单标量快照：push/pop 的背压谓词在 mutex_ 内读，
    // 但本访问器是 const 且不持锁；setCapacity 可在渲染线程调容量时并发写。
    // 单字标量用 atomic（relaxed）即可，不必为它给整个队列再加一把锁。
    size_t capacity() const { return capacity_.load(std::memory_order_relaxed); }
    
    /**
     * 设置队列容量
     */
    void setCapacity(size_t cap);
    
    /**
     * 从关联的 FramePool 获取一个空 AVFrame 外壳（供消费者保存 last_frame 等）
     */
    AVFrame* acquireFrame();

    /**
     * 【T4-② 判据用】管线驻留延迟：同一帧从 push（解码侧交出来）到 pop（渲染端取走）
     * 之间的墙钟毫秒。这是 VOD 上唯一可证的"延迟"口径——没有外部时钟，采集→显示
     * 的端到端只能靠直播源测；蓝图 4.1 那句"端到端 <50ms"此前**没有任何延迟量**。
     * p50 由样本排序取中位（样本上限 kAgeSamples）。
     */
    struct AgeStats {
        size_t n = 0;
        double avg_ms = 0.0;
        double p50_ms = 0.0;
        double max_ms = 0.0;
    };
    AgeStats ageStats();

    /** 【T4-③/#41 判据用】AVFrame 外壳池的自报（证"每帧 0 次 alloc"这句话） */
    size_t poolAllocCalls();
    size_t poolReuseHits();
    size_t poolSize();

    /**
     * 【MEM 取证·MNP_MEM_DIAG】队列内帧的像素缓冲总字节：按 AVBufferRef->data
     * 去重（同一池 buffer 被前后两帧共享时只计一次）。用于把"输出帧队列占多少
     * RSS"直接打印出来，不靠外部进程 RSS 差值反推。
     */
    size_t heldBytes();
    
    /**
     * 归还帧：池帧回收复用，非池帧彻底释放。
     * 消费者用此替代 av_frame_free，消除每帧结构体分配。
     */
    void releaseFrame(AVFrame* frame);
    
private:
    std::deque<AVFrame*> queue_;
    // 与 queue_ 一一对应的入队时刻（只多存时间戳，不碰帧数据）
    std::deque<std::chrono::steady_clock::time_point> stamp_;
    std::vector<double> age_samples_;   // 驻留延迟样本（上限 kAgeSamples）
    static const size_t kAgeSamples = 4000;
    double age_sum_ms_ = 0.0;
    size_t age_n_ = 0;
    double age_max_ms_ = 0.0;
    std::mutex mutex_;
    std::condition_variable cv_not_empty_;
    std::condition_variable cv_not_full_;
    std::atomic<size_t> capacity_;
    bool closed_ = false;
    uint64_t epoch_ = 0;
    std::unique_ptr<jishi::core::FramePool> pool_;
};

#endif
