#ifndef MNP_DEMUX_LANG_MATCH_H
#define MNP_DEMUX_LANG_MATCH_H

// =====================================================================
// 多音轨自动选择的语言标签匹配（纯函数，可单测：tests/test_lang_match.cpp）
//
// sys     = 系统 UI 语言的 2 字母码（小写，如 "zh"/"es"/"nl"；空串 = 未知）
// raw_tag = 容器语言标签（Matroska 常见 ISO 639-2/B 或 /T 三字母，或 639-1 两字母）
//
// 规则：
//  1) sys 为空 / tag 为空 / tag 为 "und"、"mis" 一律不匹配；
//  2) 大小写不敏感（标签统一折成小写再比）；
//  3) 已知系统语言（别名表内，如 es→spa）：只认别名表给出的三字母码、
//     与 sys 相同的两字母码、或带地区子标签的 sys 前缀（"zh-cn"/"pt_BR"）。
//     **不做任意前缀匹配** —— 否则 "es" 会命中爱沙尼亚语 "est"、"ja" 命中
//     爪哇语 "jav"、"ko" 命中孔卡尼语 "kok"、"de" 命中特拉华语 "del"、
//     "fr" 命中弗里斯兰语 "fry"、"ru" 命中基隆迪语 "run"、"zh" 命中壮语 "zha"；
//  4) 未收录的系统语言（如 "nl"/"sv"）：保留 2 字母前缀兜底（"nl" 命中 "nld"）。
// =====================================================================

#include <string>

namespace mnp_demux {

struct LangAlias {
    const char* sys;
    const char* tags[3];
};

inline const LangAlias* langAliasTable(int* count) {
    static const LangAlias kTable[] = {
        {"zh", {"chi", "zho", nullptr}},
        {"en", {"eng", nullptr, nullptr}},
        {"ja", {"jpn", nullptr, nullptr}},
        {"ko", {"kor", nullptr, nullptr}},
        {"fr", {"fre", "fra", nullptr}},
        {"de", {"ger", "deu", nullptr}},
        {"es", {"spa", nullptr, nullptr}},
        {"ru", {"rus", nullptr, nullptr}},
        {"pt", {"por", nullptr, nullptr}},
        {"it", {"ita", nullptr, nullptr}},
    };
    if (count) *count = (int)(sizeof(kTable) / sizeof(kTable[0]));
    return kTable;
}

// 是否带地区子标签的 sys 前缀（"zh-cn" / "zh_hans" 算，裸前缀不算）
inline bool langIsRegionSubtag(const std::string& sys, const std::string& tag) {
    if (tag.size() <= sys.size()) return false;
    if (tag.compare(0, sys.size(), sys) != 0) return false;
    const char sep = tag[sys.size()];
    return sep == '-' || sep == '_';
}

inline bool langTagMatches(const std::string& sys, const char* raw_tag) {
    if (sys.empty() || !raw_tag || !*raw_tag) return false;
    std::string tag;
    for (const char* p = raw_tag; *p; ++p) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        tag.push_back(c);
    }
    if (tag == "und" || tag == "mis") return false;

    int n = 0;
    const LangAlias* tbl = langAliasTable(&n);
    bool known = false;
    for (int i = 0; i < n; ++i) {
        if (sys != tbl[i].sys) continue;
        known = true;
        for (const char* t : tbl[i].tags) {
            if (t && tag == t) return true;
        }
        break;
    }
    if (known) {
        // 已知语言：自身 2 字母码或带地区子标签的前缀，不做任意前缀匹配
        return tag == sys || langIsRegionSubtag(sys, tag);
    }
    // 未收录语言：2 字母前缀兜底（"nl" → "nld"）
    return tag.size() >= 2 && tag.compare(0, sys.size(), sys) == 0;
}

// 首选语言项（如 "zh" / "chi" / "zh-Hans" / "zh_CN"）是否匹配容器语言标签：
// 大小写不敏感；"und"/"mis" 不匹配；带地区子标签时同主语言且含同地区子串
// 也算命中；其余回落 langTagMatches(主语言, raw_tag)。
inline bool langPrefMatches(const std::string& pref, const char* raw_tag) {
    if (pref.empty() || !raw_tag || !*raw_tag) return false;
    auto lower = [](const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
            out.push_back((c >= 'A' && c <= 'Z')
                              ? static_cast<char>(c - 'A' + 'a')
                              : c);
        }
        return out;
    };
    const std::string p = lower(pref);
    const std::string tag = lower(raw_tag);
    if (tag == "und" || tag == "mis") return false;
    if (tag == p) return true;
    const size_t sep = p.find_first_of("-_");
    std::string primary = p;
    if (sep != std::string::npos) {
        const std::string region = p.substr(sep + 1);
        primary = p.substr(0, sep);
        if (tag.compare(0, primary.size(), primary) == 0 &&
            tag.find(region) != std::string::npos) {
            return true;
        }
    }
    return langTagMatches(primary, raw_tag);
}

}  // namespace mnp_demux

#endif  // MNP_DEMUX_LANG_MATCH_H