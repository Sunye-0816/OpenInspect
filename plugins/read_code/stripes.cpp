// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "stripes.h"

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>

namespace oi {
namespace code {
namespace {

// 每列中间一段的平均值。
std::vector<float> columnProfile(const cv::Mat& upright) {
    const int skip = upright.rows / 5;
    cv::Mat mean;
    cv::reduce(upright.rowRange(skip, upright.rows - skip), mean, 0, cv::REDUCE_AVG, CV_32F);
    return {mean.ptr<float>(0), mean.ptr<float>(0) + mean.cols};
}

// 条纹里面的暗和亮：第 10、第 90 百分位。
std::pair<float, float> darkAndLight(const std::vector<float>& profile, double margin) {
    const auto n = static_cast<int>(profile.size());
    const int skip = std::clamp(static_cast<int>(margin), 0, std::max(0, n / 2 - 1));
    std::vector<float> inside(profile.begin() + skip, profile.end() - skip);
    std::sort(inside.begin(), inside.end());
    return {inside[inside.size() / 10], inside[inside.size() - 1 - inside.size() / 10]};
}

// 对比度低、条又宽的码会断成几段：方向相同、左右挨着、上下对得齐的接成一块。
std::vector<Stripes> joinPieces(std::vector<Stripes> pieces) {
    std::vector<Stripes> joined;
    while (!pieces.empty()) {
        Stripes s = pieces.front();
        pieces.erase(pieces.begin());
        for (std::size_t i = 0; i < pieces.size();) {
            const Stripes& p = pieces[i];
            const cv::Point2d u = s.u(), d = p.center - s.center;
            const double turn = std::abs(std::remainder(p.angle - s.angle, CV_PI));
            const double height = std::max(s.height, p.height);
            const double along = d.dot(u), across = d.dot(s.v());
            const double gap = std::abs(along) - 0.5 * (s.length + p.length);
            if (turn > 0.1 || gap > 0.5 * height || std::abs(across) > 0.25 * height ||
                std::min(s.height, p.height) < 0.5 * height) {
                ++i;
                continue;
            }
            const double left = std::min(-0.5 * s.length, along - 0.5 * p.length);
            const double right = std::max(0.5 * s.length, along + 0.5 * p.length);
            s.center += u * (0.5 * (left + right));
            s.length = right - left;
            s.height = height;
            pieces.erase(pieces.begin() + static_cast<std::ptrdiff_t>(i));
            i = 0;  // 变长了，前面跳过的也许接得上了
        }
        joined.push_back(s);
    }
    return joined;
}

// 分成小格算梯度的结构张量，条码那里方向非常一致；把方向相近的相邻格子连成块。
std::vector<Stripes> findPieces(const cv::Mat& gray) {
    const int cell = std::clamp(std::max(gray.cols, gray.rows) / 160, 8, 16);
    const int cols = gray.cols / cell;
    const int rows = gray.rows / cell;
    std::vector<Stripes> found;
    if (cols < 3 || rows < 1) return found;
    cv::Mat smooth, gx, gy;
    cv::GaussianBlur(gray, smooth, {3, 3}, 0);
    cv::Sobel(smooth, gx, CV_32F, 1, 0, 3, 1.0 / 8);
    cv::Sobel(smooth, gy, CV_32F, 0, 1, 3, 1.0 / 8);
    const cv::Rect used(0, 0, cols * cell, rows * cell);
    const auto shrink = [&](const cv::Mat& a, const cv::Mat& b) {
        cv::Mat product, small, soft;
        cv::multiply(a, b, product);
        cv::resize(product(used), small, {cols, rows}, 0, 0, cv::INTER_AREA);
        cv::blur(small, soft, {3, 3});
        return soft;
    };
    const cv::Mat xx = shrink(gx, gx), yy = shrink(gy, gy), xy = shrink(gx, gy);

    // 每格方向的 2 倍角单位向量，免得 0 和 180 度算成两个方向；label 为 0 的格子等着连成块。
    cv::Mat dir(rows, cols, CV_32FC2, cv::Scalar::all(0));
    cv::Mat label(rows, cols, CV_32S, cv::Scalar::all(-1));
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const float d = xx.at<float>(y, x) - yy.at<float>(y, x);
            const float c = 2.0f * xy.at<float>(y, x);
            const float energy = xx.at<float>(y, x) + yy.at<float>(y, x);
            const float n = std::sqrt(d * d + c * c);
            constexpr float kMinEnergy = 1.0f;  // 再低只剩光照的渐变
            if (energy < kMinEnergy || n < 0.7f * energy) continue;
            dir.at<cv::Vec2f>(y, x) = {d / n, c / n};
            label.at<int>(y, x) = 0;
        }
    }
    std::vector<cv::Point> stack, cells;
    int next = 0;
    for (int y0 = 0; y0 < rows; ++y0) {
        for (int x0 = 0; x0 < cols; ++x0) {
            if (label.at<int>(y0, x0) != 0) continue;
            ++next;
            cells.clear();
            stack.assign(1, {x0, y0});
            label.at<int>(y0, x0) = next;
            while (!stack.empty()) {
                const cv::Point p = stack.back();
                stack.pop_back();
                cells.push_back(p);
                const cv::Vec2f here = dir.at<cv::Vec2f>(p);
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const cv::Point q(p.x + dx, p.y + dy);
                        if (q.x < 0 || q.y < 0 || q.x >= cols || q.y >= rows) continue;
                        // 相邻两格的方向差不超过约 10 度。
                        if (label.at<int>(q) != 0 || here.dot(dir.at<cv::Vec2f>(q)) < 0.94f) {
                            continue;
                        }
                        label.at<int>(q) = next;
                        stack.push_back(q);
                    }
                }
            }
            if (cells.size() < 4) continue;
            double d = 0.0, c = 0.0;
            for (const auto& p : cells) {
                d += xx.at<float>(p) - yy.at<float>(p);
                c += 2.0 * xy.at<float>(p);
            }
            Stripes s;
            s.angle = 0.5 * std::atan2(c, d);
            const cv::Point2d u = s.u(), v = s.v();
            double u0 = 1e9, u1 = -1e9, v0 = 1e9, v1 = -1e9;
            for (const auto& p : cells) {
                const cv::Point2d at((p.x + 0.5) * cell - 0.5, (p.y + 0.5) * cell - 0.5);
                u0 = std::min(u0, at.dot(u));
                u1 = std::max(u1, at.dot(u));
                v0 = std::min(v0, at.dot(v));
                v1 = std::max(v1, at.dot(v));
            }
            s.center = u * (0.5 * (u0 + u1)) + v * (0.5 * (v0 + v1));
            s.length = u1 - u0 + cell;
            s.height = v1 - v0 + cell;
            found.push_back(s);
        }
    }
    std::sort(found.begin(), found.end(), [](const Stripes& a, const Stripes& b) {
        return a.length * a.height > b.length * b.height;
    });
    if (found.size() > 200) found.resize(200);  // 满是纹理的图上会有很多小块
    found = joinPieces(std::move(found));
    found.erase(std::remove_if(found.begin(), found.end(),
                               [&](const Stripes& s) { return s.length < 3 * cell; }),
                found.end());
    return found;
}

}  // namespace

