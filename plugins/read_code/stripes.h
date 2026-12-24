// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 找斜着放的一维码：ZXing 只沿横、竖扫描，要先找到条纹、转正，再给它读。
#pragma once

#include <opencv2/core.hpp>
#include <vector>

namespace oi {
namespace code {

// 一块方向一致的条纹，可能是一维码。u 是横穿各条的方向，v 是沿着条的方向，图像坐标 y 向下。
struct Stripes {
    cv::Point2d center;
    double angle = 0.0;   // u 的方向，弧度，(-pi/2, pi/2]
    double length = 0.0;  // 沿 u，像素
    double height = 0.0;  // 沿 v，像素

    cv::Point2d u() const;
    cv::Point2d v() const;
    bool contains(const cv::Point2d& p) const;
};

// 按面积从大到小，最多 limit 块。gray 是 CV_8UC1。
std::vector<Stripes> findStripes(const cv::Mat& gray, std::size_t limit);

// 条纹转正后的图：u 向右、v 向下，两头各多截 margin 像素，放大 scale 倍。
// to_source 把转正图上的点换回原图。
cv::Mat cropStripes(const cv::Mat& gray, const Stripes& s, double margin, double scale,
                    cv::Matx23d& to_source);

// 上下两行段的明暗变化对得上才是条。金属纹理连成的条纹对不上，早点扔掉省时间。
// upright 是 cropStripes 的结果。
bool looksLikeBars(const cv::Mat& upright);

// 从 start 那一行往两边找，把上下边界找准。
// findStripes 只准到一个小格，上下挨着的几条码还会连成一块。
Stripes refineHeight(const cv::Mat& gray, const Stripes& rough, const cv::Point2d& start);

// upright 是 cropStripes 的结果：把条纹的明暗拉开到 0~255，外面的压平；两头连着图边的深色涂白，当作
// 空白区（标签窄、底色深的时候空白区不够）。margin 是两头多截的宽度，单位同 upright。
cv::Mat stretchStripes(const cv::Mat& upright, double margin);

// 在 u 方向的 [from, to]（以原图坐标投影到 u）以外，还有没有别的条：读出来的只是条码的一段。
bool hasBarsOutside(const cv::Mat& gray, const Stripes& s, double from, double to);

// corners 围着的是不是 bars 条等宽、等距的条纹。真的一维码有宽有窄。
bool isEvenStripes(const cv::Mat& gray, const cv::Point2d (&corners)[4], int bars);

}  // namespace code
}  // namespace oi
