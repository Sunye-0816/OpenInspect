// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "netpbm.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

namespace oi {
namespace cli {
namespace {

bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
bool isDigit(char c) { return c >= '0' && c <= '9'; }

// 跳过空白和 # 注释，读一个不大于 10 亿的十进制整数。
bool readInt(const std::string& data, std::size_t* pos, int* out) {
    std::size_t p = *pos;
    for (;;) {
        while (p < data.size() && isSpace(data[p])) ++p;
        if (p >= data.size() || data[p] != '#') break;
        while (p < data.size() && data[p] != '\n') ++p;
    }
    if (p >= data.size() || !isDigit(data[p])) return false;
    long long value = 0;
    while (p < data.size() && isDigit(data[p])) {
        value = value * 10 + (data[p] - '0');
        if (value > 1000000000LL) return false;
        ++p;
    }
    *pos = p;
    *out = static_cast<int>(value);
    return true;
}

}  // namespace

Status readNetpbm(const std::string& utf8_path, Image* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "readNetpbm: out is null"};
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!file) return {StatusCode::kNotFound, "cannot open image file: " + utf8_path};
    const std::string data((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    const char kind = data.size() >= 2 && data[0] == 'P' ? data[1] : '\0';
    if (kind != '2' && kind != '3' && kind != '5' && kind != '6') {
        return {StatusCode::kInvalidArgument,
                utf8_path + ": not a PGM/PPM file (expected P2, P3, P5 or P6)"};
    }
    const bool ascii = kind == '2' || kind == '3';
    const int channels = (kind == '3' || kind == '6') ? 3 : 1;
    std::size_t pos = 2;
    int width = 0;
    int height = 0;
    int maxval = 0;
    if (!readInt(data, &pos, &width) || !readInt(data, &pos, &height) ||
        !readInt(data, &pos, &maxval) || width <= 0 || height <= 0 || maxval <= 0) {
        return {StatusCode::kInvalidArgument, utf8_path + ": bad PGM/PPM header"};
    }
    if (maxval > 255) {
        return {StatusCode::kInvalidArgument,
                utf8_path + ": only 8-bit PGM/PPM is supported (build with OpenCV for more)"};
    }
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                              static_cast<std::size_t>(channels);
    if (count > 400000000u) return {StatusCode::kInvalidArgument, utf8_path + ": image too large"};

    std::vector<std::uint8_t> samples(count);
    if (ascii) {
        for (std::size_t i = 0; i < count; ++i) {
            int v = 0;
            if (!readInt(data, &pos, &v) || v > maxval) {
                return {StatusCode::kInvalidArgument, utf8_path + ": bad pixel data"};
            }
            samples[i] = static_cast<std::uint8_t>(v);
        }
    } else {
        // 头部最后一个数字后面恰好有一个空白字符，然后是像素数据。
        if (pos >= data.size() || !isSpace(data[pos])) {
            return {StatusCode::kInvalidArgument, utf8_path + ": bad PGM/PPM header"};
        }
        ++pos;
        if (data.size() - pos < count) {
            return {StatusCode::kInvalidArgument, utf8_path + ": truncated pixel data"};
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto v = static_cast<std::uint8_t>(data[pos + i]);
            if (v > maxval) return {StatusCode::kInvalidArgument, utf8_path + ": bad pixel data"};
            samples[i] = v;
        }
    }
    if (maxval != 255) {  // 按比例换算到 0~255（四舍五入）
        for (auto& v : samples) v = static_cast<std::uint8_t>((v * 255 + maxval / 2) / maxval);
    }

    Image img = Image::allocate(width, height, channels, PixelDepth::kU8);
    for (int y = 0; y < height; ++y) {
        std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        const std::uint8_t* src = samples.data() + static_cast<std::size_t>(y) *
                                                       static_cast<std::size_t>(width) *
                                                       static_cast<std::size_t>(channels);
        for (int x = 0; x < width; ++x) {
            if (channels == 1) {
                row[x] = src[x];
            } else {  // 文件里是 RGB，转成 BGR
                row[3 * x + 0] = src[3 * x + 2];
                row[3 * x + 1] = src[3 * x + 1];
                row[3 * x + 2] = src[3 * x + 0];
            }
        }
    }
    *out = std::move(img);
    return Status::Ok();
}

}  // namespace cli
}  // namespace oi
