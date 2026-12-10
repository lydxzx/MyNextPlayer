// 可抛弃 IO worker 实现
#include "pipeline/io_worker.h"

#include <chrono>
#include <cstring>

#include "core/config/mnp_env.h"
#include "core/demuxer/demuxer.h"
#include "util/detached_thread.h"
#include "util/thread_factory.h"
#include "util/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

namespace jishi {
namespace pipeline {

IoWorker::IoWorker() = default;

IoWorker::~IoWorker() {
    stop();
}

void IoWorker::start(jishi::core::Demuxer* demuxer) {
    if (running_.load() || !demuxer) {
        return;
    }
    std::lock_guard<std::recursive_mutex> thread_lk(thread_mu_);   // 与 stop/abandon 互斥
    demuxer_ = demuxer;
    // 先换代再置 running_：被 abandon 的旧线程即使在循环条件
    // 之间被抢占，只要看到 running_=true 就必然看到新代次，随即退出。
    const uint64_t gen = generation_.fetch_add(1) + 1;
    running_.store(true);
    abandoned_.store(false);
    want_park_.store(false);
    parked_.store(false);
    stall_ms_.store(0.0);  // 慢读计量复位（重连/切档重建 worker）
    // 【复审修复】线程捕获 shared_ptr：abandon 后 owner 释放引用，worker 仍活到
    // 这次（可能卡住的）读返回并退出循环，成员不会先于线程析构。
    auto self = shared_from_this();
    thread_ = util::ThreadFactory::create([self, gen, session = demuxer->currentInput()] {
        self->loop(gen, session);
    });
}

void IoWorker::stop() {
    // 整段串行，见 thread_mu_ 注释
    std::lock_guard<std::recursive_mutex> thread_lk(thread_mu_);
    if (!running_.load()) {
        return;
    }
    running_.store(false);
    want_park_.store(false);
    if (demuxer_) {
        demuxer_->requestAbort(true);  // 唤醒在途读
    }
    cv_pop_.notify_all();
    cv_park_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    // 清空残留包（防止泄漏）
    std::lock_guard<std::mutex> lk(mu_);
    for (Item& it : queue_) {
        if (it.pkt) {
            av_packet_free(&it.pkt);
        }
    }
    queue_.clear();
    demuxer_ = nullptr;
}

void IoWorker::loop(uint64_t gen, jishi::core::Demuxer::InputHandle session) {
    // 代次守卫：abandon 之后 generation_ 会被下一次 start() 递增，
    // 旧线程读到/读到一半时都必须退出，绝不把旧会话的数据投进新会话队列。
    const auto stale = [this, gen]() {
        return generation_.load(std::memory_order_acquire) != gen;
    };
    while (running_.load() && !stale()) {
        // 停车握手：挂起等待 demux 线程执行 seek（AVFormatContext 互斥）
        if (want_park_.load()) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                parked_.store(true);
            }
            cv_park_.notify_all();
            std::unique_lock<std::mutex> lk(mu_);
            while (want_park_.load() && running_.load() && !stale()) {
                cv_park_.wait_for(lk, std::chrono::milliseconds(20));
            }
            parked_.store(false);
            continue;
        }

        AVPacket* pkt = av_packet_alloc();
        if (!pkt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        // 阻塞读（av_read_frame）；abort 时由 interrupt 回调打断。
        // 读绑定会话而不是"当前上下文"：本对象换代后，残留线程读的仍是
        // start() 那一刻的连接（shared_ptr 续命，读完才 close）。
        auto read_t0 = std::chrono::steady_clock::now();
        in_read_gen_.store(gen);
        in_read_.store(true);
        int ret = 0;
        bool ok = jishi::core::Demuxer::readOn(session, pkt, &ret);
        double read_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - read_t0).count();
        if (in_read_gen_.load() == gen) {
            in_read_.store(false);
        }
        // 会话已换代：本线程是上一个 worker 的残留读，读完即走
        if (stale()) {
            av_packet_free(&pkt);
            return;
        }
        // ABR 慢读信号：worker 侧计量真实网络阻塞。消费者侧
        // pop 等待 ≤50ms（超时上限）永远达不到 100ms 阈值—— 上线后
        // ABR stall 恒 0，弱网不再降档（verify_p4.2/p4.2b 门禁捕获）。
        // 语义与直读路径一致：阻塞超 100ms 的部分计入。
        // 注：C++17 atomic<double> 无 fetch_add（C++20 才有）→ CAS 循环。
        if (read_ms > 100.0) {
            double delta = read_ms - 100.0;
            double cur = stall_ms_.load(std::memory_order_relaxed);
            while (!stall_ms_.compare_exchange_weak(cur, cur + delta,
                                                    std::memory_order_relaxed)) {
            }
        }

