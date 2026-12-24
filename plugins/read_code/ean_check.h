// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 核对读出来的 EAN-13、EAN-8、UPC-E。校验位只有一位，拍糊时 1 和 7、2 和 8
// 的条宽很接近，错的内容也有 十分之一能通过；正好 30 条等宽的条纹（散热片、格栅）也会当成 EAN-13。
#pragma once

#include <opencv2/core.hpp>
#include <string>

namespace oi {
namespace code {

// 按读出来的数字画出条码，和图上的比，每一位都像才返回 true。
// image 是 CV_8UC1，corners 是 ZXing 在 image 上给的四个角：左上、右上、右下、左下。
// digits 带校验位：EAN-13 是 13 位，EAN-8 是 8 位，UPC-E（upce 为 true）是没展开的 8 位。
bool looksLikeEan(const cv::Mat& image, const cv::Point2d (&corners)[4], const std::string& digits,
                  bool upce);

}  // namespace code
}  // namespace oi
