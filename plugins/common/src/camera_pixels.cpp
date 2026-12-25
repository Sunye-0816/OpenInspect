// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/camera_pixels.h"

#include <cstring>
#include <limits>
#include <opencv2/imgproc.hpp>

#include "oi/cv_bridge.h"

namespace oi {
namespace camera_pixels {
namespace {

bool mulOverflow(std::size_t a, std::size_t b, std::size_t* out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) return true;
    *out = a * b;
    return false;
}

void unpackMonoLE(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                  unsigned shift, Image* dst) {
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        auto* dst_row = reinterpret_cast<std::uint16_t*>(dst->data.get() +
                                                         static_cast<std::size_t>(y) * dst->stride);
        for (int x = 0; x < width; ++x) {
            const std::size_t off = static_cast<std::size_t>(x) * 2;
            const unsigned raw = static_cast<unsigned>(src_row[off]) |
                                 (static_cast<unsigned>(src_row[off + 1]) << 8);
            dst_row[x] = static_cast<std::uint16_t>(raw << shift);
        }
    }
}

void unpackMono10p(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                   Image* dst) {
    // GenICam PFNC Mono10p：4 个 10 位像素低位在前紧排成 5 字节，再左移 6 位对齐到 U16 高位。
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        auto* dst_row = reinterpret_cast<std::uint16_t*>(dst->data.get() +
                                                         static_cast<std::size_t>(y) * dst->stride);
        for (int x = 0; x < width; x += 4) {
            const std::uint8_t* p = src_row + (static_cast<std::size_t>(x) / 4) * 5;
            const unsigned b0 = p[0];
            const unsigned b1 = p[1];
            const unsigned b2 = p[2];
            const unsigned b3 = p[3];
            const unsigned b4 = p[4];
            const unsigned p0 = b0 | ((b1 & 0x03u) << 8);
            const unsigned p1 = (b1 >> 2) | ((b2 & 0x0Fu) << 6);
            const unsigned p2 = (b2 >> 4) | ((b3 & 0x3Fu) << 4);
            const unsigned p3 = (b3 >> 6) | (b4 << 2);
            dst_row[x + 0] = static_cast<std::uint16_t>(p0 << 6);
            dst_row[x + 1] = static_cast<std::uint16_t>(p1 << 6);
            dst_row[x + 2] = static_cast<std::uint16_t>(p2 << 6);
            dst_row[x + 3] = static_cast<std::uint16_t>(p3 << 6);
        }
    }
}

void unpackMono12p(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                   Image* dst) {
    // GenICam PFNC Mono12p：2 个 12 位像素低位在前紧排成 3 字节（AB CD EF -> 0xDAB、0xEFC），
    // 再左移 4 位对齐到 U16 高位。
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        auto* dst_row = reinterpret_cast<std::uint16_t*>(dst->data.get() +
                                                         static_cast<std::size_t>(y) * dst->stride);
        for (int x = 0; x < width; x += 2) {
            const std::uint8_t* p = src_row + (static_cast<std::size_t>(x) / 2) * 3;
            const unsigned b0 = p[0];
            const unsigned b1 = p[1];
            const unsigned b2 = p[2];
            const unsigned p0 = b0 | ((b1 & 0x0Fu) << 8);
            const unsigned p1 = (b1 >> 4) | (b2 << 4);
            dst_row[x + 0] = static_cast<std::uint16_t>(p0 << 4);
            dst_row[x + 1] = static_cast<std::uint16_t>(p1 << 4);
        }
    }
}

void unpackMono10Packed(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                        Image* dst) {
    // GigE Vision Mono10Packed：3 字节 2 个像素，b0=p0[9:2]，b1[1:0]=p0[1:0]、b1[5:4]=p1[1:0]，
    // b2=p1[9:2]；解包后左移 6 位对齐到 U16 高位。
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        auto* dst_row = reinterpret_cast<std::uint16_t*>(dst->data.get() +
                                                         static_cast<std::size_t>(y) * dst->stride);
        for (int x = 0; x < width; x += 2) {
            const std::uint8_t* p = src_row + (static_cast<std::size_t>(x) / 2) * 3;
            const unsigned b0 = p[0];
            const unsigned b1 = p[1];
            const unsigned b2 = p[2];
            const unsigned p0 = (b0 << 2) | (b1 & 0x03u);
            const unsigned p1 = (b2 << 2) | ((b1 >> 4) & 0x03u);
            dst_row[x + 0] = static_cast<std::uint16_t>(p0 << 6);
            dst_row[x + 1] = static_cast<std::uint16_t>(p1 << 6);
        }
    }
}