cv::Point2d Stripes::u() const { return {std::cos(angle), std::sin(angle)}; }
cv::Point2d Stripes::v() const { return {-std::sin(angle), std::cos(angle)}; }

bool Stripes::contains(const cv::Point2d& p) const {
    const cv::Point2d d = p - center;
    return std::abs(d.dot(u())) <= 0.5 * length && std::abs(d.dot(v())) <= 0.5 * height;
}

std::vector<Stripes> findStripes(const cv::Mat& gray, std::size_t limit) {
    std::vector<Stripes> found = findPieces(gray);
    if (std::min(gray.cols, gray.rows) >= 400) {
        // 条很宽、对比度又低的，缩小一半才看得出是条纹。
        cv::Mat half;
        cv::resize(gray, half, {}, 0.5, 0.5, cv::INTER_AREA);
        for (Stripes s : findPieces(half)) {
            s.center = s.center * 2.0 + cv::Point2d(0.5, 0.5);
            s.length *= 2.0;
            s.height *= 2.0;
            const bool known = std::any_of(found.begin(), found.end(), [&](const Stripes& other) {
                return other.contains(s.center) && other.length > 0.8 * s.length;
            });
            if (!known) found.push_back(s);
        }
    }
    std::sort(found.begin(), found.end(), [](const Stripes& a, const Stripes& b) {
        return a.length * a.height > b.length * b.height;
    });
    if (found.size() > limit) found.resize(limit);
    return found;
}

