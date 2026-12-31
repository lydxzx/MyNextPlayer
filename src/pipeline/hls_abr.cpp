// =====================================================================
// HLS ABR 实现（接口说明见 hls_abr.h）
// =====================================================================

#include "hls_abr.h"
#include "common/http_options.h"
#include "core/config/config.h"

#include <cctype>
#include <cstdlib>
#include <chrono>
#include <string>
#include <vector>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

namespace jishi { namespace pipeline {

namespace {

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 相对 URI 解析（RFC 3986 §5.2 的最小实现，不引入 URI 库），覆盖播放列表
// 实际出现的四类引用：
//   ① http(s):// 绝对值直通；
//   ② 协议相对 //host/... 只继承 base 的 scheme；
//   ③ 根相对 /path 取 base 的 scheme://host 前缀（base 自身路径不参与）；
//   ④ 普通相对先拼 base 所在目录，再按 §5.2.4 归一 ./ ../（.. 不越过根）。
// base 常带查询串/片段（IPTV 把令牌放 query 是常态）：base 的 query/fragment
// 一律丢弃（相对地址不继承它们）；ref 自身的 query/fragment 不参与归一、
// 原样接回。目录提取前不裁掉的话，query 内的 '/' 会把目录截进查询串
// （如 base=.../m.m3u8?u=a/b 时 last '/' 落在 a/b 里）。
// §5.2.4 remove_dot_segments：按 '/' 分段入栈，"." 丢弃、".." 弹上一段
// （栈空不再弹 = 不越过根）；路径总以 '/' 开头（scheme://host 前缀已剥离）。
std::string removeDotSegments(const std::string& path) {
    std::vector<std::string> segs;
    size_t i = 1;  // 跳过开头的 '/'
    bool trailing_dot_seg = false;
    for (;;) {
        const size_t j = path.find('/', i);
        const std::string seg =
            path.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (j == std::string::npos) {
            trailing_dot_seg = (seg == "." || seg == "..");
        }
        if (seg == "..") {
            if (!segs.empty()) segs.pop_back();
        } else if (seg != ".") {
            segs.push_back(seg);
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    std::string out;
    for (const auto& s : segs) {
        out += '/';
        out += s;
    }
    // RFC 3986 §5.2.4：末段是 ".."/"." 被消去后必须保留目录含义的尾 '/'
    // （/a/b/.. → /a/，不是 /a；否则后续再按目录拼接会落到父目录）。
    if (trailing_dot_seg && (out.empty() || out.back() != '/')) out += '/';
    return out.empty() ? std::string("/") : out;
}

// 解析主体放在 detail::resolvePlaylistUrl（HLS 与 DASH 共用，避免两份实现漂移）。

// 从 EXT-X-STREAM-INF 属性串提取单个 NAME=VALUE（VALUE 可带引号）。
// 必须按属性边界精确匹配 NAME：裸子串查找会让 "BANDWIDTH=" 命中
// "AVERAGE-BANDWIDTH=" 的后半截（当 AVERAGE-BANDWIDTH 排在前面时读错带宽）。
std::string attrValue(const std::string& attrs, const char* name) {
    const std::string key = std::string(name) + "=";
    size_t pos = 0;
    while (pos <= attrs.size()) {
        bool in_quotes = false;
        size_t end = attrs.size();
        for (size_t i = pos; i < attrs.size(); ++i) {
            const char c = attrs[i];
            if (c == '"') in_quotes = !in_quotes;
            else if (c == ',' && !in_quotes) { end = i; break; }
        }
        std::string tok = trim(attrs.substr(pos, end - pos));
        if (tok.rfind(key, 0) == 0) {
            std::string val = tok.substr(key.size());
            if (!val.empty() && val[0] == '"') {
                size_t e = val.find('"', 1);
                if (e == std::string::npos) return "";
                return val.substr(1, e - 1);
            }
            return val;
        }
        if (end == attrs.size()) break;
        pos = end + 1;
    }
    return "";
}

} // namespace

namespace detail {

std::string resolvePlaylistUrl(const std::string& uri, const std::string& base_url) {
    if (uri.empty()) {
        return base_url.substr(0, base_url.find('#'));
    }
    if (uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0) {
        return uri;
    }
    const std::string base_no_frag = base_url.substr(0, base_url.find('#'));
    const std::string base = base_no_frag.substr(0, base_no_frag.find('?'));
    // scheme://host 前缀与 base 路径分开取：②③只用前缀，④只用路径。
    const size_t scheme_end = base.find("://");
    const bool has_scheme = scheme_end != std::string::npos;
    const size_t path_start =
        has_scheme ? base.find('/', scheme_end + 3) : 0;
    const std::string origin =
        has_scheme ? base.substr(0, path_start) : std::string();
    const std::string base_path =
        path_start == std::string::npos ? std::string() : base.substr(path_start);

    // ref 拆成 路径 + query/fragment 尾巴：尾巴不参与归一，原样接回
    const size_t ref_cut = uri.find_first_of("?#");
    const std::string ref_path =
        ref_cut == std::string::npos ? uri : uri.substr(0, ref_cut);
    const std::string ref_tail =
        ref_cut == std::string::npos ? std::string() : uri.substr(ref_cut);

    // 纯 query（?v=720p）或纯 fragment（#frag）引用：路径必须继承 base
    // （RFC 3986 §5.2.2），不能拿 base 目录拼空路径把文件名 master.m3u8 丢掉。
    if (ref_path.empty()) {
        if (!ref_tail.empty() && ref_tail[0] == '?') {
            return base + ref_tail;
        }
        return base_no_frag + ref_tail;
    }
    // ② 协议相对 //host/...：只继承 scheme，host 与路径全按 ref 原文
    if (ref_path.rfind("//", 0) == 0) {
        return has_scheme ? base.substr(0, scheme_end) + ":" + uri : uri;
    }
    // ③ 根相对 /path：origin + 归一后的 ref 路径（base 自身路径不参与）
    if (ref_path[0] == '/') {
        return origin + removeDotSegments(ref_path) + ref_tail;
    }
    // ④ 普通相对：合并 base 所在目录后归一
    const size_t slash = base_path.find_last_of('/');
    const std::string dir =
        slash == std::string::npos ? std::string("/") : base_path.substr(0, slash + 1);
    return origin + removeDotSegments(dir + ref_path) + ref_tail;
}

}  // namespace detail

bool HlsAbr::isMasterBody(const std::string& body) {
    return body.find("#EXT-X-STREAM-INF") != std::string::npos;
}

bool HlsAbr::hasIndependentAudio(const std::string& body) {
    size_t pos = 0;
    while ((pos = body.find("#EXT-X-MEDIA:", pos)) != std::string::npos) {
        const size_t eol = body.find('\n', pos);
        const std::string line = body.substr(pos, eol == std::string::npos
                                                      ? std::string::npos : eol - pos);
        if (line.find("TYPE=AUDIO") != std::string::npos ||
            line.find("TYPE=\"AUDIO\"") != std::string::npos ||
            line.find("TYPE='AUDIO'") != std::string::npos) {
            return true;
        }
        pos = eol == std::string::npos ? body.size() : eol + 1;
    }
    return false;
}

bool HlsAbr::parseMaster(const std::string& body, const std::string& base_url,
                         std::vector<HlsVariant>& out) {
    out.clear();
    if (!isMasterBody(body)) return false;

    bool pending = false;      // 上一行是 STREAM-INF，等 URI
    HlsVariant cur;

    size_t pos = 0;
    while (pos <= body.size()) {
        size_t eol = body.find('\n', pos);
        std::string line = trim(body.substr(pos, (eol == std::string::npos ? body.size() : eol) - pos));
        pos = (eol == std::string::npos) ? body.size() + 1 : eol + 1;
        if (line.empty()) continue;

        if (line[0] == '#') {
            static const char TAG[] = "#EXT-X-STREAM-INF:";
            if (line.rfind(TAG, 0) == 0) {
                std::string attrs = line.substr(sizeof(TAG) - 1);
                cur = HlsVariant{};
                std::string bw = attrValue(attrs, "BANDWIDTH");
                if (bw.empty()) bw = attrValue(attrs, "AVERAGE-BANDWIDTH");
                cur.bandwidth = bw.empty() ? 0.0 : std::strtod(bw.c_str(), nullptr);
                std::string res = attrValue(attrs, "RESOLUTION");
                if (!res.empty()) {
                    size_t x = res.find('x');
                    if (x != std::string::npos) {
                        cur.width = std::atoi(res.substr(0, x).c_str());
                        cur.height = std::atoi(res.substr(x + 1).c_str());
                    }
                }
                cur.codecs = attrValue(attrs, "CODECS");
                pending = true;
            }
            continue;  // 其余标签行（EXT-X-MEDIA 等）跳过
        }

        // 非 # 行 = URI
        if (pending) {
            cur.uri = detail::resolvePlaylistUrl(line, base_url);
            out.push_back(cur);
            pending = false;
        }
    }

    // 至少一个有效 variant（有 URI）才算 master 解析成功
    for (const auto& v : out) {
        if (!v.uri.empty()) return true;
    }
    out.clear();
    return false;
}

int HlsAbr::selectInitial(const std::vector<HlsVariant>& vs) {
    if (vs.empty()) return -1;
    int best = 0;
    for (int i = 1; i < (int)vs.size(); i++) {
        if (vs[i].bandwidth > vs[best].bandwidth) best = i;
    }
    return best;
}

void HlsAbr::reset(int n_variants, int start_idx) {
    n_ = n_variants;
    idx_ = start_idx;
    healthy_ = 0;
    last_switch_s_ = -1e9;
}

int HlsAbr::decide(double lead, double stall, double now_s) {
    if (n_ <= 1) return 0;

    // 驻留保护：切换成本 = 一次 reopen（flush+重建解码器），短时间内不反复
    double since_switch = now_s - last_switch_s_;

    // 降档：缓冲即将耗尽 + 读阻塞占比高（网络供血不足）。
    // lead 允许为负（视频落后音频时钟 = 严重饥饿，必须立刻降档）；
    // NaN（无有效缓冲信息）比较恒 false → 两分支都不触发（天然 no-op）
    if (lead < 1.5 && stall > 0.25 && idx_ > 0 && since_switch >= 10.0) {
        idx_--;
        healthy_ = 0;
        last_switch_s_ = now_s;
        return -1;
    }

    // 升档滞回：连续 2 个健康窗口（缓冲充裕且几乎零阻塞）才尝试
    if (lead > 5.0 && stall < 0.05) {
        healthy_++;
    } else {
        healthy_ = 0;
    }
    if (healthy_ >= 2 && idx_ < n_ - 1 && since_switch >= 10.0) {
        idx_++;
        healthy_ = 0;
        last_switch_s_ = now_s;
        return 1;
    }
    return 0;
}

}} // namespace jishi::pipeline

// =====================================================================
// 网络抓取（fetchUrl）：经 lavf avio 走 http/https 协议（项目已依赖 lavf，
// 不引入新依赖），供 master playlist 预解析使用。
// =====================================================================

namespace jishi { namespace pipeline {

namespace {

// 超时中断回调：avio_open2 阶段与读循环均受 deadline 约束
int abrInterruptCb(void* opaque) {
    auto* deadline = static_cast<std::chrono::steady_clock::time_point*>(opaque);
    return std::chrono::steady_clock::now() > *deadline ? 1 : 0;
}

} // namespace

bool fetchHlsUrl(const std::string& url, std::string& body, int timeout_ms) {
    body.clear();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    AVIOInterruptCB cb = {abrInterruptCb, &deadline};
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rw_timeout", "5000000", 0);  // 单次 IO 超时 5s（µs）
    // 显式协议白名单（与 mnp_open_policy.h 的网络源策略对齐）：HTTP 自带的重定向
    // 默认白名单已拦 file:/concat:，这里再禁 data: 等非网络协议。
    av_dict_set(&opts, "protocol_whitelist", "http,https,tcp,tls,httpproxy", 0);
    // 与 demuxer 同一份请求头策略：master playlist 预解析也要带鉴权头/Referer。
    jishi::config::ConfigManager& cfg = jishi::config::ConfigManager::getInstance();
    const auto hopts = jishi::media::mnpResolveHttpOptions(
        [&](const char* key) { return cfg.getString(key, ""); });
    if (!hopts.headers.empty()) av_dict_set(&opts, "headers", hopts.headers.c_str(), 0);
    if (!hopts.user_agent.empty()) {
        av_dict_set(&opts, "user_agent", hopts.user_agent.c_str(), 0);
    }

    AVIOContext* pb = nullptr;
    int ret = avio_open2(&pb, url.c_str(), AVIO_FLAG_READ, &cb, &opts);
    av_dict_free(&opts);
    if (ret < 0 || !pb) {
        return false;
    }

    bool ok = false;
    unsigned char buf[8192];
    while (std::chrono::steady_clock::now() < deadline) {
        int n = avio_read(pb, buf, sizeof(buf));
        if (n < 0) {                      // AVERROR_EOF / 错误
            ok = (n == AVERROR_EOF) && !body.empty();
            break;
        }
        if (n == 0) break;
        body.append(reinterpret_cast<char*>(buf), n);
        if (body.size() > (1u << 20)) break;  // 清单不可能 >1MB（防御异常 URL）
    }
    avio_close(pb);

    if (!ok && !body.empty() && body.find("#EXTM3U") != std::string::npos) {
        ok = true;  // 读到完整清单（服务器未显式关闭连接时也接受）
    }
    if (!ok) body.clear();
    return ok;
}

}} // namespace jishi::pipeline
