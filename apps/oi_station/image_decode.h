// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 上传的样图（docs/api/service-api.md 3.12）：按文件内容认格式，解码成 oi::Image。
// 带 OpenCV 编译时认 PNG、JPEG、BMP、PGM、PPM，不带时只认 PGM、PPM。PGM、PPM 都用 oi_cli 的代码
// 解码（apps/oi_cli/netpbm.h），带不带 OpenCV 结果一样。8 位、16 位原样保留；彩色图是 B、G、R
// 三通道，透明通道丢掉，带透明通道的灰度 PNG 变成灰度。EXIF 里的方向不管，按文件里的像素排列。
#pragma once

#include <cstddef>
#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace station {

enum class ImageFormat { kPng, kJpeg, kBmp, kPgm, kPpm };

// "PNG"、"JPEG"、"BMP"、"PGM"、"PPM"。
const char* imageFormatName(ImageFormat format);

// 从文件头看出来的信息。
struct ImageFileInfo {
    ImageFormat format = ImageFormat::kPng;
    int width = 0;
    int height = 0;
    // 解码时最多有几个通道（带透明通道的算 4 个）、每个样本几个字节：先算出解码要多大内存。
    int decoded_channels = 1;
    int sample_bytes = 1;
    bool gray = false;  // 灰度图（带透明通道的灰度 PNG 也算），解码以后留 1 个通道
};

// 只看文件头。认不出来、头不对时返回 false。
bool sniffImageFile(const std::string& bytes, ImageFileInfo* info);

// 解码。
// - 认不出来、文件坏了、这个版本不认这种格式：kInvalidArgument，*reason 为 "bad_image"。
// - 按文件头算出来解码要超过 max_bytes 字节：kInvalidArgument，*reason 为 "image_too_large"，
//   不解码。
// 成功时 *reason 为空。
Status decodeImageFile(const std::string& bytes, std::size_t max_bytes, Image* out,
                       std::string* reason);

}  // namespace station
}  // namespace oi
