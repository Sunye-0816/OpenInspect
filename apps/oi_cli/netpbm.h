// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读取 PGM / PPM（Netpbm）图片。不带 OpenCV 编译时，oi_cli 用它读图；oi_station 用它解码上传的
// PGM / PPM 样图（带不带 OpenCV 都用它，结果一样）。
#pragma once

#include <cstddef>
#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace cli {

// PGM / PPM 的头。
struct NetpbmHeader {
    int width = 0;
    int height = 0;
    int channels = 1;  // P2、P5 为 1，P3、P6 为 3
    int maxval = 0;    // 1~65535；超过 255 是 16 位图
    bool ascii = false;
    // 二进制：像素数据开始的位置；文本：头最后一个数字后面的位置。
    std::size_t data_offset = 0;
};

// 读 data 开头的 PGM / PPM 头（P2、P3、P5、P6）。不是 PGM / PPM、头不对时返回
// kInvalidArgument，信息以 what（例如文件路径）开头。
Status readNetpbmHeader(const std::string& data, const std::string& what, NetpbmHeader* out);

// 解码内存里的 PGM / PPM：P2、P5（灰度）和 P3、P6（彩色，转成与 OpenCV 相同的 BGR 顺序）。
// maxval 不超过 255 时是 U8 图，maxval 不是 255 时按比例换算到 0~255；maxval 超过 255 时是
// U16 图，值原样保留（二进制的每个值两个字节，高位在前）。错误信息以 what 开头。
Status decodeNetpbm(const std::string& data, const std::string& what, Image* out);

// 读文件再 decodeNetpbm。路径是 UTF-8。
Status readNetpbm(const std::string& utf8_path, Image* out);

}  // namespace cli
}  // namespace oi