void unpackMono12Packed(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                        Image* dst) {
    // GigE Vision Mono12Packed：3 字节 2 个像素（AB CD EF -> 0xABD、0xEFC），
    // 解包后左移 4 位对齐到 U16 高位。
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        auto* dst_row = reinterpret_cast<std::uint16_t*>(dst->data.get() +
                                                         static_cast<std::size_t>(y) * dst->stride);
        for (int x = 0; x < width; x += 2) {
            const std::uint8_t* p = src_row + (static_cast<std::size_t>(x) / 2) * 3;
            const unsigned b0 = p[0];
            const unsigned b1 = p[1];
            const unsigned b2 = p[2];
            const unsigned p0 = (b0 << 4) | (b1 & 0x0Fu);
            const unsigned p1 = (b2 << 4) | ((b1 >> 4) & 0x0Fu);
            dst_row[x + 0] = static_cast<std::uint16_t>(p0 << 4);
            dst_row[x + 1] = static_cast<std::uint16_t>(p1 << 4);
        }
    }
}

void copyRows(const std::uint8_t* src, std::size_t src_stride, std::size_t row_bytes, int height,
              Image* dst) {
    if (src_stride == row_bytes && dst->stride == row_bytes) {
        std::memcpy(dst->data.get(), src, row_bytes * static_cast<std::size_t>(height));
        return;
    }
    for (int y = 0; y < height; ++y) {
        std::memcpy(dst->data.get() + static_cast<std::size_t>(y) * dst->stride,
                    src + static_cast<std::size_t>(y) * src_stride, row_bytes);
    }
}

void convertRgbToBgr(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                     Image* dst) {
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
        std::uint8_t* dst_row = dst->data.get() + static_cast<std::size_t>(y) * dst->stride;
        for (int x = 0; x < width; ++x) {
            const std::size_t off = static_cast<std::size_t>(x) * 3;
            dst_row[off + 0] = src_row[off + 2];  // B
            dst_row[off + 1] = src_row[off + 1];  // G
            dst_row[off + 2] = src_row[off + 0];  // R
        }
    }
}

Status convertBayer8(const std::uint8_t* src, std::size_t src_stride, int width, int height,
                     int cv_code, Image* dst) {
    try {
        cv::Mat src_mat(height, width, CV_8UC1, const_cast<std::uint8_t*>(src), src_stride);
        cv::Mat dst_mat = toMat(*dst);
        cv::cvtColor(src_mat, dst_mat, cv_code);
        return Status::Ok();
    } catch (const cv::Exception& e) {
        return {StatusCode::kInternal, std::string("OpenCV Bayer conversion failed: ") + e.what()};
    }
}

}  // namespace

bool parsePixelFormat(const std::string& name, PixelFormat* out) {
    PixelFormat parsed;
    if (name == "Mono8") {
        parsed = PixelFormat::kMono8;
    } else if (name == "Mono10") {
        parsed = PixelFormat::kMono10;
    } else if (name == "Mono12") {
        parsed = PixelFormat::kMono12;
    } else if (name == "Mono14") {
        parsed = PixelFormat::kMono14;
    } else if (name == "Mono16") {
        parsed = PixelFormat::kMono16;
    } else if (name == "Mono10p") {
        parsed = PixelFormat::kMono10p;
    } else if (name == "Mono12p") {
        parsed = PixelFormat::kMono12p;
    } else if (name == "Mono10Packed") {
        parsed = PixelFormat::kMono10Packed;
    } else if (name == "Mono12Packed") {
        parsed = PixelFormat::kMono12Packed;
    } else if (name == "BayerRG8") {
        parsed = PixelFormat::kBayerRG8;
    } else if (name == "BayerGR8") {
        parsed = PixelFormat::kBayerGR8;
    } else if (name == "BayerGB8") {
        parsed = PixelFormat::kBayerGB8;
    } else if (name == "BayerBG8") {
        parsed = PixelFormat::kBayerBG8;
    } else if (name == "RGB8" || name == "RGB8Packed") {
        parsed = PixelFormat::kRgb8;
    } else if (name == "BGR8" || name == "BGR8Packed") {
        parsed = PixelFormat::kBgr8;
    } else {
        return false;
    }
    if (out != nullptr) *out = parsed;
    return true;
}

