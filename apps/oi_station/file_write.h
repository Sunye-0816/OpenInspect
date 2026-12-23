// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 写配置文件和备份：内容真正写到磁盘上（POSIX 的 fsync、Windows 的 _commit）以后才返回。“先写临时
// 文件再改名替换”要靠它：改名的时候新内容已经落盘，断电以后看到的要么是旧文件、要么是完整的新文件。
// 和 secure_random.cpp 一样直接调系统接口（核心的 oi/platform.h 没有这个功能）。
#pragma once

#include <cstddef>
#include <cstdio>
#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

// 一段一段地写一个新文件（收大文件用）：open，几次 write，最后 finish 写到磁盘上再关上。没有 finish
// 就析构时只关上，文件留着，由调用方删。
class FileWriter {
public:
    FileWriter() = default;
    ~FileWriter();

    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    // 按 UTF-8 路径新建或清空。打不开、写不进、落不了盘时返回 kInternal。
    Status open(const std::string& utf8_path);
    Status write(const char* data, std::size_t size);
    // sync 为 false 时只关上，由系统自己找时候落盘：一次写很多小文件（数据集的图）时快得多。
    Status finish(bool sync = true);
    // 不要了：只关上。
    void close();

private:
    std::FILE* file_ = nullptr;
    std::string path_;
};

// 按 UTF-8 路径新建或清空后写入 bytes，写到磁盘上再返回。出错时返回 kInternal，文件可能只写了一半。
Status writeFileDurably(const std::string& utf8_path, const std::string& bytes);

// 新文件谁能读写：kInherit 同所在的目录；kPrivate 只有系统、管理员和运行服务的账号（里面有口令）。
enum class FileAccess { kInherit, kPrivate };

// 新建一个空的 kPrivate 文件，已经有了就出错（kInternal）。之后用 writeFileDurably 写，权限不变。
Status createPrivateFile(const std::string& utf8_path);

// 先写同目录的临时文件（writeFileDurably），再改名替换 utf8_path（3.4 第 5 步）。出错时原来的文件
// 不变，临时文件删掉。
Status replaceFileDurably(const std::string& utf8_path, const std::string& bytes,
                          FileAccess access = FileAccess::kInherit);

}  // namespace station
}  // namespace oi
