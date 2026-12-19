#ifndef MNP_OPEN_POLICY_H
#define MNP_OPEN_POLICY_H

/* =====================================================================
 * 打开策略：avformat_open_input 的 protocol_whitelist 唯一出处。
 *
 * 白名单同时约束顶层输入与嵌套打开：FFmpeg 的 io_open_default() 会把
 * AVFormatContext 的 protocol_whitelist 传给每一次嵌套打开（HLS/DASH 的
 * 清单、分段、密钥 URI，HTTP 重定向目标），未列入的协议一律拒绝。
 * 因此 concat:/subfile:/data:/crypto: 这类拼接协议不会再出现在链路上。
 *
 * 取舍：
 *   - 本地文件保留 file：用户显式打开的媒体、清单里的相对/绝对路径都要能播；
 *   - 网络输入只放行它自身依赖的协议（https 依赖 tls/tcp、rtsp 用 rtp/udp/tcp、
 *     走代理时用 httpproxy），正常网络播放不受影响；
 *   - 网络输入不再带 file：远端清单/分段指向本地文件会被拒；
 *   - 本地清单（.mpd 与 HLS 的 .m3u8/.m3u）例外放开 http(s)/tcp/tls，否则
 *     dash/hls 解复用器拉不到远端分段；同样不放 crypto/data。
 * ===================================================================== */

#include <cstring>
#include <string>

namespace jishi {
namespace media {

namespace open_policy_detail {

inline bool startsWithNoCase(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = s[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

inline bool endsWithNoCase(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = s[s.size() - n + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

inline bool isLocalMpd(const std::string& path) {
    const size_t cut = path.find_first_of("?#");
    const std::string p = cut == std::string::npos ? path : path.substr(0, cut);
    return endsWithNoCase(p, ".mpd");
}

// 本地 HLS 清单：分段同样是远端地址，放开网络的理由与 .mpd 相同。
inline bool isLocalHlsPlaylist(const std::string& path) {
    const size_t cut = path.find_first_of("?#");
    const std::string p = cut == std::string::npos ? path : path.substr(0, cut);
    return endsWithNoCase(p, ".m3u8") || endsWithNoCase(p, ".m3u");
}

}  // namespace open_policy_detail

// 返回该顶层输入可用的协议白名单（逗号分隔，直接喂给 protocol_whitelist）。
inline std::string inputProtocolWhitelist(const std::string& path) {
    using open_policy_detail::startsWithNoCase;
    if (startsWithNoCase(path, "http://") || startsWithNoCase(path, "https://")) {
        return "http,https,tcp,tls,httpproxy";
    }
    if (startsWithNoCase(path, "rtsp://")) return "rtsp,rtp,rtcp,udp,tcp";
    if (startsWithNoCase(path, "rtp://")) return "rtp,rtcp,udp";
    if (startsWithNoCase(path, "udp://")) return "udp,rtp,rtcp";
    if (startsWithNoCase(path, "rtmp://") || startsWithNoCase(path, "rtmps://")) {
        return "rtmp,rtmps,tcp,tls";
    }
    if (startsWithNoCase(path, "mms://") || startsWithNoCase(path, "mmst://") ||
        startsWithNoCase(path, "mmsh://")) {
        return "mmst,mmsh,tcp";
    }
    // 本地（含 file:// 与 Windows 盘符路径）：只允许 file；
    // 本地清单例外放开 http(s) 供 dash/hls 拉分段——不放行的话本地清单里的
    // 远端分段会被整体拒掉（播放与预览都受影响）。
    if (open_policy_detail::isLocalMpd(path) ||
        open_policy_detail::isLocalHlsPlaylist(path)) {
        return "file,http,https,tcp,tls";
    }
    return "file";
}

// 顶层输入是否为网络源（Batch 54：网络判定的唯一前缀表）。
// 与 inputProtocolWhitelist 覆盖的协议对齐：http/https/rtsp/rtp/udp/rtmp/rtmps/
// mms/mmst/mmsh，大小写不敏感。demuxer.cpp（TCP 预探测门禁 / rw_timeout+watchdog
// 挂装）与 pipeline_setup.cpp（重连条件 is_network_source_）都改调本函数，
// 避免三处手抄前缀表各自漂移（旧表漏 rtmps/mmst/mmsh、且大小写敏感）。
inline bool inputPathIsNetwork(const std::string& path) {
    using open_policy_detail::startsWithNoCase;
    return startsWithNoCase(path, "http://") || startsWithNoCase(path, "https://") ||
           startsWithNoCase(path, "rtsp://") || startsWithNoCase(path, "rtp://") ||
           startsWithNoCase(path, "udp://") || startsWithNoCase(path, "rtmp://") ||
           startsWithNoCase(path, "rtmps://") || startsWithNoCase(path, "mms://") ||
           startsWithNoCase(path, "mmst://") || startsWithNoCase(path, "mmsh://");
}

// 是否 HLS/DASH 清单源（Batch 56）：复用 isLocalMpd / isLocalHlsPlaylist 口径
// —— 大小写不敏感、只看 ?/# 之前的路径段，扩展名 .m3u8 / .m3u / .mpd。
// demuxer.cpp::open 的 max_reload/seg_max_retry 限次改调本函数；旧实现是
// 大小写敏感的 4 个 find 子串（漏 .m3u、.M3u8/.Mpd 混合大小写；且 query 里
// 带 .m3u8 字样的普通媒体 URL 会被误判）。
inline bool inputIsPlaylistPath(const std::string& path) {
    return open_policy_detail::isLocalMpd(path) ||
           open_policy_detail::isLocalHlsPlaylist(path);
}

}  // namespace media
}  // namespace jishi

#endif  // MNP_OPEN_POLICY_H
