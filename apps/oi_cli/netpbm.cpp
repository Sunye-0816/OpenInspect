// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "netpbm.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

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

Status readNetpbmHeader(const std::string& data, const std::string& what, NetpbmHeader* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "readNetpbmHeader: out is null"};
    const char kind = data.size() >= 2 && data[0] == 'P' ? data[1] : '\0';
    if (kind != '2' && kind != '3' && kind != '5' && kind != '6') {
        return {StatusCode::kInvalidArgument,
                what + ": not a PGM/PPM file (expected P2, P3, P5 or P6)"};
    }
    NetpbmHeader h;
    h.ascii = kind == '2' || kind == '3';
    h.channels = (kind == '3' || kind == '6') ? 3 : 1;
    std::size_t pos = 2;
    if (!readInt(data, &pos, &h.width) || !readInt(data, &pos, &h.height) ||
        !readInt(data, &pos, &h.maxval) || h.width <= 0 || h.height <= 0 || h.maxval <= 0 ||
        h.maxval > 65535) {
        return {StatusCode::kInvalidArgument, what + ": bad PGM/PPM header"};
    }
    if (!h.ascii) {
        // 头部最后一个数字后面恰好有一个空白字符，然后是像素数据。
        if (pos >= data.size() || !isSpace(data[pos])) {
            return {StatusCode::kInvalidArgument, what + ": bad PGM/PPM header"};
        }
        ++pos;
    }
    h.data_offset = pos;
    *out = h;
    return Status::Ok();
}

Status decodeNetpbm(const std::string& data, const std::string& what, Image* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "decodeNetpbm: out is null"};
    NetpbmHeader h;
    const Status st = readNetpbmHeader(data, what, &h);
    if (!st.ok()) return st;
    const bool wide = h.maxval > 255;  // 16 位：值原样保留
    const std::size_t count = static_cast<std::size_t>(h.width) *
                              static_cast<std::size_t>(h.height) *
                              static_cast<std::size_t>(h.channels);
    if (count > 400000000u) return {StatusCode::kInvalidArgument, what + ": image too large"};
    std::size_t pos = h.data_offset;
    if (!h.ascii && data.size() - pos < count * (wide ? 2 : 1)) {
        return {StatusCode::kInvalidArgument, what + ": truncated pixel data"};
    }

    Image img =
        Image::allocate(h.width, h.height, h.channels, wide ? PixelDepth::kU16 : PixelDepth::kU8);
    for (int y = 0; y < h.height; ++y) {
        std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        for (int x = 0; x < h.width; ++x) {
            for (int c = 0; c < h.channels; ++c) {
                int v = 0;
                if (h.ascii) {
                    if (!readInt(data, &pos, &v)) v = -1;
                } else if (wide) {
                    v = (static_cast<std::uint8_t>(data[pos]) << 8) |
                        static_cast<std::uint8_t>(data[pos + 1]);
                    pos += 2;
                } else {
                    v = static_cast<std::uint8_t>(data[pos]);
                    ++pos;
                }
                if (v < 0 || v > h.maxval) {
                    return {StatusCode::kInvalidArgument, what + ": bad pixel data"};
                }
                // 文件里是 RGB，转成 BGR。
                const std::size_t i =
                    static_cast<std::size_t>(x) * static_cast<std::size_t>(h.channels) +
                    static_cast<std::size_t>(h.channels == 3 ? 2 - c : 0);
                if (wide) {
                    reinterpret_cast<std::uint16_t*>(row)[i] = static_cast<std::uint16_t>(v);
                } else if (h.maxval == 255) {
                    row[i] = static_cast<std::uint8_t>(v);
                } else {  // 按比例换算到 0~255（四舍五入）
                    row[i] = static_cast<std::uint8_t>((v * 255 + h.maxval / 2) / h.maxval);
                }
            }
        }
    }
    *out = std::move(img);
    return Status::Ok();
}

Status readNetpbm(const std::string& utf8_path, Image* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "readNetpbm: out is null"};
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!file) return {StatusCode::kNotFound, "cannot open image file: " + utf8_path};
    const std::string data((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    return decodeNetpbm(data, utf8_path, out);
}

}  // namespace cli
}  // namespace oi
