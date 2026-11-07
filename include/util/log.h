// 【修改320】进程内日志分级：默认只打用户需要的信息，诊断行进环形缓冲；
// 首次 ERROR 自动把最近一段诊断落盘。不是公共 ABI，不供插件/宿主链接。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace jishi::log {

enum class Level : int { Error = 0, Warn = 1, Info = 2, Debug = 3 };
enum class Sink { Out, Err };

struct Entry {
    std::chrono::steady_clock::time_point at;
    Level level;
    Sink sink;
    std::string line;
};

inline constexpr size_t kRingCap = 8192;

inline std::atomic<int>& levelRef() { static std::atomic<int> v{static_cast<int>(Level::Info)}; return v; }
inline std::atomic<bool>& ringEnabledRef() { static std::atomic<bool> v{true}; return v; }
inline std::atomic<bool>& dumpStartedRef() { static std::atomic<bool> v{false}; return v; }
inline std::mutex& mutexRef() { static std::mutex m; return m; }
inline std::deque<Entry>& ringRef() { static std::deque<Entry> r; return r; }
inline std::ofstream& fileRef() { static std::ofstream f; return f; }
inline std::string& filePathRef() { static std::string p; return p; }
inline std::chrono::steady_clock::time_point& startRef() {
    static std::chrono::steady_clock::time_point t{};
    return t;
}

inline Level level() { return static_cast<Level>(levelRef().load(std::memory_order_relaxed)); }
// 【修改322】统一布尔开关：0=关，1/其他非空=开，未设=调用方默认。
inline bool envOn(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && v[0] != '0';
}
inline bool enabled(Level lv) {
    return static_cast<int>(lv) <= levelRef().load(std::memory_order_relaxed);
}
inline bool debugEnabled() { return enabled(Level::Debug); }

inline Level parseLevel(const char* s) {
    if (!s || !*s) return Level::Info;
    if (std::strcmp(s, "debug") == 0 || std::strcmp(s, "trace") == 0) return Level::Debug;
    if (std::strcmp(s, "warn") == 0 || std::strcmp(s, "warning") == 0) return Level::Warn;
    if (std::strcmp(s, "error") == 0 || std::strcmp(s, "quiet") == 0) return Level::Error;
    return Level::Info;
}

inline void init() {
    static std::once_flag once;
    std::call_once(once, [] {
        startRef() = std::chrono::steady_clock::now();
        const char* lv = std::getenv("MNP_LOG_LEVEL");
        if (lv && *lv) {
            levelRef().store(static_cast<int>(parseLevel(lv)), std::memory_order_relaxed);
        } else if (envOn("MNP_SYNCDBG")) {
            // 兼容既有门禁：MNP_SYNCDBG=1 等价于 debug（但不再单独控制某几行）。
            levelRef().store(static_cast<int>(Level::Debug), std::memory_order_relaxed);
        }
        const char* ring = std::getenv("MNP_LOG_RING");
        if (ring && ring[0] == '0') ringEnabledRef().store(false, std::memory_order_relaxed);
        const char* fp = std::getenv("MNP_LOG_FILE");
        if (fp && *fp) {
            filePathRef() = fp;
            fileRef().open(std::filesystem::path(fp),
                           std::ios::out | std::ios::app | std::ios::binary);
        }
    });
}

inline void setLevel(Level lv) {
    init();
    levelRef().store(static_cast<int>(lv), std::memory_order_relaxed);
}

inline const char* levelName(Level lv) {
    switch (lv) {
        case Level::Error: return "ERROR";
        case Level::Warn: return "WARN";
        case Level::Info: return "INFO";
        case Level::Debug: return "DEBUG";
    }
    return "INFO";
}

inline void dumpRing(const char* reason) noexcept;

inline void storeLine(Level lv, Sink sink, std::string&& line) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutexRef());
    if (ringEnabledRef().load(std::memory_order_relaxed)) {
        ringRef().push_back(Entry{now, lv, sink, line});
        while (ringRef().size() > kRingCap) ringRef().pop_front();
    }
    if (fileRef().is_open()) {
        const double sec = std::chrono::duration<double>(now - startRef()).count();
        char stamp[48];
        std::snprintf(stamp, sizeof(stamp), "[+%9.3fs] ", sec);
        fileRef() << stamp << line << '\n';
        fileRef().flush();
    }
}

