// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素找圆算子（measure.find_circle 与 measure.find_circle_fixtured）：
// 沿期望圆弧均匀布置 N 把圆弧卡尺（在同一半径上沿弧平均，避免矩形采样的曲率收缩偏差），
// 用 oi::edge::EdgeExtractor::extractArc 提取各卡尺边缘点，再由 oi::geom::RobustCircleFitter
// 稳健拟合圆。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fit_common.h"
#include "oi/cv_bridge.h"
#include "oi/edge_core.h"
#include "oi/geom_fit.h"
#include "oi/plugin_api.h"

namespace oi_measure_fit {

namespace {

class FindCircleOp : public oi::IOperator {
public:
    explicit FindCircleOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "measure.find_circle_fixtured" : "measure.find_circle";
        i.label = fixtured_ ? "找圆（跟随定位）" : "找圆";
        i.version = "0.1.0";
        i.license = "Apache-2.0 AND Zlib";
        const std::string common_summary =
            "places num_calipers arc calipers at phi_k = start_angle_deg + (k+0.5)*span_deg/N "
            "(CCW-positive in image) using constant-radius arc sampling via oi::edge_core "
            "(eliminating the W^2/(24R) curvature bias of rectangular calipers), searches outward "
            "or inward along the radius, and robustly fits a circle via "
            "oi::geom::RobustCircleFitter; measurement is diameter 2*r in px (or measurement-plane "
            "mm refit via oi::geom::fitCircle when calibration_path is set)";
        if (fixtured_) {
            i.summary =
                "Fixtured subpixel circle finder relative to poses[pose_index]: transforms center "
                "(center_x, center_y) by pose (p + scale*R(angle)*v), offsets start_angle_deg by "
                "pose.angle_deg, scales radius/search_length/projection_length by scale, " +
                common_summary;
            i.inputs = {{"image", "Image", "图像"}, {"poses", "std::vector<Pose2D>", "定位位姿"}};
        } else {
            i.summary =
                "Subpixel circle finder in image coordinates around (center_x, center_y) with "
                "nominal radius: " +
                common_summary;
            i.inputs = {{"image", "Image", "图像"}};
        }
        i.outputs = {
            {"circles", "std::vector<Circle2D>", "圆"},
            {"measurements", "std::vector<Measurement>", "测量值"},
            {"edges", "std::vector<Pose2D>", "边缘点"},
            {"outliers", "std::vector<Pose2D>", "离群点"},
        };
        const std::vector<oi::ParamChoice> direction_choices = {{"outward", "由内向外"},
                                                                {"inward", "由外向内"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"center_x", "Expected circle center X (image px or fixture px)", 0.0, 0.0, 0.0,
             "圆心 X", "px"},
            {"center_y", "Expected circle center Y (image px or fixture px)", 0.0, 0.0, 0.0,
             "圆心 Y", "px"},
            {"radius", "Expected circle radius (px)", 50.0, 1.0, 100000.0, "半径", "px"},
            {"start_angle_deg", "Arc start angle in degrees (CCW-positive in image)", 0.0, -360.0,
             360.0, "起始角度", "°"},
            {"span_deg", "Arc angular span in degrees (360 for a full circle)", 360.0, 1.0, 360.0,
             "圆弧角度", "°"},
            {"search_direction", "Radial search direction: outward or inward",
             std::string("outward"), 0.0, 0.0, "搜索方向", "", direction_choices},
        };
        // 测量值是直径，单位随有没有标定文件变（px 或 mm），所以上下限不写单位。
        appendCommonParamDefs(&i.params, 16, 3, 4, "circle",
                              "px, or mm when calibration_path is set", "", fixtured_);
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            double cx = 0.0, cy = 0.0, radius = 50.0, start_ang = 0.0, span = 360.0;
            std::string dir_str;
            oi::Status st = readDoubleParam(params, "center_x", 0.0, &cx);
            if (!st.ok()) return st;
            if (!(st = readDoubleParam(params, "center_y", 0.0, &cy)).ok()) return st;
            if (!(st = readDoubleParam(params, "radius", 50.0, &radius)).ok()) return st;
            if (!(st = readDoubleParam(params, "start_angle_deg", 0.0, &start_ang)).ok()) return st;
            if (!(st = readDoubleParam(params, "span_deg", 360.0, &span)).ok()) return st;
            if (!(st = readStringParam(params, "search_direction", "outward", &dir_str)).ok())
                return st;