        // 在途读被中断/停车 → 丢弃该包（"可抛弃"语义），不投递
        if (!running_.load() || want_park_.load()) {
            av_packet_free(&pkt);
            continue;
        }
        if (!ok) {
            // 错误/EOF 作为一条记录投递（demux 循环据此判定 EOF/重连）
            Item it;
            it.pkt = nullptr;
            it.ret = ret;
            {
                std::unique_lock<std::mutex> lk(mu_);
                // 这里的等待条件原先**少了 `!want_park_`**（下面成功那一支有）。
                // 后果按代码读出来是精确的，别夸大：队列满 + 此刻有停车请求 ⇒ worker
                // 在这个 wait 里等"腾出空位"，而空位只有 demux 线程 pop 才腾得出，demux
                // 线程正等 parked_=true，而 parked_ 只在循环**顶部**才置 ⇒ 双方都在等。
                // 它不是永久死锁：demux 侧的 pauseForSeek() 有 2000ms 超时，会打
                // `[IoWorker] park TIMEOUT -> abandon` 然后走抛弃+reopen。
                // 所以真实代价是"每次撞上都要白等 2 秒 + 抛弃重建"，
                // 而不是"整窗静默永不返回"——**#63 那个 10 秒停摆不能归到它头上**，
                // 归因见 OPTIMIZATION_RECORD（这条是顺手挖到的独立缺陷）。
                // 丢弃这条记录与"可抛弃"语义一致：demux 侧随后会 seek/reopen 重读。
                while (queue_.size() >= kQueueMax && running_.load() &&
                       !want_park_.load() && !stale()) {
                    cv_pop_.wait_for(lk, std::chrono::milliseconds(10));
                }
                if (running_.load() && !want_park_.load() && !stale()) {
                    queue_.push_back(it);   // 投不出去就丢弃：demux 侧随后 seek/reopen 重读
                }
            }
            cv_pop_.notify_one();
            av_packet_free(&pkt);
            // 失败后短暂退避，避免忙等打满 CPU（本地 EOF 也走这里）
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        Item it;
        it.pkt = pkt;
        it.ret = 0;
        {
            std::unique_lock<std::mutex> lk(mu_);
            while (queue_.size() >= kQueueMax && running_.load() &&
                   !want_park_.load() && !stale()) {
                cv_pop_.wait_for(lk, std::chrono::milliseconds(10));
            }
            // 等空位期间发生换代：包作废，绝不入队（#236 复核）
            if (stale()) {
                lk.unlock();
                av_packet_free(&pkt);
                return;
            }
            queue_.push_back(it);
        }
        cv_pop_.notify_one();
    }
    // 【复审修复】被 abandon 的线程自持对象：退出前释放残留包（owner 已放手）
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (Item& it : queue_) {
            if (it.pkt) av_packet_free(&it.pkt);
        }
        queue_.clear();
    }
}

bool IoWorker::pop(AVPacket* pkt, int timeout_ms, int* ret) {
    std::unique_lock<std::mutex> lk(mu_);
    if (queue_.empty()) {
        cv_pop_.wait_for(lk, std::chrono::milliseconds(timeout_ms));
        if (queue_.empty()) {
            return false;
        }
    }
    Item it = queue_.front();
    queue_.erase(queue_.begin());
    lk.unlock();
    // 【控制面】腾出空位后叫醒 worker 立即续读：worker 等待空位
    // 用的是 10ms 轮询，无人通知就要白等到超时——trim 期间（消费速度=解码
    // 速度）这会把预读打成"队列空→pop 超时 50ms"，实测 flush->firstdec 里
    // 白付 100ms 量级。MNP_POP_NOTIFY=0 单独关掉它做 A/B（与停车唤醒分开：
    // 4 核机上它会和 slice 解码抢 CPU）。
    static const bool pop_notify = []() {
        const char* v = mnp_env("MNP_POP_NOTIFY");
        return !(v && strcmp(v, "0") == 0);
    }();
    if (pop_notify) {
        cv_pop_.notify_all();
    }

    if (ret) {
        *ret = it.ret;
    }
    if (it.pkt) {
        av_packet_move_ref(pkt, it.pkt);
        av_packet_free(&it.pkt);
        return true;
    }
    return false;  // 错误/EOF 记录：由 *ret 承载
}

// 首帧停滞时的只读快照。调用方是渲染线程，而这个类的既有约定是"只有 owner
// 线程碰内部状态"——唯一例外就是 av_packet_free()（一个碰不了锁的调用）。
// 这里**只读 std::vector 的 size 与原子量**，不动任何包、不通知、不消费 stall，
// 所以维持只读约定是安全的；反过来说，谁要在这个函数里加"顺手清一下"的动作，
// 就等于把 ABR 的慢读信号喂给了诊断日志。
IoWorker::Snapshot IoWorker::snapshot() const {
    Snapshot s;
    s.running = running_.load();
    // 旧会话线程清 in_read_ 不能顶掉新会话的"在读"状态
    s.in_read = in_read_.load() && in_read_gen_.load() == generation_.load();
    s.parked = parked_.load();
    s.abandoned = abandoned_.load();
    std::lock_guard<std::mutex> lk(mu_);
    s.queued = queue_.size();
    s.queued_full = (s.queued >= kQueueMax);   // 顶格=读得上来却没人消费；与弱网起播分家
    return s;
}

