#ifndef JISHI_UTIL_SUBTITLE_AUTODETECT_H
#define JISHI_UTIL_SUBTITLE_AUTODETECT_H

// 同名外挂字幕自动探测（纯函数，便于跨平台单测）：
// UTF-8 路径在 Windows 不能交给 CRT fopen（按 ANSI/GBK 解释会打不开中文目录/文件名），
// 统一通过 openCFileUtf8 检验候选文件是否存在且可读。

#include "util/utf8_file.h"

#include <string>
#include <vector>

namespace jishi {
namespace util {

inline std::vector<std::string> findAutoSubtitleCandidates(const std::string& video_path) {
    std::vector<std::string> out;
    const size_t last_dot = video_path.find_last_of('.');
    if (last_dot == std::string::npos) return out;
    const std::string base_path = video_path.substr(0, last_dot);
    const char* subtitle_exts[] = {".srt", ".ass", ".ssa", ".sub", ".vtt"};
    for (const char* ext : subtitle_exts) {
        std::string candidate = base_path + ext;
        FILE* f = openCFileUtf8(candidate, "r");
        if (f) {
            fclose(f);
            out.push_back(std::move(candidate));
        }
    }
    return out;
}

}  // namespace util
}  // namespace jishi

#endif  // JISHI_UTIL_SUBTITLE_AUTODETECT_H