            if (!(st = checkRange(radius, 1.0, 100000.0, "radius", "[1, 100000]")).ok()) return st;
            if (!(st = checkRange(start_ang, -360.0, 360.0, "start_angle_deg", "[-360, 360]")).ok())
                return st;
            if (!(st = checkRange(span, 1.0, 360.0, "span_deg", "[1, 360]")).ok()) return st;

            bool outward = true;
            if (dir_str == "outward") {
                outward = true;
            } else if (dir_str == "inward") {
                outward = false;
            } else {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'search_direction' must be 'outward' or 'inward'"};
            }

            CommonFitParams common;
            st = parseCommonParams(params, 16, 3, 4, "circle", fixtured_, &common);
            if (!st.ok()) return st;

            // 搜索线段不能穿过圆心：search_length 必须小于 2 * radius，避免圆弧采样落到圆心对侧。
            if (common.search_length >= 2.0 * radius) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'search_length' must be < 2 * 'radius'"};
            }

            if (!extractor_.configure(common.sigma, common.min_contrast)) {
                return {oi::StatusCode::kInvalidArgument,
                        "failed to configure edge extractor with 'sigma'/'min_contrast'"};
            }
            extractor_.reserve(static_cast<int>(std::lround(common.search_length)),
                               static_cast<int>(std::lround(common.projection_length)),
                               /*reserve_arc_maps=*/true);

            const std::size_t n = static_cast<std::size_t>(common.num_calipers);
            fitter_.reserve(n);
            found_pts_.reserve(n);
            found_poses_.reserve(n);
            inlier_mask_.reserve(n);
            inlier_mm_pts_.reserve(n);

