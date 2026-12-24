// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// SHA-256（FIPS
// 180-4）：核对用户传上来的运行库是不是官方的那个文件（docs/api/service-api.md 3.25）。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

class Sha256 {
public:
    void update(const void* data, std::size_t size);
    // 64 个小写十六进制字符。之后不能再用。
    std::string finish();

private:
    void block(const std::uint8_t* p);

    std::array<std::uint32_t, 8> state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<std::uint8_t, 64> pending_{};
    std::uint64_t size_ = 0;
};

// 按 UTF-8 路径算一个文件的。文件不在返回 kNotFound，读不了返回 kInternal。
Status fileSha256(const std::string& utf8_path, std::string* out);

}  // namespace station
}  // namespace oi
