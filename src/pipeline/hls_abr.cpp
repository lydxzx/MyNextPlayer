// =====================================================================
// HLS ABR 实现（接口说明见 hls_abr.h）
// =====================================================================

#include "hls_abr.h"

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

// 相对 URI 解析：http(s) 开头为绝对；否则以 base 目录拼接。
// base 常带查询串/片段（IPTV 把令牌放 query 是常态），目录提取前必须先
// 裁掉 —— 否则 query 内的 '/' 会把目录截进查询串，拼出非法地址
// （如 base=.../m.m3u8?u=a/b 时 last '/' 落在 a/b 里）。
// 丢弃 base 的 query/fragment 与 RFC 3986 相对解析一致：相对地址不继承它们。
std::string resolveUrl(const std::string& uri, const std::string& base_url) {
    if (uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0) {
        return uri;
    }
    std::string base = base_url.substr(0, base_url.find_first_of("?#"));
    size_t slash = base.find_last_of('/');
    if (slash == std::string::npos) return uri;
    return base.substr(0, slash + 1) + uri;
}

// 从 EXT-X-STREAM-INF 属性串提取单个 NAME=VALUE（VALUE 可带引号）
std::string attrValue(const std::string& attrs, const char* name) {
    std::string key = std::string(name) + "=";
    size_t p = attrs.find(key);
    if (p == std::string::npos) return "";
    p += key.size();
    if (p < attrs.size() && attrs[p] == '"') {
        size_t e = attrs.find('"', p + 1);
        if (e == std::string::npos) return "";
        return attrs.substr(p + 1, e - p - 1);
    }
    size_t e = attrs.find(',', p);
    if (e == std::string::npos) e = attrs.size();
    return attrs.substr(p, e - p);
}

} // namespace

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
            cur.uri = resolveUrl(line, base_url);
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
