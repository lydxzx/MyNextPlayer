#ifndef MNP_UTIL_DETACHED_THREAD_H
#define MNP_UTIL_DETACHED_THREAD_H

// =====================================================================
// DetachedThread：std::thread(...).detach() 的全仓唯一入口。
//
// 为什么收口：散落的裸 detach 各自为政——detach 拼写错在不可 join 的线程上
// 是未定义行为；"还有几条 detach 线程没退"没有任何观测手段。本类提供：
//   1. detach 恰好一次（线程对象在类内部 detach，调用方无法双 detach）；
//   2. 全局存活计数 alive()（取证/诊断用：退出前还有几条 detach 线程）；
//   3. 安全契约的文档锚点（见下）。
//
// 安全契约（使用本类的线程必须遵守）：
//   - detached 线程**不得触碰会话作用域对象**（pipeline/渲染器/队列等）；
//     要么只用静态存储数据，要么生命周期由线程自持（shared_ptr 值捕获）。
//   - 停止一律走**线程自持的停旗**（如 D3D11 vbLoop 的 shared_ptr<atomic>），
//     不 join、不向线程发信号杀线程；旗的归期=线程自己检查（轮询或系统调用
//     返回后），创建者不等待。
//   - 为什么不用 jthread/join：这批线程要么无超时阻塞在系统调用
//     （DWM WaitForVBlank），要么生命周期必须长于创建者会话（诊断
//     watchdog、被抛弃的 IoWorker 停车线程）；join 会把退出路径卡死。
//
// 不打日志：标签化日志需要 [子系统] 契约与 baseline 联动（docs/LOGGING.md），
// 本类只做语义收口与计数，不产生输出。
// =====================================================================

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include "util/thread_factory.h"

namespace jishi {
namespace util {

class DetachedThread {
public:
    DetachedThread() = delete;

    // 启动并分离：参数按值衰减捕获（std::bind 语义），线程函数返回时计数 -1。
    template <typename Fn, typename... Args>
    static void spawn(Fn&& fn, Args&&... args) {
        auto work = std::bind(std::forward<Fn>(fn), std::forward<Args>(args)...);
        // 先计数、构造失败回退：既避免"先构造后计数"留下子线程先 fetch_sub、
        // 主线程后 fetch_add 的竞态窗口（计数瞬时为 −1），又保证构造抛
        // std::system_error（资源耗尽等）时提前的 +1 被回收，不永久偏 1。
        alive_.fetch_add(1, std::memory_order_relaxed);
        try {
            auto t = ThreadFactory::create([w = std::move(work)]() mutable {
                w();
                alive_.fetch_sub(1, std::memory_order_relaxed);
            });
            if (t.joinable()) t.detach();
        } catch (...) {
            alive_.fetch_sub(1, std::memory_order_relaxed);
            throw;
        }
    }

    // 收口已有的 std::thread（如 IoWorker::abandon 的停车线程：对象在成员里，
    // stop/abandon 时才决定不等它）。外层 detached joiner 等其退出后计数 -1。
    static void adopt(std::thread&& t) {
        if (!t.joinable()) return;
        // 用 shared_ptr 持有被收口线程：捕获 lambda 可拷贝（ThreadCreator 的
        // 类型擦除要求目标可拷贝），同时避免 joinable 线程被临时对象析构。
        auto tp = std::make_shared<std::thread>(std::move(t));
        alive_.fetch_add(1, std::memory_order_relaxed);
        try {
            auto wrapped = ThreadFactory::create([tp]() mutable {
                tp->join();
                alive_.fetch_sub(1, std::memory_order_relaxed);
            });
            if (wrapped.joinable()) wrapped.detach();
        } catch (...) {
            alive_.fetch_sub(1, std::memory_order_relaxed);
            // 所有权交还调用方：否则 shared_ptr 持有的 joinable 线程在栈展开
            // 析构处被 ~std::thread 析构（未 join），直接 std::terminate。
            t = std::move(*tp);
            throw;
        }
    }

    // 仍存活（未返回线程函数）的 detached 线程数。粗粒度：joiner 包装的
    // 线程在线程函数返回后即减，实际线程退出可能再晚一拍。
    static int alive() { return alive_.load(std::memory_order_relaxed); }

private:
    static inline std::atomic<int> alive_{0};
};

}  // namespace util
}  // namespace jishi

#endif  // MNP_UTIL_DETACHED_THREAD_H
