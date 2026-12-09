// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli 公共的图片读取和扩展名判断：run 与 bench 共用，避免重复代码。
#pragma once

#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace cli {

// 按 UTF-8 路径读取图片：带 OpenCV 编译时用 oi::readImageFile，否则读 PGM/PPM。
Status readImage(const std::string& utf8_path, Image* out);

// 按 UTF-8 路径写出图片（如 .png，U16 写成 16 位 PNG）：需要带 OpenCV 编译。
Status writeImage(const std::string& utf8_path, const Image& image);

// 判断文件扩展名（含前导点，例如 ".png"、".PGM"，不分大小写）是否是当前构建支持的图片格式：
// 不带 OpenCV 时为 .pgm/.ppm；带 OpenCV 时再加 .png/.jpg/.jpeg/.bmp（vcpkg 未启用 TIFF）。
bool isSupportedImageExtension(const std::string& ext);

}  // namespace cli
}  // namespace oi
