#ifndef MNP_PLATFORM_X11_XDND_H
#define MNP_PLATFORM_X11_XDND_H

// XDND text/uri-list 单行 → 本地路径或原样网络 URL。
// http/https URL 必须保持原样（UNIX 路径解码会破坏 URL 中合法的 %20/%2F 等
// percent-encoding）；仅 file:// URI 的本地路径与纯本地路径做 percent-decode。

#include <cctype>
#include <cstdlib>
#include <string>

namespace jishi { namespace platform {

inline bool xdndStartsWithNoCase(const std::string& s, const char* prefix) {
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (i >= s.size()) return false;
        const unsigned char a = static_cast<unsigned char>(s[i]);
        const unsigned char b = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

inline std::string xdndDecodePath(const std::string& raw) {
    std::string s = raw;
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    if (s.empty()) return "";

    // 网络 URL 原样保留（只去掉尾部换行）；播放器直接交给 FFmpeg。
    if (xdndStartsWithNoCase(s, "http://") ||
        xdndStartsWithNoCase(s, "https://")) {
        return s;
    }

    if (xdndStartsWithNoCase(s, "file://")) {
        s = s.substr(7);
        size_t slash = s.find('/');
        if (slash == std::string::npos) return "";
        std::string host = s.substr(0, slash);
        if (!host.empty() && host != "localhost") return "";  // 远程挂载不处理
        s = s.substr(slash);
    }

    // file:// 本地路径与纯本地路径做 percent-decode。
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit((unsigned char)s[i + 1]) &&
            std::isxdigit((unsigned char)s[i + 2])) {
            out.push_back((char)std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

}}  // namespace jishi::platform

#endif  // MNP_PLATFORM_X11_XDND_H
