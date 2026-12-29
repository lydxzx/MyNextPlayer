// 进程内日志分级：默认只打用户需要的信息，诊断行进环形缓冲；
// 首次 ERROR 自动把最近一段诊断落盘。文件落盘批量刷新（Warn/Error 立即刷），
// 默认日志文件只写当前级别放行的行；显式 MNP_LOG_FILE 仍收全级别。
// 不是公共 ABI，不供插件/宿主链接。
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
#include <io.h>
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// 编译期格式检查：GCC/Clang 认 __attribute__((__format__))，能在编译期抓出
// "格式串与参数不匹配"（C 侧 mnp_log_c.h 用同名宏，语义一致）。
// 原型名用保留拼写 __printf__：与 printf 完全等价，但不会把裸输出门禁
// （tools/check_logs.py 的 bare ratchet）误判成新增 printf 调用。
// MSVC 没有等价的用户函数属性，这里退化为空——不影响功能，只是少了这道静态网。
#ifndef MNP_LOG_PRINTF_ATTR
#if defined(__GNUC__) || defined(__clang__)
#define MNP_LOG_PRINTF_ATTR(fmt_idx, arg_idx) \
    __attribute__((__format__(__printf__, fmt_idx, arg_idx)))
#else
#define MNP_LOG_PRINTF_ATTR(fmt_idx, arg_idx)
#endif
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
// 单个日志文件上限 8MB：长时间播放时滚动一份 <name>.1，避免无限增长。
inline constexpr long long kLogMaxBytes = 8LL * 1024 * 1024;
// 日志文件批量刷盘：热路径不再每行 flush（Windows 重定向/落盘同步写会偶发
// 阻塞 100~200ms，曾把渲染线程卡住导致音画同步连丢数帧）。Error/Warn 立即刷。
inline constexpr long long kFileFlushIntervalMs = 200;
inline constexpr long long kFileFlushBytes = 64LL * 1024;

inline std::atomic<int>& levelRef() { static std::atomic<int> v{static_cast<int>(Level::Info)}; return v; }
inline std::atomic<bool>& ringEnabledRef() { static std::atomic<bool> v{true}; return v; }
inline std::atomic<bool>& fileAllLevelsRef() { static std::atomic<bool> v{false}; return v; }
inline std::atomic<bool>& dumpStartedRef() { static std::atomic<bool> v{false}; return v; }
inline std::mutex& mutexRef() { static std::mutex m; return m; }
inline std::deque<Entry>& ringRef() { static std::deque<Entry> r; return r; }
inline std::ofstream& fileRef() { static std::ofstream f; return f; }
inline std::string& filePathRef() { static std::string p; return p; }
inline std::string& fileHeaderRef() { static std::string h; return h; }
inline long long& fileBytesRef() { static long long n = 0; return n; }
inline long long& filePendingRef() { static long long n = 0; return n; }
inline std::chrono::steady_clock::time_point& fileLastFlushRef() {
    static std::chrono::steady_clock::time_point t{};
    return t;
}
inline bool& fileOpenedRef() { static bool b = false; return b; }
inline bool& headerWrittenRef() { static bool b = false; return b; }
inline std::chrono::steady_clock::time_point& startRef() {
    static std::chrono::steady_clock::time_point t{};
    return t;
}

inline Level level() { return static_cast<Level>(levelRef().load(std::memory_order_relaxed)); }
// 统一布尔开关：0=关，1/其他非空=开，未设=调用方默认。
inline bool envOn(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && v[0] != '0';
}
inline bool enabled(Level lv) {
    return static_cast<int>(lv) <= levelRef().load(std::memory_order_relaxed);
}
inline bool debugEnabled() { return enabled(Level::Debug); }
// 文件落盘策略：显式 MNP_LOG_FILE 保留“所有级别（含 debug）”取证契约；
// 播放器默认 jishi_player.log 只写当前级别放行的行（debug 仍进环形缓冲供
// ERROR/stall dump），避免默认 info 播放时把逐帧调试日志同步写盘。
inline bool fileAcceptsLevel(bool allLevels, Level msg, Level cur) {
    return allLevels || static_cast<int>(msg) <= static_cast<int>(cur);
}
// 消息是否至少有一个去处：控制台放行、环形缓冲在录、或显式全级别日志文件。
// 默认 info 下 ring 默认开启，所以 debug 仍会格式化进环形缓冲（保留诊断），
// 但不再进入默认日志文件；关掉 ring（MNP_LOG_RING=0）且控制台/文件都不要时
// 可以在格式化前直接返回。
inline bool needMessage(Level lv) {
    return enabled(lv) || ringEnabledRef().load(std::memory_order_relaxed) ||
           fileAllLevelsRef().load(std::memory_order_relaxed);
}

