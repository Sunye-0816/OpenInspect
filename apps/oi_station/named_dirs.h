// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个目录下按名字放的子目录：模型库的模型、训练的数据集。新建和删除都靠改名，所以别的程序看到的
// 都是完整的子目录；做到一半断电留下的以 . 开头，下次启动时清掉。
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include "oi/status.h"

namespace oi {
namespace station {

// 做到一半的东西的名字都这样开头。
constexpr char kTemporaryPrefix[] = ".tmp-";

// 文件的修改时间换成系统时钟的时间。
std::chrono::system_clock::time_point toSystemTime(std::filesystem::file_time_type t);

// root 下已经有这个名字的子目录（不分 ASCII 大小写，别的文字按文件系统的规则）。
bool nameTaken(const std::filesystem::path& root, const std::string& name);

// root 下名字完全一样的子目录。和目录里实际有的名字比，不拿 name 拼路径：".."、带分隔符的、以 .
// 开头的都找不到。
bool findNamedDir(const std::filesystem::path& root, const std::string& name,
                  std::filesystem::path* out);

// root 下的一个临时目录名，以 . 开头，不和已有的重。
std::filesystem::path temporaryDir(const std::filesystem::path& root);

// 改名，to 是已经有的文件时换掉它。Windows 上有人开着 from 或者 to 时（杀毒软件看一眼刚写好的文件，
// 别的请求正在读要换掉的文件）报没有权限，过一会儿就好，所以多试几次，最多约 2 秒。
void renameWithRetry(const std::filesystem::path& from, const std::filesystem::path& to,
                     std::error_code& ec);

// 删掉 root 下的子目录 name：先改名再删，文件正开着时 Windows 不让改名，这时返回
// kFailedPrecondition， 一个文件都没动。本来就不在时返回成功，*removed 为 false。
Status removeNamedDir(const std::filesystem::path& root, const std::string& name, bool* removed);

// 清掉 root 下做到一半的（名字以 kTemporaryPrefix 开头的）。服务启动时调用。
void removeTemporaryDirs(const std::filesystem::path& root);

}  // namespace station
}  // namespace oi
