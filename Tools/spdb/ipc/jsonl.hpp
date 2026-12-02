/**
 * jsonl.hpp — 极简 JSON Lines 编解码（无第三方依赖）
 *
 * 协议（tester 草案 §4）：一行一个 UTF-8 JSON 对象，`\n` 分隔。
 * 本文件只解决我们的两种需求：
 *   · **写**：把扁平对象拼成一行，字段值是已经编码好的 JSON 片段；
 *   · **读**：把一行解析成扁平 `key → 原始值` 表（字符串会解转义）。
 *
 * 不支持/不打算支持：多行对象、注释、NaN、深度嵌套查询。daemon 与客户端
 * 之间的消息都是扁平对象；万一将来需要嵌套，`raw_object` 会把它原样收进来，
 * 调用方自己再解析。
 */

#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace jsonl {

// ── 写 ──────────────────────────────────────────────────────────

/// JSON 字符串转义（含控制字符 → \u00XX），保证一条消息只占一行。
inline std::string quote(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string number(long long v)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%lld", v);
    return std::string(buf);
}

inline std::string unumber(unsigned long long v)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%llu", v);
    return std::string(buf);
}

inline std::string boolean(bool v) { return v ? "true" : "false"; }
inline std::string null() { return "null"; }

/// 组装扁平对象；values 必须已经是编码好的 JSON 片段。
inline std::string obj(std::initializer_list<std::pair<const char*, std::string>> kv)
{
    std::string out = "{";
    bool first = true;
    for (const auto& [k, v] : kv) {
        if (!first)
            out.push_back(',');
        first = false;
        out += quote(k);
        out.push_back(':');
        out += v;
    }
    out.push_back('}');
    return out;
}

// ── 读 ──────────────────────────────────────────────────────────

class reader {
public:
    /// 解析一行 JSON 对象。失败返回 false（调用方按 `bad_message` 处理）。
    bool parse(const std::string& line)
    {
        fields_.clear();
        pos_ = 0;
        line_ = &line;

        skip_ws();
        if (!eat('{'))
            return false;
        skip_ws();
        if (eat('}'))
            return pos_ == line.size() || only_ws_left();

        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(&key))
                return false;
            skip_ws();
            if (!eat(':'))
                return false;
            skip_ws();
            std::string val;
            if (!parse_value(&val))
                return false;
            fields_[std::move(key)] = std::move(val);
            skip_ws();
            if (eat('}'))
                return only_ws_left();
            if (!eat(','))
                return false;
        }
    }

    bool has(const char* key) const
    {
        return fields_.find(key) != fields_.end();
    }

    std::string str(const char* key, const std::string& def = std::string()) const
    {
        auto it = fields_.find(key);
        return it == fields_.end() ? def : it->second;
    }

    long long i64(const char* key, long long def = 0) const
    {
        auto it = fields_.find(key);
        if (it == fields_.end() || it->second.empty())
            return def;
        try {
            return std::stoll(it->second);
        } catch (...) {
            return def;
        }
    }

    bool boolean(const char* key, bool def = false) const
    {
        auto it = fields_.find(key);
        if (it == fields_.end())
            return def;
        if (it->second == "true")
            return true;
        if (it->second == "false")
            return false;
        return def;
    }

private:
    bool only_ws_left() const
    {
        for (size_t i = pos_; i < line_->size(); ++i)
            if (!is_ws((*line_)[i]))
                return false;
        return true;
    }

    static bool is_ws(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    void skip_ws()
    {
        while (pos_ < line_->size() && is_ws((*line_)[pos_]))
            ++pos_;
    }

    bool eat(char c)
    {
        if (pos_ < line_->size() && (*line_)[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string* out)
    {
        if (!eat('"'))
            return false;
        out->clear();
        while (pos_ < line_->size()) {
            char c = (*line_)[pos_++];
            if (c == '"')
                return true;
            if (c != '\\') {
                out->push_back(c);
                continue;
            }
            if (pos_ >= line_->size())
                return false;
            char e = (*line_)[pos_++];
            switch (e) {
            case '"':  out->push_back('"'); break;
            case '\\': out->push_back('\\'); break;
            case '/':  out->push_back('/'); break;
            case 'b':  out->push_back('\b'); break;
            case 'f':  out->push_back('\f'); break;
            case 'n':  out->push_back('\n'); break;
            case 'r':  out->push_back('\r'); break;
            case 't':  out->push_back('\t'); break;
            case 'u': {
                if (pos_ + 4 > line_->size())
                    return false;
                unsigned cp = 0;
                for (int i = 0; i < 4; ++i) {
                    char h = (*line_)[pos_++];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                    else return false;
                }
                // 代理对不展开（本协议的消息里不会出现）；BMP 直接编码 UTF-8。
                if (cp < 0x80) {
                    out->push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    /// 值：字符串解转义；数字/true/false/null 原样；对象/数组收集原始切片。
    bool parse_value(std::string* out)
    {
        if (pos_ >= line_->size())
            return false;
        if ((*line_)[pos_] == '"')
            return parse_string(out);

        if ((*line_)[pos_] == '{' || (*line_)[pos_] == '[') {
            const size_t start = pos_;
            if (!skip_balanced())
                return false;
            out->assign(line_->begin() + static_cast<long>(start),
                        line_->begin() + static_cast<long>(pos_));
            return true;
        }

        const size_t start = pos_;
        while (pos_ < line_->size() && (*line_)[pos_] != ',' &&
               (*line_)[pos_] != '}' && (*line_)[pos_] != ']')
            ++pos_;
        size_t end = pos_;
        while (end > start && is_ws((*line_)[end - 1]))
            --end;
        out->assign(line_->begin() + static_cast<long>(start),
                    line_->begin() + static_cast<long>(end));
        return !out->empty();
    }

    bool skip_balanced()
    {
        char open = (*line_)[pos_++];
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        bool in_str = false;
        while (pos_ < line_->size()) {
            char c = (*line_)[pos_++];
            if (in_str) {
                if (c == '\\' && pos_ < line_->size())
                    ++pos_;
                else if (c == '"')
                    in_str = false;
                continue;
            }
            if (c == '"') {
                in_str = true;
            } else if (c == open) {
                ++depth;
            } else if (c == close) {
                if (--depth == 0)
                    return true;
            }
        }
        return false;
    }

    const std::string* line_ = nullptr;
    size_t pos_ = 0;
    std::map<std::string, std::string> fields_;
};

}  // namespace jsonl
