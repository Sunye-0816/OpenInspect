// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个字的样子：缩放到固定大小的灰度小图、宽高比、在行里的高低，和两个样子有多像。
#pragma once

#include <array>
#include <cstdint>
#include <opencv2/core.hpp>
#include <vector>

namespace oi_read_ocr_font {

constexpr int kGlyphWidth = 20;
constexpr int kGlyphHeight = 28;

struct Glyph {
    // kGlyphHeight × kGlyphWidth，CV_8U，笔画亮、背景暗。
    // 明暗只有 16 档：字模文件一个像素存一个十六进制数。
    cv::Mat pixels;
    double aspect = 1.0;  // 外接框的宽 ÷ 高
    // 外接框的上下边在行里的位置：0 是大写字母和数字的顶，1 是它们的底。
    double top = 0.0;
    double bottom = 1.0;
};

// 比较用的特征，由小图算出来。
struct GlyphFeature {
    struct Shifted {
        std::vector<float> soft;  // 稍微模糊的灰度，0~1
        std::vector<float> gray;  // 减去平均、长度归一
    };
    // 每种平移一份。只有字模要平移，读到的字只有第一份。
    std::vector<Shifted> shifts;
};

// ink 是 CV_32F，0 是背景，1 是笔画。box 是字的外接框。
cv::Mat normalizeGlyph(const cv::Mat& ink, const cv::Rect& box);

GlyphFeature describeGlyph(const cv::Mat& pixels, bool with_shifts);

// 两个样子的形状有多像，0~1。同一个字一般在 0.8 以上，不是同一个字的绝大多数不到 0.5。
double compareShapes(const GlyphFeature& glyph, const GlyphFeature& sample);

}  // namespace oi_read_ocr_font
