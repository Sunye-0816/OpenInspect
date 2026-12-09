// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "image_io.h"

#include <string>

#include "netpbm.h"
#if defined(OI_CLI_WITH_OPENCV)
#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#endif

namespace oi {
namespace cli {

Status readImage(const std::string& utf8_path, Image* out) {
#if defined(OI_CLI_WITH_OPENCV)
    cv::Mat mat;
    const Status st = readImageFile(utf8_path, &mat, cv::IMREAD_ANYDEPTH | cv::IMREAD_ANYCOLOR);
    if (!st.ok()) return st;
    return fromMat(mat, out);
#else
    return readNetpbm(utf8_path, out);
#endif
}

Status writeImage(const std::string& utf8_path, const Image& image) {
#if defined(OI_CLI_WITH_OPENCV)
    if (image.empty()) {
        return {StatusCode::kInvalidArgument, "cannot write empty image: " + utf8_path};
    }
    return writeImageFile(utf8_path, toMat(image));
#else
    (void)utf8_path;
    (void)image;
    return {StatusCode::kUnavailable,
            "writing PNG images needs OpenCV; build with an -opencv or -camera preset"};
#endif
}

bool isSupportedImageExtension(const std::string& ext) {
    std::string lower = ext;
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (lower == ".pgm" || lower == ".ppm") return true;
#if defined(OI_CLI_WITH_OPENCV)
    // vcpkg.json 里 opencv4 未开启 TIFF 特性，仅支持 PNG、JPEG、BMP 和内置的 PGM/PPM。
    return lower == ".png" || lower == ".jpg" || lower == ".jpeg" || lower == ".bmp";
#else
    return false;
#endif
}

}  // namespace cli
}  // namespace oi
