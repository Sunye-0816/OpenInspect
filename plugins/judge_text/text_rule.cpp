// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "text_rule.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace oi {
namespace {

// 不成字的字节变成 U+FFFD，一个字节算一个。
std::u32string decodeUtf8(const std::string& s) {
    std::u32string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto first = static_cast<unsigned char>(s[i]);
        const int extra = first < 0x80             ? 0
                          : (first & 0xE0) == 0xC0 ? 1
                          : (first & 0xF0) == 0xE0 ? 2
                          : (first & 0xF8) == 0xF0 ? 3
                                                   : -1;
        char32_t c = extra == 0   ? first
                     : extra == 1 ? first & 0x1Fu
                     : extra == 2 ? first & 0x0Fu
                                  : first & 0x07u;
        bool ok = extra >= 0 && i + static_cast<std::size_t>(extra) < s.size();
        for (int k = 1; ok && k <= extra; ++k) {
            const auto next = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
            ok = (next & 0xC0) == 0x80;
            c = (c << 6) | (next & 0x3Fu);
        }
        out.push_back(ok ? c : U'\uFFFD');
        i += ok ? static_cast<std::size_t>(extra) + 1 : 1;
    }
    return out;
}

bool isSpace(char32_t c) {
    return c == U' ' || (c >= U'\t' && c <= U'\r') || c == U'\u00A0' || c == U'\u3000' ||
           (c >= U'\u2000' && c <= U'\u200B');
}
bool isDigit(char32_t c) { return c >= U'0' && c <= U'9'; }
bool isLetter(char32_t c) { return (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z'); }
char32_t lower(char32_t c) { return c >= U'A' && c <= U'Z' ? c + (U'a' - U'A') : c; }

// wchar_t 在 Windows 上是 16 位：放不下的字（少用的汉字、表情）拆成两个。
std::wstring toWide(const std::u32string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (const char32_t c : s) {
        if constexpr (sizeof(wchar_t) == 2) {
            if (c > 0xFFFF) {
                out.push_back(static_cast<wchar_t>(0xD800 + ((c - 0x10000) >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + ((c - 0x10000) & 0x3FF)));
                continue;
            }
        }
        out.push_back(static_cast<wchar_t>(c));
    }
    return out;
}

}  // namespace

Status TextRule::make(const std::string& kind, const std::string& expected, bool ignore_spaces,
                      bool ignore_case, TextRule* out) {
    static const std::pair<const char*, Kind> kKinds[] = {
        {"none", Kind::kNone},          {"equals", Kind::kEquals},
        {"contains", Kind::kContains},  {"starts_with", Kind::kStartsWith},
        {"ends_with", Kind::kEndsWith}, {"format", Kind::kFormat},
        {"regex", Kind::kRegex}};
    const auto found = std::find_if(std::begin(kKinds), std::end(kKinds),
                                    [&](const auto& item) { return kind == item.first; });
    if (found == std::end(kKinds)) {
        return {StatusCode::kInvalidArgument, "unknown text rule '" + kind + "'"};
    }
    TextRule rule;
    rule.kind_ = found->second;
    rule.ignore_spaces_ = ignore_spaces;
    rule.ignore_case_ = ignore_case;
    if (rule.kind_ == Kind::kNone) {
        *out = std::move(rule);
        return Status::Ok();
    }
    if (rule.kind_ == Kind::kRegex) {
        const std::u32string pattern = decodeUtf8(expected);
        if (pattern.empty()) return {StatusCode::kInvalidArgument, "the expected text is empty"};
        auto flags = std::regex_constants::ECMAScript;
        if (ignore_case) flags |= std::regex_constants::icase;
        try {
            rule.regex_.assign(toWide(pattern), flags);
        } catch (const std::regex_error& e) {
            return {StatusCode::kInvalidArgument,
                    "bad regular expression '" + expected + "': " + e.what()};
        }
        *out = std::move(rule);
        return Status::Ok();
    }
    rule.expected_ = rule.normalize(expected);
    if (rule.expected_.empty()) {
        return {StatusCode::kInvalidArgument, "the expected text is empty"};
    }
    if (rule.kind_ == Kind::kFormat) {
        const std::u32string& e = rule.expected_;
        for (std::size_t i = 0; i < e.size(); ++i) {
            FormatItem item;
            item.literal = e[i];
            if (e[i] == U'\\') {
                if (++i == e.size()) {
                    return {StatusCode::kInvalidArgument, "the format ends with a backslash"};
                }
                item.literal = e[i];
            } else if (e[i] == U'#') {
                item.what = FormatItem::kDigit;
            } else if (e[i] == U'@') {
                item.what = FormatItem::kLetter;
            } else if (e[i] == U'?') {
                item.what = FormatItem::kAny;
            }
            rule.format_.push_back(item);
        }
    }
    *out = std::move(rule);
    return Status::Ok();
}

std::u32string TextRule::normalize(const std::string& utf8) const {
    std::u32string text = decodeUtf8(utf8);
    if (ignore_spaces_) text.erase(std::remove_if(text.begin(), text.end(), isSpace), text.end());
    if (ignore_case_) std::transform(text.begin(), text.end(), text.begin(), lower);
    return text;
}

bool TextRule::matches(const std::u32string& text) const {
    const std::u32string& e = expected_;
    switch (kind_) {
        case Kind::kNone:
            return true;
        case Kind::kEquals:
            return text == e;
        case Kind::kContains:
            return text.find(e) != std::u32string::npos;
        case Kind::kStartsWith:
            return text.compare(0, e.size(), e) == 0;
        case Kind::kEndsWith:
            return text.size() >= e.size() &&
                   text.compare(text.size() - e.size(), e.size(), e) == 0;
        case Kind::kFormat:
            return text.size() == format_.size() &&
                   std::equal(text.begin(), text.end(), format_.begin(),
                              [](char32_t c, const FormatItem& item) {
                                  switch (item.what) {
                                      case FormatItem::kDigit:
                                          return isDigit(c);
                                      case FormatItem::kLetter:
                                          return isLetter(c);
                                      case FormatItem::kAny:
                                          return true;
                                      case FormatItem::kLiteral:
                                          break;
                                  }
                                  return c == item.literal;
                              });
        case Kind::kRegex:
            return std::regex_match(toWide(text), regex_);
    }
    return false;
}

}  // namespace oi
