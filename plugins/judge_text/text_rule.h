// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一段文字合不合规则。按字比，不按字节：一个汉字算一个。
#pragma once

#include <cstddef>
#include <cstdint>
#include <regex>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

// 日期，从 1970-01-01 起的天数。写法里没有“日”的（2027/12）是整个月：first 到 last。
struct DateSpan {
    std::int64_t first = 0;
    std::int64_t last = 0;
};

// 今天，按本机的时区，天数的算法和 DateSpan 一样。
std::int64_t localToday();

class TextRule {
public:
    // kind：
    //   none         什么都行
    //   equals       和 expected 一样
    //   contains     里面有 expected
    //   starts_with  开头是 expected
    //   ends_with    结尾是 expected
    //   format       整段合 expected 写的格式：# 一个数字，@ 一个英文字母，? 任意一个字，
    //                其余照字面；反斜杠后面的字照字面，用来写 \# \@ \? \\ 这几个
    //   regex        整段合 expected 写的正则表达式（ECMAScript 写法）
    //   date         里面有 expected 这种写法的日期：YYYY 或 YY（20 开头）年，MM 月，DD
    //   日（可以没有），
    //                其余照字面，例如 EXP YYYY/MM/DD；反斜杠后面的字照字面；空格都不算
    // ignore_spaces：比之前去掉文字和 expected 里的空白（正则只去掉文字里的）。
    // ignore_case：英文字母不分大小写。
    static Status make(const std::string& kind, const std::string& expected, bool ignore_spaces,
                       bool ignore_case, TextRule* out);

    // 按 ignore_spaces、ignore_case 处理过的文字，length() 和 matches() 都用它。
    std::u32string normalize(const std::string& utf8) const;

    bool matches(const std::u32string& normalized) const;

    bool isDate() const { return kind_ == Kind::kDate; }

    // 规则是 date 时取出日期：从左往右第一个合写法、日历上真有的。没有返回 false。
    bool findDate(const std::u32string& normalized, DateSpan* out) const;

private:
    enum class Kind { kNone, kEquals, kContains, kStartsWith, kEndsWith, kFormat, kRegex, kDate };
    struct FormatItem {
        enum { kLiteral, kDigit, kLetter, kAny, kYear4, kYear2, kMonth, kDay } what = kLiteral;
        char32_t literal = 0;
    };

    Status makeDate(const std::string& expected);
    bool dateAt(const std::u32string& text, std::size_t pos, DateSpan* out) const;

    Kind kind_ = Kind::kNone;
    bool ignore_spaces_ = false;
    bool ignore_case_ = false;
    std::u32string expected_;
    std::vector<FormatItem> format_;
    std::wregex regex_;
};

}  // namespace oi
