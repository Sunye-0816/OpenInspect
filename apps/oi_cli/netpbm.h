// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读取 PGM / PPM（Netpbm）图片。不带 OpenCV 编译时，oi_cli 用它读图。
#pragma once

#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace cli {

// 支持 P2、P5（灰度）和 P3、P6（彩色，转成与 OpenCV 相同的 BGR 顺序），结果是 U8 图。
// 只支持 8 位图（maxval 不超过 255）；maxval 不是 255 时按比例换算到 0~255。路径是 UTF-8。
Status readNetpbm(const std::string& utf8_path, Image* out);

}  // namespace cli
}  // namespace oi
