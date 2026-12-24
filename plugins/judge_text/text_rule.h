// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一段文字合不合规则。按字比，不按字节：一个汉字算一个。
#pragma once

#include <cstddef>
#include <regex>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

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
    // ignore_spaces：比之前去掉文字和 expected 里的空白（正则只去掉文字里的）。
    // ignore_case：英文字母不分大小写。
    static Status make(const std::string& kind, const std::string& expected, bool ignore_spaces,
                       bool ignore_case, TextRule* out);

    // 按 ignore_spaces、ignore_case 处理过的文字，length() 和 matches() 都用它。
    std::u32string normalize(const std::string& utf8) const;

    bool matches(const std::u32string& normalized) const;

private:
    enum class Kind { kNone, kEquals, kContains, kStartsWith, kEndsWith, kFormat, kRegex };
    struct FormatItem {
        enum { kLiteral, kDigit, kLetter, kAny } what = kLiteral;
        char32_t literal = 0;
    };

    Kind kind_ = Kind::kNone;
    bool ignore_spaces_ = false;
    bool ignore_case_ = false;
    std::u32string expected_;
    std::vector<FormatItem> format_;
    std::wregex regex_;
};

}  // namespace oi
