// =====================================================================
// C ABI 控制接口（宿主侧）实现
//
// 命令：CommandBus::parse 做语法校验 → 入队（宿主主循环 pump 后执行）
// 事件：宿主 emit → 客户端 poll（FIFO，字符串按值拷贝，无生命周期问题）
// 状态：宿主 set_state → 客户端 get_state（近似读快照）
// 所有共享结构由互斥锁保护；事件队列上限 256 条防订阅者缺席时无限增长。
// =====================================================================
#include "control/mnp_control.h"

#include <cstring>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "core/plugin/command_bus.h"

namespace {

struct Ev {
    int event = 0;
    double arg = 0.0;
    std::string str;
};

struct MnpControlImpl {
    std::mutex mu;
    std::deque<std::string> cmds;
    std::deque<Ev> events;
    std::unordered_map<std::string, std::string> state;
    MnpStateProviderFn provider = nullptr;
    void* provider_user = nullptr;
    int provider_calls = 0;
    std::condition_variable provider_cv;
    // 【复审修复】默认句柄是函数内静态对象，delete 它是 UB——标记后 destroy 跳过
    bool is_default = false;
};

constexpr size_t kMaxEvents = 256;
constexpr size_t kMaxCmds = 128;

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
    ~ProviderCallGuard() {
        if (!active) return;
        std::lock_guard<std::mutex> lk(im->mu);
        --im->provider_calls;
        if (im->provider_calls == 0) im->provider_cv.notify_all();
    }
};

}  // namespace

extern "C" {

int mnp_ctl_version(void) {
    return MNP_CONTROL_ABI_VERSION;
}

MnpControl* mnp_ctl_create(void) {
    return static_cast<MnpControl*>(static_cast<void*>(new MnpControlImpl()));
}

void mnp_ctl_destroy(MnpControl* ctl) {
    if (!ctl) return;
    MnpControlImpl* im = as_impl(ctl);
    if (im->is_default) {
        // 默认句柄归库所有（静态存储），销毁请求按幂等 no-op 处理
        return;
    }
    {
        std::unique_lock<std::mutex> lk(im->mu);
        im->provider = nullptr;
        im->provider_user = nullptr;
        im->provider_cv.wait(lk, [&] { return im->provider_calls == 0; });
    }
    delete im;
}

MnpControl* mnp_ctl_default(void) {
    // 进程内单例：函数内静态，退出时析构（播放器单会话语义）
    static MnpControlImpl inst;
    inst.is_default = true;
    return static_cast<MnpControl*>(static_cast<void*>(&inst));
}

int mnp_ctl_command(MnpControl* ctl, const char* cmd) {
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
}

int mnp_ctl_pump(MnpControl* ctl, char* out, size_t cap) {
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
}

void mnp_ctl_emit(MnpControl* ctl, int event, double arg, const char* str) {
    if (!ctl) {
        return;
    }
    MnpControlImpl* im = as_impl(ctl);
    std::lock_guard<std::mutex> lk(im->mu);
    if (im->events.size() >= kMaxEvents) {
        im->events.pop_front();  // 丢弃最旧事件（订阅者缺席）
    }
    Ev e;
    e.event = event;
    e.arg = arg;
    if (str) {
        e.str = str;
    }
    im->events.push_back(std::move(e));
}

int mnp_ctl_poll(MnpControl* ctl, int* event, double* arg,
                 char* str_buf, size_t str_cap) {
    if (!ctl || !event) {
        return -1;
    }
    MnpControlImpl* im = as_impl(ctl);
    std::lock_guard<std::mutex> lk(im->mu);
    if (im->events.empty()) {
        return 0;
    }
    Ev e = im->events.front();
    im->events.pop_front();
    *event = e.event;
    if (arg) {
        *arg = e.arg;
    }
    if (str_buf && str_cap > 0) {
        copy_out(e.str, str_buf, str_cap);
    }
    return 1;
}

int mnp_ctl_set_state(MnpControl* ctl, const char* key, const char* value) {
    if (!ctl || !key || !value) {
        return -1;
    }
    MnpControlImpl* im = as_impl(ctl);
    std::lock_guard<std::mutex> lk(im->mu);
    im->state[key] = value;
    return 0;
}

void mnp_ctl_set_state_provider(MnpControl* ctl, MnpStateProviderFn fn,
                                void* user) {
    if (!ctl) {
        return;
    }
    MnpControlImpl* im = as_impl(ctl);
    std::unique_lock<std::mutex> lk(im->mu);
    if (!fn && im->provider) {
        im->provider = nullptr;
        im->provider_user = nullptr;
        im->provider_cv.wait(lk, [&] { return im->provider_calls == 0; });
        return;
    }
    im->provider = fn;
    im->provider_user = user;
}

int mnp_ctl_get_state(MnpControl* ctl, const char* key, char* buf, size_t cap) {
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
        if (fn) ++im->provider_calls;
    }
    ProviderCallGuard guard{im, fn != nullptr};
    if (fn) {
        const int n = fn(user, key, buf, cap);
        if (n > 0) {
            return n;
        }
    }
    std::lock_guard<std::mutex> lk(im->mu);
    auto it = im->state.find(key);
    if (it == im->state.end()) {
        return 0;  // 未知 key
    }
    return static_cast<int>(copy_out(it->second, buf, cap));
}

void mnp_ctl_reset(MnpControl* ctl) {
    if (!ctl) {
        return;
    }
    MnpControlImpl* im = as_impl(ctl);
    std::lock_guard<std::mutex> lk(im->mu);
    im->cmds.clear();
    im->events.clear();
}

}  // extern "C"