OutputFormat outputFormatOf(PixelFormat format) {
    switch (format) {
        case PixelFormat::kMono8:
            return {1, PixelDepth::kU8};
        case PixelFormat::kMono10:
        case PixelFormat::kMono12:
        case PixelFormat::kMono14:
        case PixelFormat::kMono16:
        case PixelFormat::kMono10p:
        case PixelFormat::kMono12p:
        case PixelFormat::kMono10Packed:
        case PixelFormat::kMono12Packed:
            return {1, PixelDepth::kU16};
        case PixelFormat::kBayerRG8:
        case PixelFormat::kBayerGR8:
        case PixelFormat::kBayerGB8:
        case PixelFormat::kBayerBG8:
        case PixelFormat::kRgb8:
        case PixelFormat::kBgr8:
            return {3, PixelDepth::kU8};
    }
    return {1, PixelDepth::kU8};
}

Status validateDimensions(PixelFormat format, int width, int height, std::size_t* out_row_bytes) {
    if (width <= 0 || height <= 0) {
        return {StatusCode::kInvalidArgument, "image width and height must be positive"};
    }
    const std::size_t w = static_cast<std::size_t>(width);
    const std::size_t h = static_cast<std::size_t>(height);
    std::size_t row_bytes = 0;

    switch (format) {
        case PixelFormat::kMono8:
        case PixelFormat::kBayerRG8:
        case PixelFormat::kBayerGR8:
        case PixelFormat::kBayerGB8:
        case PixelFormat::kBayerBG8:
            row_bytes = w;
            break;
        case PixelFormat::kMono10:
        case PixelFormat::kMono12:
        case PixelFormat::kMono14:
        case PixelFormat::kMono16:
            if (mulOverflow(w, 2, &row_bytes)) {
                return {StatusCode::kInvalidArgument, "image row size overflow"};
            }
            break;
        case PixelFormat::kMono10p: {
            // 10 位打包（4 像素 = 5 字节）：width * 10 必须是 8 的倍数，即 width 为 4 的倍数。
            if ((w % 4) != 0) {
                return {StatusCode::kInvalidArgument,
                        "packed format Mono10p requires width * 10 to be a multiple of 8 "
                        "(width must be divisible by 4)"};
            }
            if (mulOverflow(w / 4, 5, &row_bytes)) {
                return {StatusCode::kInvalidArgument, "image row size overflow"};
            }
            break;
        }
        case PixelFormat::kMono12p:
        case PixelFormat::kMono10Packed:
        case PixelFormat::kMono12Packed: {
            // 3 字节 2 像素（每像素占 12 位）：width * 12 必须是 8 的倍数，即 width 为偶数。
            if ((w % 2) != 0) {
                return {StatusCode::kInvalidArgument,
                        "packed 12-bit/pixel format requires width * 12 to be a multiple of 8 "
                        "(width must be even)"};
            }
            if (mulOverflow(w / 2, 3, &row_bytes)) {
                return {StatusCode::kInvalidArgument, "image row size overflow"};
            }
            break;
        }
        case PixelFormat::kRgb8:
        case PixelFormat::kBgr8:
            if (mulOverflow(w, 3, &row_bytes)) {
                return {StatusCode::kInvalidArgument, "image row size overflow"};
            }
            break;
    }

    std::size_t total_bytes = 0;
    if (mulOverflow(row_bytes, h, &total_bytes)) {
        return {StatusCode::kInvalidArgument, "image buffer size overflow"};
    }
    if (out_row_bytes != nullptr) *out_row_bytes = row_bytes;
    return Status::Ok();
}

