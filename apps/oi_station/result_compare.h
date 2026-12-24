// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡检查（docs/api/service-api.md 3.25）的“比较结果”：同一张图在显卡和 CPU 上各跑一遍，看两边的
// 结果是不是一样。
#pragma once

#include <vector>

#include "oi/types.h"

namespace oi {
namespace station {

// 允许差多少，见 3.25。
constexpr double kMaxBoxDiffPx = 0.5;
constexpr double kMaxScoreDiff = 0.01;
constexpr double kMaxAnomalyScoreDiff = 0.001;
constexpr double kMaxMapDiff = 0.01;

struct ResultDiff {
    int targets = 0;    // 比了几个目标
    int unmatched = 0;  // 另一边没有的
    double max_box_diff_px = 0;
    double max_score_diff = 0;
    double max_map_diff = 0;

    void add(const ResultDiff& other);
    // 检测、分割和缺陷检测允许的范围不一样。
    bool withinTolerance(bool anomaly) const;
};

// 两边的目标一一对应。分数离 threshold 不到 kMaxScoreDiff
// 的不算：可能一边刚好够、另一边刚好不够。所以 a、b 要包括分数低到 threshold - kMaxScoreDiff
// 的目标，不然会误报。
ResultDiff compareDetections(const std::vector<Detection>& a, const std::vector<Detection>& b,
                             double threshold);

// 热力图大小不一样、有 NaN 时 max_map_diff 为无穷大。
ResultDiff compareAnomaly(const AnomalyResult& a, const AnomalyResult& b);

}  // namespace station
}  // namespace oi