inline Level parseLevel(const char* s) {
    if (!s || !*s) return Level::Info;
    if (std::strcmp(s, "debug") == 0 || std::strcmp(s, "trace") == 0) return Level::Debug;
    if (std::strcmp(s, "warn") == 0 || std::strcmp(s, "warning") == 0) return Level::Warn;
    if (std::strcmp(s, "error") == 0 || std::strcmp(s, "quiet") == 0) return Level::Error;
    return Level::Info;
}

// 平台差异之一：日志目录按系统规范取，不硬编码用户路径。
//   Windows: %LOCALAPPDATA%\MyNextPlayer\logs\
//   Linux  : $XDG_STATE_HOME/MyNextPlayer/logs/，未设置回落 ~/.local/state/...
inline std::filesystem::path defaultLogDir() {
#ifdef _WIN32
    const char* lad = std::getenv("LOCALAPPDATA");
    std::error_code ec;
    const std::filesystem::path base =
        (lad && *lad) ? std::filesystem::path(lad)
                      : std::filesystem::temp_directory_path(ec);
    return base / "MyNextPlayer" / "logs";
#else
    const char* xdg = std::getenv("XDG_STATE_HOME");
    std::error_code ec;
    std::filesystem::path base;
    if (xdg && *xdg) {
        base = std::filesystem::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = (home && *home) ? std::filesystem::path(home)
                               : std::filesystem::current_path(ec);
        base /= ".local/state";
    }
    return base / "MyNextPlayer" / "logs";
#endif
}

// 平台差异之二：控制台这一路是否要写。
// Windows：GUI 双击时标准输出句柄不存在；有句柄（控制台/重定向/管道）就写。
// Linux：TTY 或有效重定向都写——门禁脚本靠管道抓输出，不能只认 isatty。
inline bool consoleAvailable() {
    static const bool v = [] {
#ifdef _WIN32
        const intptr_t out = _get_osfhandle(_fileno(stdout));
        const intptr_t err = _get_osfhandle(_fileno(stderr));
        return (out != -1 && out != 0) || (err != -1 && err != 0);
#else
        if (isatty(STDOUT_FILENO) || isatty(STDERR_FILENO)) return true;
        struct stat st {};
        return fstat(STDOUT_FILENO, &st) == 0;
#endif
    }();
    return v;
}

// 以下三个函数在持有 mutexRef() 时调用。
inline void flushFileLocked(std::chrono::steady_clock::time_point now) {
    if (!fileRef().is_open()) return;
    fileRef().flush();
    filePendingRef() = 0;
    fileLastFlushRef() = now;
}

inline void writeHeaderLocked() {
    if (!fileRef().is_open()) return;
    if (fileHeaderRef().empty() || headerWrittenRef()) return;
    fileRef() << fileHeaderRef() << '\n';
    fileBytesRef() += static_cast<long long>(fileHeaderRef().size()) + 1;
    filePendingRef() += static_cast<long long>(fileHeaderRef().size()) + 1;
    headerWrittenRef() = true;
    fileRef().flush();
    filePendingRef() = 0;
    fileLastFlushRef() = std::chrono::steady_clock::now();
}

inline void rotateLocked() {
    const std::string path = filePathRef();
    if (path.empty()) return;
    fileRef().close();
    filePendingRef() = 0;
    std::error_code ec;
    const std::string rolled = path + ".1";
    std::filesystem::remove(rolled, ec);
    std::filesystem::rename(path, rolled, ec);
    fileRef().open(path, std::ios::out | std::ios::app | std::ios::binary);
    if (!fileRef().is_open()) return;
    fileBytesRef() = 0;
    headerWrittenRef() = false;
    writeHeaderLocked();   // 新文件仍以构建标识开头
}

inline void openLogFileLocked(const char* buildLine) {
    if (buildLine && *buildLine) fileHeaderRef() = buildLine;
    if (fileOpenedRef()) {
        writeHeaderLocked();   // 文件已由别的入口打开：补写本进程首行
        return;
    }
    fileOpenedRef() = true;

    const char* fp = std::getenv("MNP_LOG_FILE");
    const bool explicitFile = (fp && *fp);
    std::string path;
    if (explicitFile) {
        path = fp;
    } else if (buildLine) {
        // 播放器默认落盘；测试/工具未显式指定时维持"不落盘"的旧行为。
        path = (defaultLogDir() / "jishi_player.log").string();
    } else {
        return;
    }

    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    fileRef().open(p, std::ios::out | std::ios::app | std::ios::binary);
    if (!fileRef().is_open()) return;
    fileAllLevelsRef().store(explicitFile, std::memory_order_relaxed);
    filePathRef() = p.string();
    fileBytesRef() = 0;
    const auto sz = std::filesystem::file_size(p, ec);
    if (!ec) fileBytesRef() = static_cast<long long>(sz);
    filePendingRef() = 0;
    fileLastFlushRef() = std::chrono::steady_clock::now();
    writeHeaderLocked();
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
        // MNP_LOG_FILE 仍在任意进程里生效（测试/门禁指定路径）。
        if (std::getenv("MNP_LOG_FILE")) {
            std::lock_guard<std::mutex> lock(mutexRef());
            openLogFileLocked(nullptr);
        }
    });
}

