// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 操作系统的密码学随机数（盐、令牌用）。和平台有关的代码只在这一处：Windows 用 BCryptGenRandom，
// macOS 用 arc4random_buf，Linux 用 getrandom。
#pragma once

#include <cstddef>
#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

// 往 out 里写 size 个随机字节。系统调用失败时返回 kInternal（实际上几乎不会发生）。
Status secureRandomBytes(void* out, std::size_t size);

// size 个随机字节写成十六进制（2 × size 个字符），做猜不到的编号用。
Status secureRandomHex(std::size_t size, std::string* out);

}  // namespace station
}  // namespace oi
