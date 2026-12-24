// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读文字的算子共用：把 UTF-8 拆成一个个字，和参数 charset（只认这些字）的写法。
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "oi/op_params.h"

namespace oi {

// 把 UTF-8 拆成一个个字。不合法时返回 false。
inline bool splitUtf8(const std::string& text, std::vector<std::string>* out) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        const std::size_t n = lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if ((lead >= 0x80 && lead < 0xC2) || lead > 0xF4 || i + n > text.size()) return false;
        for (std::size_t k = 1; k < n; ++k) {
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) return false;
        }
        out->push_back(text.substr(i, n));
        i += n;
    }
    return true;
}

// charset 里的一段，first 和 last 是同一个字时就是一个字。
// UTF-8 按字节比大小和按字的编号比是一样的。
struct CharRange {
    std::string first;
    std::string last;

    bool contains(const std::string& c) const { return c >= first && c <= last; }
};

// 例如 "0-9A-Z/-"：两个字中间的 - 是范围，两头的 - 是它自己。空字符串得到空的 *out，表示不限。
inline Status parseCharset(const std::string& charset, std::vector<CharRange>* out) {
    out->clear();
    std::vector<std::string> chars;
    if (!splitUtf8(charset, &chars)) return paramError("charset", "is not valid UTF-8");
    for (std::size_t i = 0; i < chars.size(); ++i) {
        if (i + 2 < chars.size() && chars[i + 1] == "-") {
            if (chars[i + 2] < chars[i]) {
                return paramError("charset", "has the range " + chars[i] + "-" + chars[i + 2] +
                                                 ", which is backwards");
            }
            out->push_back({chars[i], chars[i + 2]});
            i += 2;
        } else {
            out->push_back({chars[i], chars[i]});
        }
    }
    return Status::Ok();
}

inline bool inCharset(const std::vector<CharRange>& ranges, const std::string& c) {
    return ranges.empty() || std::any_of(ranges.begin(), ranges.end(),
                                         [&](const CharRange& r) { return r.contains(c); });
}

}  // namespace oi
