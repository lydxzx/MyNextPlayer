#ifndef MNP_RENDER_ENGINE_GUARD_H
#define MNP_RENDER_ENGINE_GUARD_H

#include <exception>

namespace jishi { namespace control {

// 引擎线程最外层兜底：pipeline::start() 抛异常时必须在本线程内接住，
// 不能让异常逃出 std::thread 入口触发 std::terminate（否则 join 永远等不到）。
// 正常返回不调用 on_error，也不改变任何返回值；on_error 自身异常同样吞掉。
template <typename Fn, typename OnError>
void runEngineThreadGuarded(Fn&& fn, OnError&& on_error) noexcept {
    try {
        fn();
    } catch (const std::exception& e) {
        try {
            on_error(e.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            on_error("unknown");
        } catch (...) {
        }
    }
}

}}  // namespace jishi::control

#endif  // MNP_RENDER_ENGINE_GUARD_H