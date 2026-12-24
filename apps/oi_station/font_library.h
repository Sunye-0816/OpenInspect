// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模库（docs/api/service-api.md 3.28）：工位文件旁边 fonts/ 目录里的字模文件，一个文件一种字体，
// 文件名是 <名>.json。每次都现看磁盘，直接拷进去的也认。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "config_files.h"

namespace oi {
namespace station {

struct FontInfo {
    std::string name;
    std::string path;      // 显示用的绝对路径，见 displayPath()
    std::string revision;  // 内容的版本号；文件读不了时为空
    std::size_t glyphs = 0;
    std::vector<std::string> chars;  // 教过哪些字，不重复，按码位排
    std::string problem;             // 读不了、不合格式的原因，平时为空
    std::uint64_t size_bytes = 0;
    std::chrono::system_clock::time_point time;
};

class FontLibrary {
public:
    // dir 是 fonts/ 目录（UTF-8 路径），不用先建好。
    explicit FontLibrary(std::string dir);

    // 全部字模文件，按修改时间从新到旧。
    std::vector<FontInfo> list() const;

    // 名字完全一样的字模文件，不在时返回 false。file 不为空时给出原文，读不了时是空的。
    bool find(const std::string& name, FontInfo* out, ConfigText* file = nullptr) const;

    // 已经有这个名字的（不分 ASCII 大小写，别的文字按文件系统的规则）。
    bool taken(const std::string& name) const;

    // 这个名字的文件放在哪。name 要先用 isValidEntryName() 检查过。
    std::string pathOf(const std::string& name) const;

private:
    const std::string dir_;
};

}  // namespace station
}  // namespace oi
