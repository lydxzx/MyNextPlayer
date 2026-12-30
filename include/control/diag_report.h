#ifndef JISHI_CONTROL_DIAG_REPORT_H
#define JISHI_CONTROL_DIAG_REPORT_H

// 脱敏播放诊断报告（IPC `diag` / 播放诊断仪第一切片）：纯组装 + 解析工具，
// 头文件内实现以便 logic 测试直接编译。
//
// 脱敏口径（硬约束）：
//   · 报告只由白名单字段组成，**不含任何路径/URL/媒体名/设备全名**；
//   · 所有字符串字段（version/build/platform/后端名）必须过 diagSanitizeToken：
//     只允许 [A-Za-z0-9._+-]，其余任何字符（含路径分隔符、空格、中文）整串
//     替换为 "redacted" ⇒ 用户路径不可能以明文进入报告；
//   · 数值来自 state 键文本，解析失败/非有限一律回落到 -1（"不可用"），
//     不把 NaN/Inf 写进 JSON（保持单行合法 JSON）。
//   · 输出保证单行，可直接作为 IPC 行协议应答。

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "mnp/version.h"
#include "pipeline/startup_probe.h"   // Windows: K32GetProcessMemoryInfo 手写布局

#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

namespace jishi { namespace control {

#define MNP_DIAG_STR_HELPER(x) #x
#define MNP_DIAG_STR(x) MNP_DIAG_STR_HELPER(x)

// 版本号 = 客户端 API 版本 major.minor（与 include/mnp/version.h 单一来源）。
inline std::string diagAppVersion() {
    return std::string(MNP_DIAG_STR(MNP_CLIENT_API_MAJOR) "." MNP_DIAG_STR(MNP_CLIENT_API_MINOR));
}

// 构建 head：产品目标由 CMake 注入 MNP_BUILD_HEAD；测试目标未注入时为 unknown。
// 只读编译期常量，避免让独立的 mnp_control.dll 为取一个字符串去链 diag_ring.cpp。
inline std::string diagBuildHead() {
#ifdef MNP_BUILD_HEAD
    return std::string(MNP_BUILD_HEAD);
#else
    return std::string("unknown");
#endif
}

// 脱敏 token：只放行 [A-Za-z0-9._+-]；空串 → "unknown"，含其它字符 → "redacted"。
inline std::string diagSanitizeToken(const std::string& s) {
    if (s.empty()) return "unknown";
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == '-' || c == '+';
        if (!ok) return "redacted";
    }
    return s;
}

inline long long diagParseInt(const std::string& s, long long fallback) {
    if (s.empty()) return fallback;
    errno = 0;
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return fallback;
    return v;
}

inline double diagParseDouble(const std::string& s, double fallback) {
    if (s.empty()) return fallback;
    errno = 0;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (errno != 0 || end == s.c_str() || *end != '\0' || !std::isfinite(v)) {
        return fallback;
    }
    return v;
}

// 进程 RSS（MB）；取不到返回 -1。
// Windows：K32GetProcessMemoryInfo 的 WorkingSetSize（与日志 MEM 口径一致）；
// Linux：/proc/self/statm 的驻留页数。
inline double diagProcessRssMb() {
#ifdef _WIN32
    // 与日志 MEM 口径同一个探针：WorkingSetSize（非私有字节）。
    const MnpProbeMem m = mnpStartupProbeMem();
    if (m.ok && m.ws_bytes > 0) {
        return (double)m.ws_bytes / (1024.0 * 1024.0);
    }
    return -1.0;
#else
    FILE* fp = std::fopen("/proc/self/statm", "r");
    if (!fp) return -1.0;
    long pages = 0, resident = 0;
    const int ok = std::fscanf(fp, "%ld %ld", &pages, &resident);
    std::fclose(fp);
    if (ok != 2 || resident <= 0) return -1.0;
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return -1.0;
    return (double)resident * (double)page / (1024.0 * 1024.0);
#endif
}

struct DiagReport {
    std::string version;   // API 版本 major.minor
    std::string build;     // 构建 head；未注入时为 "unknown"
    std::string platform;  // windows / linux / other
    double rss_mb = -1.0;
    long long renders = -1;
    long long drops = -1;
    double fps = -1.0;
    int queue = -1;
    double sync_diff_ms = -1.0;
    double decode_ms = -1.0;
    double render_ms = -1.0;
    double gpu_pass_ms = -1.0;
    std::string decode_backend;
    std::string render_backend;
    std::string stall_cause = "none";
    int width = 0;
    int height = 0;
    int paused = 0;
    int eof = 0;
};

inline std::string diagReportJson(const DiagReport& r) {
    const double rss = std::isfinite(r.rss_mb) ? r.rss_mb : -1.0;
    const double fps = std::isfinite(r.fps) ? r.fps : -1.0;
    const double sd = std::isfinite(r.sync_diff_ms) ? r.sync_diff_ms : -1.0;
    const double dec = std::isfinite(r.decode_ms) ? r.decode_ms : -1.0;
    const double ren = std::isfinite(r.render_ms) ? r.render_ms : -1.0;
    const double gpu = std::isfinite(r.gpu_pass_ms) ? r.gpu_pass_ms : -1.0;
    char buf[1280];
    std::snprintf(
        buf, sizeof(buf),
        "{\"schema\":1,\"version\":\"%s\",\"build\":\"%s\",\"platform\":\"%s\","
        "\"rss_mb\":%.1f,\"renders\":%lld,\"drops\":%lld,\"fps\":%.2f,\"queue\":%d,"
        "\"sync_diff_ms\":%.3f,\"decode_ms\":%.3f,\"render_ms\":%.3f,"
        "\"gpu_pass_ms\":%.3f,\"decode_backend\":\"%s\",\"render_backend\":\"%s\","
        "\"stall_cause\":\"%s\",\"width\":%d,\"height\":%d,\"paused\":%d,\"eof\":%d}",
        diagSanitizeToken(r.version).c_str(), diagSanitizeToken(r.build).c_str(),
        diagSanitizeToken(r.platform).c_str(), rss, r.renders, r.drops, fps, r.queue,
        sd, dec, ren, gpu, diagSanitizeToken(r.decode_backend).c_str(),
        diagSanitizeToken(r.render_backend).c_str(),
        diagSanitizeToken(r.stall_cause).c_str(),
        r.width, r.height, r.paused, r.eof);
    return std::string(buf);
}

// 用状态查询回调组装完整报告（IPC `diag` / PlayerController / C ABI 共用）。
// 字段顺序与 diagReportJson 白名单一一对应；回调未知键可返回空串。
template <typename QueryFn>
inline DiagReport diagBuildReport(QueryFn&& query) {
    DiagReport r;
    r.version = diagAppVersion();
    r.build = diagBuildHead();
#if defined(_WIN32)
    r.platform = "windows";
#elif defined(__linux__)
    r.platform = "linux";
#else
    r.platform = "other";
#endif
    r.rss_mb = diagProcessRssMb();
    r.renders = diagParseInt(query("renders"), -1);
    r.drops = diagParseInt(query("drops"), -1);
    r.fps = diagParseDouble(query("fps"), -1.0);
    r.queue = static_cast<int>(diagParseInt(query("queue"), -1));
    r.sync_diff_ms = diagParseDouble(query("sync_diff_ms"), -1.0);
    r.decode_ms = diagParseDouble(query("decode_ms"), -1.0);
    r.render_ms = diagParseDouble(query("render_ms"), -1.0);
    r.gpu_pass_ms = diagParseDouble(query("gpu_pass_ms"), -1.0);
    r.decode_backend = query("decode_backend");
    r.render_backend = query("render_backend");
    r.stall_cause = query("stall_cause");
    r.width = static_cast<int>(diagParseInt(query("width"), 0));
    r.height = static_cast<int>(diagParseInt(query("height"), 0));
    r.paused = query("paused") == "1" ? 1 : 0;
    r.eof = query("eof") == "1" ? 1 : 0;
    return r;
}

template <typename QueryFn>
inline std::string diagReportLineFromQuery(QueryFn&& query) {
    return diagReportJson(diagBuildReport(query));
}

// 默认报告文件名（当前目录 cwd）与落盘工具：先写同目录 .tmp 再 rename
// 原子替换，失败清理 .tmp；报告本身只含白名单字段，不写路径/媒体名。
inline std::string diagDefaultReportFileName() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "diag_report_%Y%m%d_%H%M%S.json", &tm);
    return std::string(buf);
}

