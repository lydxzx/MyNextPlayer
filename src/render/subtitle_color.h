#ifndef MNP_SUBTITLE_COLOR_H
#define MNP_SUBTITLE_COLOR_H

// 字幕颜色解析（纯函数，可头文件内联，供逻辑单测直含）：
//   - "RRGGBB"（6 位 hex，R/G/B 各 2 位）→ 0x00BBGGRR（A=0 不透明）
//   - "&HAABBGGRR" / "&HBBGGRR"：原生 ASS 色串原样透传（保留 alpha 字节）
// 返回 true=解析成功；空串 / 长度不符 / 非法 hex → false。

#include <cstdint>
#include <cstdio>
#include <string>

namespace jishi {
namespace render {

inline bool parseSubtitleColor(const std::string& in, uint32_t& out) {
    if (in.empty()) return false;

    // 原生 ASS 色串："&H" 前缀 + 8(或 6) 位 hex；整值透传，不拆字节。
    if (in[0] == '&') {
        const char* p = in.c_str() + 1;
        if (*p == 'H' || *p == 'h') ++p;  // 跳过 &H 前缀
        unsigned v = 0;
        if (std::sscanf(p, "%x", &v) == 1) {
            out = v;
            return true;
        }
        return false;
    }

    if (in.size() != 6) return false;
    unsigned r = 0, g = 0, b = 0;
    if (std::sscanf(in.c_str(), "%2x%2x%2x", &r, &g, &b) != 3) return false;
    out = 0x00000000u | (b << 16) | (g << 8) | r;
    return true;
}

}  // namespace render
}  // namespace jishi

#endif  // MNP_SUBTITLE_COLOR_H
