// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "json.h"

#include <charconv>
#include <cmath>
#include <cstring>
#include <locale>
#include <sstream>
#include <system_error>

namespace oi {
namespace json {

const Value* Value::find(const std::string& key) const {
    if (type_ != Type::kObject) return nullptr;
    for (const auto& member : object_) {
        if (member.first == key) return &member.second;
    }
    return nullptr;
}

std::string Value::position() const {
    return "line " + std::to_string(line_) + ", column " + std::to_string(column_);
}

const char* Value::typeName(Type type) {
    switch (type) {
        case Type::kNull:
            return "null";
        case Type::kBool:
            return "boolean";
        case Type::kInt:
            return "integer";
        case Type::kDouble:
            return "number";
        case Type::kString:
            return "string";
        case Type::kArray:
            return "array";
        case Type::kObject:
            return "object";
    }
    return "unknown";
}

// 递归下降解析器。按 RFC 8259 实现，不支持注释和结尾多余的逗号。
class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    Status parseDocument(Value* out) {
        // 跳过 UTF-8 BOM：Windows 记事本保存的文件常带它。
        if (text_.size() >= 3 && byteAt(0) == 0xEF && byteAt(1) == 0xBB && byteAt(2) == 0xBF) {
            pos_ = 3;
        }
        Value value;
        Status st = parseValue(&value, 0);
        if (!st.ok()) return st;
        skipWhitespace();
        if (!atEnd()) return error("unexpected characters after the JSON value");
        *out = std::move(value);
        return Status::Ok();
    }

private:
    static constexpr int kMaxDepth = 128;

    unsigned char byteAt(std::size_t i) const { return static_cast<unsigned char>(text_[i]); }
    bool atEnd() const { return pos_ >= text_.size(); }
    char peek() const { return text_[pos_]; }
    static bool isDigit(char c) { return c >= '0' && c <= '9'; }

    // 前进一个字节并维护行号、列号。列号按 UTF-8 字符计：走完一个完整字符才加一。
    void advance() {
        const unsigned char c = byteAt(pos_);
        ++pos_;
        if (c == '\n') {
            ++line_;
            column_ = 1;
            return;
        }
        if (atEnd() || (byteAt(pos_) & 0xC0) != 0x80) ++column_;
    }

    void skipWhitespace() {
        while (!atEnd()) {
            const char c = peek();
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            advance();
        }
    }

    Status errorAt(int line, int column, const std::string& message) const {
        return {StatusCode::kInvalidArgument, "line " + std::to_string(line) + ", column " +
                                                  std::to_string(column) + ": " + message};
    }
    Status error(const std::string& message) const { return errorAt(line_, column_, message); }

    Status parseValue(Value* out, int depth) {
        if (depth > kMaxDepth) return error("nesting is deeper than 128 levels");
        skipWhitespace();
        if (atEnd()) return error("unexpected end of input, expected a value");
        out->line_ = line_;
        out->column_ = column_;
        const char c = peek();
        switch (c) {
            case '{':
                return parseObject(out, depth);
            case '[':
                return parseArray(out, depth);
            case '"':
                out->type_ = Value::Type::kString;
                return parseString(&out->string_);
            case 't':
                return parseLiteral("true", Value::Type::kBool, true, out);
            case 'f':
                return parseLiteral("false", Value::Type::kBool, false, out);
            case 'n':
                return parseLiteral("null", Value::Type::kNull, false, out);
            default:
                break;
        }
        if (c == '-' || isDigit(c)) return parseNumber(out);
        return error("unexpected character, expected a value");
    }

    Status parseLiteral(const char* word, Value::Type type, bool bool_value, Value* out) {
        const std::size_t n = std::strlen(word);
        if (text_.compare(pos_, n, word) != 0) {
            return error("invalid literal, expected true, false or null");
        }
        for (std::size_t i = 0; i < n; ++i) advance();
        out->type_ = type;
        out->bool_ = bool_value;
        return Status::Ok();
    }

