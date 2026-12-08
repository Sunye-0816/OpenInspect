// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli bench 的统计与字段提取（只用标准 C++，不依赖 OpenCV）。
// 单独编成静态库 oi_cli_bench_stats，供 bench 子命令和单元测试直接链接。
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "oi/types.h"

namespace oi {
namespace cli {

// 将角度差折算到 (-180, 180]（度）。
double wrapAngleDeltaDeg(double delta_deg);

// 在线数值统计：以首个有效值为平移参考的 Welford 算法，避免大均值小方差时的精度损失。
// 非有限数（NaN / Inf）会被忽略。is_angle 为 true 时按首个有效值展开角度后再统计。
class RunningStats {
public:
    explicit RunningStats(bool is_angle = false) : is_angle_(is_angle) {}

    void add(double value);

    std::size_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    bool hasStd() const { return count_ >= 2; }

    double mean() const;
    double sampleStd() const;
    double min() const;
    double max() const;
    double range() const;

private:
    bool is_angle_ = false;
    std::size_t count_ = 0;
    double ref_ = 0.0;
    double mean_offset_ = 0.0;
    double m2_ = 0.0;
    double min_offset_ = 0.0;
    double max_offset_ = 0.0;
    double min_raw_ = 0.0;
    double max_raw_ = 0.0;
};

// 最近秩百分位：取已排序数组 sorted_values 中第 ceil(q * R) 小的值（1-based，q 在 [0, 1]）。
// 数组为空时返回 NaN。
double nearestRankPercentile(const std::vector<double>& sorted_values, double q);

struct TimingSummary {
    double mean = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double max = 0.0;
};

// 统计一组耗时的均值、p50、p95、最大值；空输入时返回全 0。
TimingSummary summarizeTimings(std::vector<double> values);

// 单次运行中从 oi::Value 抽出的一个字段样本。
struct FieldSample {
    int index = -1;  // >= 0 表示向量元素下标；-1 表示标量或按名称区分的测量
    std::string name;
    std::string unit;
    double value = 0.0;
    bool is_angle = false;
    bool has_verdict = false;
    Verdict verdict = Verdict::kUnknown;
};

// 单次运行中某个流程输出键的字段提取结果。
struct ExtractedValue {
    bool supported = false;
    bool is_vector = false;
    std::string type_name;
    std::vector<FieldSample> fields;
};

// 从 oi::Value 中按约定提取统计字段（Pose2D、Line2D、Circle2D、Measurement、double、int64）。
// Measurement 在同一输出中出现重名时，从第 2 个起依次追加 "#1"、"#2"... 区分。
ExtractedValue extractValueFields(const Value& value);

struct FieldAccumulator {
    std::string name;
    std::string unit;
    RunningStats stats;
    bool has_verdict = false;
    std::size_t pass_count = 0;
    std::size_t fail_count = 0;
    std::size_t unknown_count = 0;
};

struct GroupAccumulator {
    int index = -1;  // -1 表示不带下标的分组；>= 0 表示向量元素下标
    std::vector<FieldAccumulator> fields;
};

// 单个流程输出键跨多次运行的累计统计。
struct OutputAccumulator {
    std::string key;
    bool seen = false;
    bool supported = false;
    bool is_vector = false;
    std::string type_name;
    std::vector<GroupAccumulator> groups;  // 按 index 升序

    void addExtracted(const ExtractedValue& extracted);
};

// 按 RFC 4180 转义 CSV 字段：含逗号、双引号或换行时用双引号包裹并将内部双引号双写。
std::string csvEscape(const std::string& field);

}  // namespace cli
}  // namespace oi
