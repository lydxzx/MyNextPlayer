#ifndef JISHI_IPC_JSON_H
#define JISHI_IPC_JSON_H

// 轻量 JSON 解析/序列化（纯头内联，无外部依赖，供 IPC JSON 模式与 headless 单测复用）。
// 设计约束：
//   - 只接受单个完整 JSON 值，尾随非空白视为非法；
//   - 递归深度上限 32，防止深层嵌套输入打爆栈；
//   - 非 ASCII 字节按 UTF-8 原样透传，\uXXXX（含高低代理对）解码为 UTF-8；
//   - 输出恒为单行（CR/LF/NUL 转义），符合 IPC 行协议约束。

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace jishi {
namespace control {
namespace ipcjson {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    const Value* find(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
    bool isNull() const { return type == Type::Null; }
    bool isString() const { return type == Type::String; }
    bool isNumber() const { return type == Type::Number; }
    bool isBool() const { return type == Type::Bool; }
    bool isArray() const { return type == Type::Array; }
};

inline std::string quote(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    static const char* kHex = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0xf]);
                    out.push_back(kHex[c & 0xf]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

inline void appendUtf8(std::string* out, uint32_t cp) {
    if (cp <= 0x7f) {
        out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7ff) {
        out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out->push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0x10ffff) {
        out->push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

inline std::string numberToString(double v) {
    if (!std::isfinite(v)) return "null";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string(buf);
}

inline std::string dump(const Value& v) {
    switch (v.type) {
        case Value::Type::Null:   return "null";
        case Value::Type::Bool:   return v.b ? "true" : "false";
        case Value::Type::Number: return numberToString(v.num);
        case Value::Type::String: return quote(v.str);
        case Value::Type::Array: {
            std::string out = "[";
            for (size_t i = 0; i < v.arr.size(); ++i) {
                if (i) out.push_back(',');
                out += dump(v.arr[i]);
            }
            out.push_back(']');
            return out;
        }
        case Value::Type::Object: {
            std::string out = "{";
            for (size_t i = 0; i < v.obj.size(); ++i) {
                if (i) out.push_back(',');
                out += quote(v.obj[i].first);
                out.push_back(':');
                out += dump(v.obj[i].second);
            }
            out.push_back('}');
            return out;
        }
    }
    return "null";
}

namespace detail {

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(Value* out) {
        skipWs();
        if (!parseValue(out, 0)) return false;
        skipWs();
        return pos_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 32;
    const std::string& s_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
            ++pos_;
        }
    }

    bool literal(const char* lit, Value* out, Value::Type type, bool b) {
        const size_t n = std::strlen(lit);
        if (s_.compare(pos_, n, lit) != 0) return false;
        pos_ += n;
        out->type = type;
        out->b = b;
        return true;
    }

    bool hex4(uint32_t* out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else return false;
        }
        *out = v;
        return true;
    }

    bool parseString(std::string* out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out->clear();
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) return false;  // 控制字符必须转义
            if (c != '\\') {
                out->push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char e = s_[pos_++];
            switch (e) {
                case '"':  out->push_back('"');  break;
                case '\\': out->push_back('\\'); break;
                case '/':  out->push_back('/');  break;
                case 'b':  out->push_back('\b'); break;
                case 'f':  out->push_back('\f'); break;
                case 'n':  out->push_back('\n'); break;
                case 'r':  out->push_back('\r'); break;
                case 't':  out->push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(&cp)) return false;
                    if (cp >= 0xd800 && cp <= 0xdbff) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' ||
                            s_[pos_ + 1] != 'u') return false;
                        pos_ += 2;
                        uint32_t lo = 0;
                        if (!hex4(&lo) || lo < 0xdc00 || lo > 0xdfff) return false;
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                        return false;
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool parseNumber(Value* out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && std::isdigit((unsigned char)s_[pos_])) ++pos_;
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit((unsigned char)s_[pos_])) return false;
            while (pos_ < s_.size() && std::isdigit((unsigned char)s_[pos_])) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit((unsigned char)s_[pos_])) return false;
            while (pos_ < s_.size() && std::isdigit((unsigned char)s_[pos_])) ++pos_;
        }
        const std::string token = s_.substr(start, pos_ - start);
        char* end = nullptr;
        const double v = std::strtod(token.c_str(), &end);
        if (end != token.c_str() + token.size() || !std::isfinite(v)) return false;
        out->type = Value::Type::Number;
        out->num = v;
        return true;
    }

    bool parseValue(Value* out, int depth) {
        if (depth > kMaxDepth) return false;
        skipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '"') {
            out->type = Value::Type::String;
            return parseString(&out->str);
        }
        if (c == 't') return literal("true", out, Value::Type::Bool, true);
        if (c == 'f') return literal("false", out, Value::Type::Bool, false);
        if (c == 'n') return literal("null", out, Value::Type::Null, false);
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        if (c == '[') {
            ++pos_;
            out->type = Value::Type::Array;
            out->arr.clear();
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
            for (;;) {
                Value item;
                if (!parseValue(&item, depth + 1)) return false;
                out->arr.push_back(std::move(item));
                skipWs();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == ']') { ++pos_; return true; }
                if (s_[pos_] != ',') return false;
                ++pos_;
            }
        }
        if (c == '{') {
            ++pos_;
            out->type = Value::Type::Object;
            out->obj.clear();
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
            for (;;) {
                skipWs();
                std::string key;
                if (!parseString(&key)) return false;
                skipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                ++pos_;
                Value item;
                if (!parseValue(&item, depth + 1)) return false;
                out->obj.emplace_back(std::move(key), std::move(item));
                skipWs();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == '}') { ++pos_; return true; }
                if (s_[pos_] != ',') return false;
                ++pos_;
            }
        }
        return false;
    }
};

}  // namespace detail

inline bool parse(const std::string& text, Value* out) {
    if (!out) return false;
    detail::Parser p(text);
    return p.parse(out);
}

}  // namespace ipcjson
}  // namespace control
}  // namespace jishi

#endif  // JISHI_IPC_JSON_H
