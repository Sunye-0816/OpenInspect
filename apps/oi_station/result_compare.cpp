// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "result_compare.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace oi {
namespace station {
namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();
// 差得比这还多的就不是同一个目标了。
constexpr double kSameTargetPx = 20 * kMaxBoxDiffPx;

// 四条边最多差多少像素。
double boxDiff(const Region& a, const Region& b) {
    const double dx = std::abs(a.cx - b.cx), dy = std::abs(a.cy - b.cy);
    const double dw = std::abs(a.width - b.width) / 2, dh = std::abs(a.height - b.height) / 2;
    const double diff = std::max(dx + dw, dy + dh);
    return std::isfinite(diff) ? diff : kInfinity;
}

double scoreDiff(double a, double b) {
    const double diff = std::abs(a - b);
    return std::isfinite(diff) ? diff : kInfinity;
}

}  // namespace

void ResultDiff::add(const ResultDiff& other) {
    targets += other.targets;
    unmatched += other.unmatched;
    max_box_diff_px = std::max(max_box_diff_px, other.max_box_diff_px);
    max_score_diff = std::max(max_score_diff, other.max_score_diff);
    max_map_diff = std::max(max_map_diff, other.max_map_diff);
}

bool ResultDiff::withinTolerance(bool anomaly) const {
    if (anomaly) return max_score_diff <= kMaxAnomalyScoreDiff && max_map_diff <= kMaxMapDiff;
    return unmatched == 0 && max_box_diff_px <= kMaxBoxDiffPx && max_score_diff <= kMaxScoreDiff;
}

ResultDiff compareDetections(const std::vector<Detection>& a, const std::vector<Detection>& b,
                             double threshold) {
    ResultDiff diff;
    std::vector<bool> used(b.size(), false);
    const auto clear = [threshold](const Detection& d) {
        return !(d.confidence < threshold + kMaxScoreDiff);  // NaN 也算数，会报出来
    };
    // 分数高的先挑。两边都从高到低排好了（算子的约定），这里不依赖它。
    std::vector<std::size_t> order(a.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    const auto rank = [&a](std::size_t i) {
        return std::isnan(a[i].confidence) ? -1.0f : a[i].confidence;
    };
    std::stable_sort(order.begin(), order.end(),
                     [&rank](std::size_t i, std::size_t j) { return rank(i) > rank(j); });
    for (const std::size_t i : order) {
        std::size_t best = b.size();
        double best_cost = kInfinity;
        for (std::size_t j = 0; j < b.size(); ++j) {
            if (used[j] || b[j].class_id != a[i].class_id) continue;
            const double box = boxDiff(a[i].box, b[j].box);
            if (box > kSameTargetPx) continue;
            // 同一个位置可能有几个重叠的目标，所以分数也要看。
            const double cost =
                box / kMaxBoxDiffPx + scoreDiff(a[i].confidence, b[j].confidence) / kMaxScoreDiff;
            if (cost < best_cost) {
                best_cost = cost;
                best = j;
            }
        }
        const bool counts = clear(a[i]) || (best < b.size() && clear(b[best]));
        if (best < b.size()) {
            used[best] = true;
            if (counts) {
                diff.max_box_diff_px =
                    std::max(diff.max_box_diff_px, boxDiff(a[i].box, b[best].box));
                diff.max_score_diff =
                    std::max(diff.max_score_diff, scoreDiff(a[i].confidence, b[best].confidence));
            }
        } else if (counts) {
            ++diff.unmatched;
        }
        if (counts) ++diff.targets;
    }
    for (std::size_t j = 0; j < b.size(); ++j) {
        if (used[j] || !clear(b[j])) continue;
        ++diff.targets;
        ++diff.unmatched;
    }
    return diff;
}

ResultDiff compareAnomaly(const AnomalyResult& a, const AnomalyResult& b) {
    ResultDiff diff;
    diff.max_score_diff = scoreDiff(a.score, b.score);
    const Image &x = a.heatmap, &y = b.heatmap;
    if (x.empty() || y.empty() || x.width != y.width || x.height != y.height ||
        x.depth != PixelDepth::kF32 || y.depth != PixelDepth::kF32 || x.channels != 1 ||
        y.channels != 1) {
        diff.max_map_diff = kInfinity;
        return diff;
    }
    for (int row = 0; row < x.height; ++row) {
        const std::uint8_t* p = x.data.get() + static_cast<std::ptrdiff_t>(row) * x.stride;
        const std::uint8_t* q = y.data.get() + static_cast<std::ptrdiff_t>(row) * y.stride;
        for (int col = 0; col < x.width; ++col, p += sizeof(float), q += sizeof(float)) {
            float u = 0, v = 0;
            std::memcpy(&u, p, sizeof(u));
            std::memcpy(&v, q, sizeof(v));
            diff.max_map_diff = std::max(diff.max_map_diff, scoreDiff(u, v));
        }
    }
    return diff;
}

}  // namespace station
}  // namespace oi