// 播放器入口：接管默认日志文件（首行写构建标识），控制台另行按条件输出。
inline void initPlayer(const char* buildLine) {
    init();
    std::lock_guard<std::mutex> lock(mutexRef());
    openLogFileLocked(buildLine);
}

inline const std::string& filePath() { return filePathRef(); }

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
        const bool writeThis = fileAcceptsLevel(
            fileAllLevelsRef().load(std::memory_order_relaxed), lv,
            static_cast<Level>(levelRef().load(std::memory_order_relaxed)));
        if (!writeThis) return;
        const double sec = std::chrono::duration<double>(now - startRef()).count();
        char stamp[48];
        std::snprintf(stamp, sizeof(stamp), "[+%9.3fs] ", sec);
        fileRef() << stamp << line << '\n';
        const long long added = static_cast<long long>(std::strlen(stamp)) +
                                static_cast<long long>(line.size()) + 1;
        fileBytesRef() += added;
        filePendingRef() += added;
        const bool urgent = static_cast<int>(lv) <= static_cast<int>(Level::Warn);
        const auto sinceFlushMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - fileLastFlushRef()).count();
        if (urgent || filePendingRef() >= kFileFlushBytes ||
            sinceFlushMs >= kFileFlushIntervalMs) {
            fileRef().flush();
            filePendingRef() = 0;
            fileLastFlushRef() = now;
        }
        if (fileBytesRef() >= kLogMaxBytes) rotateLocked();
    }
}

inline void flushFile() noexcept {
    init();
    std::lock_guard<std::mutex> lock(mutexRef());
    flushFileLocked(std::chrono::steady_clock::now());
}

inline void emitText(Level lv, Sink sink, const char* tag, std::string text) noexcept {
    init();
    if (!needMessage(lv)) return;
    std::string line;
    line.reserve(std::strlen(tag) + text.size() + 4);
    line += '[';
    line += tag;
    line += "] ";
    line += text;
    storeLine(lv, sink, std::string(line));
    if (enabled(lv) && consoleAvailable()) {
        std::FILE* f = (sink == Sink::Err) ? stderr : stdout;
        std::fprintf(f, "%s\n", line.c_str());
        std::fflush(f);
    }
    if (lv == Level::Error) dumpRing("error");
}

// 格式化的公共实现（C 桥 mnp_log_emit_c 也走这里，避免两处各写一套）。
// 先写栈缓冲：绝大多数日志一行就够，省掉"先量长度再分配"的第一遍 vsnprintf
// 与那次堆分配；只有超长才回落到堆。终止符用 n+1 容量显式留出——
// 旧实现给 std::string 只分配 n 字节、却让 vsnprintf 写 n+1 字节（越界 1 字节，
// 属未定义行为，只是靠标准库实现兜着不炸）。
// 注意第二个属性参数：这个重载的最后一个形参是 va_list，不是 ...。
// GCC/Clang 的 __format__ 规定「va_list 版本第三个参数必须写 0」，写首个可变
// 参的序号会被判为 "does not refer to a variable argument list" 直接编译失败
// （MSVC 上该属性宏为空，本机永远看不到这个错，只有 Linux/CI 会炸）。
MNP_LOG_PRINTF_ATTR(4, 0)
inline void emitV(Level lv, Sink sink, const char* tag, const char* fmt,
                  va_list ap) noexcept {
    init();
    if (!needMessage(lv)) return;
    char stackbuf[512];
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(stackbuf, sizeof(stackbuf), fmt, ap2);
    va_end(ap2);
    if (n < 0) return;
    if (static_cast<size_t>(n) < sizeof(stackbuf)) {
        emitText(lv, sink, tag, std::string(stackbuf, static_cast<size_t>(n)));
        return;
    }
    std::string body(static_cast<size_t>(n) + 1, '\0');   // +1 = 终止符
    std::vsnprintf(body.data(), body.size(), fmt, ap);
    body.resize(static_cast<size_t>(n));
    emitText(lv, sink, tag, std::move(body));
}

MNP_LOG_PRINTF_ATTR(4, 5)
inline void emit(Level lv, Sink sink, const char* tag, const char* fmt, ...) noexcept {
    va_list ap;
    va_start(ap, fmt);
    emitV(lv, sink, tag, fmt, ap);
    va_end(ap);
}

inline void line(Level lv, Sink sink, const char* tag, const std::string& text) noexcept {
    init();
    if (!needMessage(lv)) return;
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
        flushFileLocked(std::chrono::steady_clock::now());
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
        ::jishi::log::init();                                      \
        if (::jishi::log::needMessage(lv)) {                       \
            std::ostringstream mnp_log_oss;                        \
            mnp_log_oss << __VA_ARGS__;                            \
            ::jishi::log::line(lv, sink, tag, mnp_log_oss.str());  \
        }                                                          \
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
