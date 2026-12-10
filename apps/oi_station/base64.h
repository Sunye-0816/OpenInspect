// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 不补 '=' 的 base64（RFC 4648）：账号文件里的盐和哈希用标准字母表（第 4 节），令牌用网址安全的
// 字母表（第 5 节）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace oi {
namespace station {

enum class Base64Alphabet {
    kStandard,  // A-Z a-z 0-9 + /
    kUrl,       // A-Z a-z 0-9 - _
};

std::string encodeBase64(const std::uint8_t* data, std::size_t size, Base64Alphabet alphabet);

// 只接受不补 '=' 的写法；有字母表以外的字符、长度不对、或者最后一个字符里多出来的位不是 0 时
// 返回 false（同一串字节只有一种写法）。
bool decodeBase64(const std::string& text, Base64Alphabet alphabet, std::vector<std::uint8_t>* out);

}  // namespace station
}  // namespace oi
