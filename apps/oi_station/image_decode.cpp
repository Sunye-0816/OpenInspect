// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "image_decode.h"

#include <climits>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "netpbm.h"

#if defined(OI_STATION_WITH_OPENCV)
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#endif

namespace oi {
namespace station {
namespace {

std::uint32_t byteAt(const std::string& b, std::size_t pos) {
    return static_cast<std::uint8_t>(b[pos]);
}
std::uint32_t be16(const std::string& b, std::size_t pos) {
    return (byteAt(b, pos) << 8) | byteAt(b, pos + 1);
}
std::uint32_t be32(const std::string& b, std::size_t pos) {
    return (be16(b, pos) << 16) | be16(b, pos + 2);
}
std::uint32_t le16(const std::string& b, std::size_t pos) {
    return byteAt(b, pos) | (byteAt(b, pos + 1) << 8);
}
std::int64_t le32Signed(const std::string& b, std::size_t pos) {
    const std::int64_t v = le16(b, pos) | (static_cast<std::int64_t>(le16(b, pos + 2)) << 16);
    return v >= 0x80000000LL ? v - 0x100000000LL : v;
}

bool validSize(std::int64_t width, std::int64_t height) {
    return width > 0 && height > 0 && width <= INT_MAX && height <= INT_MAX;
}

// PNG：8 字节签名，第一个块是 IHDR（宽、高、位深、颜色类型）。
bool sniffPng(const std::string& b, ImageFileInfo* info) {
    if (b.size() < 33 || b.compare(0, 8, "\x89PNG\r\n\x1a\n") != 0 ||
        b.compare(12, 4, "IHDR") != 0) {
        return false;
    }
    const std::int64_t width = be32(b, 16);
    const std::int64_t height = be32(b, 20);
    const std::uint32_t bit_depth = byteAt(b, 24);
    const std::uint32_t color_type = byteAt(b, 25);
    if (!validSize(width, height)) return false;
    if (bit_depth != 1 && bit_depth != 2 && bit_depth != 4 && bit_depth != 8 && bit_depth != 16) {
        return false;
    }
    // 图像数据之前有没有 tRNS 块：彩色、调色板的图有它时，OpenCV 解出 4 个通道。
    bool trns = false;
    std::size_t pos = 8;
    while (pos + 8 <= b.size()) {
        const std::uint32_t length = be32(b, pos);
        if (b.compare(pos + 4, 4, "tRNS") == 0) {
            trns = true;
            break;
        }
        if (b.compare(pos + 4, 4, "IDAT") == 0 || length > b.size()) break;
        pos += 12 + static_cast<std::size_t>(length);
    }
    info->format = ImageFormat::kPng;
    info->width = static_cast<int>(width);
    info->height = static_cast<int>(height);
    info->sample_bytes = bit_depth == 16 ? 2 : 1;
    info->gray = color_type == 0 || color_type == 4;
    switch (color_type) {
        case 0:  // 灰度
            info->decoded_channels = 1;
            return true;
        case 2:  // 彩色
        case 3:  // 调色板
            info->decoded_channels = trns ? 4 : 3;
            return true;
        case 4:  // 灰度加透明，OpenCV 解成 B、G、R、A
        case 6:  // 彩色加透明
            info->decoded_channels = 4;
            return true;
        default:
            return false;
    }
}

// JPEG：FF D8 开头，找第一个 SOF 段（高、宽、分量数）。
bool sniffJpeg(const std::string& b, ImageFileInfo* info) {
    if (b.size() < 4 || byteAt(b, 0) != 0xFF || byteAt(b, 1) != 0xD8) return false;
    std::size_t pos = 2;
    while (pos + 4 <= b.size()) {
        if (byteAt(b, pos) != 0xFF) return false;
        const std::uint32_t marker = byteAt(b, pos + 1);
        if (marker == 0xFF) {  // 填充字节
            ++pos;
            continue;
        }
        pos += 2;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;  // 没有长度的段
        if (marker == 0xD9 || marker == 0xDA) return false;  // 还没有 SOF 就结束、开始扫描
        const std::size_t length = be16(b, pos);
        if (length < 2) return false;
        const bool sof =
            marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (sof) {
            if (length < 8 || pos + 8 > b.size()) return false;
            const std::uint32_t precision = byteAt(b, pos + 2);
            const std::int64_t height = be16(b, pos + 3);
            const std::int64_t width = be16(b, pos + 5);
            const std::uint32_t components = byteAt(b, pos + 7);
            if (!validSize(width, height)) return false;
            if (components != 1 && components != 3 && components != 4) return false;
            info->format = ImageFormat::kJpeg;
            info->width = static_cast<int>(width);
            info->height = static_cast<int>(height);
            info->gray = components == 1;
            info->decoded_channels = components == 1 ? 1 : 3;  // CMYK 也解成 B、G、R
            info->sample_bytes = precision > 8 ? 2 : 1;
            return true;
        }
        pos += length;
    }
    return false;
}

// BMP："BM" 开头，偏移 14 是信息头：12 字节的老格式，或者 40 字节及以上的。
bool sniffBmp(const std::string& b, ImageFileInfo* info) {
    if (b.size() < 26 || b[0] != 'B' || b[1] != 'M') return false;
    const std::int64_t header_size = le32Signed(b, 14);
    std::int64_t width = 0;
    std::int64_t height = 0;
    std::uint32_t bits = 0;
    if (header_size == 12) {
        width = le16(b, 18);
        height = le16(b, 20);
        bits = le16(b, 24);
    } else if (header_size >= 40 && b.size() >= 30) {
        width = le32Signed(b, 18);
        height = le32Signed(b, 22);  // 负数表示从上到下存
        if (height < 0) height = -height;
        bits = le16(b, 28);
    } else {
        return false;
    }
    if (!validSize(width, height)) return false;
    if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) {
        return false;
    }
    info->format = ImageFormat::kBmp;
    info->width = static_cast<int>(width);
    info->height = static_cast<int>(height);
    info->gray = false;  // 调色板全是灰色时 OpenCV 解成 1 个通道，照样收
    info->decoded_channels = bits == 32 ? 4 : 3;
    info->sample_bytes = 1;
    return true;
}

bool sniffNetpbm(const std::string& b, ImageFileInfo* info) {
    cli::NetpbmHeader h;
    if (!cli::readNetpbmHeader(b, "", &h).ok()) return false;
    info->format = h.channels == 1 ? ImageFormat::kPgm : ImageFormat::kPpm;
    info->width = h.width;
    info->height = h.height;
    info->gray = h.channels == 1;
    info->decoded_channels = h.channels;
    info->sample_bytes = h.maxval > 255 ? 2 : 1;
    return true;
}

std::string mib(std::uint64_t bytes) {
    return std::to_string((bytes + (std::uint64_t{1} << 20) - 1) >> 20) + " MiB";
}

#if defined(OI_STATION_WITH_OPENCV)
// OpenCV 解出来的图换成样图：8 位、16 位；灰度留 1 个通道，彩色留 B、G、R，透明通道丢掉。
// 1、3 通道的直接用 OpenCV 的内存，不拷贝。
Status imageFromMat(const cv::Mat& mat, bool gray, Image* out) {
    if (mat.depth() != CV_8U && mat.depth() != CV_16U) {
        return {StatusCode::kInvalidArgument, "the image is neither 8-bit nor 16-bit"};
    }
    const int channels = mat.channels();
    if (channels < 1 || channels > 4) {
        return {StatusCode::kInvalidArgument,
                "the image has " + std::to_string(channels) + " channels"};
    }
    const int keep = (gray || channels <= 2) ? 1 : 3;
    if (channels == keep) return fromMat(mat, out);
    const PixelDepth depth = mat.depth() == CV_8U ? PixelDepth::kU8 : PixelDepth::kU16;
    const std::size_t sample = Image::bytesPerSample(depth);
    Image img = Image::allocate(mat.cols, mat.rows, keep, depth);
    for (int y = 0; y < mat.rows; ++y) {
        const std::uint8_t* src = mat.ptr<std::uint8_t>(y);
        std::uint8_t* dst = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        for (int x = 0; x < mat.cols; ++x) {
            std::memcpy(dst + static_cast<std::size_t>(x) * keep * sample,
                        src + static_cast<std::size_t>(x) * channels * sample, keep * sample);
        }
    }
    *out = std::move(img);
    return Status::Ok();
}
#endif

}  // namespace

const char* imageFormatName(ImageFormat format) {
    switch (format) {
        case ImageFormat::kPng:
            return "PNG";
        case ImageFormat::kJpeg:
            return "JPEG";
        case ImageFormat::kBmp:
            return "BMP";
        case ImageFormat::kPgm:
            return "PGM";
        case ImageFormat::kPpm:
            return "PPM";
    }
    return "?";
}

bool sniffImageFile(const std::string& bytes, ImageFileInfo* info) {
    ImageFileInfo i;
    const bool found = sniffPng(bytes, &i) || sniffJpeg(bytes, &i) || sniffBmp(bytes, &i) ||
                       sniffNetpbm(bytes, &i);
    if (found) *info = i;
    return found;
}

Status decodeImageFile(const std::string& bytes, std::size_t max_bytes, Image* out,
                       std::string* reason) {
    *reason = "bad_image";
#if defined(OI_STATION_WITH_OPENCV)
    const bool with_opencv = true;
#else
    const bool with_opencv = false;
#endif
    ImageFileInfo info;
    if (!sniffImageFile(bytes, &info)) {
        return {StatusCode::kInvalidArgument,
                with_opencv ? "not a PNG, JPEG, BMP, PGM or PPM image" : "not a PGM or PPM image"};
    }
    const std::uint64_t need = static_cast<std::uint64_t>(info.width) *
                               static_cast<std::uint64_t>(info.height) *
                               static_cast<std::uint64_t>(info.decoded_channels) *
                               static_cast<std::uint64_t>(info.sample_bytes);
    if (need > max_bytes) {
        *reason = "image_too_large";
        return {StatusCode::kInvalidArgument,
                std::string("the ") + imageFormatName(info.format) + " image is " +
                    std::to_string(info.width) + "x" + std::to_string(info.height) +
                    " and would take " + mib(need) + " decoded, more than " + mib(max_bytes)};
    }
    const std::string what = std::string(imageFormatName(info.format)) + " image";
    Image img;
    if (info.format == ImageFormat::kPgm || info.format == ImageFormat::kPpm) {
        const Status st = cli::decodeNetpbm(bytes, what, &img);
        if (!st.ok()) return {StatusCode::kInvalidArgument, st.message()};
    } else {
#if defined(OI_STATION_WITH_OPENCV)
        cv::Mat mat;
        Status st = decodeImageBytes(bytes.data(), bytes.size(), &mat, cv::IMREAD_UNCHANGED, what);
        if (st.ok()) st = imageFromMat(mat, info.gray, &img);
        if (!st.ok()) return {StatusCode::kInvalidArgument, st.message()};
#else
        return {StatusCode::kInvalidArgument,
                std::string("this build reads only PGM and PPM images; ") +
                    imageFormatName(info.format) + " needs a build with OpenCV"};
#endif
    }
    reason->clear();
    *out = std::move(img);
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
