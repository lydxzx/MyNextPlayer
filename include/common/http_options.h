#ifndef MNP_COMMON_HTTP_OPTIONS_H
#define MNP_COMMON_HTTP_OPTIONS_H

// 网络源自定义 HTTP 请求头（IPTV/鉴权流常用 Referer/Origin/Authorization/Cookie）。
// 纯函数：把用户配置规范化为 FFmpeg AVFormatContext/AVIO 的 `headers` 选项
// （每行 "Key: Value\r\n"，不带额外换行注入），供 demuxer 与 HLS ABR 预解析共用。
//
// 输入格式：
//   raw_headers : 多条 "Key: Value"，用 '|' 或换行分隔；空行忽略；
//   referer     : 非空时追加 "Referer: <referer>"（若 headers 未显式给出 referer）。
// 安全约束：
//   · header 名只允许 [A-Za-z0-9-]，值不得含 CR/LF/NUL，防止 CRLF 注入；
//   · 输出长度上限 8192 字节；超限截断到上一条完整 header 之后。

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>

namespace jishi {
namespace media {

inline std::string mnpTrimHttpField(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

inline bool mnpValidHttpHeaderName(const std::string& name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-';
        if (!ok) return false;
    }
    return true;
}

inline std::string mnpBuildHttpHeaders(const std::string& raw_headers,
                                       const std::string& raw_referer) {
    constexpr size_t kMaxBytes = 8192;
    std::string out;
    bool has_referer = false;

    auto appendLine = [&](const std::string& line) -> bool {
        const std::string t = mnpTrimHttpField(line);
        if (t.empty()) return true;
        const size_t colon = t.find(':');
        if (colon == std::string::npos) return true;  // 非法行忽略
        const std::string name = mnpTrimHttpField(t.substr(0, colon));
        std::string value = mnpTrimHttpField(t.substr(colon + 1));
        if (!mnpValidHttpHeaderName(name)) return true;
        for (unsigned char c : value) {
            if (c == '\r' || c == '\n' || c == '\0') return true;
        }
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower == "referer") has_referer = true;
        const std::string entry = name + ": " + value + "\r\n";
        if (out.size() + entry.size() > kMaxBytes) return false;
        out += entry;
        return true;
    };

    // '|' 与换行（CRLF/LF）都是多条头的合法分隔符；先把 CRLF 归一为 LF，
    // 再逐段切分。段内残留的裸 CR/LF 由 appendLine 拒绝，防止值内注入伪造头。
    // 值本身含 '|' 时会被切开，但鉴权场景的头值一般不含 '|'；需要时改用换行分隔。
    std::string normalized;
    normalized.reserve(raw_headers.size());
    for (size_t i = 0; i < raw_headers.size(); ++i) {
        if (raw_headers[i] == '\r' && i + 1 < raw_headers.size() &&
            raw_headers[i + 1] == '\n') {
            continue;
        }
        normalized.push_back(raw_headers[i]);
    }
    size_t start = 0;
    while (start <= normalized.size()) {
        size_t end = normalized.find_first_of("|\n", start);
        if (end == std::string::npos) end = normalized.size();
        if (!appendLine(normalized.substr(start, end - start))) return out;
        if (end == normalized.size()) break;
        start = end + 1;
    }

    const std::string ref = mnpTrimHttpField(raw_referer);
    if (!ref.empty() && !has_referer) {
        for (unsigned char c : ref) {
            if (c == '\r' || c == '\n' || c == '\0') return out;
        }
        const std::string entry = "Referer: " + ref + "\r\n";
        if (out.size() + entry.size() <= kMaxBytes) out += entry;
    }
    return out;
}

// env 优先；返回空串表示未设置（由调用方回退配置）。
inline std::string mnpHttpEnvValue(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

struct MnpHttpOptions {
    std::string headers;     // 已规范化为 "Key: Value\r\n" 序列；空=无自定义头
    std::string user_agent;  // 空=沿用 FFmpeg 默认
};

// ConfigGetter(const char* key) -> std::string；env 优先、配置兜底。
template <typename ConfigGetter>
inline MnpHttpOptions mnpResolveHttpOptions(ConfigGetter&& get_cfg) {
    auto pick = [&](const char* env_name, const char* cfg_key) {
        const std::string ev = mnpHttpEnvValue(env_name);
        return ev.empty() ? get_cfg(cfg_key) : ev;
    };
    MnpHttpOptions o;
    o.headers = mnpBuildHttpHeaders(pick("MNP_HTTP_HEADERS", "http_headers"),
                                    pick("MNP_HTTP_REFERER", "http_referer"));
    o.user_agent = pick("MNP_HTTP_USER_AGENT", "http_user_agent");
    return o;
}

}}  // namespace jishi::media

#endif  // MNP_COMMON_HTTP_OPTIONS_H
