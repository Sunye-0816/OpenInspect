// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从 ZIP 文件（Python 的 wheel 也是 ZIP）里取文件，用来装显卡加速的运行库（docs/api/service-api.md
// 3.25）。只支持存储和 deflate 两种，不支持加密、分卷和 ZIP64。先核对过整个文件的 SHA-256
// 再交给它； 即使内容不对，也只会返回错误，不会读写到缓冲区外面。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {
namespace station {

struct ZipEntry {
    std::string name;  // 带目录，分隔符是 /
    std::uint64_t size = 0;
    std::uint64_t compressed_size = 0;
    std::uint64_t header_offset = 0;
    std::uint32_t crc32 = 0;
    std::uint16_t method = 0;
};

// 列出里面的文件，不包括目录。不是 ZIP、格式不对时返回 kInvalidArgument。
Status listZip(const std::string& utf8_path, std::vector<ZipEntry>* out);

// 解出一个文件，一段一段地交给 write；大小和校验值不对返回 kInvalidArgument，write 出错时返回它的
// 错误。这两种情况下已经交出去的内容都不能用。
Status extractZipEntry(const std::string& utf8_path, const ZipEntry& entry,
                       const std::function<Status(const char* data, std::size_t size)>& write);

}  // namespace station
}  // namespace oi
