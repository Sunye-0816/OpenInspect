// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// UTF-8 的解码和检查：账号名、密码、界面静态文件的路径都要求是合法的 UTF-8。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace station {

// 把 UTF-8 解成 Unicode 码位。截断、多余的续字节、过长的编码、代理区和超出 U+10FFFF 都算不合法。
bool decodeUtf8(const std::string& s, std::vector<char32_t>* out);

// s 是不是合法的 UTF-8（规则同 decodeUtf8）。
bool isValidUtf8(const std::string& s);

}  // namespace station
}  // namespace oi