Status convertPixelBuffer(PixelFormat format, const std::uint8_t* src, std::size_t src_size,
                          int width, int height, std::size_t src_stride, Image* dst) {
    if (src == nullptr) return {StatusCode::kInvalidArgument, "source pixel buffer is null"};
    if (dst == nullptr || dst->empty()) {
        return {StatusCode::kInvalidArgument, "destination image is not allocated"};
    }

    std::size_t row_bytes = 0;
    Status st = validateDimensions(format, width, height, &row_bytes);
    if (!st.ok()) return st;

    const OutputFormat out_fmt = outputFormatOf(format);
    if (dst->width != width || dst->height != height || dst->channels != out_fmt.channels ||
        dst->depth != out_fmt.depth) {
        return {StatusCode::kInvalidArgument,
                "destination image dimensions or format do not match"};
    }
    const std::size_t dst_min_row = static_cast<std::size_t>(width) *
                                    static_cast<std::size_t>(out_fmt.channels) *
                                    Image::bytesPerSample(out_fmt.depth);
    if (dst->stride < dst_min_row) {
        return {StatusCode::kInvalidArgument, "destination image stride is too small"};
    }
    if (out_fmt.depth == PixelDepth::kU16 && (dst->stride % sizeof(std::uint16_t)) != 0) {
        return {StatusCode::kInvalidArgument,
                "destination U16 image stride must be aligned to 2 bytes"};
    }

    const std::size_t row_stride = (src_stride == 0) ? row_bytes : src_stride;
    if (row_stride < row_bytes) {
        return {StatusCode::kInvalidArgument, "source stride is smaller than row byte size"};
    }
    std::size_t prefix_bytes = 0;
    if (mulOverflow(static_cast<std::size_t>(height - 1), row_stride, &prefix_bytes) ||
        prefix_bytes > std::numeric_limits<std::size_t>::max() - row_bytes) {
        return {StatusCode::kInvalidArgument, "source stride size overflow"};
    }
    const std::size_t min_src_size = prefix_bytes + row_bytes;
    if (src_size < min_src_size) {
        return {StatusCode::kInvalidArgument, "source pixel buffer is shorter than expected"};
    }

    switch (format) {
        case PixelFormat::kMono8:
        case PixelFormat::kBgr8:
            copyRows(src, row_stride, row_bytes, height, dst);
            return Status::Ok();
        case PixelFormat::kMono10:
            unpackMonoLE(src, row_stride, width, height, 6, dst);
            return Status::Ok();
        case PixelFormat::kMono12:
            unpackMonoLE(src, row_stride, width, height, 4, dst);
            return Status::Ok();
        case PixelFormat::kMono14:
            unpackMonoLE(src, row_stride, width, height, 2, dst);
            return Status::Ok();
        case PixelFormat::kMono16:
            unpackMonoLE(src, row_stride, width, height, 0, dst);
            return Status::Ok();
        case PixelFormat::kMono10p:
            unpackMono10p(src, row_stride, width, height, dst);
            return Status::Ok();
        case PixelFormat::kMono12p:
            unpackMono12p(src, row_stride, width, height, dst);
            return Status::Ok();
        case PixelFormat::kMono10Packed:
            unpackMono10Packed(src, row_stride, width, height, dst);
            return Status::Ok();
        case PixelFormat::kMono12Packed:
            unpackMono12Packed(src, row_stride, width, height, dst);
            return Status::Ok();
        case PixelFormat::kBayerRG8:
            // OpenCV 按左上角 2x2 命名的别名（不能用按第二行命名的老名字 COLOR_BayerRG2BGR）。
            return convertBayer8(src, row_stride, width, height, cv::COLOR_BayerRGGB2BGR, dst);
        case PixelFormat::kBayerGR8:
            return convertBayer8(src, row_stride, width, height, cv::COLOR_BayerGRBG2BGR, dst);
        case PixelFormat::kBayerGB8:
            return convertBayer8(src, row_stride, width, height, cv::COLOR_BayerGBRG2BGR, dst);
        case PixelFormat::kBayerBG8:
            return convertBayer8(src, row_stride, width, height, cv::COLOR_BayerBGGR2BGR, dst);
        case PixelFormat::kRgb8:
            convertRgbToBgr(src, row_stride, width, height, dst);
            return Status::Ok();
    }
    return {StatusCode::kInvalidArgument, "unsupported pixel format"};
}

ImagePool::ImagePool(int buffer_count)
    : max_slots_(static_cast<std::size_t>(buffer_count > 2 ? buffer_count : 4)) {}

Image ImagePool::acquire(int width, int height, int channels, PixelDepth depth) {
    for (Image& slot : slots_) {
        if (slot.data && slot.data.use_count() == 1 && slot.width == width &&
            slot.height == height && slot.channels == channels && slot.depth == depth) {
            return slot;
        }
    }
    Image fresh = Image::allocate(width, height, channels, depth);
    for (Image& slot : slots_) {
        if (slot.data && slot.data.use_count() == 1) {
            slot = fresh;
            return fresh;
        }
    }
    if (slots_.size() < max_slots_) slots_.push_back(fresh);
    return fresh;
}

}  // namespace camera_pixels
}  // namespace oi