bool IoWorker::pauseForSeek(int timeout_ms) {
    if (!running_.load()) {
        return true;  // 未启用（直读模式）
    }
    want_park_.store(true);
    // 【控制面】叫醒可能正等在"队列有空间"上的 worker：它每 10ms
    // 轮询一次（cv_pop_.wait_for），不唤醒就要白等到下一拍——实测停车等待
    // 1.5~10.7ms，几乎全是这一段（见 park detail 的 wait）。
    // MNP_PARK_NOTIFY=0 仅用于 A/B 取证（关掉即回到旧行为）。
    static const bool park_notify = []() {
        const char* v = mnp_env("MNP_PARK_NOTIFY");
        return !(v && strcmp(v, "0") == 0);
    }();
    if (park_notify) {
        cv_pop_.notify_all();
    }
    bool was_in_read = in_read_.load();
    auto t0 = std::chrono::steady_clock::now();
    if (demuxer_) {
        demuxer_->requestAbort(true);  // 打断在途 av_read_frame
    }
    // 等待 worker 挂起（超时 = lavf 内建重试路径不查 interrupt → 需抛弃）
    // 【seek 取证】不能 5ms 轮询：parked_ 由 worker 在 mu_ 内置真并
    // notify cv_park_，这里同一把锁上等条件变量即可在停车瞬间返回（实测
    // consume->aseek 里 5ms 轮询平均白付 ~2.5ms、p95 高达 22ms）。
    auto deadline = t0 + std::chrono::milliseconds(timeout_ms);
    const bool prof = mnp_env("MNP_SEEK_PROF") != nullptr;   // 【取证】
    auto t_parked = t0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        while (!parked_.load()) {
            // worker 已停（等待期间被 stop/abandon）：没有在途 av_read_frame，
            // 等价于已挂起，立即返回。否则 parked_ 永不置真，白等满 park_ms（默认 2s）
            // 才走抛弃+reopen（stop 与 seek 并发的换台路径每次撞上都要付这笔时间）。
            if (!running_.load()) {
                return true;
            }
            if (std::chrono::steady_clock::now() > deadline) {
                MNP_LOGW_ERR("IoWorker", "park.timeout timeout_ms=%d in_read=%d action=abandon",
                             timeout_ms, (int)was_in_read);
                return false;
            }
            cv_park_.wait_for(lk, std::chrono::milliseconds(2));
        }
        t_parked = std::chrono::steady_clock::now();
    }
    int lat = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    // 停车后必须清空缓冲队列——seek 后 demux 必须从新位置取包。
    // 旧实现保留 ≤32 个 seek 前缓冲包：解码器对无参考帧的 P/B 包不出帧，
    // 一路"烧"到下一个关键帧才出画面（实测远距 seek 落点漂移 +13~16.5s、
    // e2e 延迟 14.6s——烧包时长 = 包速率 × 跨越内容时长）
    int flushed = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (Item& it : queue_) {
            if (it.pkt) {
                av_packet_free(&it.pkt);
            }
            flushed++;
        }
        queue_.clear();
    }
    // 诊断取证：在途慢读是否被 interrupt 立即打断 + 缓冲清空规模
    MNP_LOGI_OUT("IoWorker", "park.ok latency_ms=%d in_read=%d flushed=%d",
                 lat, (int)was_in_read, flushed);
    // 【控制面取证】把停车拆成"等 worker 挂起"与"清缓冲队列"两段
    if (prof) {
        auto t_end = std::chrono::steady_clock::now();
        auto us = [](std::chrono::steady_clock::duration d) {
            return (long long)std::chrono::duration_cast<std::chrono::microseconds>(d).count();
        };
        MNP_LOGD_OUT("IoWorker", "park.detail wait_us=%lld clear_us=%lld in_read=%d flushed=%d",
                     us(t_parked - t0), us(t_end - t_parked), (int)was_in_read, flushed);
    }
    return true;
}

void IoWorker::resumeAfterSeek() {
    if (!running_.load()) {
        return;
    }
    if (demuxer_) {
        demuxer_->requestAbort(false);
    }
    want_park_.store(false);
    cv_park_.notify_all();
}

void IoWorker::abandon() {
    // 与 stop() 互斥：否则可能出现"一边 detach、一边 join 已失效句柄"
    std::lock_guard<std::recursive_mutex> thread_lk(thread_mu_);
    // 抛弃：不再等待该 worker（其 av_read_frame 返回后自行退出）。
    // 线程 detach 以避免阻塞 demux 循环；running_ 置 false 使其不再投递。
    abandoned_.store(true);
    running_.store(false);
    if (demuxer_) {
        demuxer_->requestAbort(true);
    }
    cv_park_.notify_all();
    cv_pop_.notify_all();
    if (thread_.joinable()) {
        // detach 收口走统一入口：存活计数可观测（取证），语义不变
        jishi::util::DetachedThread::adopt(std::move(thread_));
    }
}

}  // namespace pipeline
}  // namespace jishi
