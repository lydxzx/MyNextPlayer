#ifndef MNP_MEDIA_PORT_PARSE_H
#define MNP_MEDIA_PORT_PARSE_H

// 媒体服务监听端口严格解析（纯函数，无 socket/内核依赖，可被测试 TU 直接包含）。
// 合法口径：非空、全 ASCII 数字、取值 1..65535。空串 / 非数字 / 负数 / 前导符号 /
// 尾随字母或空格 / 越界端口一律判非法；解析失败不改写出参。
// 旧实现 `atoi(s)` 把 ""、"abc"、"8080a" 都静默落成 0，端口 0 不是合法监听端口。

#include <cstddef>

namespace mnp_media {

inline bool parsePort(const char* s, int& out) {
    if (!s || !*s) return false;
    std::size_t len = 0;
    while (s[len] != '\0') {
        if (s[len] < '0' || s[len] > '9') return false;
        ++len;
    }
    if (len == 0 || len > 5) return false;  // 合法端口最大 65535（五位）
    int v = 0;
    for (std::size_t i = 0; i < len; ++i) {
        v = v * 10 + (s[i] - '0');
    }
    if (v < 1 || v > 65535) return false;
    out = v;
    return true;
}

}  // namespace mnp_media

#endif  // MNP_MEDIA_PORT_PARSE_H
