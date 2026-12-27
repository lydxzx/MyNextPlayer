// DASH ABR 实现：MPD 解析 / 改写 / URL 拼接（纯字符串手术）
//
// 为什么不用 XML 库：MPD 是机器生成的规整 XML，所需信息只有有限几个
// 标签/属性（AdaptationSet/Representation/SegmentTemplate/BaseURL），
// 字符串扫描零依赖且对未知属性/命名空间天然宽容。畸形输入一律宽松
// 容错（解析不到就返回空，走直通 lavf 路径，行为退化安全）。
//
// 偏移一致性约定：maskNonMarkup 用等长空格替换注释与 CDATA，parseMpd 记录的
// Representation 区间在【原文 body】上同样有效——rewriteMpd 直接按
// 区间删原文，无需重扫。
#include "dash_abr.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace jishi { namespace pipeline {

namespace {

std::string toLower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return s;
}

// 把注释与 CDATA 整段（含定界符）替换为等长空格，保偏移稳定。
// 注释/CDATA 正文里的 <Representation>/<BaseURL>/<SegmentTemplate> 只是
// 文本，解析与建树前统一屏蔽，避免被误当成真实标签。
void maskNonMarkup(std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t c = s.find("<!--", pos);
        const size_t d = s.find("<![CDATA[", pos);
        if (c == std::string::npos && d == std::string::npos) break;
        const bool is_cdata = (c == std::string::npos || (d != std::string::npos && d < c));
        const size_t start = is_cdata ? d : c;
        const size_t close =
            s.find(is_cdata ? "]]>" : "-->", start + (is_cdata ? 9 : 4));
        if (close == std::string::npos) {
            for (size_t i = start; i < s.size(); ++i) s[i] = ' ';
            break;
        }
        const size_t stop = close + 3;
        for (size_t i = start; i < stop; ++i) s[i] = ' ';
        pos = stop;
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

// 从 [begin, end) 原文提取 XML 文本值：跳过注释、解包 CDATA、解码常用实体。
// 与 maskNonMarkup 的屏蔽不同，这里面向值是合法文本的 BaseURL，保留文本内容。
void appendUtf8CodePoint(std::string& out, unsigned long cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string decodeXmlEntities(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (in[i] != '&') {
            out.push_back(in[i++]);
            continue;
        }
        const size_t semi = in.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back(in[i++]);
            continue;
        }
        const std::string ent = in.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos") {
            out.push_back('\'');
        } else if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = 0;
            bool ok = ent.size() > 1;
            if (ok && (ent[1] == 'x' || ent[1] == 'X')) {
                ok = ent.size() > 2;
                for (size_t k = 2; ok && k < ent.size(); ++k) {
                    const char c = ent[k];
                    if (c >= '0' && c <= '9') cp = cp * 16 + static_cast<unsigned long>(c - '0');
                    else if (c >= 'a' && c <= 'f') cp = cp * 16 + static_cast<unsigned long>(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') cp = cp * 16 + static_cast<unsigned long>(c - 'A' + 10);
                    else ok = false;
                    if (cp > 0x10FFFF) ok = false;
                }
            } else if (ok) {
                for (size_t k = 1; ok && k < ent.size(); ++k) {
                    const char c = ent[k];
                    if (c >= '0' && c <= '9') cp = cp * 10 + static_cast<unsigned long>(c - '0');
                    else ok = false;
                    if (cp > 0x10FFFF) ok = false;
                }
            }
            if (ok && cp > 0 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                appendUtf8CodePoint(out, cp);
            } else {
                out.append(in, i, semi - i + 1);
            }
        } else {
            out.append(in, i, semi - i + 1);
        }
        i = semi + 1;
    }
    return out;
}

