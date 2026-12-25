// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 图像的二进制格式（docs/api/service-api.md 第 5 节）：WebSocket 的预览图和 HTTP 的整张缩小图、
// 原图局部共用。也在这里做预览图的缩小和换 8 位、原图局部的裁剪。
#pragma once

#include <cstdint>
#include <string>

#include "api_json.h"
#include "oi/types.h"

namespace oi {
namespace station {

// 拼成一条消息：魔数 "OIIM"，uint32（小端）头 JSON 的字节数 N，头 JSON（末尾补空格，
// 使 8 + N 是 8 的倍数），然后是紧排的像素（每行 width × channels × 样本字节数，
// 行和行之间没有填充）。头 JSON 的字段由调用方给全。像素按本机字节序写，
// 支持的平台（x86-64、ARM64）都是小端。
std::string encodeImageMessage(const Json& header, const Image& pixels);

// 头 JSON：type（"preview"、"image"、"region"）、station、seq、frame_id、x、y，pixels 的 width、
// height、channels、depth，原图 source 的 source_width、source_height。
Json imageMessageHeader(const std::string& type, const std::string& station, std::uint64_t seq,
                        std::uint64_t frame_id, int x, int y, const Image& pixels,
                        const Image& source);

// 样图（3.12）的头：同 imageMessageHeader，只是没有 station、seq、frame_id，换成样图编号 sample。
Json sampleMessageHeader(const std::string& type, std::uint64_t sample, int x, int y,
                         const Image& pixels, const Image& source);

// 调曝光（3.31）拍的图的头：同 imageMessageHeader，只是没有 seq、frame_id。input 是几台相机的工位里
// 哪台相机，一台的为空、不写。tune 是曝光、增益和亮度。
Json tuneMessageHeader(const std::string& station, const std::string& input, const Json& tune,
                       const Image& pixels, const Image& source);

// 预览图和整张缩小图：取最小的整数 k，使 max(宽, 高) / k 向上取整后不超过 max_side；
// 每 k × k 个像素取平均（右边、下边不满 k 的按实际个数平均），再换成 8 位：U8 四舍五入；
// U16 先四舍五入再右移 8 位；F32 把 0~1 映射到 0~255，超出的截断，NaN 当 0。
// 4 通道的丢掉 A。返回 1 或 3 通道的 U8 图。原图为空、max_side 小于 1、
// 通道数不是 1、3、4 时返回空图。
Image downscaleTo8Bit(const Image& source, int max_side);

// 原图从 (x, y) 起宽 w、高 h 的一块：超出原图的部分裁掉，不缩小、不换位深。
// *out 和原图共享缓冲区，行距同原图；*out_x、*out_y 是裁剪以后左上角的位置。
// w、h 小于 1，或者这一块完全在图外时返回 false。
bool cropImage(const Image& source, int x, int y, int w, int h, Image* out, int* out_x, int* out_y);

}  // namespace station
}  // namespace oi