            center_x_ = cx;
            center_y_ = cy;
            radius_ = radius;
            start_angle_deg_ = start_ang;
            span_deg_ = span;
            outward_ = outward;
            common_ = std::move(common);
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "find_circle operator must be initialized before run"};
            }
            const std::size_t expected_in = fixtured_ ? 2 : 1;
            if (in.size() != expected_in || out.size() != 4) {
                return {oi::StatusCode::kInvalidArgument,
                        fixtured_ ? "expects 2 inputs (image, poses) and 4 outputs"
                                  : "expects 1 input (image) and 4 outputs"};
            }

            const auto* img = ctx.get<oi::Image>(in[0]);
            if (img == nullptr || img->empty()) {
                return {oi::StatusCode::kNotFound, "no image at " + in[0]};
            }
            const oi::Status img_st =
                validateImageAndCalibration(*img, common_.has_calibration, common_.calib);
            if (!img_st.ok()) return img_st;

            double cx = center_x_;
            double cy = center_y_;
            double radius = radius_;
            double start_ang = start_angle_deg_;
            double search_len = common_.search_length;
            double proj_len = common_.projection_length;

            if (fixtured_) {
                const auto* poses = ctx.get<std::vector<oi::Pose2D>>(in[1]);
                if (poses == nullptr) {
                    return {oi::StatusCode::kNotFound, "no poses at " + in[1]};
                }
                const std::size_t idx = static_cast<std::size_t>(common_.pose_index);
                if (idx >= poses->size()) {
                    emitNotFound(ctx, out, {});
                    return oi::Status::Ok();
                }
                const oi::Pose2D& pose = (*poses)[idx];
                if (!std::isfinite(pose.x_px) || !std::isfinite(pose.y_px) ||
                    !std::isfinite(pose.angle_deg) || !std::isfinite(pose.scale) ||
                    pose.scale <= 0.0) {
                    emitNotFound(ctx, out, {});
                    return oi::Status::Ok();
                }
                const double pose_rad = pose.angle_deg * kPi / 180.0;
                const oi::Point2D c = transformFixturedPoint(
                    pose, std::cos(pose_rad), std::sin(pose_rad), center_x_, center_y_);
                cx = c.x;
                cy = c.y;
                radius = radius_ * pose.scale;
                start_ang = start_angle_deg_ + pose.angle_deg;
                search_len = common_.search_length * pose.scale;
                proj_len = common_.projection_length * pose.scale;
            }

            const cv::Mat src = oi::toMat(*img);
            const double full_scale = img->depth == oi::PixelDepth::kU16 ? 65535.0 : 255.0;
            const int n = static_cast<int>(common_.num_calipers);
            const double step_deg = span_deg_ / static_cast<double>(n);

            found_pts_.clear();
            found_poses_.clear();
            for (int k = 0; k < n; ++k) {
                const double phi_deg = start_ang + (static_cast<double>(k) + 0.5) * step_deg;
                if (!extractor_.extractArc(
                        src, {cx, cy, radius, phi_deg, search_len, proj_len, outward_})) {
                    continue;
                }
                const oi::edge::EdgeCandidate* edge =
                    extractor_.selectEdge(common_.polarity, common_.select);
                if (edge == nullptr) continue;

                const double phi_rad = phi_deg * kPi / 180.0;
                const double r_edge = outward_ ? (radius + edge->pos) : (radius - edge->pos);
                const double ex_px = cx + r_edge * std::cos(phi_rad);
                const double ey_px = cy - r_edge * std::sin(phi_rad);
                const double search_ang_deg =
                    normalizeAngleDeg(outward_ ? phi_deg : (phi_deg + 180.0));

                found_pts_.push_back({ex_px, ey_px});
                oi::Pose2D ep = makeEdgePose(ex_px, ey_px, search_ang_deg, edge->grad, full_scale);
                if (common_.has_calibration) fillPhysicalCoord(common_.calib, &ep);
                found_poses_.push_back(ep);
            }

            const std::size_t found_count = found_pts_.size();
            inlier_mask_.assign(found_count, 0);
            oi::geom::Circle fitted_px;
            oi::geom::RobustStats stats;
            oi::geom::RobustOptions opts;
            opts.outlier_threshold = common_.outlier_px;
            opts.min_inliers = static_cast<std::size_t>(common_.min_points);
            opts.max_rounds = 10;

            if (found_count < opts.min_inliers ||
                !fitter_.fit(found_pts_.data(), found_count, opts, &fitted_px, inlier_mask_.data(),
                             &stats)) {
                emitNotFound(ctx, out, found_poses_);
                return oi::Status::Ok();
            }

            std::vector<oi::Pose2D> edges;
            std::vector<oi::Pose2D> outliers;
            edges.reserve(stats.num_inliers);
            outliers.reserve(found_count - stats.num_inliers);
            inlier_mm_pts_.clear();
            bool all_inliers_mm_ok = true;

            for (std::size_t k = 0; k < found_count; ++k) {
                if (inlier_mask_[k] != 0) {
                    edges.push_back(found_poses_[k]);
                    if (common_.has_calibration) {
                        if (found_poses_[k].has_physical) {
                            inlier_mm_pts_.push_back({found_poses_[k].x_mm, found_poses_[k].y_mm});
                        } else {
                            all_inliers_mm_ok = false;
                        }
                    }
                } else {
                    outliers.push_back(found_poses_[k]);
                }
            }

            oi::Circle2D result;
            result.center_px = fitted_px.center;
            result.radius_px = fitted_px.radius;
            result.has_physical = false;
            result.rms = stats.rms;
            result.score =
                static_cast<double>(stats.num_inliers) / static_cast<double>(common_.num_calipers);

            oi::Measurement meas;
            if (!common_.has_calibration) {
                meas = makeValidMeasurement(common_.name, 2.0 * fitted_px.radius, common_.lower,
                                            common_.upper, "px");
            } else {
                // 毫米模式：用像素内点换算到测量平面后重拟合圆，以像素圆换算后的平面圆作初值；
                // 有内点换算失败时测量值为 NaN/FAIL，几何结果只留像素字段（has_physical = false）。
                oi::geom::Circle init_mm;
                const oi::geom::Circle* init_ptr = nullptr;
                oi::Point2D c_mm;
                if (all_inliers_mm_ok && oi::pixelToPlane(common_.calib, fitted_px.center, &c_mm)) {
                    double r_sum = 0.0;
                    for (const oi::Point2D& p : inlier_mm_pts_) {
                        r_sum += std::hypot(p.x - c_mm.x, p.y - c_mm.y);
                    }
                    const double r_avg = r_sum / static_cast<double>(inlier_mm_pts_.size());
                    if (std::isfinite(r_avg) && r_avg > 0.0) {
                        init_mm = {c_mm, r_avg};
                        init_ptr = &init_mm;
                    }
                }
                oi::geom::Circle fitted_mm;
                double rms_mm = 0.0;
                bool mm_ok = false;
                if (all_inliers_mm_ok) {
                    mm_ok = oi::geom::fitCircle(inlier_mm_pts_.data(), inlier_mm_pts_.size(),
                                                init_ptr, &fitted_mm, &rms_mm);
                    if (!mm_ok && init_ptr != nullptr) {
                        mm_ok = oi::geom::fitCircle(inlier_mm_pts_.data(), inlier_mm_pts_.size(),
                                                    nullptr, &fitted_mm, &rms_mm);
                    }
                }
                if (mm_ok) {
                    result.center_mm = fitted_mm.center;
                    result.radius_mm = fitted_mm.radius;
                    result.has_physical = true;
                    result.rms = rms_mm;
                    meas = makeValidMeasurement(common_.name, 2.0 * fitted_mm.radius, common_.lower,
                                                common_.upper, "mm");
                } else {
                    meas =
                        makeNotFoundMeasurement(common_.name, common_.lower, common_.upper, "mm");
                }
            }

            ctx.set(out[0], std::vector<oi::Circle2D>{result});
            ctx.set(out[1], std::vector<oi::Measurement>{meas});
            ctx.set(out[2], std::move(edges));
            ctx.set(out[3], std::move(outliers));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