std::string elementTextValue(const std::string& raw, size_t begin, size_t end) {
    if (begin >= raw.size() || begin >= end) return "";
    if (end > raw.size()) end = raw.size();
    std::string out;
    size_t i = begin;
    while (i < end) {
        if (i + 4 <= end && raw.compare(i, 4, "<!--") == 0) {
            const size_t close = raw.find("-->", i + 4);
            if (close == std::string::npos || close + 3 > end) {
                // 未闭合注释：截断处理，其后内容不再属于文本值。
                break;
            }
            i = close + 3;
            continue;
        }
        if (i + 9 <= end && raw.compare(i, 9, "<![CDATA[") == 0) {
            const size_t close = raw.find("]]>", i + 9);
            if (close == std::string::npos || close > end) {
                // 未闭合 CDATA：把剩余部分原样解包后使用（不再解实体）。
                out.append(raw, i + 9, end - (i + 9));
                break;
            }
            out.append(raw, i + 9, close - (i + 9));
            i = close + 3;
            continue;
        }
        const size_t next_c = raw.find("<!--", i);
        const size_t next_d = raw.find("<![CDATA[", i);
        size_t next = end;
        if (next_c != std::string::npos && next_c + 4 <= end && next_c < next) {
            next = next_c;
        }
        if (next_d != std::string::npos && next_d + 9 <= end && next_d < next) {
            next = next_d;
        }
        out += decodeXmlEntities(raw.substr(i, next - i));
        i = next;
    }
    const size_t l = out.find_first_not_of(" \t\r\n");
    if (l == std::string::npos) return "";
    const size_t r = out.find_last_not_of(" \t\r\n");
    return out.substr(l, r - l + 1);
}

std::string escapeXmlText(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else out.push_back(c);
    }
    return out;
}

bool isHttpUrl(const std::string& u) {
    return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0;
}

// 是否带显式 URI scheme（RFC 3986：ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"）。
// Windows 盘符 "D:/..." 也会命中；调用方只在“非 http(s) 显式 scheme”时进一步处理。
bool hasExplicitScheme(const std::string& v) {
    if (v.empty()) return false;
    const unsigned char c0 = static_cast<unsigned char>(v[0]);
    if (!std::isalpha(c0)) return false;
    for (size_t i = 1; i < v.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(v[i]);
        if (c == ':') return true;
        if (!(std::isalnum(c) || c == '+' || c == '-' || c == '.')) return false;
    }
    return false;
}

// 远端 MPD 改写：非 http(s) 的显式 scheme（file:/concat:/data:/ftp: 等）不得原样
// 保留进本地临时 .mpd——dashdec 会按 file: 读本地磁盘，绕过远端禁 file 的白名单。
// 剥掉 scheme 前缀（含 Windows 盘符这种形似 scheme 的前缀）后按相对路径拼到源站
// http(s) BaseURL 下，保证最终仍是远端地址且不残留可被协议识别的 scheme 文本。
std::string stripNonHttpSchemePrefix(std::string v) {
    while (hasExplicitScheme(v) && !isHttpUrl(v)) {
        const size_t colon = v.find(':');
        if (colon == std::string::npos) break;
        v.erase(0, colon + 1);
        size_t p = 0;
        while (p < v.size() && v[p] == '/') ++p;
        v.erase(0, p);
    }
    return v;
}

// rewriteMpd 用的轻量 XML 元素树：只为准确知道 BaseURL / SegmentTemplate
// 的真实祖先与作用域（文本 rfind 会被已删除/保留的音频 Representation 干扰）。
struct MpdXmlNode {
    std::string name;
    size_t start = 0;        // '<' 位置
    size_t open_end = 0;     // 开标签 '>' 位置
    size_t close_start = std::string::npos;  // "</name>" 的 '<' 位置
    size_t end = 0;          // 元素结束后一位
    int parent = -1;
    bool closed = false;
    bool self_closing = false;
    std::vector<int> children;
};

bool isMpdScopeName(const std::string& name) {
    return name == "MPD" || name == "Period" || name == "AdaptationSet" ||
           name == "Representation";
}

size_t findXmlTagEnd(const std::string& s, size_t lt) {
    char quote = 0;
    for (size_t i = lt + 1; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            return i;
        }
    }
    return std::string::npos;
}

