#ifndef JISHI_IO_WORKER_H
#define JISHI_IO_WORKER_H

// =====================================================================
// 【任务 D】可抛弃 IO worker
//
// 问题：demux 循环直接调 av_read_frame，网络源一次慢读（HLS connect
// 拒绝路径最长 34s+，见修改45）会阻塞整个 demux 循环——期间 seek/重连
// 请求全部排队等待，用户操作无响应。
//
// 方案：把阻塞读抽到独立 worker 线程（唯一持有 AVFormatContext 做读操作）：
//   - demux 循环改为从有界队列取包（非阻塞读的消费者）；
//   - seek 前与 worker 握手"停车"（中断在途读 → 丢弃该包 → 挂起等待），
//     停车成功后 demux 循环才执行 av_seek_frame（互斥保证安全）；
//   - 若 worker 超时未停车（lavf 内建重试路径不查询 interrupt 回调），
//     视为"不可中断" → 抛弃该 worker（detach，读返回后自行退出并释放），
//     由 P4.2 重连链 reopen 出新 AVFormatContext + 新 worker。
//
// 本地文件：interrupt 立即生效，停车握手毫秒级，行为与旧路径等价。
// 开关：MNP_IOWORKER=0 回退到 demux 循环直读（对照/应急）。
// =====================================================================

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "core/demuxer/demuxer.h"

struct AVPacket;

namespace jishi {
namespace core {
class Demuxer;
}
namespace pipeline {

class IoWorker : public std::enable_shared_from_this<IoWorker> {
public:
    IoWorker();
    ~IoWorker();

    // 启动/停止（owner = demux 线程）
    void start(jishi::core::Demuxer* demuxer);
    void stop();

    // 取包：阻塞至多 timeout_ms。返回 true=pkt 有效（调用方须 unref）；
    // false=超时/空；*ret 承载 av_read_frame 返回码（AVERROR_EOF 等）
    bool pop(AVPacket* pkt, int timeout_ms, int* ret);

    // seek 握手：请求停车 → 等待 worker 挂起（超时返回 false = 需抛弃）
    bool pauseForSeek(int timeout_ms = 2000);
    void resumeAfterSeek();

    // 抛弃：worker 不再被等待（其读返回后自行退出）；调用方随后 reopen
    void abandon();
    bool isAbandoned() const { return abandoned_.load(); }
    bool running() const { return running_.load(); }

    // 【#63 首帧停滞自证】只读快照：不消费任何东西（特别注意**不要**在这里调
    // drainStallMs()——那是 ABR 的信号，被诊断读走就等于把症状喂给了日志）。
    // 存在的理由：那次停摆只留下"10 秒一行不出"，而"worker 卡在 av_read_frame 里"
    // 与"worker 活着但没包可读"是两个完全不同的病根，日志里必须分得开。
    struct Snapshot {
        bool running = false;
        bool in_read = false;      // 正在 av_read_frame 内
        bool parked = false;       // 已挂起（不在读）
        bool abandoned = false;    // 被抛弃（seek 慢读没赶回来）
        size_t queued = 0;         // 已读回待弹出的包
        // 【#83】"包已堆到顶格"单独给一个比特：判据要区分"读不上来"（弱网起播，
        // 必须放它过去）与"读得上来但没人消费"（真停摆）。让调用方自己拿
        // queued 去比 kQueueMax，等于把容量这个内部事实抄第二份到判据里。
        bool queued_full = false;
    };
    Snapshot snapshot() const;

    // 【P4.2 修复】慢读计量（ABR 信号）：worker 线程侧累计 av_read_frame
    // 阻塞超 100ms 的部分——消费者侧 pop 等待 ≤50ms 反映不了真实网络
    // 阻塞（任务D 曾使 ABR 信号断裂：stall 恒 0 永不降档）。
    // drainStallMs() 抽取并清零（demux 循环每轮调，非 HLS 场景防累积）。
    double drainStallMs() {
        return stall_ms_.exchange(0.0, std::memory_order_relaxed);
    }

private:
    void loop(uint64_t gen, jishi::core::Demuxer::InputHandle session);

    struct Item {
        AVPacket* pkt = nullptr;   // 已读取的包（堆分配，弹出方负责释放）
        int ret = 0;               // AVERROR_EOF / 0 / 其它错误码
    };

    jishi::core::Demuxer* demuxer_ = nullptr;
    // 【#101 修】线程生命周期必须串行：stop() 里"先 joinable() 再 join()"与 abandon()
    // 里的 detach 是同一类非原子检查——并发时一个 detach、另一个拿着已关闭的句柄 join，
    // MSVC 的 std::thread::join() 会抛 errc::no_such_process（实测崩在音频侧的同构路径上，
    // 栈：WasapiAudioBackend::stop → AudioOutput::stop → AsyncPipeline::start）。
    // 这里用 recursive 是为了以后若 stop() 内部再调别的加锁函数不炸。
    std::recursive_mutex thread_mu_;
    std::thread thread_;

    mutable std::mutex mu_;     // 【#63】snapshot() 是只读诊断 ⇒ 需要 mutable 才能在 const 里上锁
    std::condition_variable cv_pop_;    // 队列非空通知
    std::condition_variable cv_park_;   // 停车握手通知
    std::vector<Item> queue_;
    const size_t kQueueMax = 32;

    std::atomic<bool> running_{false};
    std::atomic<bool> parked_{false};     // worker 已挂起（不在 av_read_frame 内）
    std::atomic<bool> want_park_{false};  // 请求停车
    std::atomic<bool> abandoned_{false};
    std::atomic<bool> in_read_{false};    // 诊断：worker 是否在 av_read_frame 内
    // 【#236 复核】代次：start() 每建一条新会话就 +1。被 abandon 的旧线程
    // 读返回后看到代次已变即退出——旧实现里 running_ 会被新会话重新置 true，
    // 旧线程会带着旧位置的包继续投进新会话队列。
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> in_read_gen_{0};  // in_read_ 属于哪一代（防旧线程清掉新会话标志）
    std::atomic<double> stall_ms_{0.0};   // 【P4.2 修复】慢读累计（>100ms 部分）
};

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_IO_WORKER_H
