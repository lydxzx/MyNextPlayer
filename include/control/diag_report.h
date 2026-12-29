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

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "mnp/version.h"
#include "pipeline/startup_probe.h"   // Windows: K32GetProcessMemoryInfo 手写布局

#ifndef _WIN32
#include <unistd.h>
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
    char buf[1024];
    std::snprintf(
        buf, sizeof(buf),
        "{\"schema\":1,\"version\":\"%s\",\"build\":\"%s\",\"platform\":\"%s\","
        "\"rss_mb\":%.1f,\"renders\":%lld,\"drops\":%lld,\"fps\":%.2f,\"queue\":%d,"
        "\"sync_diff_ms\":%.3f,\"decode_ms\":%.3f,\"render_ms\":%.3f,"
        "\"gpu_pass_ms\":%.3f,\"decode_backend\":\"%s\",\"render_backend\":\"%s\","
        "\"width\":%d,\"height\":%d,\"paused\":%d,\"eof\":%d}",
        diagSanitizeToken(r.version).c_str(), diagSanitizeToken(r.build).c_str(),
        diagSanitizeToken(r.platform).c_str(), rss, r.renders, r.drops, fps, r.queue,
        sd, dec, ren, gpu, diagSanitizeToken(r.decode_backend).c_str(),
        diagSanitizeToken(r.render_backend).c_str(), r.width, r.height, r.paused, r.eof);
    return std::string(buf);
}

}}  // namespace jishi::control

#endif  // JISHI_CONTROL_DIAG_REPORT_H