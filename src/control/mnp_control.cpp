// =====================================================================
// C ABI 控制接口（宿主侧）实现
//
// 命令：CommandBus::parse 做语法校验 → 入队（宿主主循环 pump 后执行）
// 事件：宿主 emit → 客户端 poll（FIFO，字符串按值拷贝，无生命周期问题）
// 状态：宿主 set_state → 客户端 get_state（近似读快照）
// 所有共享结构由互斥锁保护；事件队列上限 256 条防订阅者缺席时无限增长。
// =====================================================================
#include "control/mnp_control.h"
#include "control/mnp_control_internal.h"
#include "util/log.h"

#include <cstring>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <utility>

#include "core/plugin/command_bus.h"
#include "pipeline/metrics_state.h"   // 诊断键单一清单（与 queryState/快照共用）

namespace {

struct Ev {
    int event = 0;
    double arg = 0.0;
    std::string str;
};

struct MnpControlImpl {
    explicit MnpControlImpl(bool def = false) : is_default(def) {}

    std::mutex mu;
    std::deque<std::string> cmds;
    std::deque<Ev> events;
    std::unordered_map<std::string, std::string> state;
    MnpStateProviderFn provider = nullptr;
    void* provider_user = nullptr;
    int provider_calls = 0;
    std::unordered_map<std::thread::id, int> provider_threads;
    std::condition_variable provider_cv;
    // 默认句柄是函数内静态对象，delete 它是 UB——构造期确定后不再改写。
    const bool is_default;
};

constexpr size_t kMaxEvents = 256;
constexpr size_t kMaxCmds = 128;
constexpr size_t kMaxStateKeys = 256;
constexpr size_t kMaxStateBytes = 64u * 1024u;
constexpr size_t kMaxStateKeyLen = 128;
constexpr size_t kMaxStateValueLen = 4096;

MnpControlImpl* as_impl(MnpControl* ctl) {
    return static_cast<MnpControlImpl*>(static_cast<void*>(ctl));
}

// 复制到 C 缓冲区：返回写入字节数（不含结尾 0）
size_t copy_out(const std::string& s, char* out, size_t cap) {
    if (!out || cap == 0) {
        return 0;
    }
    size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    std::memcpy(out, s.data(), n);
    out[n] = '\0';
    return n;
}

struct ProviderCallGuard {
    MnpControlImpl* im;
    bool active;
    std::thread::id tid;
    ~ProviderCallGuard() {
        if (!active) return;
        std::lock_guard<std::mutex> lk(im->mu);
        --im->provider_calls;
        auto it = im->provider_threads.find(tid);
        if (it != im->provider_threads.end()) {
            if (--it->second <= 0) im->provider_threads.erase(it);
        }
        if (im->provider_calls == 0) im->provider_cv.notify_all();
    }
};

// 清除当前 provider（若需要）并等待所有非当前回调线程的在途调用退出；
// 同一个线程正在 provider 回调内重入时只等待其它线程，避免自死锁。
void clearProviderLocked(std::unique_lock<std::mutex>& lk, MnpControlImpl* im) {
    im->provider = nullptr;
    im->provider_user = nullptr;
    const auto self = std::this_thread::get_id();
    int self_calls = 0;
    auto it = im->provider_threads.find(self);
    if (it != im->provider_threads.end()) self_calls = it->second;
    if (self_calls > 0) {
        im->provider_cv.wait(lk, [&] { return im->provider_calls <= self_calls; });
    } else {
        im->provider_cv.wait(lk, [&] { return im->provider_calls == 0; });
    }
}

}  // namespace

