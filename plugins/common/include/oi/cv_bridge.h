// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi::Image 与 cv::Mat 之间的零拷贝转换，只给插件使用（核心不依赖 OpenCV）。
// CMake 目标：oi::cv_bridge。
#pragma once

#include <cstdint>
#include <memory>
#include <opencv2/core.hpp>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {

// PixelDepth 对应的 OpenCV 深度（CV_8U / CV_16U / CV_32F）。
inline int cvDepthOf(PixelDepth depth) {
    switch (depth) {
        case PixelDepth::kU8:
            return CV_8U;
        case PixelDepth::kU16:
            return CV_16U;
        case PixelDepth::kF32:
            return CV_32F;
    }
    return CV_8U;
}

// 返回直接指向 img 像素的 cv::Mat 视图，不拷贝数据。
// 视图不持有内存：使用期间 img 必须保持有效；通过视图写入会改动 img 的像素。
// img 为空时返回空 Mat。
inline cv::Mat toMat(const Image& img) {
    if (img.empty()) return cv::Mat();
    const int type = CV_MAKETYPE(cvDepthOf(img.depth), img.channels);
    return cv::Mat(img.height, img.width, type, img.data.get(), img.stride);
}

// 把 cv::Mat 包装成 oi::Image，不拷贝数据：两者共享同一块像素内存，
// Image 持有 Mat 的一个引用，内存在 Image（及其副本）全部销毁后才释放。
// 只支持二维、深度为 CV_8U / CV_16U / CV_32F、1 到 4 通道的 Mat。
// 如果 Mat 指向外部缓冲区（不持有内存），由调用方保证该缓冲区比 Image 活得久。
inline Status fromMat(const cv::Mat& mat, Image* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "out is null"};
    if (mat.empty() || mat.dims != 2) {
        return {StatusCode::kInvalidArgument, "expects a non-empty 2D cv::Mat"};
    }
    if (mat.channels() < 1 || mat.channels() > 4) {
        return {StatusCode::kInvalidArgument, "expects 1 to 4 channels"};
    }
    PixelDepth depth;
    switch (mat.depth()) {
        case CV_8U:
            depth = PixelDepth::kU8;
            break;
        case CV_16U:
            depth = PixelDepth::kU16;
            break;
        case CV_32F:
            depth = PixelDepth::kF32;
            break;
        default:
            return {StatusCode::kInvalidArgument, "unsupported cv::Mat depth"};
    }

    Image img;
    img.width = mat.cols;
    img.height = mat.rows;
    img.channels = mat.channels();
    img.depth = depth;
    img.stride = mat.step[0];
    cv::Mat keeper = mat;  // 持有一份引用，保证像素内存不被提前释放
    img.data = std::shared_ptr<std::uint8_t[]>(
        mat.data, [keeper](std::uint8_t*) mutable { keeper.release(); });
    *out = std::move(img);
    return Status::Ok();
}

}  // namespace oi