cv::Mat cropStripes(const cv::Mat& gray, const Stripes& s, double margin, double scale,
                    cv::Matx23d& to_source) {
    const cv::Size size(std::max(1, static_cast<int>((s.length + 2 * margin) * scale)),
                        std::max(8, static_cast<int>(s.height * scale)));
    const cv::Point2d du = s.u() * (1.0 / scale), dv = s.v() * (1.0 / scale);
    const cv::Point2d origin =
        s.center - du * (0.5 * (size.width - 1)) - dv * (0.5 * (size.height - 1));
    to_source = {du.x, dv.x, origin.x, du.y, dv.y, origin.y};
    cv::Mat upright;
    cv::warpAffine(gray, upright, to_source, size, cv::INTER_CUBIC | cv::WARP_INVERSE_MAP,
                   cv::BORDER_REPLICATE);
    return upright;
}

bool looksLikeBars(const cv::Mat& upright) {
    if (upright.cols < 8 || upright.rows < 8) return false;
    // 中间附近、相隔几行的两段，各自取平均。条歪几度时，离得近才对得上。
    const int middle = upright.rows / 2;
    const int gap = upright.rows >= 24 ? 4 : 1, band = std::min(8, middle - gap);
    cv::Mat means[2], changes[2];
    cv::reduce(upright.rowRange(middle - gap - band, middle - gap), means[0], 0, cv::REDUCE_AVG,
               CV_32F);
    cv::reduce(upright.rowRange(middle + gap, middle + gap + band), means[1], 0, cv::REDUCE_AVG,
               CV_32F);
    for (int i = 0; i < 2; ++i) {
        cv::subtract(means[i].colRange(2, upright.cols), means[i].colRange(0, upright.cols - 2),
                     changes[i]);
    }
    const double size = cv::norm(changes[0]) * cv::norm(changes[1]);
    return size > 0.0 && changes[0].dot(changes[1]) > 0.4 * size;
}

Stripes refineHeight(const cv::Mat& gray, const Stripes& rough, const cv::Point2d& start) {
    constexpr double kExtra = 16.0;
    Stripes s = rough;
    Stripes wide = s;
    wide.height += 2 * kExtra;
    cv::Matx23d to_source;
    const cv::Mat upright = cropStripes(gray, wide, 0.0, 1.0, to_source);
    // 每行左右两点差多少：条里大，条的上下外面小。先沿着条平滑，压掉噪声。
    cv::Mat smooth, diff, rows;
    cv::blur(upright, smooth, {1, 7});
    cv::absdiff(smooth.colRange(2, smooth.cols), smooth.colRange(0, smooth.cols - 2), diff);
    cv::reduce(diff, rows, 1, cv::REDUCE_AVG, CV_32F);
    std::vector<float> sorted(rows.begin<float>(), rows.end<float>());
    std::sort(sorted.begin(), sorted.end());
    const float inside = sorted[sorted.size() * 7 / 10];
    const float limit = 0.5f * (inside + sorted.front());
    const double at = (start - s.center).dot(s.v()) + 0.5 * (upright.rows - 1);
    int top = std::clamp(static_cast<int>(std::lround(at)), 0, upright.rows - 1);
    int bottom = top;
    if (rows.at<float>(top) < limit) return s;
    while (top > 0 && rows.at<float>(top - 1) >= limit) --top;
    while (bottom + 1 < upright.rows && rows.at<float>(bottom + 1) >= limit) ++bottom;
    s.height = bottom - top + 1;
    s.center += s.v() * (0.5 * (top + bottom) - 0.5 * (upright.rows - 1));
    return s;
}