    Status parseObject(Value* out, int depth) {
        out->type_ = Value::Type::kObject;
        advance();  // '{'
        skipWhitespace();
        if (!atEnd() && peek() == '}') {
            advance();
            return Status::Ok();
        }
        for (;;) {
            skipWhitespace();
            if (atEnd()) return error("unexpected end of input inside an object");
            if (peek() != '"') {
                return error("expected a string key (trailing commas are not allowed)");
            }
            const int key_line = line_;
            const int key_column = column_;
            std::string key;
            Status st = parseString(&key);
            if (!st.ok()) return st;
            if (out->find(key) != nullptr) {
                return errorAt(key_line, key_column, "duplicate key \"" + key + "\"");
            }
            skipWhitespace();
            if (atEnd() || peek() != ':') return error("expected ':' after the object key");
            advance();
            Value value;
            st = parseValue(&value, depth + 1);
            if (!st.ok()) return st;
            out->object_.emplace_back(std::move(key), std::move(value));
            skipWhitespace();
            if (atEnd()) return error("unexpected end of input inside an object");
            if (peek() == ',') {
                advance();
                continue;
            }
            if (peek() == '}') {
                advance();
                return Status::Ok();
            }
            return error("expected ',' or '}' in the object");
        }
    }

    Status parseArray(Value* out, int depth) {
        out->type_ = Value::Type::kArray;
        advance();  // '['
        skipWhitespace();
        if (!atEnd() && peek() == ']') {
            advance();
            return Status::Ok();
        }
        for (;;) {
            skipWhitespace();
            if (!atEnd() && peek() == ']') {
                return error("expected a value (trailing commas are not allowed)");
            }
            Value value;
            Status st = parseValue(&value, depth + 1);
            if (!st.ok()) return st;
            out->array_.push_back(std::move(value));
            skipWhitespace();
            if (atEnd()) return error("unexpected end of input inside an array");
            if (peek() == ',') {
                advance();
                continue;
            }
            if (peek() == ']') {
                advance();
                return Status::Ok();
            }
            return error("expected ',' or ']' in the array");
        }
    }

    static void appendUtf8(std::uint32_t cp, std::string* out) {
        if (cp < 0x80) {
            out->push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    Status parseHex4(std::uint32_t* out) {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            if (atEnd()) return error("incomplete \\u escape");
            const char h = peek();
            std::uint32_t digit = 0;
            if (h >= '0' && h <= '9') {
                digit = static_cast<std::uint32_t>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
                digit = static_cast<std::uint32_t>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
                digit = static_cast<std::uint32_t>(h - 'A' + 10);
            } else {
                return error("invalid hex digit in \\u escape");
            }
            value = value * 16 + digit;
            advance();
        }
        *out = value;
        return Status::Ok();
    }

    // 解析 \uXXXX（pos_ 指向 'u'），代理对合成一个码点后按 UTF-8 写出。
    Status parseUnicodeEscape(std::string* out) {
        advance();  // 'u'
        std::uint32_t cp = 0;
        Status st = parseHex4(&cp);
        if (!st.ok()) return st;
        if (cp >= 0xDC00 && cp <= 0xDFFF) return error("unpaired surrogate in \\u escape");
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (pos_ + 1 >= text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                return error("unpaired surrogate in \\u escape");
            }
            advance();  // '\'
            advance();  // 'u'
            std::uint32_t low = 0;
            st = parseHex4(&low);
            if (!st.ok()) return st;
            if (low < 0xDC00 || low > 0xDFFF) return error("invalid surrogate pair in \\u escape");
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        }
        appendUtf8(cp, out);
        return Status::Ok();
    }

    // 校验一个多字节 UTF-8 字符（拒绝过长编码、代理区和超出 U+10FFFF 的码点），原样拷贝。
    Status copyUtf8Char(std::string* out) {
        const unsigned char lead = byteAt(pos_);
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if ((lead & 0xE0) == 0xC0) {
            len = 2;
            cp = lead & 0x1Fu;
        } else if ((lead & 0xF0) == 0xE0) {
            len = 3;
            cp = lead & 0x0Fu;
        } else if ((lead & 0xF8) == 0xF0) {
            len = 4;
            cp = lead & 0x07u;
        } else {
            return error("invalid UTF-8 in string");
        }
        if (pos_ + len > text_.size()) return error("invalid UTF-8 in string");
        for (std::size_t i = 1; i < len; ++i) {
            const unsigned char b = byteAt(pos_ + i);
            if ((b & 0xC0) != 0x80) return error("invalid UTF-8 in string");
            cp = (cp << 6) | (b & 0x3Fu);
        }
        const bool overlong =
            (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000);
        if (overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return error("invalid UTF-8 in string");
        }
        out->append(text_, pos_, len);
        for (std::size_t i = 0; i < len; ++i) advance();
        return Status::Ok();
    }

