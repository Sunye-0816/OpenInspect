// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "bench_stats.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <variant>

#include "oi/flow.h"

namespace oi {
namespace cli {

namespace {

constexpr double kPi = 3.14159265358979323846;

double lineAngleDeg(const Point2D& p1, const Point2D& p2) {
    const double dx = p2.x - p1.x;
    const double dy = p2.y - p1.y;
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0 && dy == 0.0)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double deg = std::atan2(-dy, dx) * (180.0 / kPi);
    if (deg <= -180.0) deg = 180.0;
    return deg == 0.0 ? 0.0 : deg;
}

void appendPoseFields(const Pose2D& p, int index, std::vector<FieldSample>* out) {
    out->push_back({index, "x_px", "px", p.x_px, false, false, Verdict::kUnknown});
    out->push_back({index, "y_px", "px", p.y_px, false, false, Verdict::kUnknown});
    out->push_back({index, "angle_deg", "deg", p.angle_deg, true, false, Verdict::kUnknown});
    out->push_back({index, "score", "", p.score, false, false, Verdict::kUnknown});
    if (p.has_physical) {
        out->push_back({index, "x_mm", "mm", p.x_mm, false, false, Verdict::kUnknown});
        out->push_back({index, "y_mm", "mm", p.y_mm, false, false, Verdict::kUnknown});
    }
}

void appendLineFields(const Line2D& l, int index, std::vector<FieldSample>* out) {
    const double mid_x_px = 0.5 * (l.p1_px.x + l.p2_px.x);
    const double mid_y_px = 0.5 * (l.p1_px.y + l.p2_px.y);
    const double angle = lineAngleDeg(l.p1_px, l.p2_px);
    const char* rms_unit = l.has_physical ? "mm" : "px";
    out->push_back({index, "mid_x_px", "px", mid_x_px, false, false, Verdict::kUnknown});
    out->push_back({index, "mid_y_px", "px", mid_y_px, false, false, Verdict::kUnknown});
    out->push_back({index, "angle_deg", "deg", angle, true, false, Verdict::kUnknown});
    out->push_back({index, "rms", rms_unit, l.rms, false, false, Verdict::kUnknown});
    out->push_back({index, "score", "", l.score, false, false, Verdict::kUnknown});
    if (l.has_physical) {
        const double mid_x_mm = 0.5 * (l.p1_mm.x + l.p2_mm.x);
        const double mid_y_mm = 0.5 * (l.p1_mm.y + l.p2_mm.y);
        out->push_back({index, "mid_x_mm", "mm", mid_x_mm, false, false, Verdict::kUnknown});
        out->push_back({index, "mid_y_mm", "mm", mid_y_mm, false, false, Verdict::kUnknown});
    }
}

void appendCircleFields(const Circle2D& c, int index, std::vector<FieldSample>* out) {
    const char* rms_unit = c.has_physical ? "mm" : "px";
    out->push_back({index, "center_x_px", "px", c.center_px.x, false, false, Verdict::kUnknown});
    out->push_back({index, "center_y_px", "px", c.center_px.y, false, false, Verdict::kUnknown});
    out->push_back({index, "radius_px", "px", c.radius_px, false, false, Verdict::kUnknown});
    out->push_back({index, "rms", rms_unit, c.rms, false, false, Verdict::kUnknown});
    out->push_back({index, "score", "", c.score, false, false, Verdict::kUnknown});
    if (c.has_physical) {
        out->push_back(
            {index, "center_x_mm", "mm", c.center_mm.x, false, false, Verdict::kUnknown});
        out->push_back(
            {index, "center_y_mm", "mm", c.center_mm.y, false, false, Verdict::kUnknown});
        out->push_back({index, "radius_mm", "mm", c.radius_mm, false, false, Verdict::kUnknown});
    }
}

GroupAccumulator& findOrInsertGroup(std::vector<GroupAccumulator>* groups, int index) {
    auto it = std::lower_bound(groups->begin(), groups->end(), index,
                               [](const GroupAccumulator& g, int idx) { return g.index < idx; });
    if (it == groups->end() || it->index != index) {
        it = groups->insert(it, GroupAccumulator{index, {}});
    }
    return *it;
}

FieldAccumulator& findOrAppendField(GroupAccumulator* group, const FieldSample& sample) {
    for (auto& f : group->fields) {
        if (f.name == sample.name) {
            if (f.unit.empty() && !sample.unit.empty()) f.unit = sample.unit;
            return f;
        }
    }
    group->fields.push_back(FieldAccumulator{
        sample.name, sample.unit, RunningStats(sample.is_angle), sample.has_verdict, 0, 0, 0});
    return group->fields.back();
}

}  // namespace

double wrapAngleDeltaDeg(double delta_deg) {
    double r = std::fmod(delta_deg, 360.0);
    if (r <= -180.0) r += 360.0;
    if (r > 180.0) r -= 360.0;
    if (r <= -180.0) r = 180.0;
    return r == 0.0 ? 0.0 : r;
}

void RunningStats::add(double value) {
    if (!std::isfinite(value)) return;
    if (count_ == 0) {
        count_ = 1;
        ref_ = value;
        mean_offset_ = 0.0;
        m2_ = 0.0;
        min_offset_ = 0.0;
        max_offset_ = 0.0;
        min_raw_ = value;
        max_raw_ = value;
        return;
    }
    const double y = is_angle_ ? wrapAngleDeltaDeg(value - ref_) : (value - ref_);
    ++count_;
    const double delta = y - mean_offset_;
    mean_offset_ += delta / static_cast<double>(count_);
    const double delta2 = y - mean_offset_;
    m2_ += delta * delta2;
    if (y < min_offset_) min_offset_ = y;
    if (y > max_offset_) max_offset_ = y;
    if (!is_angle_) {
        if (value < min_raw_) min_raw_ = value;
        if (value > max_raw_) max_raw_ = value;
    }
}

double RunningStats::mean() const {
    if (count_ == 0) return std::numeric_limits<double>::quiet_NaN();
    return ref_ + mean_offset_;
}

double RunningStats::sampleStd() const {
    if (count_ < 2) return std::numeric_limits<double>::quiet_NaN();
    const double var = m2_ / static_cast<double>(count_ - 1);
    return std::sqrt(var < 0.0 ? 0.0 : var);
}

double RunningStats::min() const {
    if (count_ == 0) return std::numeric_limits<double>::quiet_NaN();
    return is_angle_ ? (ref_ + min_offset_) : min_raw_;
}

double RunningStats::max() const {
    if (count_ == 0) return std::numeric_limits<double>::quiet_NaN();
    return is_angle_ ? (ref_ + max_offset_) : max_raw_;
}

double RunningStats::range() const {
    if (count_ == 0) return std::numeric_limits<double>::quiet_NaN();
    return is_angle_ ? (max_offset_ - min_offset_) : (max_raw_ - min_raw_);
}

double nearestRankPercentile(const std::vector<double>& sorted_values, double q) {
    if (sorted_values.empty()) return std::numeric_limits<double>::quiet_NaN();
    const double clamped = std::clamp(q, 0.0, 1.0);
    const double rank_d = std::ceil(clamped * static_cast<double>(sorted_values.size()));
    std::size_t rank = static_cast<std::size_t>(rank_d);
    if (rank < 1) rank = 1;
    if (rank > sorted_values.size()) rank = sorted_values.size();
    return sorted_values[rank - 1];
}

TimingSummary summarizeTimings(std::vector<double> values) {
    TimingSummary s;
    if (values.empty()) return s;
    RunningStats stats;
    for (double v : values) stats.add(v);
    std::sort(values.begin(), values.end());
    s.mean = stats.mean();
    s.p50 = nearestRankPercentile(values, 0.5);
    s.p95 = nearestRankPercentile(values, 0.95);
    s.max = values.back();
    return s;
}

ExtractedValue extractValueFields(const Value& value) {
    ExtractedValue result;
    result.type_name = valueTypeName(value);

    if (const auto* p = std::get_if<Pose2D>(&value)) {
        result.supported = true;
        appendPoseFields(*p, -1, &result.fields);
    } else if (const auto* poses = std::get_if<std::vector<Pose2D>>(&value)) {
        result.supported = true;
        result.is_vector = true;
        for (std::size_t i = 0; i < poses->size(); ++i) {
            appendPoseFields((*poses)[i], static_cast<int>(i), &result.fields);
        }
    } else if (const auto* lines = std::get_if<std::vector<Line2D>>(&value)) {
        result.supported = true;
        result.is_vector = true;
        for (std::size_t i = 0; i < lines->size(); ++i) {
            appendLineFields((*lines)[i], static_cast<int>(i), &result.fields);
        }
    } else if (const auto* circles = std::get_if<std::vector<Circle2D>>(&value)) {
        result.supported = true;
        result.is_vector = true;
        for (std::size_t i = 0; i < circles->size(); ++i) {
            appendCircleFields((*circles)[i], static_cast<int>(i), &result.fields);
        }
    } else if (const auto* ms = std::get_if<std::vector<Measurement>>(&value)) {
        result.supported = true;
        result.is_vector = true;
        std::unordered_map<std::string, std::size_t> name_counts;
        for (const auto& m : *ms) {
            const std::size_t seen = name_counts[m.name]++;
            std::string field_name = m.name;
            if (seen > 0) field_name += "#" + std::to_string(seen);
            result.fields.push_back(
                {-1, std::move(field_name), m.unit, m.value, false, true, m.verdict});
        }
    } else if (const auto* d = std::get_if<double>(&value)) {
        result.supported = true;
        result.fields.push_back({-1, "value", "", *d, false, false, Verdict::kUnknown});
    } else if (const auto* i64 = std::get_if<std::int64_t>(&value)) {
        result.supported = true;
        result.fields.push_back(
            {-1, "value", "", static_cast<double>(*i64), false, false, Verdict::kUnknown});
    }
    return result;
}

void OutputAccumulator::addExtracted(const ExtractedValue& extracted) {
    if (!seen) {
        seen = true;
        supported = extracted.supported;
        is_vector = extracted.is_vector;
        type_name = extracted.type_name;
    }
    if (!extracted.supported) return;
    for (const auto& sample : extracted.fields) {
        GroupAccumulator& group = findOrInsertGroup(&groups, sample.index);
        FieldAccumulator& field = findOrAppendField(&group, sample);
        field.stats.add(sample.value);
        if (sample.has_verdict) {
            field.has_verdict = true;
            switch (sample.verdict) {
                case Verdict::kPass:
                    ++field.pass_count;
                    break;
                case Verdict::kFail:
                    ++field.fail_count;
                    break;
                case Verdict::kUnknown:
                    ++field.unknown_count;
                    break;
            }
        }
    }
}

std::string csvEscape(const std::string& field) {
    bool needs_quote = false;
    for (char c : field) {
        if (c == ',' || c == '"' || c == '\r' || c == '\n') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) return field;
    std::string out;
    out.reserve(field.size() + 2);
    out.push_back('"');
    for (char c : field) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

}  // namespace cli
}  // namespace oi