inline std::string diagDefaultReportPath(const std::string& dir = std::string()) {
    const std::string name = diagDefaultReportFileName();
    if (dir.empty()) return name;
    return (std::filesystem::u8path(dir) / name).u8string();
}

inline bool diagWriteReportFile(const std::string& path, const std::string& json) {
    if (path.empty()) return false;
    std::filesystem::path tmp;
    try {
        const std::filesystem::path target = std::filesystem::u8path(path);
        static std::atomic<unsigned long long> seq_counter{0};
        const unsigned long long seq =
            seq_counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
        const long long pid = static_cast<long long>(_getpid());
        tmp = target.parent_path() /
              (target.filename().wstring() + L"." + std::to_wstring(pid) + L"." +
               std::to_wstring(seq) + L".tmp");
#else
        const long long pid = static_cast<long long>(getpid());
        tmp = target.parent_path() /
              (target.filename().string() + "." + std::to_string(pid) + "." +
               std::to_string(seq) + ".tmp");
#endif
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) return false;
            out.write(json.data(), static_cast<std::streamsize>(json.size()));
            out.put('\n');
            out.flush();
            if (!out.good()) {
                out.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return false;
            }
            out.close();
            if (!out) {
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        std::error_code ec;
        for (int attempt = 0; attempt < 16; ++attempt) {
            std::filesystem::rename(tmp, target, ec);
            if (!ec) return true;
#if defined(_WIN32)
            // 同目标并发替换时 Windows 可能短暂返回 ACCESS_DENIED/SHARING_VIOLATION；
            // 仅对可瞬态恢复的错误重试，且每次写的暂存文件唯一、最终 rename 原子。
            if (ec.value() != 5 && ec.value() != 32) break;
#else
            break;
#endif
            if (attempt + 1 < 16) std::this_thread::yield();
        }
        {
            std::error_code ignore;
            std::filesystem::remove(tmp, ignore);
        }
        return false;
    } catch (...) {
        if (!tmp.empty()) {
            std::error_code ignore;
            std::filesystem::remove(tmp, ignore);
        }
        return false;
    }
}

}}  // namespace jishi::control

#endif  // JISHI_CONTROL_DIAG_REPORT_H