cv::Mat stretchStripes(const cv::Mat& upright, double margin) {
    const std::vector<float> profile = columnProfile(upright);
    const auto [dark, light] = darkAndLight(profile, margin);
    const double gain = 255.0 / std::max(4.0f, light - dark);
    cv::Mat stretched;
    upright.convertTo(stretched, CV_8U, gain, -dark * gain);
    const float middle = 0.5f * (dark + light);
    int left = 0, right = stretched.cols;
    while (left < right && profile[static_cast<std::size_t>(left)] < middle) ++left;
    while (right > left && profile[static_cast<std::size_t>(right) - 1] < middle) --right;
    stretched.colRange(0, left).setTo(255);
    stretched.colRange(right, stretched.cols).setTo(255);
    return stretched;
}

bool hasBarsOutside(const cv::Mat& gray, const Stripes& s, double from, double to) {
    // 条纹两头再多看一段：断开的条码，条纹可能只找到一半。
    const double margin = 24.0 + 0.2 * s.length;
    cv::Matx23d to_source;
    const cv::Mat upright = cropStripes(gray, s, margin, 1.0, to_source);
    const std::vector<float> profile = columnProfile(upright);
    const auto [dark, light] = darkAndLight(profile, margin);
    const float low = dark + 0.35f * (light - dark), high = dark + 0.65f * (light - dark);
    const double start = s.center.dot(s.u()) - 0.5 * (upright.cols - 1);
    // 两边各数一数明暗变了几次。标签的边最多变两次，条码剩下的一段要多得多。
    int changes[2] = {0, 0};
    int last[2] = {0, 0};
    for (std::size_t i = 0; i < profile.size(); ++i) {
        const double at = start + static_cast<double>(i);
        const int side = at < from - 2.0 ? 0 : at > to + 2.0 ? 1 : -1;
        const int level = profile[i] < low ? -1 : profile[i] > high ? 1 : 0;
        if (side < 0 || level == 0) continue;
        if (last[side] != 0 && last[side] != level) ++changes[side];
        last[side] = level;
    }
    return changes[0] > 3 || changes[1] > 3;
}

bool isEvenStripes(const cv::Mat& gray, const cv::Point2d (&corners)[4], int bars) {
    // 从左到右、中间几行的平均，减去附近的平均。
    const cv::Point2d left = 0.5 * (corners[0] + corners[3]);
    const cv::Point2d right = 0.5 * (corners[1] + corners[2]);
    const cv::Point2d down = corners[3] - corners[0];
    const double length = cv::norm(right - left), height = cv::norm(down);
    if (length < 2.0 * bars) return false;
    const int cols = std::max(16 * bars, static_cast<int>(length));
    const int rows = std::clamp(static_cast<int>(0.5 * height), 1, 15);
    const cv::Point2d dx = (right - left) * (1.0 / cols);
    const cv::Point2d dy = height > 0.0 ? down * (1.0 / height) : cv::Point2d();
    const cv::Point2d origin = left + 0.5 * (down - dy * (rows - 1));
    const cv::Matx23d to_source(dx.x, dy.x, origin.x, dx.y, dy.y, origin.y);
    cv::Mat band, profile, around;
    cv::warpAffine(gray, band, to_source, {cols, rows}, cv::INTER_LINEAR | cv::WARP_INVERSE_MAP,
                   cv::BORDER_REPLICATE);
    cv::reduce(band, profile, 0, cv::REDUCE_AVG, CV_32F);
    const double pitch = cols / (bars - 0.5);
    cv::blur(profile, around, {static_cast<int>(4.0 * pitch) | 1, 1});
    profile -= around;
    // 错开一条的距离再和自己比：等宽的条纹对得上。读出来的两头会差一点，距离也试几种。
    double best = 0.0;
    const int least = static_cast<int>(0.95 * pitch), most = static_cast<int>(1.05 * pitch) + 1;
    for (int shift = least; shift <= most; ++shift) {
        const cv::Mat a = profile.colRange(0, cols - shift), b = profile.colRange(shift, cols);
        const double size = cv::norm(a) * cv::norm(b);
        if (size > 0.0) best = std::max(best, a.dot(b) / size);
    }
    return best > 0.62;
}

}  // namespace code
}  // namespace oi
