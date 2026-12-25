// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机原始像素缓冲区到 oi::Image 的转换，和交给调用方的图像怎么反复使用。相机驱动插件
// （acquire.aravis、acquire.gentl）共用。CMake 目标 oi::camera_pixels。
// 不依赖 Aravis，便于单元测试；仅 Bayer8 去马赛克使用 OpenCV（opencv_imgproc）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace camera_pixels {

enum class PixelFormat {
    kMono8,
    kMono10,
    kMono12,
    kMono14,
    kMono16,
    kMono10p,
    kMono12p,
    kMono10Packed,
    kMono12Packed,
    kBayerRG8,
    kBayerGR8,
    kBayerGB8,
    kBayerBG8,
    kRgb8,
    kBgr8,
};

struct OutputFormat {
    int channels = 1;
    PixelDepth depth = PixelDepth::kU8;
};

// 按 GenICam 标准名解析像素格式（同时接受老名字 RGB8Packed、BGR8Packed）。
// 不支持时返回 false。
bool parsePixelFormat(const std::string& name, PixelFormat* out);

// 返回转换后 oi::Image 的通道数和位深。
OutputFormat outputFormatOf(PixelFormat format);

// 检查宽、高是否合法（正整数，且打包格式满足每行字节对齐），并输出每行有效字节数。
Status validateDimensions(PixelFormat format, int width, int height, std::size_t* out_row_bytes);

// 把相机原始像素缓冲区转换到已按 outputFormatOf(format) 与 (width, height) 预分配好的 *dst。
// src_stride 为 0 表示行紧排（等于 validateDimensions 算出的每行字节数）；否则不得小于每行字节数。
Status convertPixelBuffer(PixelFormat format, const std::uint8_t* src, std::size_t src_size,
                          int width, int height, std::size_t src_stride, Image* dst);

// 反复使用已经分配好的图像，稳定运行时 grab() 不再新分配像素内存。不是线程安全的；交出去的图像在
// ImagePool 析构以后仍然有效，可以在别的线程里释放。
class ImagePool {
public:
    // buffer_count 是相机的帧缓冲区个数，池子里最多留这么多张（不到 3 个时留 4 张）。
    explicit ImagePool(int buffer_count);

    // 取一张没人在用、尺寸和格式都对的图像，没有就新分配一张。
    Image acquire(int width, int height, int channels, PixelDepth depth);

private:
    std::size_t max_slots_;
    std::vector<Image> slots_;
};

}  // namespace camera_pixels
}  // namespace oi