inline void emitText(Level lv, Sink sink, const char* tag, std::string text) noexcept {
    init();
    std::string line;
    line.reserve(std::strlen(tag) + text.size() + 4);
    line += '[';
    line += tag;
    line += "] ";
    line += text;
    storeLine(lv, sink, std::string(line));
    if (enabled(lv)) {
        std::FILE* f = (sink == Sink::Err) ? stderr : stdout;
        std::fprintf(f, "%s\n", line.c_str());
        std::fflush(f);
    }
    if (lv == Level::Error) dumpRing("error");
}

inline void emit(Level lv, Sink sink, const char* tag, const char* fmt, ...) noexcept {
    init();
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    std::string body(static_cast<size_t>(n), '\0');
    std::vsnprintf(body.data(), body.size() + 1, fmt, ap2);
    va_end(ap2);
    emitText(lv, sink, tag, std::move(body));
}

inline void line(Level lv, Sink sink, const char* tag, const std::string& text) noexcept {
    emitText(lv, sink, tag, text);
}

inline void dumpRing(const char* reason) noexcept {
    init();
    if (!ringEnabledRef().load(std::memory_order_relaxed)) return;
    if (dumpStartedRef().exchange(true)) return;

    std::deque<Entry> copy;
    {
        std::lock_guard<std::mutex> lock(mutexRef());
        copy = ringRef();
    }
    if (copy.empty()) return;

    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) dir = std::filesystem::current_path(ec);
#ifdef _WIN32
    const long pid = static_cast<long>(_getpid());
#else
    const long pid = static_cast<long>(getpid());
#endif
    const long long uid = static_cast<long long>(
        std::chrono::system_clock::now().time_since_epoch().count());
    char name[96];
    std::snprintf(name, sizeof(name), "mnp_diag_%ld_%lld.log", pid, uid);
    const std::filesystem::path path = dir / name;

    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        std::fprintf(stderr, "[Diag] 诊断落盘失败：无法打开 %s\n", path.string().c_str());
        return;
    }
    out << "# MyNextPlayer diagnostics\n";
    out << "# reason=" << (reason ? reason : "?") << " pid=" << pid
        << " level=" << levelName(level()) << " entries=" << copy.size() << "\n";
    const auto base = copy.front().at;
    for (const auto& e : copy) {
        const double sec = std::chrono::duration<double>(e.at - base).count();
        char stamp[48];
        std::snprintf(stamp, sizeof(stamp), "[+%9.3fs] ", sec);
        out << stamp << e.line << '\n';
    }
    out.close();
    std::fprintf(stderr, "[Diag] 最近 %zu 条诊断已保存: %s\n", copy.size(),
                 path.string().c_str());
    std::fflush(stderr);
}

}  // namespace jishi::log

#define MNP_LOGD_OUT(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Debug, ::jishi::log::Sink::Out, tag, __VA_ARGS__)
#define MNP_LOGD_ERR(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Debug, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGI_OUT(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Info, ::jishi::log::Sink::Out, tag, __VA_ARGS__)
#define MNP_LOGI_ERR(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Info, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGW_ERR(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Warn, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGE_ERR(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Error, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGE_OUT(tag, ...) \
    ::jishi::log::emit(::jishi::log::Level::Error, ::jishi::log::Sink::Out, tag, __VA_ARGS__)

#define MNP_LOG_STREAM(lv, sink, tag, ...)                          \
    do {                                                           \
        std::ostringstream mnp_log_oss;                            \
        mnp_log_oss << __VA_ARGS__;                                \
        ::jishi::log::line(lv, sink, tag, mnp_log_oss.str());      \
    } while (0)
#define MNP_LOGD_STREAM_OUT(tag, ...) \
    MNP_LOG_STREAM(::jishi::log::Level::Debug, ::jishi::log::Sink::Out, tag, __VA_ARGS__)
#define MNP_LOGD_STREAM_ERR(tag, ...) \
    MNP_LOG_STREAM(::jishi::log::Level::Debug, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGI_STREAM_OUT(tag, ...) \
    MNP_LOG_STREAM(::jishi::log::Level::Info, ::jishi::log::Sink::Out, tag, __VA_ARGS__)
#define MNP_LOGW_STREAM_ERR(tag, ...) \
    MNP_LOG_STREAM(::jishi::log::Level::Warn, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
#define MNP_LOGE_STREAM_ERR(tag, ...) \
    MNP_LOG_STREAM(::jishi::log::Level::Error, ::jishi::log::Sink::Err, tag, __VA_ARGS__)
