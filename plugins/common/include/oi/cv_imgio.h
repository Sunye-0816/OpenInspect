// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按 UTF-8 路径读写图片文件（PNG、JPEG、BMP、PGM/PPM 等），只给插件使用。CMake 目标：oi::cv_imgio。
// 不要直接用 cv::imread / cv::imwrite：它们在 Windows 上按本地代码页解释路径，中文路径会失败。
// 这里用 std::filesystem 读写文件字节，再用 cv::imdecode / cv::imencode 编解码，
// 并把 OpenCV 可能抛出的异常转换成 oi::Status（插件边界不抛异常）。
#pragma once

#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

// 读取图片文件到 *out。flags 同 cv::imread，默认保持文件原有的通道数和位深。
inline Status readImageFile(const std::string& utf8_path, cv::Mat* out,
                            int flags = cv::IMREAD_UNCHANGED) {
    if (out == nullptr) {
        return Status(StatusCode::kInvalidArgument, "readImageFile: out is null");
    }
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!file) {
        return Status(StatusCode::kNotFound, "cannot open image file: " + utf8_path);
    }
    const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)),
                                           std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        return Status(StatusCode::kInvalidArgument, "image file is empty: " + utf8_path);
    }
    cv::Mat img;
    try {
        img = cv::imdecode(bytes, flags);
    } catch (const cv::Exception& e) {
        return Status(StatusCode::kInvalidArgument,
                      "cannot decode image file: " + utf8_path + ": " + e.what());
    }
    if (img.empty()) {
        return Status(StatusCode::kInvalidArgument,
                      "unsupported or corrupt image file: " + utf8_path);
    }
    *out = img;
    return Status::Ok();
}

// 把 img 写成图片文件，格式由扩展名决定（.png、.jpg、.bmp 等）。params 同 cv::imwrite。
inline Status writeImageFile(const std::string& utf8_path, const cv::Mat& img,
                             const std::vector<int>& params = {}) {
    if (img.empty()) {
        return Status(StatusCode::kInvalidArgument, "writeImageFile: image is empty");
    }
    const std::filesystem::path path = std::filesystem::u8path(utf8_path);
    const std::string ext = path.extension().u8string();
    if (ext.empty()) {
        return Status(StatusCode::kInvalidArgument,
                      "image file name needs an extension: " + utf8_path);
    }
    std::vector<unsigned char> bytes;
    try {
        if (!cv::imencode(ext, img, bytes, params)) {
            return Status(StatusCode::kInvalidArgument, "cannot encode image as " + ext);
        }
    } catch (const cv::Exception& e) {
        return Status(StatusCode::kInvalidArgument,
                      "cannot encode image as " + ext + ": " + e.what());
    }
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return Status(StatusCode::kFailedPrecondition, "cannot create image file: " + utf8_path);
    }
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    if (!file) {
        return Status(StatusCode::kInternal, "cannot write image file: " + utf8_path);
    }
    return Status::Ok();
}

}  // namespace oi