namespace jishi { namespace control {

bool clearStateProviderIf(MnpControl* ctl, void* user) {
    if (!ctl) return false;
    MnpControlImpl* im = as_impl(ctl);
    std::unique_lock<std::mutex> lk(im->mu);
    if (!im->provider || im->provider_user != user) {
        return false;
    }
    clearProviderLocked(lk, im);
    return true;
}

bool isReservedStateKey(const char* key) {
    if (!key) return false;
    if (jishi::pipeline::isDiagnosticStateKey(key)) return true;
    static const char* const kReserved[] = {
        "pos", "dur", "volume", "speed", "paused",
        "eof", "width", "height", "audio_device", "error", "track_list",
        "audio_delay", "sub_delay", "playlist", "chapters", "meta", "streams"};
    for (const char* r : kReserved) {
        if (std::strcmp(key, r) == 0) return true;
    }
    return false;
}

void readStateBatch(MnpControl* ctl, const char* const* keys, char** bufs,
                    const size_t* caps, size_t n) {
    if (!ctl || !keys || !bufs || !caps) return;
    for (size_t i = 0; i < n; ++i) {
        if (bufs[i] && caps[i] > 0) bufs[i][0] = '\0';
    }
    try {
        MnpControlImpl* im = as_impl(ctl);
        std::vector<bool> from_provider(n, false);
        for (size_t i = 0; i < n; ++i) {
            if (!bufs[i] || caps[i] == 0 || !keys[i]) continue;
            MnpStateProviderFn fn = nullptr;
            void* user = nullptr;
            {
                std::lock_guard<std::mutex> lk(im->mu);
                fn = im->provider;
                user = im->provider_user;
                if (fn) {
                    ++im->provider_calls;
                    ++im->provider_threads[std::this_thread::get_id()];
                }
            }
            if (fn) {
                int rc = 0;
                {
                    ProviderCallGuard guard{im, true, std::this_thread::get_id()};
                    rc = fn(user, keys[i], bufs[i], caps[i]);
                }
                if (rc > 0) {
                    // C ABI provider 允许只写 rc 字节不写 '\0'，按返回长度补终止符，
                    // 防止调用方 atof/printf 越界读到栈上残留字节。
                    const size_t len = (size_t)rc < caps[i] ? (size_t)rc : caps[i] - 1;
                    bufs[i][len] = '\0';
                    from_provider[i] = true;
                }
            }
        }
        // 未由 provider 覆盖的键在同一把锁内一次取齐，避免逐键加锁间被并发写穿插。
        std::lock_guard<std::mutex> lk(im->mu);
        for (size_t i = 0; i < n; ++i) {
            if (from_provider[i] || !bufs[i] || caps[i] == 0 || !keys[i]) continue;
            auto it = im->state.find(keys[i]);
            if (it != im->state.end()) copy_out(it->second, bufs[i], caps[i]);
        }
    } catch (...) {
    }
}

}}  // namespace jishi::control

