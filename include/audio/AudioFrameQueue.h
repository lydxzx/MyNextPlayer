#ifndef AUDIO_FRAME_QUEUE_H
#define AUDIO_FRAME_QUEUE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

extern "C" {
#include <libavutil/frame.h>
}

/**
 * 音频零拷贝环形缓冲
 *
 * SPSC 定长环形缓冲：音频解码线程写 / SDL 回调线程读。
 * - 热路径 pop() 无锁、零分配；push() 只与低频 clear()/dropBefore() 串行化元数据，
 *   消除 clear 落在 final check 与 push 之间时旧 PCM 漏入新纪代的窗口
 * - 容量为字节数（向上取整到 2 的幂），默认 1MiB ≈ 5.5s @48kHz 立体声 S16
 *   （5.1 声道只有 ≈1.8s —— 门控/设备停顿超过它就会触顶）
 * - pushBlocking() 是解码线程用的背压入口：满时等待消费，**绝不丢 PCM**
 *   （丢一帧 = 内容空洞；时钟只算已交付字节，音画会永久错位）。
 *   push() 的"满则丢弃"语义保留给单测/非播放路径
 * - clear() 可从任意线程调用（seek/flush/stop）：仅递增世代计数；pop()
 *   拷贝前后校验世代，期间发生 clear 则作废本次数据（返回 0 = 静音）并
 *   把 read_pos 抬到 clear_mark_（只抬不降；不清到 write_pos，以免跳过
 *   dropBefore 保留的后缀或 clear 后新写入的 PCM）。read_pos 全程仅由消费
 *   线程写、单调前进，结构上不可能回退重读已清数据（旧 CAS 前移方案存在
 *   回退竞态，已弃用）
 *
 * 线程模型（严格 SPSC + 低频 clear）：
 * - push()/pushBlocking(): 仅音频解码线程（AudioDecodeLoop → AudioDecoder::decode）
 * - pop():   仅 SDL 音频回调线程（AudioOutput::audioCallback）
 * - clear(): 主渲染线程（seek/flush/stop 路径）
 */
class AudioFrameQueue {
public:
    explicit AudioFrameQueue(size_t capacity_bytes = 1u << 20);
    ~AudioFrameQueue();

    AudioFrameQueue(const AudioFrameQueue&) = delete;
    AudioFrameQueue& operator=(const AudioFrameQueue&) = delete;

    /**
     * 生产者：推送原始 PCM 数据
     * @param pts 本块首个样本的媒体 PTS（秒）；AV_NOPTS_VALUE=未知。
     *            仅用于 dropBefore() 的精确定位，不参与播放路径
     * @return true=已入队；false=参数无效 / 单块超过容量 / 队列已满（丢弃新数据）
     */
    bool push(const uint8_t* data, int size, double pts = AV_NOPTS_VALUE);

    /**
     * 生产者背压版：队列放不下时每 5ms 重试，直到消费者腾出空间。
     * abort 返回 true（退出/seek/flush）或等待期间发生 clear()（本块属旧位置）
     * 时放弃本块并返回 false —— 调用方不要再补推这块旧数据。
     * 只在解码线程调用；消费侧 pop() 仍绝不阻塞。
     */
    bool pushBlocking(const uint8_t* data, int bytes,
                      const std::function<bool()>& abort,
                      double pts = AV_NOPTS_VALUE);

    /**
     * 消费者：取出数据填充到 SDL 音频缓冲区（绝不阻塞、绝不等待）
     * @return 实际拷贝的字节数（0=暂时无数据/期间发生 clear，调用方填静音）
     */
    int pop(uint8_t* buffer, int buffer_size);

    /** 清空队列（任意线程可调用；丢弃由消费者在下次 pop 时惰性完成） */
    void clear();

    /**
     * 只丢弃 PTS < target_pts 的旧块，保留其后已入队的 PCM。
     * 整队 clear() 会把"落点之后、已解出"的音频一起丢掉，而解码器不会回退
     * ⇒ 重建后的首帧已经跑到落点后 0.2~0.7s，起播自然偏晚（stale gate 恢复
     * 路径实测 anchor 比落点晚 0.72s、起播晚 0.456s）。
     * 复用 clear 的惰性丢弃机制：只把 mark 指到首个保留块的起点并递增世代，
     * 消费线程在下次 pop 时跳过前缀，后缀不受影响。
     * @param first_kept_pts 成功时写入首个保留块的 PTS（秒）
     * @return true=队列中存在落点之后、尚可播的音频；false=没有可保留的音频
     *         （调用方按原语义整队 clear）
     */
    bool dropBefore(double target_pts, double* first_kept_pts);

    /** 当前可读字节数（物理水位 write-read；clear 后由消费线程惰性更新） */
    size_t size() const;

    /**
     * 逻辑可读字节：与 size() 相同口径但扣掉 clear()/dropBefore() 已丢弃的
     * 前缀（horizon = max(read_pos, clear_mark)）。预取/欠载判据必须用它，
     * 否则"清队后、设备尚未 pop"的窗口会把旧 PCM 误当成可读数据。
     */
    size_t logicalSize() const {
        return static_cast<size_t>(usedBytes());
    }