private:
    void emitNotFound(oi::Context& ctx, const std::vector<std::string>& out,
                      const std::vector<oi::Pose2D>& all_found) const {
        const char* unit = common_.has_calibration ? "mm" : "px";
        ctx.set(out[0], std::vector<oi::Circle2D>{});
        ctx.set(out[1], std::vector<oi::Measurement>{makeNotFoundMeasurement(
                            common_.name, common_.lower, common_.upper, unit)});
        ctx.set(out[2], std::vector<oi::Pose2D>{});
        ctx.set(out[3], all_found);
    }

    bool fixtured_ = false;
    bool initialized_ = false;
    double center_x_ = 0.0;
    double center_y_ = 0.0;
    double radius_ = 50.0;
    double start_angle_deg_ = 0.0;
    double span_deg_ = 360.0;
    bool outward_ = true;
    CommonFitParams common_;

    // 热路径复用的提取器、拟合器和工作缓冲区。
    oi::edge::EdgeExtractor extractor_;
    oi::geom::RobustCircleFitter fitter_;
    std::vector<oi::Point2D> found_pts_;
    std::vector<oi::Pose2D> found_poses_;
    std::vector<std::uint8_t> inlier_mask_;
    std::vector<oi::Point2D> inlier_mm_pts_;
};

}  // namespace

std::unique_ptr<oi::IOperator> createFindCircle() { return std::make_unique<FindCircleOp>(false); }

std::unique_ptr<oi::IOperator> createFindCircleFixtured() {
    return std::make_unique<FindCircleOp>(true);
}

}  // namespace oi_measure_fit
