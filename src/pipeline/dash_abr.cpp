// DASH ABR 实现：MPD 解析 / 改写 / URL 拼接（纯字符串手术）
//
// 为什么不用 XML 库：MPD 是机器生成的规整 XML，所需信息只有有限几个
// 标签/属性（AdaptationSet/Representation/SegmentTemplate/BaseURL），
// 字符串扫描零依赖且对未知属性/命名空间天然宽容。畸形输入一律宽松
// 容错（解析不到就返回空，走直通 lavf 路径，行为退化安全）。
//
// 偏移一致性约定：stripComments 用等长空格替换注释，parseMpd 记录的
// Representation 区间在【原文 body】上同样有效——rewriteMpd 直接按
// 区间删原文，无需重扫。
#include "dash_abr.h"

#include <algorithm>
#include <cstdlib>

namespace jishi { namespace pipeline {

namespace {

std::string toLower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return s;
}

// 跳过 <!-- --> 注释（等长空格替换，保偏移稳定）
void stripComments(std::string& s) {
    size_t pos = 0;
    while ((pos = s.find("<!--", pos)) != std::string::npos) {
        size_t e = s.find("-->", pos + 4);
        if (e == std::string::npos) {
            for (size_t i = pos; i < s.size(); i++) s[i] = ' ';
            return;
        }
        for (size_t i = pos; i < e + 3; i++) s[i] = ' ';
        pos = e + 3;
    }
}

// 提取开标签内的属性值（attr="val" / attr='val' / attr=val）。
// 属性名必须以空白/标签起始为前导——防止 "width=" 匹配到 "bandwidth=" 子串
std::string tagAttr(const std::string& tag, const char* name) {
    std::string pat = std::string(name) + "=";
    size_t p = 0;
    while ((p = tag.find(pat, p)) != std::string::npos) {
        if (p == 0 || tag[p - 1] == ' ' || tag[p - 1] == '\t' ||
            tag[p - 1] == '\n' || tag[p - 1] == '\r') {
            break;
        }
        p += 1;  // 前导非空白：是其它属性名的子串（如 bandwidth=），继续找
    }
    if (p == std::string::npos) return "";
    p += pat.size();
    if (p >= tag.size()) return "";
    char q = tag[p];
    if (q == '"' || q == '\'') {
        size_t e = tag.find(q, p + 1);
        return e == std::string::npos ? "" : tag.substr(p + 1, e - p - 1);
    }
    size_t e = tag.find_first_of(" \t/>", p);
    return e == std::string::npos ? tag.substr(p) : tag.substr(p, e - p);
}

// 从 <name ...> 的 '>' 之后提取元素文本（至 </name>）；elem_end 输出 </name> 结束位
std::string elemText(const std::string& s, size_t open_end, const char* name,
                     size_t* elem_end) {
    std::string close = std::string("</") + name + ">";
    size_t e = s.find(close, open_end);
    if (e == std::string::npos) {
        if (elem_end) *elem_end = open_end;
        return "";
    }
    if (elem_end) *elem_end = e + close.size();
    return s.substr(open_end, e - open_end);
}

bool isHttpUrl(const std::string& u) {
    return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0;
}

}  // namespace

// ---- joinUrl：与 HLS parseMaster 共用 detail::resolvePlaylistUrl ----
// 原先这里协议相对硬编码 "http:"（HTTPS 源降级 HTTP），且未剥离 base 的
// query/fragment 就用 find_last_of('/') 截目录（query 内含 '/' 时截坏 URL）。
std::string DashAbr::joinUrl(const std::string& base_url, const std::string& rel) {
    return detail::resolvePlaylistUrl(rel, base_url);
}

bool DashAbr::isMpdBody(const std::string& body) {
    return body.find("<MPD") != std::string::npos;
}

bool DashAbr::isDynamicMpd(const std::string& body) {
    return body.find("type=\"dynamic\"") != std::string::npos ||
           body.find("type='dynamic'") != std::string::npos ||
           body.find("minimumUpdatePeriod") != std::string::npos;
}

namespace {

// 从 s 的 r_start（'<Representation' 起点）解析一个 Representation 块。
// 非"可播视频档"（无 bandwidth / 音频组 / 无 mime 且无分辨率）→ bandwidth=0
// 但 span 仍有效（调用方跳过时按 end 推进）。
bool parseOneRepresentation(const std::string& s, size_t r_start, size_t scan_end,
                            const std::string& group_mime, const std::string& base_url,
                            DashRep* out) {
    out->begin = r_start;
    out->end = r_start;  // 异常时 span 无效
    out->v = HlsVariant{};
    out->id.clear();

    size_t open_end = s.find('>', r_start);
    if (open_end == std::string::npos || open_end >= scan_end) return false;
    bool self_closing = (open_end > r_start && s[open_end - 1] == '/');
    std::string attrs = s.substr(r_start, open_end - r_start);

    out->end = open_end + 1;
    if (!self_closing) {
        size_t ce = s.find("</Representation>", open_end);
        if (ce == std::string::npos || ce >= scan_end) {
            // 闭合缺失：当自闭合容错（块区间到 '>' 为止，改写时会留残骸但不崩溃）
            self_closing = true;
        } else {
            out->end = ce + std::string("</Representation>").size();
        }
    }

    out->id = tagAttr(attrs, "id");
    out->v.bandwidth = std::strtod(tagAttr(attrs, "bandwidth").c_str(), nullptr);
    if (out->v.bandwidth <= 0) {
        return true;  // span 有效但无效档（无带宽无法选档）
    }
    out->v.width = std::atoi(tagAttr(attrs, "width").c_str());
    out->v.height = std::atoi(tagAttr(attrs, "height").c_str());
    out->v.codecs = tagAttr(attrs, "codecs");

    std::string mime = toLower(group_mime + " " + tagAttr(attrs, "mimeType") + " " +
                               tagAttr(attrs, "contentType"));
    bool is_video = mime.find("video") != std::string::npos ||
                    (out->v.width > 0 && out->v.height > 0);
    if (!is_video) {
        out->v.bandwidth = 0;  // 音频/其它组：跳过
        return true;
    }

    // BaseURL（模板模式下可能没有：SegmentTemplate 用 $RepresentationID$ 寻址）
    if (!self_closing) {
        size_t base_tag = s.find("<BaseURL", r_start);
        if (base_tag != std::string::npos && base_tag < out->end) {
            size_t bt_open = s.find('>', base_tag);
            if (bt_open != std::string::npos && bt_open < out->end) {
                std::string b = elemText(s, bt_open + 1, "BaseURL", nullptr);
                b.erase(b.find_last_not_of(" \t\r\n") + 1);  // trim
                if (!b.empty()) {
                    out->v.uri = DashAbr::joinUrl(base_url, b);
                }
            }
        }
    }
    return true;
}

}  // namespace

int DashAbr::parseMpd(const std::string& body, const std::string& base_url,
                      std::vector<DashRep>& out) {
    out.clear();
    std::string s = body;
    stripComments(s);

    bool have_as = s.find("<AdaptationSet") != std::string::npos;

    size_t search_from = 0;
    while (true) {
        if (have_as) {
            size_t as = s.find("<AdaptationSet", search_from);
            if (as == std::string::npos) break;
            size_t open_end = s.find('>', as);
            if (open_end == std::string::npos) break;
            size_t next_as = s.find("<AdaptationSet", open_end);
            size_t period_end = s.find("</Period>", open_end);
            size_t group_end = std::min(next_as == std::string::npos ? s.size() : next_as,
                                        period_end == std::string::npos ? s.size()
                                                                        : period_end);
            std::string group_open = s.substr(as, open_end - as);
            std::string group_mime = toLower(tagAttr(group_open, "mimeType") + " " +
                                             tagAttr(group_open, "contentType"));

            size_t p = open_end + 1;
            while (p < group_end) {
                size_t r = s.find("<Representation", p);
                if (r == std::string::npos || r >= group_end) break;
                DashRep rep;
                if (!parseOneRepresentation(s, r, group_end, group_mime, base_url, &rep) ||
                    rep.end <= rep.begin) {
                    break;  // 解析异常，防死循环
                }
                p = rep.end;
                if (rep.v.bandwidth > 0) {
                    out.push_back(std::move(rep));
                }
            }
            search_from = group_end;
        } else {
            // Representation 直挂 Period（无 AdaptationSet 分组）
            size_t r = s.find("<Representation", search_from);
            if (r == std::string::npos) break;
            DashRep rep;
            if (!parseOneRepresentation(s, r, s.size(), "", base_url, &rep) ||
                rep.end <= rep.begin) {
                break;
            }
            search_from = rep.end;
            if (rep.v.bandwidth > 0) {
                out.push_back(std::move(rep));
            }
        }
    }
    return (int)out.size();
}

bool DashAbr::rewriteMpd(const std::string& body, const std::vector<DashRep>& reps,
                         int keep_idx, const std::string& base_url, std::string& out) {
    if (reps.empty() || keep_idx < 0 || keep_idx >= (int)reps.size()) {
        return false;
    }

    std::string s = body;

    // 1) 从后往前删除非目标 Representation 块（保偏移稳定）
    for (int i = (int)reps.size() - 1; i >= 0; i--) {
        if (i == keep_idx) continue;
        if (reps[i].end > reps[i].begin && reps[i].end <= s.size()) {
            s.erase(reps[i].begin, reps[i].end - reps[i].begin);
        }
    }

    // 2) 残留文本相对 URL 绝对化
    //    a) 全部 <BaseURL> 元素文本
    {
        size_t p = 0;
        while (true) {
            size_t bt = s.find("<BaseURL", p);
            if (bt == std::string::npos) break;
            size_t oe = s.find('>', bt);
            if (oe == std::string::npos) break;
            size_t elem_end = 0;
            std::string b = elemText(s, oe + 1, "BaseURL", &elem_end);
            std::string trimmed = b;
            size_t nb = trimmed.find_first_not_of(" \t\r\n");
            size_t ne = trimmed.find_last_not_of(" \t\r\n");
            trimmed = (nb == std::string::npos) ? ""
                                                : trimmed.substr(nb, ne - nb + 1);
            // 非 http(s):// 一律绝对化（含 // 协议相对 URL：产物是本地临时文件，
            // 保留 // 会被 dashdec 按 file:// 本地/UNC 路径解析而偏离源站）。
            if (!trimmed.empty() && !isHttpUrl(trimmed)) {
                std::string abs = DashAbr::joinUrl(base_url, trimmed);
                s.replace(oe + 1, b.size(), abs);
                elem_end += (int)abs.size() - (int)b.size();
            }
            p = elem_end;
        }
    }
    //    b) SegmentTemplate 的 initialization/media 属性（保留 $...$ 模板）。
    //       寻址基准规则（DASH BaseURL + SegmentTemplate 层级）：
    //       - 属性值本身以 // 开头（协议相对优先级高于 BaseURL，且本地 MPD 下
    //         scheme 会变成 file:）：必须绝对化为 http(s):// 绝对 URL；
    //       - 普通相对值且作用域内已有 2)a 绝对化好的 <BaseURL>：保持相对不改，
    //         交给 dashdec 按 BaseURL 拼接（否则用 base_url 绝对化会绕过 <BaseURL>
    //         的目录/CDN 前缀，例如丢掉 <BaseURL>media/</BaseURL> 里的 media/）；
    //       - 作用域内无可用 <BaseURL>：用 MPD 的 base_url 兜底绝对化。
    {
        auto trimStr = [](const std::string& x) -> std::string {
            const size_t b = x.find_first_not_of(" \t\r\n");
            if (b == std::string::npos) return "";
            const size_t e = x.find_last_not_of(" \t\r\n");
            return x.substr(b, e - b + 1);
        };
        // 查找 [scope_begin, upper) 内最后一个直接子级 <BaseURL> 文本
        auto lastBaseInRange = [&](size_t scope_begin, size_t upper) -> std::string {
            size_t last_b = std::string::npos;
            size_t pos = scope_begin;
            while (true) {
                size_t bt = s.find("<BaseURL", pos);
                if (bt == std::string::npos || bt >= upper) break;
                // 排除 <BaseURLFoo 这类非精确标签名
                if (bt + 8 < upper &&
                    (s[bt + 8] == '>' || s[bt + 8] == ' ' || s[bt + 8] == '\t' ||
                     s[bt + 8] == '\r' || s[bt + 8] == '\n' || s[bt + 8] == '/')) {
                    last_b = bt;
                }
                pos = bt + 8;
            }
            if (last_b == std::string::npos) return "";
            size_t gt = s.find('>', last_b);
            size_t end = (gt != std::string::npos) ? s.find("</BaseURL>", gt)
                                                  : std::string::npos;
            if (gt == std::string::npos || end == std::string::npos || gt >= upper) {
                return "";
            }
            return trimStr(s.substr(gt + 1, end - gt - 1));
        };
        // 由内向外按 BaseURL 覆盖语义查最近的有效 BaseURL
        auto resolveScopeBaseUrl = [&](size_t st_pos) -> std::string {
            const char* ancestors[] = {"<Representation", "<AdaptationSet",
                                       "<Period", "<MPD"};
            const char* child_tags[] = {"<Representation", "<AdaptationSet",
                                        "<AdaptationSet", nullptr};
            for (int i = 0; i < 4; ++i) {
                size_t sc = s.rfind(ancestors[i], st_pos);
                if (sc == std::string::npos) continue;
                size_t gt = s.find('>', sc);
                if (gt == std::string::npos || gt >= st_pos) continue;
                // 父元素自身的 BaseURL 位于其开标签后、首个子级容器之前
                size_t upper = st_pos;
                if (child_tags[i]) {
                    size_t first_child = s.find(child_tags[i], gt + 1);
                    if (first_child != std::string::npos && first_child < upper) {
                        upper = first_child;
                    }
                }
                std::string b = lastBaseInRange(gt + 1, upper);
                if (!b.empty()) return b;
            }
            return "";
        };

        size_t p = 0;
        while (true) {
            size_t st = s.find("<SegmentTemplate", p);
            if (st == std::string::npos) break;
            size_t oe = s.find('>', st);
            if (oe == std::string::npos) break;
            const std::string scope_base = resolveScopeBaseUrl(st);
            const bool has_abs_base = isHttpUrl(scope_base);
            std::string tag = s.substr(st, oe - st);

            struct ValueSpan { size_t vs, ve; };
            std::vector<ValueSpan> spans;
            size_t i = sizeof("<SegmentTemplate") - 1;  // 跳过标签名
            while (i < tag.size()) {
                while (i < tag.size() &&
                       (tag[i] == ' ' || tag[i] == '\t' || tag[i] == '\n' ||
                        tag[i] == '\r')) {
                    ++i;
                }
                if (i >= tag.size() || tag[i] == '/' || tag[i] == '>') break;
                const size_t ns = i;
                while (i < tag.size() &&
                       (tag[i] != '=' && tag[i] != ' ' && tag[i] != '\t' &&
                        tag[i] != '\n' && tag[i] != '\r' && tag[i] != '>' &&
                        tag[i] != '/')) {
                    ++i;
                }
                const std::string aname = tag.substr(ns, i - ns);
                size_t j = i;
                while (j < tag.size() && (tag[j] == ' ' || tag[j] == '\t')) ++j;
                if (j >= tag.size() || tag[j] != '=') { i = j; continue; }
                ++j;
                while (j < tag.size() && (tag[j] == ' ' || tag[j] == '\t')) ++j;
                if (j >= tag.size() || (tag[j] != '"' && tag[j] != '\'')) {
                    i = j;
                    continue;
                }
                const char q = tag[j++];
                const size_t vs = j;
                const size_t ve = tag.find(q, j);
                if (ve == std::string::npos) break;
                if (aname == "initialization" || aname == "media") {
                    spans.push_back({vs, ve});
                }
                i = ve + 1;
            }
            for (auto it = spans.rbegin(); it != spans.rend(); ++it) {
                const std::string val = tag.substr(it->vs, it->ve - it->vs);
                if (val.empty() || isHttpUrl(val)) continue;
                // 协议相对 // 必须绝对化；普通相对值在有绝对 <BaseURL> 承接时保持相对
                if (val.rfind("//", 0) != 0 && has_abs_base) continue;
                const std::string abs = DashAbr::joinUrl(base_url, val);
                tag.replace(it->vs, it->ve - it->vs, abs);
            }
            s.replace(st, oe - st, tag);
            p = st + tag.size();  // 新 '>' 的下一字符位置（tag 替换后已变长）
        }
    }

    out = std::move(s);
    return true;
}

}} // namespace jishi::pipeline
