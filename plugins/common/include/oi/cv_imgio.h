// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按 UTF-8 路径读写图片文件（PNG、JPEG、BMP、PGM/PPM 等），也能解码内存里的图片文件内容，
// 给插件和带 OpenCV 编译的程序用。CMake 目标：oi::cv_imgio。
// 不要直接用 cv::imread / cv::imwrite：它们在 Windows 上按本地代码页解释路径，中文路径会失败。
// 这里用 std::filesystem 读写文件字节，再用 cv::imdecode / cv::imencode 编解码，
// 并把 OpenCV 可能抛出的异常转换成 oi::Status（插件边界不抛异常）。
#pragma once

#include <climits>
#include <cstddef>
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

// 解码内存里的图片文件内容（data 开始的 size 个字节，不拷贝）到 *out。flags 同 cv::imdecode，
// 默认保持原有的通道数和位深。what 写进错误信息，例如 "image file: <路径>"。
// 解不出来时返回 kInvalidArgument。
inline Status decodeImageBytes(const void* data, std::size_t size, cv::Mat* out,
                               int flags = cv::IMREAD_UNCHANGED,
                               const std::string& what = "image") {
    if (out == nullptr) {
        return Status(StatusCode::kInvalidArgument, "decodeImageBytes: out is null");
    }
    if (data == nullptr || size == 0) {
        return Status(StatusCode::kInvalidArgument, what + " is empty");
    }
    if (size > static_cast<std::size_t>(INT_MAX)) {
        return Status(StatusCode::kInvalidArgument, what + " is larger than 2 GiB");
    }
    // 只读用的视图，cv::imdecode 不改它。
    const cv::Mat buffer(1, static_cast<int>(size), CV_8U, const_cast<void*>(data));
    cv::Mat img;
    try {
        img = cv::imdecode(buffer, flags);
    } catch (const cv::Exception& e) {
        return Status(StatusCode::kInvalidArgument, "cannot decode " + what + ": " + e.what());
    }
    if (img.empty()) {
        return Status(StatusCode::kInvalidArgument, "unsupported or corrupt " + what);
    }
    *out = img;
    return Status::Ok();
}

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
    return decodeImageBytes(bytes.data(), bytes.size(), out, flags, "image file: " + utf8_path);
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
