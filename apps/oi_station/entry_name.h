// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型、数据集的名字（docs/api/service-api.md 3.17）：就是磁盘上的目录名，所以要在 Windows、macOS、
// Linux 上都能当目录名，也不能指到别的目录去。
#pragma once

#include <string>

namespace oi {
namespace station {

// 名字合不合规则：合法的 UTF-8，1~64 个字符、最多 200 字节；没有控制字符和 \ / : * ? " < > |；不以
// . 或空格开头、结尾；不是 Windows 的保留名（CON、NUL、COM1 等，带扩展名也不行）。
bool isValidEntryName(const std::string& name);

// 比较重名用：ASCII 字母不分大小写。别的文字的大小写由文件系统自己管（Windows、macOS 上不分）。
std::string foldEntryName(const std::string& name);

}  // namespace station
}  // namespace oi
