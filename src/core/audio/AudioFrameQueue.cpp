#include "audio/AudioFrameQueue.h"

#include <libavutil/avutil.h>

#include <chrono>
#include <cstring>
#include <thread>

// ─────────────────────────────────────────────────────
// SPSC 定长环形缓冲（音频零拷贝）
//
// 内存序协议（经典 SPSC）：
// - 生产者写数据 → release 存 write_pos；消费者 acquire 读 write_pos 后读数据
// - 消费者读数据 → release 存 read_pos；生产者 acquire 读 read_pos 后覆写
// 保证消费者永远看到完整写入、生产者永远不覆写未读数据。
// ─────────────────────────────────────────────────────

AudioFrameQueue::AudioFrameQueue(size_t capacity_bytes) {
    // 向上取整到 2 的幂（最小 4KB），索引用掩码回绕
    size_t cap = 4096;
    while (cap < capacity_bytes) {
        cap <<= 1;
    }
    capacity_ = cap;
    mask_ = cap - 1;
    buffer_ = new uint8_t[cap];
}

AudioFrameQueue::~AudioFrameQueue() {
    delete[] buffer_;
}

bool AudioFrameQueue::push(const uint8_t* data, int size, double pts) {
    return pushInternal(data, size, pts, false, 0, 0);
}

bool AudioFrameQueue::pushInternal(const uint8_t* data, int size, double pts,
                                   bool from_blocking, uint64_t epoch,
                                   uint64_t drop_gen0) {
    if (!data || size <= 0) {
        return false;
    }
    if (static_cast<size_t>(size) >= capacity_) {
        return false;  // 单块超过容量，无法容纳（PCM 帧不会发生）
    }

    std::lock_guard<std::mutex> lk(meta_mu_);
    if (from_blocking) {
        // 整队 clear() 才无条件作废所有旧块。
        if (full_clear_gen_.load(std::memory_order_acquire) != epoch) {
            return false;
        }
        // dropBefore 阈值只在“本块进入 pushBlocking 之后才发生 dropBefore”时
        // 对这一块生效，绝不残留到后续正常解码块；无有效 PTS（AV_NOPTS_VALUE/NaN）
        // 无法证明属于前缀，保留不误丢（与 push 一致）。
        if (drop_gen_.load(std::memory_order_acquire) != drop_gen0 &&
            pts == pts && pts != (double)AV_NOPTS_VALUE &&
            pts < drop_target_pts_.load(std::memory_order_acquire)) {
            return false;
        }
    }

    uint64_t w = write_pos_.load(std::memory_order_relaxed);  // 仅本线程写
    // 按逻辑水位算已占用：clear/dropBefore 丢掉的前缀不该再占容量。
    // 消费端停机（暂停）时 read_pos 不推进，若这里用 w-r 会把"已清空"的
    // 队列误判为满，pushBlocking 永久等待 ⇒ 暂停→播放后音频永不启动。
    uint64_t used = usedBytes();

    if (used + static_cast<uint64_t>(size) > capacity_) {
        // 满：丢弃新数据。仅当音频解码超前播放 >5s 时出现（病态）。
        // 【音频时钟诊断】累计丢弃量：音画失步定界的关键证据——
        // 若丢弃发生，设备消费的是"有洞"的音频流，媒体时间与设备
        // 已播样本数将出现恒定偏差。
        dropped_bytes_ += static_cast<uint64_t>(size);
        return false;
    }

    // 写入（环形可能分两段）
    size_t off = static_cast<size_t>(w & mask_);
    size_t first = capacity_ - off;
    size_t n = static_cast<size_t>(size);
    if (n <= first) {
        std::memcpy(buffer_ + off, data, n);
    } else {
        std::memcpy(buffer_ + off, data, first);
        std::memcpy(buffer_, data + first, n - first);
    }

    write_pos_.store(w + n, std::memory_order_release);
    pruneLocked();
    meta_.push_back({w, static_cast<uint64_t>(n), pts});
    return true;
}

