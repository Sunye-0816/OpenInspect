// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读码：在一张灰度图上找出并读出一维码、二维码。解码用 ZXing-C++（third_party/zxing-cpp），
// 它读不到的（斜着放的一维码、点阵码、太小的、拍糊的）在外面换着办法处理图像再试。
#pragma once

#include <cstdint>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

namespace oi {
namespace code {

// 码制，可以用 | 合在一起。
enum Symbology : unsigned {
    kQrCode = 1u << 0,  // 含 Micro QR、rMQR
    kDataMatrix = 1u << 1,
    kCode128 = 1u << 2,  // 含 GS1-128
    kCode39 = 1u << 3,
    kEanUpc = 1u << 4,
    kCode93 = 1u << 5,
    kItf = 1u << 6,
    kCodabar = 1u << 7,
    kPdf417 = 1u << 8,
    kAztec = 1u << 9,
    kDataBar = 1u << 10,  // GS1 DataBar
};
constexpr unsigned kLinear = kCode128 | kCode39 | kEanUpc | kCode93 | kItf | kCodabar | kDataBar;

enum class Effort { kFast, kStandard, kThorough };
enum class TextStyle { kReadable, kRaw, kEscaped, kHex };

struct Options {
    unsigned symbologies = kQrCode | kDataMatrix | kCode128 | kCode39 | kEanUpc;
    int max_codes = 1;  // 读够这么多个就停
    Effort effort = Effort::kStandard;
    int timeout_ms = 1000;  // 到了就不再试下一种办法，0 表示不限；正在试的那一种会做完
    bool check_digit = false;  // Code 39、ITF 的可选校验位：不对的不要
    TextStyle text_style = TextStyle::kReadable;
};

struct Result {
    int class_id = 0;       // Symbology 的第几位
    std::string symbology;  // "QRCode"、"DataMatrix"、"Code128" 等
    std::string text;       // UTF-8
    float quality = 1.0f;  // 二维码没用掉的纠错能力，0~1；一维码没有这个数，为 1
    cv::Point2d corners[4];  // 从码自己的左上角起顺时针，像素中心为整数
};

// gray 是 CV_8UC1。读不到时返回空，不抛 ZXing 的异常。
std::vector<Result> readCodes(const cv::Mat& gray, const Options& options);

}  // namespace code
}  // namespace oi
