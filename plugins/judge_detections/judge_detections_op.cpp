// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/calibration.h"
#include "oi/plugin_api.h"

namespace {
using oi::Point2D;
using oi::StatusCode;
using oi::Verdict;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kUnlimited = std::numeric_limits<double>::infinity();

// 两向量 (b-a)、(d-c) 张成的平行四边形面积。
double area(const Point2D& a, const Point2D& b, const Point2D& c, const Point2D& d) {
    return std::abs((b.x - a.x) * (d.y - c.y) - (b.y - a.y) * (d.x - c.x));
}

double boxArea(const oi::Region& b, const oi::CameraCalibration* calib) {
    if (b.width < 0 || b.height < 0) return kNaN;
    if (!calib) return b.width * b.height;

    // 图像上逆时针为正，y 轴向下。四边形面积是两条对角线叉积绝对值的一半。
    const double angle =
        b.kind == oi::Region::Kind::kRotatedRect ? b.angle_deg * std::acos(-1.0) / 180 : 0;
    const double c = std::cos(angle), s = std::sin(angle);
    const auto corner = [&](double u, double v, Point2D* point) {
        const double x = u * b.width, y = v * b.height;
        return oi::pixelToPlane(*calib, {b.cx + x * c + y * s, b.cy - x * s + y * c}, point);
    };
    Point2D tl, tr, bl, br;
    if (!corner(-0.5, -0.5, &tl) || !corner(0.5, -0.5, &tr) || !corner(-0.5, 0.5, &bl) ||
        !corner(0.5, 0.5, &br))
        return kNaN;
    return area(tl, br, tr, bl) / 2;
}

double maskArea(const oi::Detection& det, const oi::CameraCalibration* calib) {
    const auto& mask = det.mask;
    if (mask.depth != oi::PixelDepth::kU8 || mask.channels != 1 ||
        mask.stride < static_cast<std::size_t>(mask.width))
        return kNaN;
    double sum = 0;
    constexpr int kBlock = 64;
    for (int y = 0; y < mask.height;) {
        const int h = std::min(kBlock, mask.height - y);
        for (int x = 0; x < mask.width;) {
            const int w = std::min(kBlock, mask.width - x);
            int pixels = 0;
            for (int row = y; row < y + h; ++row) {
                const auto* p = mask.data.get() + row * mask.stride + x;
                for (int i = 0; i < w; ++i) pixels += p[i] != 0;
            }
            if (calib && pixels) {
                // 边块按实际宽高取中心。沿 x 和 y 各跨一个像素做中心差分。
                const double cx = static_cast<double>(det.mask_x) + x + (w - 1) * 0.5;
                const double cy = static_cast<double>(det.mask_y) + y + (h - 1) * 0.5;
                Point2D l, r, t, b;
                if (!oi::pixelToPlane(*calib, {cx - 0.5, cy}, &l) ||
                    !oi::pixelToPlane(*calib, {cx + 0.5, cy}, &r) ||
                    !oi::pixelToPlane(*calib, {cx, cy - 0.5}, &t) ||
                    !oi::pixelToPlane(*calib, {cx, cy + 0.5}, &b))
                    return kNaN;
                sum += pixels * area(l, r, t, b);
            } else {
                sum += pixels;
            }
            x += w;
        }
        y += h;
    }
    return sum;
}

class JudgeDetections : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "judge.detections";
        i.label = "检测结果判定";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary =
            "Judge count, largest and total area after filtering detections. Use mask pixels or "
            "box area in px², or calibrated area in mm². Failed conversion fails all checks.";
        i.inputs = {{"image", "Image", "图像"},
                    {"detections", "std::vector<Detection>", "检测结果"}};
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量值"}};
        i.params = {
            {"classes", "Comma-separated class names, empty for all", std::string{}, 0, 0,
             "类别（英文逗号分隔）"},
            {"min_area", "Ignore smaller detections", 0.0, 0, 0, "最小计入面积"},
            {"min_count", "Minimum count", std::int64_t{0}, 0, 0, "个数下限"},
            {"max_count", "Maximum count, -1 for no limit", std::int64_t{0}, 0, 0,
             "个数上限（-1 不限）"},
            {"max_area", "Maximum individual area, 0 disables check", 0.0, 0, 0,
             "单个面积上限（0 不判）"},
            {"max_total_area", "Maximum total area, 0 disables check", 0.0, 0, 0,
             "总面积上限（0 不判）"},
            {"calibration_path", "Calibration file for mm², empty for px²", std::string{}, 0, 0,
             "标定文件"},
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            ready_ = false;
            classes_.clear();
            oi::Params values;
            for (const auto& def : info().params) {
                const auto it = params.find(def.name);
                auto value = it == params.end() ? def.default_value : it->second;
                if (std::holds_alternative<double>(def.default_value)) {
                    if (const auto* n = std::get_if<std::int64_t>(&value))
                        value = static_cast<double>(*n);
                    const auto* d = std::get_if<double>(&value);
                    if (!d || !std::isfinite(*d) || *d < 0)
                        return {StatusCode::kInvalidArgument,
                                def.name + " must be finite and non-negative"};
                }
                if (value.index() != def.default_value.index())
                    return {StatusCode::kInvalidArgument, "invalid type for " + def.name};
                values.emplace(def.name, std::move(value));
            }
            const auto lo = std::get<std::int64_t>(values.at("min_count"));
            const auto hi = std::get<std::int64_t>(values.at("max_count"));
            if (lo < 0 || (hi != -1 && hi < lo))
                return {StatusCode::kInvalidArgument,
                        "require min_count >= 0 and max_count >= min_count or -1"};
            min_count_ = static_cast<double>(lo);
            max_count_ = hi == -1 ? kUnlimited : static_cast<double>(hi);
            min_area_ = std::get<double>(values.at("min_area"));
            max_area_ = std::get<double>(values.at("max_area"));
            max_total_ = std::get<double>(values.at("max_total_area"));
            std::istringstream names(std::get<std::string>(values.at("classes")));
            for (std::string name; std::getline(names, name, ',');) {
                const auto start = name.find_first_not_of(" \t\r\n");
                if (start != std::string::npos)
                    classes_.push_back(
                        name.substr(start, name.find_last_not_of(" \t\r\n") - start + 1));
            }
            const auto& path = std::get<std::string>(values.at("calibration_path"));
            calibrated_ = !path.empty();
            if (calibrated_) {
                const auto st = oi::loadCalibrationFile(path, &calib_);
                if (!st.ok()) return {st.code(), "calibration_path: " + st.message()};
            }
            ready_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!ready_)
                return {StatusCode::kFailedPrecondition, "judge.detections is not initialized"};
            if (in.size() != 2 || out.size() != 1)
                return {StatusCode::kInvalidArgument, "expected image, detections and one output"};
            const auto* image = ctx.get<oi::Image>(in[0]);
            const auto* detections = ctx.get<std::vector<oi::Detection>>(in[1]);
            if (!image || image->empty()) return {StatusCode::kNotFound, "no image at " + in[0]};
            if (!detections) return {StatusCode::kNotFound, "no detections at " + in[1]};
            if (calibrated_) {
                if (image->width != calib_.image_width || image->height != calib_.image_height)
                    return {StatusCode::kInvalidArgument, "image size does not match calibration"};
                if (!image->camera_id.empty() && !calib_.camera_id.empty() &&
                    image->camera_id != calib_.camera_id)
                    return {StatusCode::kInvalidArgument, "camera_id does not match calibration"};
            }
            const auto* calib = calibrated_ ? &calib_ : nullptr;
            double count = 0, largest = 0, total = 0;
            for (const auto& det : *detections) {
                if (!classes_.empty() &&
                    std::find(classes_.begin(), classes_.end(), det.class_name) == classes_.end())
                    continue;
                const double a = det.mask.empty() ? boxArea(det.box, calib) : maskArea(det, calib);
                if (!std::isfinite(a)) {
                    // 面积未知时不能按最小面积剔除，也不能让后续有效目标掩盖错误。
                    largest = total = kNaN;
                } else {
                    if (a < min_area_) continue;
                    largest = std::max(largest, a);
                    total += a;
                }
                ++count;
            }
            const bool invalid = !std::isfinite(total);
            const auto check = [invalid](double value, double lower, double upper) {
                return invalid || value < lower || value > upper ? Verdict::kFail : Verdict::kPass;
            };
            const auto measure = [&](const char* name, double value, double limit) {
                return oi::Measurement{
                    name,
                    invalid ? kNaN : value,
                    calibrated_ ? "mm²" : "px²",
                    0,
                    limit == 0 ? kUnlimited : limit,
                    !invalid && limit == 0 ? Verdict::kUnknown : check(value, 0, limit)};
            };
            ctx.set(out[0],
                    std::vector<oi::Measurement>{{"count", count, "", min_count_, max_count_,
                                                  check(count, min_count_, max_count_)},
                                                 measure("max_area", largest, max_area_),
                                                 measure("total_area", total, max_total_)});
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        }
    }

private:
    bool ready_ = false, calibrated_ = false;
    oi::CameraCalibration calib_;
    std::vector<std::string> classes_;
    double min_area_ = 0, min_count_ = 0, max_count_ = 0, max_area_ = 0, max_total_ = 0;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<JudgeDetections>(); }
}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