std::vector<MpdXmlNode> buildMpdTree(const std::string& src) {
    std::string scan = src;
    maskNonMarkup(scan);   // 等长空格替换注释与 CDATA，偏移与原文一致
    std::vector<MpdXmlNode> nodes;
    std::vector<int> stack;
    size_t pos = 0;
    while (pos < scan.size()) {
        const size_t lt = scan.find('<', pos);
        if (lt == std::string::npos || lt + 1 >= scan.size()) break;
        const char c = scan[lt + 1];
        if (c == '?' || c == '!') {   // XML 声明 / DOCTYPE 等
            const size_t gt = findXmlTagEnd(scan, lt);
            if (gt == std::string::npos) break;
            pos = gt + 1;
            continue;
        }
        const bool closing = (c == '/');
        size_t name_start = lt + (closing ? 2 : 1);
        size_t name_end = name_start;
        while (name_end < scan.size()) {
            const unsigned char ch = static_cast<unsigned char>(scan[name_end]);
            if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == ':' || ch == '.') {
                ++name_end;
            } else {
                break;
            }
        }
        if (name_end == name_start) {
            pos = lt + 1;
            continue;
        }
        const std::string name = scan.substr(name_start, name_end - name_start);
        const size_t gt = findXmlTagEnd(scan, lt);
        if (gt == std::string::npos) break;
        if (closing) {
            int match = -1;
            for (int k = static_cast<int>(stack.size()) - 1; k >= 0; --k) {
                if (nodes[stack[k]].name == name) {
                    match = k;
                    break;
                }
            }
            if (match >= 0) {
                const int idx = stack[match];
                nodes[idx].close_start = lt;
                nodes[idx].end = gt + 1;
                nodes[idx].closed = true;
                // match 之上的未闭合子元素保持 closed=false（畸形输入跳过）
                stack.resize(static_cast<size_t>(match));
            }
            pos = gt + 1;
            continue;
        }
        const bool self_closing = (gt > lt && scan[gt - 1] == '/');
        MpdXmlNode node;
        node.name = name;
        node.start = lt;
        node.open_end = gt;
        node.parent = stack.empty() ? -1 : stack.back();
        node.self_closing = self_closing;
        if (self_closing) {
            node.closed = true;
            node.close_start = gt + 1;
            node.end = gt + 1;
        }
        const int idx = static_cast<int>(nodes.size());
        nodes.push_back(std::move(node));
        if (nodes[idx].parent >= 0) {
            nodes[nodes[idx].parent].children.push_back(idx);
        }
        if (!self_closing) stack.push_back(idx);
        pos = gt + 1;
    }
    return nodes;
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
    std::string s = body;
    maskNonMarkup(s);  // CDATA/注释正文里的伪属性不算真实 MPD 属性
    return s.find("type=\"dynamic\"") != std::string::npos ||
           s.find("type='dynamic'") != std::string::npos ||
           s.find("minimumUpdatePeriod") != std::string::npos;
}

