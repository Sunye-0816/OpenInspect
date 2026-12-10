// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 存图（工位文件的 save_images，同 oi_cli live）：带 OpenCV 编译时写 PNG（16 位图写成 16 位 PNG），
// 不带 OpenCV 时不能存图。
#pragma once

#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace station {

// 这个版本能不能存图（编译时带没带 OpenCV）。
bool canSaveImages();

// 按 UTF-8 路径写图片文件，格式按扩展名。不能存图时返回 kUnavailable。
Status saveImageFile(const std::string& utf8_path, const Image& image);

}  // namespace station
}  // namespace oi
