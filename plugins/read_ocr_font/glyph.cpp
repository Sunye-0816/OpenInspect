// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "glyph.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <opencv2/imgproc.hpp>

namespace oi_read_ocr_font {
namespace {

// 太瘦、太扁的字（1、I、-、_）不拉满，只拉到这个宽高比或者它的倒数，不然噪声也跟着放大。
constexpr double kMinAspect = 0.35;
constexpr double kMinFlatness = 0.45;

void normalize(std::vector<float>* v) {
    double sum = 0.0;
    for (const float x : *v) sum += static_cast<double>(x) * x;
    if (sum < 1e-12) return;
    const auto scale = static_cast<float>(1.0 / std::sqrt(sum));
    for (float& x : *v) x *= scale;
}

// 分 8 路加，编译器才能用上向量指令。
float dot(const std::vector<float>& a, const std::vector<float>& b) {
    constexpr std::size_t kLanes = 8;
    static_assert(kGlyphWidth * kGlyphHeight % kLanes == 0);
    float sums[kLanes] = {};
    for (std::size_t i = 0; i < a.size(); i += kLanes) {
        for (std::size_t k = 0; k < kLanes; ++k) sums[k] += a[i + k] * b[i + k];
    }
    float sum = 0.0f;
    for (const float s : sums) sum += s;
    return sum;
}

GlyphFeature::Shifted shifted(const cv::Mat& soft, int dx, int dy) {
    GlyphFeature::Shifted out;
    out.soft.reserve(static_cast<std::size_t>(kGlyphWidth * kGlyphHeight));
    double sum = 0.0;
    for (int y = 0; y < kGlyphHeight; ++y) {
        const float* row = soft.ptr<float>(std::clamp(y - dy, 0, kGlyphHeight - 1));
        for (int x = 0; x < kGlyphWidth; ++x) {
            out.soft.push_back(row[std::clamp(x - dx, 0, kGlyphWidth - 1)]);
            sum += out.soft.back();
        }
    }
    out.gray = out.soft;
    const auto mean = static_cast<float>(sum / static_cast<double>(out.gray.size()));
    for (float& v : out.gray) v -= mean;
    normalize(&out.gray);
    return out;
}

// 差得最厉害的那一小块（3×3）平均差多少。整体很像、只有一处不一样的字（P 和 R、O 和 Q）靠它分开。
double worstDifference(const std::vector<float>& a, const std::vector<float>& b) {
    std::array<float, kGlyphWidth * kGlyphHeight> d;
    for (std::size_t i = 0; i < d.size(); ++i) d[i] = a[i] - b[i];
    float worst = 0.0f;
    for (int y = 1; y + 1 < kGlyphHeight; ++y) {
        const float* row = d.data() + static_cast<std::ptrdiff_t>(y) * kGlyphWidth;
        const auto column = [row](int x) {
            return row[x - kGlyphWidth] + row[x] + row[x + kGlyphWidth];
        };
        float left = column(0);
        float middle = column(1);
        for (int x = 1; x + 1 < kGlyphWidth; ++x) {
            const float right = column(x + 1);
            worst = std::max(worst, std::abs(left + middle + right));
            left = middle;
            middle = right;
        }
    }
    return worst / 9.0;
}

}  // namespace

cv::Mat normalizeGlyph(const cv::Mat& ink, const cv::Rect& box) {
    const double aspect = static_cast<double>(box.width) / box.height;
    // 四周各留一个像素。
    const double full_w = kGlyphWidth - 2;
    const double full_h = kGlyphHeight - 2;
    double w = full_w;
    double h = full_h;
    if (aspect < kMinAspect) w = std::max(2.0, full_w * aspect / kMinAspect);
    if (1.0 / aspect < kMinFlatness) h = std::max(2.0, full_h / aspect / kMinFlatness);
    // 输出像素 → 输入坐标。缩小时先按倍数模糊，免得漏掉细笔画。
    const double sx = box.width / w;
    const double sy = box.height / h;
    const cv::Rect around = cv::Rect(box.x - 3, box.y - 3, box.width + 6, box.height + 6) &
                            cv::Rect(cv::Point(), ink.size());
    cv::Mat source = ink(around);
    cv::Mat soft;
    if (sx > 1.0 || sy > 1.0) {
        cv::GaussianBlur(source, soft, cv::Size(), std::max(0.1, 0.45 * (sx - 1.0) + 0.1),
                         std::max(0.1, 0.45 * (sy - 1.0) + 0.1),
                         cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
        source = soft;
    }
    const double cx = box.x - around.x + (box.width - 1) / 2.0;
    const double cy = box.y - around.y + (box.height - 1) / 2.0;
    const cv::Matx23d map(sx, 0.0, cx - sx * (kGlyphWidth - 1) / 2.0, 0.0, sy,
                          cy - sy * (kGlyphHeight - 1) / 2.0);
    cv::Mat out;
    cv::warpAffine(source, out, map, cv::Size(kGlyphWidth, kGlyphHeight),
                   cv::INTER_LINEAR | cv::WARP_INVERSE_MAP, cv::BORDER_CONSTANT, cv::Scalar(0));
    cv::Mat pixels(out.size(), CV_8U);
    for (int y = 0; y < out.rows; ++y) {
        for (int x = 0; x < out.cols; ++x) {
            const float v = std::clamp(out.at<float>(y, x), 0.0f, 1.0f);
            pixels.at<std::uint8_t>(y, x) = static_cast<std::uint8_t>(std::lround(v * 15.0f) * 17);
        }
    }
    return pixels;
}

GlyphFeature describeGlyph(const cv::Mat& pixels, bool with_shifts) {
    GlyphFeature f;
    cv::Mat soft;
    pixels.convertTo(soft, CV_32F, 1.0 / 255.0);
    cv::GaussianBlur(soft, soft, cv::Size(3, 3), 0.8, 0.8, cv::BORDER_REPLICATE);
    f.shifts.push_back(shifted(soft, 0, 0));
    if (with_shifts) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx != 0 || dy != 0) f.shifts.push_back(shifted(soft, dx, dy));
            }
        }
    }
    return f;
}

double compareShapes(const GlyphFeature& glyph, const GlyphFeature& sample) {
    // 第一份没有平移。它差得远，挪一个像素也不会像，后面的不用比了。
    const GlyphFeature::Shifted* best = &sample.shifts[0];
    double alike = dot(glyph.shifts[0].gray, best->gray);
    if (alike < 0.4) return 0.0;
    for (const GlyphFeature::Shifted& shift : sample.shifts) {
        const double s = dot(glyph.shifts[0].gray, shift.gray);
        if (s <= alike) continue;
        alike = s;
        best = &shift;
    }
    if (alike < 0.5) return 0.0;
    // 整体差多少，加上差得最厉害的一处差多少。在合成图上量，同一个字 99.8% 在 0.63 以内，不同的字
    // （8 和 B 这种本来就难分的除外）99% 在 0.63 以上。
    const double difference = 1.0 - alike + worstDifference(glyph.shifts[0].soft, best->soft);
    return 1.0 / (1.0 + std::exp((difference - 0.66) / 0.11));
}

}  // namespace oi_read_ocr_font
