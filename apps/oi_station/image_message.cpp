// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "image_message.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "output_json.h"

namespace oi {
namespace station {
namespace {

// 先沿行连续累加各列，避免逐像素整除。横向合并时跳过 alpha，末块按实际像素数换算。
template <typename Sample, typename Sum, typename Column, typename Finish>
void downscaleRows(const Image& src, int k, Image* out, Finish finish) {
    const std::size_t in_c = static_cast<std::size_t>(src.channels);
    const std::size_t out_c = static_cast<std::size_t>(out->channels);
    std::vector<Column> columns(static_cast<std::size_t>(src.width) * in_c);
    for (int oy = 0; oy < out->height; ++oy) {
        std::fill(columns.begin(), columns.end(), Column{});
        const int y0 = oy * k;
        const int y1 = y0 + std::min(src.height - y0, k);
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* row = src.data.get() + static_cast<std::size_t>(y) * src.stride;
            for (std::size_t i = 0; i < columns.size(); ++i) {
                Sample value;
                std::memcpy(&value, row + i * sizeof(Sample), sizeof(Sample));
                columns[i] += static_cast<Column>(value);
            }
        }
        std::uint8_t* dst_row = out->data.get() + static_cast<std::size_t>(oy) * out->stride;
        for (int ox = 0; ox < out->width; ++ox) {
            const int block_w = std::min(src.width - ox * k, k);
            const Sum count = static_cast<Sum>(block_w) * static_cast<Sum>(y1 - y0);
            for (std::size_t c = 0; c < out_c; ++c) {
                const std::size_t i = static_cast<std::size_t>(ox) * out_c + c;
                Sum sum{};
                const auto* begin = columns.data() + static_cast<std::size_t>(ox * k) * in_c + c;
                for (int x = 0; x < block_w; ++x) sum += begin[static_cast<std::size_t>(x) * in_c];
                dst_row[i] = finish(sum, count);
            }
        }
    }
}

std::uint8_t roundedMean(std::uint64_t sum, std::uint64_t count) {
    return static_cast<std::uint8_t>((sum + count / 2) / count);
}

std::uint8_t roundedMean16(std::uint64_t sum, std::uint64_t count) {
    return static_cast<std::uint8_t>(((sum + count / 2) / count) >> 8);
}

std::uint8_t unitToByte(double sum, double count) {
    const double v = sum / count * 255.0;
    if (!(v > 0.0)) return 0;  // 也挡住 NaN
    if (v >= 255.0) return 255;
    return static_cast<std::uint8_t>(v + 0.5);
}

// 头里位置和尺寸的字段：x、y，这块像素的 width、height、channels、depth，原图的宽和高。
void addPlacement(Json* j, int x, int y, const Image& pixels, const Image& source) {
    (*j)["x"] = x;
    (*j)["y"] = y;
    (*j)["width"] = pixels.width;
    (*j)["height"] = pixels.height;
    (*j)["channels"] = pixels.channels;
    (*j)["depth"] = depthName(pixels.depth);
    (*j)["source_width"] = source.width;
    (*j)["source_height"] = source.height;
}

}  // namespace

std::string encodeImageMessage(const Json& header, const Image& pixels) {
    std::string head = dumpJson(header);
    head.append((8 - (8 + head.size()) % 8) % 8, ' ');
    const std::size_t rows = pixels.empty() ? 0 : static_cast<std::size_t>(pixels.height);
    const std::size_t row_bytes = pixels.empty() ? 0
                                                 : static_cast<std::size_t>(pixels.width) *
                                                       static_cast<std::size_t>(pixels.channels) *
                                                       Image::bytesPerSample(pixels.depth);
    std::string msg;
    msg.reserve(8 + head.size() + rows * row_bytes);
    msg.append("OIIM", 4);
    const std::uint32_t n = static_cast<std::uint32_t>(head.size());
    for (int i = 0; i < 4; ++i) msg.push_back(static_cast<char>((n >> (8 * i)) & 0xFFu));
    msg += head;
    for (std::size_t y = 0; y < rows; ++y) {
        msg.append(reinterpret_cast<const char*>(pixels.data.get() + y * pixels.stride), row_bytes);
    }
    return msg;
}

Json imageMessageHeader(const std::string& type, const std::string& station, std::uint64_t seq,
                        std::uint64_t frame_id, int x, int y, const Image& pixels,
                        const Image& source) {
    Json j;
    j["type"] = type;
    j["station"] = station;
    j["seq"] = seq;
    j["frame_id"] = frame_id;
    addPlacement(&j, x, y, pixels, source);
    return j;
}

Json sampleMessageHeader(const std::string& type, std::uint64_t sample, int x, int y,
                         const Image& pixels, const Image& source) {
    Json j;
    j["type"] = type;
    j["sample"] = sample;
    addPlacement(&j, x, y, pixels, source);
    return j;
}

Json tuneMessageHeader(const std::string& station, const std::string& input, const Json& tune,
                       const Image& pixels, const Image& source) {
    Json j;
    j["type"] = "image";
    j["station"] = station;
    if (!input.empty()) j["input"] = input;
    j["tune"] = tune;
    addPlacement(&j, 0, 0, pixels, source);
    return j;
}

Image downscaleTo8Bit(const Image& source, int max_side) {
    if (source.empty() || max_side < 1) return Image{};
    if (source.channels != 1 && source.channels != 3 && source.channels != 4) return Image{};
    const int longest = std::max(source.width, source.height);
    const int k = std::max(1, longest / max_side + (longest % max_side != 0 ? 1 : 0));
    const int out_w = source.width / k + (source.width % k != 0 ? 1 : 0);
    const int out_h = source.height / k + (source.height % k != 0 ? 1 : 0);
    Image out =
        Image::allocate(out_w, out_h, source.channels == 4 ? 3 : source.channels, PixelDepth::kU8);
    switch (source.depth) {
        case PixelDepth::kU8:
            // 每列最多累加 UINT32_MAX / 单个样本上限 行。
            if (std::min(k, source.height) <= 16843009)
                downscaleRows<std::uint8_t, std::uint64_t, std::uint32_t>(source, k, &out,
                                                                          roundedMean);
            else
                downscaleRows<std::uint8_t, std::uint64_t, std::uint64_t>(source, k, &out,
                                                                          roundedMean);
            break;
        case PixelDepth::kU16:
            // 每列最多累加 UINT32_MAX / 单个样本上限 行。
            if (std::min(k, source.height) <= 65537)
                downscaleRows<std::uint16_t, std::uint64_t, std::uint32_t>(source, k, &out,
                                                                           roundedMean16);
            else
                downscaleRows<std::uint16_t, std::uint64_t, std::uint64_t>(source, k, &out,
                                                                           roundedMean16);
            break;
        case PixelDepth::kF32:
            downscaleRows<float, double, double>(source, k, &out, unitToByte);
            break;
    }
    return out;
}

bool cropImage(const Image& source, int x, int y, int w, int h, Image* out, int* out_x,
               int* out_y) {
    if (source.empty() || w < 1 || h < 1) return false;
    // 用 64 位算，x + w 这类加法不会溢出。
    const std::int64_t x0 = std::max<std::int64_t>(x, 0);
    const std::int64_t y0 = std::max<std::int64_t>(y, 0);
    const std::int64_t x1 = std::min<std::int64_t>(static_cast<std::int64_t>(x) + w, source.width);
    const std::int64_t y1 = std::min<std::int64_t>(static_cast<std::int64_t>(y) + h, source.height);
    if (x0 >= x1 || y0 >= y1) return false;
    const std::size_t offset = static_cast<std::size_t>(y0) * source.stride +
                               static_cast<std::size_t>(x0) *
                                   static_cast<std::size_t>(source.channels) *
                                   Image::bytesPerSample(source.depth);
    Image view = source;
    view.data = std::shared_ptr<std::uint8_t[]>(source.data, source.data.get() + offset);
    view.width = static_cast<int>(x1 - x0);
    view.height = static_cast<int>(y1 - y0);
    *out = std::move(view);
    *out_x = static_cast<int>(x0);
    *out_y = static_cast<int>(y0);
    return true;
}

}  // namespace station
}  // namespace oi
