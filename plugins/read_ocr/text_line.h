// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一行文字在图上的位置。
#pragma once

#include <opencv2/core.hpp>

namespace oi_read_ocr {

// 坐标是像素中心（和 oi::Pose2D 相同），y 向下。
struct TextLine {
    cv::Point2d center;
    cv::Point2d right{1.0, 0.0};  // 单位向量，从左到右读的方向
    double width = 0.0;           // 沿 right
    double height = 0.0;
    double score = 0.0;  // 找字的把握，0~1

    // 从字的顶到字的底，图像上看是 right 顺时针转 90°。
    cv::Point2d down() const { return {-right.y, right.x}; }
    cv::Point2d topLeft() const { return center - right * (width / 2) - down() * (height / 2); }
    // 同一行字，转 180° 读。
    TextLine flipped() const {
        TextLine line = *this;
        line.right = -right;
        return line;
    }
};

}  // namespace oi_read_ocr
