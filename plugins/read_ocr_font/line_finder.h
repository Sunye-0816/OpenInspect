// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在图上找文字行，把每一行转平、缩放到差不多大，分出笔画。
#pragma once

#include <opencv2/core.hpp>
#include <vector>

namespace oi_read_ocr_font {

struct FinderOptions {
    double min_height = 8.0;  // 比它矮的不算字（标点跟着旁边的字走），像素
    double max_height = 0.0;  // 0 表示不限
    // 只要中心在这里面的连通块。图上它外面的地方只用来估背景。
    cv::Rect2d inside;
};

// 一行字大概在哪里。
struct LinePlace {
    cv::Point2d center;
    cv::Point2d right{1.0, 0.0};  // 单位向量，从左到右
    double width = 0.0;
    double text_height = 0.0;  // 大多数字有多高
};

// 转平、缩放好的一行。坐标都是 ink 的像素。
struct LineImage {
    cv::Mat ink;                  // CV_32F，0 是背景，1 是笔画
    cv::Mat labels;               // CV_32S，每个像素属于哪个连通块，0 是背景
    std::vector<cv::Rect> boxes;  // 每个连通块的外接框，下标是编号
    std::vector<int> parts;       // 属于这一行的连通块
    double top = 0.0;  // 高的字（大写字母、数字）的顶和底，底是最下面一个像素的下边
    double bottom = 0.0;

    // 它的像素 p 对应原来的图的 origin + (right * p.x + down * p.y) / scale。
    cv::Point2d origin;
    cv::Point2d right{1.0, 0.0};
    double scale = 1.0;

    double height() const { return bottom - top; }
    cv::Point2d toSource(const cv::Point2d& p) const {
        return origin + (right * p.x + cv::Point2d(-right.y, right.x) * p.y) * (1.0 / scale);
    }
};

// 图上较少的那一种明暗是不是比背景暗。
bool inkIsDark(const cv::Mat& gray);

// 找文字行，从上到下。gray 是 CV_8U 单通道，dark 表示字比背景暗。各行可以一起歪一点，±6° 以内。
std::vector<LinePlace> findLines(const cv::Mat& gray, bool dark, const FinderOptions& options);

// 取出一行。没有字时返回 false。
bool takeLine(const cv::Mat& gray, bool dark, const FinderOptions& options, const LinePlace& place,
              LineImage* line);

}  // namespace oi_read_ocr_font