namespace {

// 从 s 的 r_start（'<Representation' 起点）解析一个 Representation 块。
// 非"可播视频档"（无 bandwidth / 音频组 / 无 mime 且无分辨率）→ bandwidth=0
// 但 span 仍有效（调用方跳过时按 end 推进）。
bool parseOneRepresentation(const std::string& s, const std::string& raw,
                            size_t r_start, size_t scan_end,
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
            size_t base_close = s.find("</BaseURL>", bt_open + 1);
            if (bt_open != std::string::npos && bt_open < out->end &&
                base_close != std::string::npos && base_close < out->end) {
                std::string b = elementTextValue(raw, bt_open + 1, base_close);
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
    maskNonMarkup(s);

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
                if (!parseOneRepresentation(s, body, r, group_end, group_mime,
                                            base_url, &rep) ||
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
            if (!parseOneRepresentation(s, body, r, s.size(), "", base_url, &rep) ||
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

    // 改写扫描用副本：注释与 CDATA 同解析阶段一样屏蔽为空格，偏移与当前 s 一致，
    // 避免非标记文本被当标签/URL 处理。
    std::string scan = s;
    maskNonMarkup(scan);

    // 2) 残留文本相对 URL 绝对化（按 XML 真实父子层级解析作用域，不再用
    //    文本 rfind 猜祖先；文档里仍有被保留的音频 Representation）。
    struct TextEdit {
        size_t pos;
        size_t len;
        std::string text;
    };
    auto applyEditsDesc = [](std::string& target, std::vector<TextEdit>& edits) {
        std::sort(edits.begin(), edits.end(),
                  [](const TextEdit& a, const TextEdit& b) { return a.pos > b.pos; });
        for (const auto& e : edits) {
            if (e.pos <= target.size() && e.len <= target.size() - e.pos) {
                target.replace(e.pos, e.len, e.text);
            }
        }
    };

    // 2)a <BaseURL>：按层级解析（子级相对 BaseURL 相对父作用域地址拼接；
    //     协议相对 // 继承父级/MPD 的 scheme；畸形/空/未闭合元素跳过）。
    {
        const std::vector<MpdXmlNode> nodes = buildMpdTree(scan);
        std::vector<std::string> resolved_base(nodes.size());
        std::vector<TextEdit> edits;
        for (int idx = 0; idx < static_cast<int>(nodes.size()); ++idx) {
            if (!isMpdScopeName(nodes[idx].name)) continue;
            std::string parent_base = base_url;
            for (int p = nodes[idx].parent; p >= 0; p = nodes[p].parent) {
                if (isMpdScopeName(nodes[p].name)) {
                    parent_base = resolved_base[p];
                    break;
                }
            }
            std::string own_base;
            for (int c : nodes[idx].children) {
                const MpdXmlNode& cn = nodes[c];
                if (cn.name != "BaseURL") continue;
                if (!cn.closed || cn.self_closing) continue;
                // 文本值必须从当前原文 s 提取：CDATA 解包、注释剥离、实体解码
                const std::string text =
                    elementTextValue(s, cn.open_end + 1, cn.close_start);
                if (text.empty()) continue;
                const std::string abs =
                    isHttpUrl(text)
                        ? text
                        : DashAbr::joinUrl(parent_base.empty() ? base_url : parent_base, text);
                if (!isHttpUrl(abs)) continue;
                if (abs != text) {
                    const size_t pos = cn.open_end + 1;
                    edits.push_back({pos, cn.close_start - pos, escapeXmlText(abs)});
                }
                if (own_base.empty()) own_base = abs;
            }
            resolved_base[idx] = own_base.empty() ? parent_base : own_base;
        }
        applyEditsDesc(s, edits);
        // 2)b 需要看到 2)a 改写后的绝对 BaseURL，刷新扫描副本。
        scan = s;
        maskNonMarkup(scan);
    }
    // 2)b SegmentTemplate 的 initialization/media 属性（保留 $...$ 模板）。
    //       - 属性值本身是 //（协议相对，优先级高于 BaseURL）：必须绝对化为
    //         http(s):// 绝对 URL（本地临时 MPD 下 scheme 会变 file:）；
    //       - 普通相对值且模板作用域内存在已绝对化的 <BaseURL>：保持相对，
    //         交给 dashdec 按 BaseURL 层级拼接；
    //       - 作用域内无可用 <BaseURL>：用 MPD 的 base_url 兜底绝对化。
    //       AdaptationSet/Period/MPD 级模板的“作用域”还要覆盖其下每个
    //       Representation（模板可被 Representation 自己的 BaseURL 承接），
    //       且不能把文档前面其它 AdaptationSet 的 BaseURL 误当自己的。
    {
        const std::vector<MpdXmlNode> nodes = buildMpdTree(scan);
        auto hasDirectAbsBase = [&](int idx) -> bool {
            for (int c : nodes[idx].children) {
                const MpdXmlNode& cn = nodes[c];
                if (cn.name != "BaseURL") continue;
                if (!cn.closed || cn.self_closing) continue;
                const std::string text =
                    elementTextValue(s, cn.open_end + 1, cn.close_start);
                if (!text.empty() && isHttpUrl(text)) return true;
            }
            return false;
        };
        auto directAbsBaseUrl = [&](int idx) -> std::string {
            for (int c : nodes[idx].children) {
                const MpdXmlNode& cn = nodes[c];
                if (cn.name != "BaseURL") continue;
                if (!cn.closed || cn.self_closing) continue;
                const std::string text =
                    elementTextValue(s, cn.open_end + 1, cn.close_start);
                if (isHttpUrl(text)) return text;
            }
            return std::string();
        };
        // 模板所在作用域最近一层已绝对化的 <BaseURL>：显式非法 scheme 的值
        // 需要绝对化时按它转成同一 CDN 下的远端地址（而不是绕回 MPD 目录）。
        auto effectiveBaseForTemplate = [&](int tpl_idx) -> std::string {
            for (int p = nodes[tpl_idx].parent; p >= 0; p = nodes[p].parent) {
                if (!isMpdScopeName(nodes[p].name)) continue;
                std::string b = directAbsBaseUrl(p);
                if (!b.empty()) return b;
            }
            return base_url;
        };
        auto templateHasAbsBase = [&](int tpl_idx) -> bool {
            std::vector<int> scopes;
            for (int p = nodes[tpl_idx].parent; p >= 0; p = nodes[p].parent) {
                if (isMpdScopeName(nodes[p].name)) scopes.push_back(p);
            }
            bool inside_rep = false;
            for (int sc : scopes) {
                if (nodes[sc].name == "Representation") {
                    inside_rep = true;
                    break;
                }
            }
            for (int sc : scopes) {
                if (hasDirectAbsBase(sc)) return true;
            }
            if (inside_rep || scopes.empty()) return false;
            const int scope = scopes.front();
            int rep_count = 0;
            for (int idx = 0; idx < static_cast<int>(nodes.size()); ++idx) {
                if (nodes[idx].name != "Representation") continue;
                bool descendant = false;
                for (int p = nodes[idx].parent; p >= 0; p = nodes[p].parent) {
                    if (p == scope) {
                        descendant = true;
                        break;
                    }
                }
                if (!descendant) continue;
                ++rep_count;
                bool rep_has_base = false;
                for (int p = idx; p >= 0 && p != scope; p = nodes[p].parent) {
                    if (isMpdScopeName(nodes[p].name) && hasDirectAbsBase(p)) {
                        rep_has_base = true;
                        break;
                    }
                }
                if (!rep_has_base) return false;
            }
            return rep_count > 0;
        };

        std::vector<TextEdit> edits;
        for (int idx = 0; idx < static_cast<int>(nodes.size()); ++idx) {
            if (nodes[idx].name != "SegmentTemplate") continue;
            const MpdXmlNode& tn = nodes[idx];
            const size_t st = tn.start;
            const size_t oe = tn.open_end;
            if (oe <= st || oe >= s.size()) continue;
            const bool has_abs_base = templateHasAbsBase(idx);
            const std::string join_base = effectiveBaseForTemplate(idx);
            const std::string tag_orig = s.substr(st, oe - st);
            std::string tag = tag_orig;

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
                // 协议相对 // 必须绝对化；带显式 scheme（file:/concat:/data: 等）
                // 的非 http(s) 值也必须绝对化到源站 http(s) 下，不得原样留在本地 .mpd。
                // 普通相对路径与 / 根相对在有绝对 <BaseURL> 承接时保持相对。
                const bool explicit_scheme = hasExplicitScheme(val);
                if (val.rfind("//", 0) != 0 && !explicit_scheme && has_abs_base) continue;
                const std::string rel = explicit_scheme ? stripNonHttpSchemePrefix(val) : val;
                const std::string abs = DashAbr::joinUrl(join_base, rel);
                tag.replace(it->vs, it->ve - it->vs, abs);
            }
            if (tag != tag_orig) {
                edits.push_back({st, oe - st, std::move(tag)});
            }
        }
        applyEditsDesc(s, edits);
    }

    out = std::move(s);
    return true;
}

}} // namespace jishi::pipeline
