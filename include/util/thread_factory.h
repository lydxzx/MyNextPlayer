#ifndef MNP_UTIL_THREAD_FACTORY_H
#define MNP_UTIL_THREAD_FACTORY_H

// =====================================================================
// ThreadFactory：全仓 std::thread(...) / std::async(...) 构造的可注入收口。
//
// 等价判据（默认路径，不得放松）：
//   1. 不 catch、不吞异常：构造抛 std::system_error（资源耗尽等）时，
//      与裸 std::thread / std::async 一字节不动地穿出，工厂不做任何兜底回收；
//   2. 不改启动时机、不改线程属性（不设栈大小 / 亲和 / 优先级 / 线程名）；
//   3. 参数严格完美转发（forward<Fn> / forward<Args>），默认路径不做值拷贝兜底。
//
// 注入点：仅测试替换。prod 路径永远走默认 std 转发；注入 creator 整体替换
// 构造动作（测试里只抛 system_error，不携带工作函数）。状态回退义务留在各
// 调用方——与裸 std::thread 抛出时的义务完全一致。
//
// 不打日志：与 DetachedThread 一致，本类只做构造收口与注入缝，不产生输出。
// =====================================================================

#include <any>
#include <future>
#include <functional>
#include <thread>
#include <type_traits>
#include <utility>

namespace jishi {
namespace util {

class ThreadFactory {
public:
    // 注入用：自定义线程构造器。入参是待跑的工作函数（测试可选择同步执行它，
    // 或直接抛错模拟资源耗尽）；置空 / reset 恢复默认 std::thread 转发。
    using ThreadCreator = std::function<std::thread(std::function<void()>)>;

    // 注入用：自定义异步构造器（R = 工作函数返回值；无参）。
    template <typename R>
    using AsyncCreator = std::function<std::future<R>()>;

    static void setThreadCreator(ThreadCreator creator) {
        thread_creator_ = std::move(creator);
    }
    static void resetThreadCreator() { thread_creator_ = nullptr; }

    template <typename R>
    static void setAsyncCreator(AsyncCreator<R> creator) {
        async_creator_ = std::move(creator);
    }
    static void resetAsyncCreator() { async_creator_.reset(); }

    // 构造并返回 std::thread。默认路径 = 裸 std::thread(完美转发...)；
    // 注入路径把工作函数交给 creator（可同步执行，也可抛错）。
    template <typename Fn, typename... Args>
    static std::thread create(Fn&& fn, Args&&... args) {
        if (thread_creator_) {
            // 类型擦除成 std::function<void()> 再交给 creator：成员指针/可调用体
            // 先 bind 成无参闭包，避免直接把原始 Fn 传给 operator() 的类型不匹配。
            std::function<void()> body =
                std::bind(std::forward<Fn>(fn), std::forward<Args>(args)...);
            return thread_creator_(std::move(body));
        }
        return std::thread(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    // 对应 std::async(std::launch::async, ...)：返回 future<R>。
    // 同样不 catch、不包异常；默认直接转发 std::async。
    template <typename Fn, typename... Args>
    static auto createAsync(Fn&& fn, Args&&... args)
        -> std::future<std::invoke_result_t<Fn, Args...>> {
        using R = std::invoke_result_t<Fn, Args...>;
        if (!async_creator_.has_value()) {
            return std::async(std::launch::async, std::forward<Fn>(fn),
                              std::forward<Args>(args)...);
        }
        auto& creator = std::any_cast<AsyncCreator<R>&>(async_creator_);
        return creator();
    }

private:
    static inline ThreadCreator thread_creator_{nullptr};
    static inline std::any async_creator_{};
};

}  // namespace util
}  // namespace jishi

#endif  // MNP_UTIL_THREAD_FACTORY_H