    /** clear() 调用次数（世代计数，诊断/测试用于检测流断裂） */
    uint64_t clearGeneration() const {
        return clear_gen_.load(std::memory_order_acquire);
    }

    /** 环形缓冲容量（字节，2 的幂） */
    size_t capacity() const { return capacity_; }

    /**
     * 【长按让位】pushBlocking 正在背压等待（解码线程被 PCM 水位顶住）。
     * demux 在音频门控挂起期据此丢音频包让位给视频：门控期设备不消费，
     * 解码线程顶住后音频包队列 50 深填满，demux 每包阻塞 2s，夹在音频包
     * 之间的视频包被拖着走（实测物理键盘长按松手后 video_no_data 2s、
     * 画面等钟 5s）。按水位判断不可靠——块大小不定，水位未到 75% 也可能
     * 因下一块放不下而背压。
     */
    bool pushWaiting() const {
        return push_waiting_.load(std::memory_order_acquire);
    }

 /** 【音频时钟诊断】push 时队列满而丢弃的字节总数（音画失步定界用） */
    uint64_t droppedBytes() const {
        return dropped_bytes_.load(std::memory_order_relaxed);
    }

 /** 【音频时钟诊断】当前可读字节（= write_pos - read_pos） */
    size_t queuedBytes() const { return size(); }

private:
    uint8_t* buffer_;
    size_t capacity_;  // 2 的幂
    size_t mask_;      // capacity_ - 1

    // 单调递增字节偏移（不回绕取模，用掩码索引，彻底消除回绕竞态）
    std::atomic<uint64_t> write_pos_{0};  // 仅生产者前进
    std::atomic<uint64_t> read_pos_{0};   // 仅消费者前进（单调，clear 惰性丢弃）

    std::atomic<uint64_t> clear_gen_{0};  // clear()/dropBefore() 世代计数（消费端失效判据/诊断用）
    // 整队清空世代：只有 clear() 递增；dropBefore() 保留后缀，不得据此丢弃
    // 正在背压等待入队的新块。
    std::atomic<uint64_t> full_clear_gen_{0};
    // 最近一次实际前移水位的 dropBefore 落点阈值与世代号：只对“进入 pushBlocking
    // 之后才发生 dropBefore”的背压块按其有效 PTS 判断；晚到的正常新块和无 PTS
    // （AV_NOPTS_VALUE/NaN）块绝不受历史阈值残留影响（与 push 行为一致）。
    std::atomic<double> drop_target_pts_{-1.7976931348623157e308};
    std::atomic<uint64_t> drop_gen_{0};
    // 【修复·seek 旧音残留】clear 时刻的写指针快照：消费线程若发现世代变了，
    // 必须把 read_pos 抬到该快照（丢弃 clear 之前写入的全部旧 PCM）。
    // 之前只靠"拷贝前后校验世代"，只能发现**本次 pop 期间**发生的 clear；
    // 若 clear 发生在两次 pop 之间（暂停时设备已停、回调不跑），下一次 pop
    // 从头读到的世代就是新值，永远判不出差异 ⇒ 旧位置 PCM 会被当新数据播出
    // （实测 seek 后仍残留 213504 字节 ≈ 1.1s，最坏可到 1MiB ≈ 5.5s）。
    std::atomic<uint64_t> clear_mark_{0};
    uint64_t read_gen_{0};      // 仅消费线程写：上次 pop 见到的世代
    std::atomic<uint64_t> dropped_bytes_{0};  // 【音频时钟诊断】满时丢弃字节
    // 【长按让位】仅 pushBlocking 线程写：true=正在背压等待消费者腾空间
    std::atomic<bool> push_waiting_{false};

    // 按 PTS 定位丢弃所需的分块元数据。只在 push/clear/dropBefore
    // 里加锁；pop 热路径仍无锁（元数据不参与消费）。
    struct ChunkMeta {
        uint64_t start;   // 块首字节的绝对写偏移
        uint64_t bytes;
        double pts;       // 块首样本的媒体时间（秒）
    };
    std::deque<ChunkMeta> meta_;
    mutable std::mutex meta_mu_;

    // 已消费/已丢弃的水位：read_pos 与 clear_mark 的较大者（调用方持 meta_mu_）
    uint64_t consumedHorizonLocked() const;
    void pruneLocked();
    bool pushInternal(const uint8_t* data, int size, double pts,
                      bool from_blocking, uint64_t epoch, uint64_t drop_gen0);

    // 生产者视角的"已占用字节"：以逻辑水位
    // horizon = max(read_pos, clear_mark) 为起点。clear()/dropBefore() 已丢弃
    // 的前缀不再占容量——否则消费端停机（暂停）时惰性 clear 之后 size()
    // 仍报满，pushBlocking 会在"队列实际为空"时永久背压死等（死亡链根因）。
    uint64_t usedBytes() const;
};

#endif