bool AudioFrameQueue::pushBlocking(const uint8_t* data, int bytes,
                                   const std::function<bool()>& abort,
                                   double pts) {
    if (!data || bytes <= 0) {
        return false;
    }
    if (static_cast<size_t>(bytes) >= capacity_) {
        return false;
    }
    // 队列未满也必须先看 abort：seek/flush 已置位时，解码中途产出的旧位置
    // PCM 不能落进刚清空的队列（下方等待循环里的检查覆盖不到这条路径）。
    if (abort && abort()) {
        return false;
    }
    // 【音画失步根因】队列满时绝不能丢：丢掉的是**内容中段**，
    // 而设备时钟只累计已交付字节 ⇒ 恢复后声音永久超前于画面（48k 立体声
    // S16 的 1MiB 也只有约 5.5s，seek 门控/设备停顿很容易超过）。这里改为背压等待。
    // 等待期间发生整队 clear() ⇒ 本块属于旧位置，直接放弃（与 flush 语义一致）。
    // dropBefore() 只裁掉落点前的前缀，不能据此丢弃背压中的新块；它是否
    // 属于被裁前缀由下方 pushInternal 按 PTS 阈值判断。
    const uint64_t full_gen0 = full_clear_gen_.load(std::memory_order_acquire);
    const uint64_t drop_gen0 = drop_gen_.load(std::memory_order_acquire);
    // 判满用逻辑水位（usedBytes），与 push() 同一口径。消费端停机时
    // 惰性 clear 后容量立即释放，不再"看起来满"而永久背压。
    // 【长按让位】等待期间置位 push_waiting_，demux 在音频门控挂起期据此
    // 丢音频包让位给视频（否则 demux 每包阻塞 2s，视频断供）。所有退出
    // 路径都必须先清标志。
    push_waiting_.store(true, std::memory_order_release);
    while (usedBytes() + static_cast<size_t>(bytes) > capacity_) {
        if (abort && abort()) {
            push_waiting_.store(false, std::memory_order_release);
            return false;
        }
        if (full_clear_gen_.load(std::memory_order_acquire) != full_gen0) {
            push_waiting_.store(false, std::memory_order_release);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    push_waiting_.store(false, std::memory_order_release);
    if (full_clear_gen_.load(std::memory_order_acquire) != full_gen0) {
        return false;
    }
    return pushInternal(data, bytes, pts, true, full_gen0, drop_gen0);
}

int AudioFrameQueue::pop(uint8_t* buffer, int buffer_size) {
    if (!buffer || buffer_size <= 0) {
        return 0;
    }

    // 【修复·seek 旧音残留】先处理"上一次 pop 之后发生的 clear"：把 read_pos
    // 抬到 clear 时刻的写指针快照，丢掉 clear 之前写入的全部旧 PCM。
    // 只在消费线程执行（read_pos 仅本线程写），不引入任何 CAS 竞态。
    uint64_t gen0 = clear_gen_.load(std::memory_order_acquire);
    if (gen0 != read_gen_) {
        read_gen_ = gen0;
        uint64_t mark = clear_mark_.load(std::memory_order_acquire);
        if (mark > read_pos_.load(std::memory_order_relaxed)) {
            read_pos_.store(mark, std::memory_order_release);
        }
    }

    uint64_t r = read_pos_.load(std::memory_order_relaxed);  // 仅本线程写
    uint64_t w = write_pos_.load(std::memory_order_acquire); // 看生产者进度
    uint64_t avail = (w >= r) ? (w - r) : 0;
    if (avail == 0) {
        // 暂无数据（回调不等待）。若期间发生 clear，
        // 同步丢弃语义：read_pos 推进到 write_pos（本线程独占写，无竞态）
        if (clear_gen_.load(std::memory_order_acquire) != gen0) {
            // 与 pop 开头的惰性清理同口径：抬到 clear_mark_（clear 时是 clear 时刻
            // 写指针，dropBefore 时是保留块起点），而不是 write_pos——后者会把
            // dropBefore 保留下来的后缀或 clear 之后新写入的 PCM 一并跳过。
            const uint64_t mark = clear_mark_.load(std::memory_order_acquire);
            if (mark > r) {
                read_pos_.store(mark, std::memory_order_release);
            }
        }
        return 0;
    }

    size_t n = (static_cast<size_t>(buffer_size) < avail)
                   ? static_cast<size_t>(buffer_size)
                   : static_cast<size_t>(avail);

    size_t off = static_cast<size_t>(r & mask_);
    size_t first = capacity_ - off;
    if (n <= first) {
        std::memcpy(buffer, buffer_ + off, n);
    } else {
        std::memcpy(buffer, buffer_ + off, first);
        std::memcpy(buffer + first, buffer_, n - first);
    }

    // 【clear 竞态防护】拷贝期间世代变化：本次拷出的数据不作废返回，返回 0
    //（调用方填静音）并把 read_pos 抬到 clear_mark_（只抬不降）——对 clear
    // 即丢到 clear 时写指针、对 dropBefore 即丢到保留块起点，绝不跳过保留段。
    // read_pos 仅由消费线程写（本函数），单调前进，无 CAS 必要。
    if (clear_gen_.load(std::memory_order_acquire) != gen0) {
        const uint64_t mark = clear_mark_.load(std::memory_order_acquire);
        if (mark > r) {
            read_pos_.store(mark, std::memory_order_release);
        }
        return 0;
    }

    read_pos_.store(r + n, std::memory_order_release);
    return static_cast<int>(n);
}

void AudioFrameQueue::clear() {
    // 与 pushInternal 同一把锁：clear 的 mark/gen 发布与 PCM 写入不能交叉。
    std::lock_guard<std::mutex> lk(meta_mu_);
    // 丢弃语义由消费者惰性执行：先记下 clear 时刻的写指针（clear 之前写入的
    // 全是旧位置 PCM），再递增世代。pop() 下次进入时若发现世代变化，就把
    // read_pos 抬到该快照——**两次 pop 之间发生的 clear 也能生效**。
    // read_pos 全程仅由消费线程写 → 单调前进，不会重读已清数据。
    clear_mark_.store(write_pos_.load(std::memory_order_acquire),
                      std::memory_order_release);
    clear_gen_.fetch_add(1, std::memory_order_release);
    full_clear_gen_.fetch_add(1, std::memory_order_release);
    drop_target_pts_.store(-1.7976931348623157e308,
                           std::memory_order_release);
    meta_.clear();
}

uint64_t AudioFrameQueue::consumedHorizonLocked() const {
    const uint64_t r = read_pos_.load(std::memory_order_acquire);
    const uint64_t m = clear_mark_.load(std::memory_order_acquire);
    return m > r ? m : r;
}

// 生产者侧占用字节（无锁快照）。与 consumedHorizonLocked
// 同一水位定义，但不持 meta_mu_：push/pushBlocking 的热路径不引入锁。
// 该值只用于判满；写入位置仍是 write_pos_，被丢弃的前缀空间可直接复用，
// 消费线程在下次 pop 看到世代变化时会把 read_pos 抬到 clear_mark_，
// 读到的刚好是 clear 之后新写入的数据。
uint64_t AudioFrameQueue::usedBytes() const {
    const uint64_t w = write_pos_.load(std::memory_order_acquire);
    const uint64_t r = read_pos_.load(std::memory_order_acquire);
    const uint64_t m = clear_mark_.load(std::memory_order_acquire);
    const uint64_t horizon = m > r ? m : r;
    return (w >= horizon) ? (w - horizon) : 0;
}

void AudioFrameQueue::pruneLocked() {
    const uint64_t horizon = consumedHorizonLocked();
    while (!meta_.empty() &&
           meta_.front().start + meta_.front().bytes <= horizon) {
        meta_.pop_front();
    }
}

bool AudioFrameQueue::dropBefore(double target_pts, double* first_kept_pts) {
    std::lock_guard<std::mutex> lk(meta_mu_);
    pruneLocked();
    const uint64_t horizon = consumedHorizonLocked();
    for (const ChunkMeta& c : meta_) {
        if (c.start + c.bytes <= horizon) {
            continue;  // 已被消费/丢弃
        }
        if (!(c.pts == c.pts) || c.pts < target_pts) {
            continue;  // 落点之前（含未知 PTS/NaN）：随前缀一起丢
        }
        // 首个保留块：把丢弃水位抬到它的起点，后缀原样留给消费线程。
        const uint64_t mark = (c.start > horizon) ? c.start : horizon;
        if (mark > horizon) {
            // clear() 走另一线程（seek）时可能已把水位推得更高：只许抬高，
            // 绝不回退（回退会把已清掉的旧 PCM 重新暴露给消费者）。
            uint64_t cur = clear_mark_.load(std::memory_order_acquire);
            while (mark > cur &&
                   !clear_mark_.compare_exchange_weak(cur, mark,
                                                      std::memory_order_release,
                                                      std::memory_order_acquire)) {
            }
            clear_gen_.fetch_add(1, std::memory_order_release);
            drop_target_pts_.store(target_pts, std::memory_order_release);
            drop_gen_.fetch_add(1, std::memory_order_release);
        }
        if (first_kept_pts) {
            *first_kept_pts = c.pts;
        }
        return true;
    }
    return false;
}

size_t AudioFrameQueue::size() const {
    // 物理水位（write-read）。clear() 之后 read_pos 由消费线程惰性推进，
    // 所以这里会暂时仍报旧值——这是既有契约（test_audio_ring T7 固化）。
    // 需要"逻辑可读量"（已扣掉 clear/dropBefore 前缀）的调用方用 logicalSize()。
    uint64_t w = write_pos_.load(std::memory_order_acquire);
    uint64_t r = read_pos_.load(std::memory_order_acquire);
    return (w >= r) ? static_cast<size_t>(w - r) : 0;
}
