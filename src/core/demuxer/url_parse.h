#ifndef JISHI_CORE_DEMUXER_URL_PARSE_H
#define JISHI_CORE_DEMUXER_URL_PARSE_H

#include <string>

namespace jishi { namespace core {

// 严格解析 URL 端口后缀（host:port 冒号之后那段）。
// 合法口径：非空、全 ASCII 数字、取值 1..65535。空串 / 非数字 / 负数 / 前导符号 /
// 尾随字母 / 越界端口一律判非法。旧实现 `atoi(suffix)` 把 `""`、`"abc"` 都解析成 0，
// 端口 0 不是合法 TCP 监听端口，会被当成合法端口继续 TCP 预探测。
// 返回 true 时 `*out_port` 为解析出的端口；false 时 `*out_port` 不改写。
inline bool parseHttpPortSuffix(const std::string& suffix, int* out_port) {
    if (!out_port || suffix.empty()) return false;
    if (suffix.size() > 5) return false;  // 合法端口最大 65535（五位）
    for (char c : suffix) {
        if (c < '0' || c > '9') return false;
    }
    int v = 0;
    for (char c : suffix) {
        v = v * 10 + (c - '0');
    }
    if (v < 1 || v > 65535) return false;
    *out_port = v;
    return true;
}

}}  // namespace jishi::core

#endif  // JISHI_CORE_DEMUXER_URL_PARSE_H