    Status parseString(std::string* out) {
        advance();  // 开头的引号
        out->clear();
        for (;;) {
            if (atEnd()) return error("unterminated string");
            const unsigned char c = byteAt(pos_);
            if (c == '"') {
                advance();
                return Status::Ok();
            }
            if (c < 0x20) return error("control characters in strings must be escaped");
            if (c >= 0x80) {
                Status st = copyUtf8Char(out);
                if (!st.ok()) return st;
                continue;
            }
            if (c != '\\') {
                out->push_back(static_cast<char>(c));
                advance();
                continue;
            }
            advance();  // '\'
            if (atEnd()) return error("unterminated string");
            const char e = peek();
            if (e == 'u') {
                Status st = parseUnicodeEscape(out);
                if (!st.ok()) return st;
                continue;
            }
            switch (e) {
                case '"':
                case '\\':
                case '/':
                    out->push_back(e);
                    break;
                case 'b':
                    out->push_back('\b');
                    break;
                case 'f':
                    out->push_back('\f');
                    break;
                case 'n':
                    out->push_back('\n');
                    break;
                case 'r':
                    out->push_back('\r');
                    break;
                case 't':
                    out->push_back('\t');
                    break;
                default:
                    return error("invalid escape sequence in string");
            }
            advance();
        }
    }

    Status parseNumber(Value* out) {
        const std::size_t start = pos_;
        const int start_line = line_;
        const int start_column = column_;
        bool is_integer = true;
        if (peek() == '-') advance();
        if (atEnd() || !isDigit(peek())) return error("invalid number");
        if (peek() == '0') {
            advance();
            if (!atEnd() && isDigit(peek())) return error("leading zeros are not allowed");
        } else {
            while (!atEnd() && isDigit(peek())) advance();
        }
        if (!atEnd() && peek() == '.') {
            is_integer = false;
            advance();
            if (atEnd() || !isDigit(peek())) return error("expected a digit after '.'");
            while (!atEnd() && isDigit(peek())) advance();
        }
        if (!atEnd() && (peek() == 'e' || peek() == 'E')) {
            is_integer = false;
            advance();
            if (!atEnd() && (peek() == '+' || peek() == '-')) advance();
            if (atEnd() || !isDigit(peek())) return error("expected a digit in the exponent");
            while (!atEnd() && isDigit(peek())) advance();
        }
        const std::string token = text_.substr(start, pos_ - start);
        if (is_integer) {
            std::int64_t value = 0;
            const char* end = token.data() + token.size();
            const auto result = std::from_chars(token.data(), end, value);
            if (result.ec == std::errc() && result.ptr == end) {
                out->type_ = Value::Type::kInt;
                out->int_ = value;
                return Status::Ok();
            }
            // 超出 int64 范围的整数按小数处理。
        }
        // 用 classic locale，避免系统区域设置把小数点当成逗号。
        std::istringstream stream(token);
        stream.imbue(std::locale::classic());
        double value = 0.0;
        stream >> value;
        if (stream.fail() || !std::isfinite(value)) {
            return errorAt(start_line, start_column, "number out of range");
        }
        out->type_ = Value::Type::kDouble;
        out->double_ = value;
        return Status::Ok();
    }

    const std::string& text_;
    std::size_t pos_ = 0;
    int line_ = 1;
    int column_ = 1;
};

Status parse(const std::string& text, Value* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "json::parse: out is null"};
    Parser parser(text);
    return parser.parseDocument(out);
}

}  // namespace json
}  // namespace oi