extern "C" {

int mnp_ctl_version(void) {
    return MNP_CONTROL_ABI_VERSION;
}

MnpControl* mnp_ctl_create(void) {
    try {
        return static_cast<MnpControl*>(static_cast<void*>(new MnpControlImpl()));
    } catch (...) {
        return nullptr;
    }
}

void mnp_ctl_destroy(MnpControl* ctl) {
    if (!ctl) return;
    try {
        MnpControlImpl* im = as_impl(ctl);
        if (im->is_default) {
            // 默认句柄归库所有（静态存储），销毁请求按幂等 no-op 处理
            return;
        }
        {
            std::unique_lock<std::mutex> lk(im->mu);
            // 在 provider 回调内由同线程销毁：clearProviderLocked 不会等本线程
            // 的回调帧退出，若此刻 delete 会让外层 get_state 栈帧与守卫析构
            // 访问已释放对象。安全拒绝并保留句柄，回调退出后可再次销毁。
            auto self_it =
                im->provider_threads.find(std::this_thread::get_id());
            if (self_it != im->provider_threads.end() && self_it->second > 0) {
                lk.unlock();
                MNP_LOGW_ERR("SDK",
                             "ctl.destroy_rejected reason=inside_provider_callback");
                return;
            }
            clearProviderLocked(lk, im);
        }
        delete im;
    } catch (...) {
    }
}

MnpControl* mnp_ctl_default(void) {
    try {
        // 进程内单例：函数内静态，退出时析构（播放器单会话语义）
        static MnpControlImpl inst(true);
        return static_cast<MnpControl*>(static_cast<void*>(&inst));
    } catch (...) {
        return nullptr;
    }
}

int mnp_ctl_command(MnpControl* ctl, const char* cmd) {
    try {
        if (!ctl || !cmd || cmd[0] == '\0') {
            return -1;
        }
        // 语法校验（未知命令 / 缺参数 / 参数越界 → ok=false）
        jishi::control::ParsedCommand pc = jishi::control::CommandBus::parse(cmd);
        if (!pc.ok) {
            return -2;
        }
        MnpControlImpl* im = as_impl(ctl);
        std::lock_guard<std::mutex> lk(im->mu);
        if (im->cmds.size() >= kMaxCmds) {
            return -3;  // 队列满（宿主未 pump）
        }
        im->cmds.push_back(cmd);
        return 0;
    } catch (...) {
        return -1;
    }
}

int mnp_ctl_pump(MnpControl* ctl, char* out, size_t cap) {
    try {
        if (!ctl || !out || cap == 0) {
            return -1;
        }
        MnpControlImpl* im = as_impl(ctl);
        std::lock_guard<std::mutex> lk(im->mu);
        if (im->cmds.empty()) {
            return 0;
        }
        std::string s = im->cmds.front();
        im->cmds.pop_front();
        return static_cast<int>(copy_out(s, out, cap));
    } catch (...) {
        return -1;
    }
}

void mnp_ctl_emit(MnpControl* ctl, int event, double arg, const char* str) {
    if (!ctl) {
        return;
    }
    try {
        MnpControlImpl* im = as_impl(ctl);
        std::string sv;
        if (str) sv = str;
        std::lock_guard<std::mutex> lk(im->mu);
        if (im->events.size() >= kMaxEvents) {
            im->events.pop_front();  // 丢弃最旧事件（订阅者缺席）
        }
        Ev e;
        e.event = event;
        e.arg = arg;
        e.str = std::move(sv);
        im->events.push_back(std::move(e));
    } catch (...) {
    }
}

int mnp_ctl_poll(MnpControl* ctl, int* event, double* arg,
                 char* str_buf, size_t str_cap) {
    try {
        if (!ctl || !event) {
            return -1;
        }
        MnpControlImpl* im = as_impl(ctl);
        std::lock_guard<std::mutex> lk(im->mu);
        if (im->events.empty()) {
            return 0;
        }
        Ev e = std::move(im->events.front());
        im->events.pop_front();
        *event = e.event;
        if (arg) {
            *arg = e.arg;
        }
        if (str_buf && str_cap > 0) {
            copy_out(e.str, str_buf, str_cap);
        }
        return 1;
    } catch (...) {
        return -1;
    }
}

int mnp_ctl_set_state(MnpControl* ctl, const char* key, const char* value) {
    try {
        if (!ctl || !key || !value) {
            return -1;
        }
        std::string k(key);
        std::string v(value);
        if (k.size() > kMaxStateKeyLen || v.size() > kMaxStateValueLen) {
            return -1;
        }
        MnpControlImpl* im = as_impl(ctl);
        std::lock_guard<std::mutex> lk(im->mu);
        auto it = im->state.find(k);
        if (it == im->state.end() && im->state.size() >= kMaxStateKeys) {
            return -1;
        }
        size_t total = k.size() + v.size();
        for (const auto& kv : im->state) {
            if (kv.first != k) total += kv.first.size() + kv.second.size();
        }
        if (total > kMaxStateBytes) {
            return -1;
        }
        if (it == im->state.end()) {
            im->state.emplace(std::move(k), std::move(v));
        } else {
            it->second = std::move(v);
        }
        return 0;
    } catch (...) {
        return -1;
    }
}

void mnp_ctl_set_state_provider(MnpControl* ctl, MnpStateProviderFn fn,
                                void* user) {
    if (!ctl) {
        return;
    }
    try {
        MnpControlImpl* im = as_impl(ctl);
        std::unique_lock<std::mutex> lk(im->mu);
        // 先摘掉旧 provider 并等在途旧回调结束（同线程重入只等其它线程），
        // 再发布新 provider，避免调用方释放旧 user 后仍被回调访问。
        clearProviderLocked(lk, im);
        if (fn) {
            im->provider = fn;
            im->provider_user = user;
        }
    } catch (...) {
    }
}

int mnp_ctl_get_state(MnpControl* ctl, const char* key, char* buf, size_t cap) {
    try {
        if (!ctl || !key || !buf || cap == 0) {
            return -1;
        }
        MnpControlImpl* im = as_impl(ctl);
        // 提供者回调放在锁外：它可能读正在运行的管线，不能与命令/状态锁互相等待。
        MnpStateProviderFn fn = nullptr;
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            fn = im->provider;
            user = im->provider_user;
            if (fn) {
                ++im->provider_calls;
                ++im->provider_threads[std::this_thread::get_id()];
            }
        }
        ProviderCallGuard guard{im, fn != nullptr, std::this_thread::get_id()};
        if (fn) {
            const int n = fn(user, key, buf, cap);
            if (n > 0) {
                // 与 readStateBatch 同口径：C ABI provider 允许只写 n 字节不写
                // '\0'，这里按返回长度补终止符并把返回值钳到实际写入长度，
                // 防止调用方 atof/printf 越界读到 buf 上残留字节。
                const size_t len = (size_t)n < cap ? (size_t)n : cap - 1;
                buf[len] = '\0';
                return (int)len;
            }
        }
        std::lock_guard<std::mutex> lk(im->mu);
        auto it = im->state.find(key);
        if (it == im->state.end()) {
            return 0;  // 未知 key
        }
        return static_cast<int>(copy_out(it->second, buf, cap));
    } catch (...) {
        return -1;
    }
}

void mnp_ctl_reset(MnpControl* ctl) {
    if (!ctl) {
        return;
    }
    try {
        MnpControlImpl* im = as_impl(ctl);
        std::lock_guard<std::mutex> lk(im->mu);
        im->cmds.clear();
        im->events.clear();
        im->state.clear();
    } catch (...) {
    }
}

}  // extern "C"