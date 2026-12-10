// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 写配置文件和备份：内容真正写到磁盘上（POSIX 的 fsync、Windows 的 _commit）以后才返回。“先写临时
// 文件再改名替换”要靠它：改名的时候新内容已经落盘，断电以后看到的要么是旧文件、要么是完整的新文件。
// 和 secure_random.cpp 一样直接调系统接口（核心的 oi/platform.h 没有这个功能）。
#pragma once

#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

// 按 UTF-8 路径新建或清空后写入 bytes，写到磁盘上再返回。出错时返回 kInternal，文件可能只写了一半。
Status writeFileDurably(const std::string& utf8_path, const std::string& bytes);

// 先写同目录的临时文件（writeFileDurably），再改名替换 utf8_path（3.4 第 5 步）。出错时原来的文件
// 不变，临时文件删掉。
Status replaceFileDurably(const std::string& utf8_path, const std::string& bytes);

}  // namespace station
}  // namespace oi
