// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素找线算子（measure.find_line 与 measure.find_line_fixtured）：
// 沿期望线段 S -> E 均匀布置 N 把矩形卡尺（搜索方向为从起点望向终点的左往右），
// 用 oi::edge::EdgeExtractor 提取各卡尺边缘点，再由 oi::geom::RobustLineFitter 稳健拟合直线。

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

// 计算点 p 在直线 l 上的垂足。
oi::Point2D projectOntoLine(const oi::geom::Line& l, const oi::Point2D& p) {
    const double t = (p.x - l.point.x) * l.direction.x + (p.y - l.point.y) * l.direction.y;
    return {l.point.x + t * l.direction.x, l.point.y + t * l.direction.y};
}

class FindLineOp : public oi::IOperator {
public:
    explicit FindLineOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "measure.find_line_fixtured" : "measure.find_line";
        i.label = fixtured_ ? "找直线（跟随定位）" : "找直线";
        i.version = "0.1.0";
        i.license = "Apache-2.0 AND Zlib";
        const std::string common_summary =
            "places num_calipers rectangular calipers at S + (k+0.5)/N*(E-S) searching at "
            "theta = alpha - 90 deg (left to right looking from S to E, CCW-positive), robustly "
            "fits a line via oi::geom::RobustLineFitter; Line2D endpoints p1/p2 are perpendicular "
            "feet of S/E; measurement is line angle atan2(-dy, dx) in (-180, 180] deg (refit in "
            "measurement-plane mm when calibration_path is set)";
        if (fixtured_) {
            i.summary =
                "Fixtured subpixel line finder relative to poses[pose_index]: transforms segment "
                "S=(start_x,start_y) -> E=(end_x,end_y) by pose (p + scale*R(angle)*v) and scales "
                "search_length/projection_length by scale, " +
                common_summary;
            i.inputs = {{"image", "Image", "图像"}, {"poses", "std::vector<Pose2D>", "定位位姿"}};
        } else {
            i.summary =
                "Subpixel line finder in image coordinates along segment S=(start_x,start_y) -> "
                "E=(end_x,end_y): " +
                common_summary;
            i.inputs = {{"image", "Image", "图像"}};
        }
        i.outputs = {
            {"lines", "std::vector<Line2D>", "直线"},
            {"measurements", "std::vector<Measurement>", "测量值"},
            {"edges", "std::vector<Pose2D>", "边缘点"},
            {"outliers", "std::vector<Pose2D>", "离群点"},
        };
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"start_x", "Expected line segment start X (image px or fixture px)", 0.0, 0.0, 0.0,
             "起点 X", "px"},
            {"start_y", "Expected line segment start Y (image px or fixture px)", 0.0, 0.0, 0.0,
             "起点 Y", "px"},
            {"end_x", "Expected line segment end X (image px or fixture px)", 100.0, 0.0, 0.0,
             "终点 X", "px"},
            {"end_y", "Expected line segment end Y (image px or fixture px)", 0.0, 0.0, 0.0,
             "终点 Y", "px"},
        };
        // 测量值是直线角度，有没有标定都是度。
        appendCommonParamDefs(&i.params, 10, 2, 3, "line", "deg", "°", fixtured_);
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            double sx = 0.0, sy = 0.0, ex = 100.0, ey = 0.0;
            oi::Status st = readDoubleParam(params, "start_x", 0.0, &sx);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "start_y", 0.0, &sy);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "end_x", 100.0, &ex);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "end_y", 0.0, &ey);
            if (!st.ok()) return st;
            if (std::hypot(ex - sx, ey - sy) < 1.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameters 'start_x'/'start_y'/'end_x'/'end_y': segment length must be "
                        ">= 1 px"};
            }

            CommonFitParams common;
            st = parseCommonParams(params, 10, 2, 3, "line", fixtured_, &common);
            if (!st.ok()) return st;

            if (!extractor_.configure(common.sigma, common.min_contrast)) {
                return {oi::StatusCode::kInvalidArgument,
                        "failed to configure edge extractor with 'sigma'/'min_contrast'"};
            }
            extractor_.reserve(static_cast<int>(std::lround(common.search_length)),
                               static_cast<int>(std::lround(common.projection_length)),
                               /*reserve_arc_maps=*/false);

            const std::size_t n = static_cast<std::size_t>(common.num_calipers);
            fitter_.reserve(n);
            found_pts_.reserve(n);
            found_poses_.reserve(n);
            inlier_mask_.reserve(n);
            inlier_mm_pts_.reserve(n);

            start_x_ = sx;
            start_y_ = sy;
            end_x_ = ex;
            end_y_ = ey;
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
                        "find_line operator must be initialized before run"};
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

            oi::Point2D s{start_x_, start_y_};
            oi::Point2D e{end_x_, end_y_};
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
                const double cos_p = std::cos(pose_rad);
                const double sin_p = std::sin(pose_rad);
                s = transformFixturedPoint(pose, cos_p, sin_p, start_x_, start_y_);
                e = transformFixturedPoint(pose, cos_p, sin_p, end_x_, end_y_);
                search_len = common_.search_length * pose.scale;
                proj_len = common_.projection_length * pose.scale;
            }

            const double seg_dx = e.x - s.x;
            const double seg_dy = e.y - s.y;
            const double seg_len = std::hypot(seg_dx, seg_dy);
            if (!std::isfinite(seg_len) || seg_len < 1e-9) {
                emitNotFound(ctx, out, {});
                return oi::Status::Ok();
            }

            // 线段角 α = atan2(-u_y, u_x)，搜索角 θ = α - 90°（从 S 望向 E，从左往右搜）。
            const double alpha_deg = angleDegFromDelta(seg_dx, seg_dy);
            const double search_angle_deg = normalizeAngleDeg(alpha_deg - 90.0);
            const double search_rad = search_angle_deg * kPi / 180.0;
            const double search_dx = std::cos(search_rad);
            const double search_dy = -std::sin(search_rad);

            const cv::Mat src = oi::toMat(*img);
            const double full_scale = img->depth == oi::PixelDepth::kU16 ? 65535.0 : 255.0;
            const int n = static_cast<int>(common_.num_calipers);
            const double inv_n = 1.0 / static_cast<double>(n);

            found_pts_.clear();
            found_poses_.clear();
            for (int k = 0; k < n; ++k) {
                const double frac = (static_cast<double>(k) + 0.5) * inv_n;
                const double cx = s.x + frac * seg_dx;
                const double cy = s.y + frac * seg_dy;
                if (!extractor_.extractRect(src,
                                            {cx, cy, search_angle_deg, search_len, proj_len})) {
                    continue;
                }
                const oi::edge::EdgeCandidate* edge =
                    extractor_.selectEdge(common_.polarity, common_.select);
                if (edge == nullptr) continue;

                const double ex_px = cx + edge->pos * search_dx;
                const double ey_px = cy + edge->pos * search_dy;
                found_pts_.push_back({ex_px, ey_px});
                oi::Pose2D ep =
                    makeEdgePose(ex_px, ey_px, search_angle_deg, edge->grad, full_scale);
                if (common_.has_calibration) fillPhysicalCoord(common_.calib, &ep);
                found_poses_.push_back(ep);
            }

            const std::size_t found_count = found_pts_.size();
            inlier_mask_.assign(found_count, 0);
            oi::geom::Line fitted_px;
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

            const oi::Point2D p1_px = projectOntoLine(fitted_px, s);
            const oi::Point2D p2_px = projectOntoLine(fitted_px, e);
            if (std::hypot(p2_px.x - p1_px.x, p2_px.y - p1_px.y) < 1e-9) {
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

            oi::Line2D result;
            result.p1_px = p1_px;
            result.p2_px = p2_px;
            result.has_physical = false;
            result.rms = stats.rms;
            result.score =
                static_cast<double>(stats.num_inliers) / static_cast<double>(common_.num_calipers);

            oi::Measurement meas;
            if (!common_.has_calibration) {
                const double angle_deg = angleDegFromDelta(p2_px.x - p1_px.x, p2_px.y - p1_px.y);
                meas = makeValidMeasurement(common_.name, angle_deg, common_.lower, common_.upper,
                                            "deg");
            } else {
                // 毫米模式：用像素内点换算到测量平面后重拟合直线；若有内点换算失败，
                // 测量值为 NaN/FAIL，几何结果仅留像素字段（has_physical = false）。
                oi::geom::Line fitted_mm;
                double rms_mm = 0.0;
                oi::Point2D s_mm, e_mm;
                bool mm_endpoints_ok = false;
                if (all_inliers_mm_ok &&
                    oi::geom::fitLine(inlier_mm_pts_.data(), inlier_mm_pts_.size(), &fitted_mm,
                                      &rms_mm)) {
                    if (oi::pixelToPlane(common_.calib, s, &s_mm) &&
                        oi::pixelToPlane(common_.calib, e, &e_mm)) {
                        mm_endpoints_ok = true;
                    } else if (oi::pixelToPlane(common_.calib, p1_px, &s_mm) &&
                               oi::pixelToPlane(common_.calib, p2_px, &e_mm)) {
                        mm_endpoints_ok = true;
                    }
                }
                if (mm_endpoints_ok) {
                    const oi::Point2D p1_mm = projectOntoLine(fitted_mm, s_mm);
                    const oi::Point2D p2_mm = projectOntoLine(fitted_mm, e_mm);
                    if (std::hypot(p2_mm.x - p1_mm.x, p2_mm.y - p1_mm.y) >= 1e-9) {
                        result.p1_mm = p1_mm;
                        result.p2_mm = p2_mm;
                        result.has_physical = true;
                        result.rms = rms_mm;
                        const double angle_mm_deg =
                            angleDegFromDelta(p2_mm.x - p1_mm.x, p2_mm.y - p1_mm.y);
                        meas = makeValidMeasurement(common_.name, angle_mm_deg, common_.lower,
                                                    common_.upper, "deg");
                    } else {
                        meas = makeNotFoundMeasurement(common_.name, common_.lower, common_.upper,
                                                       "deg");
                    }
                } else {
                    meas =
                        makeNotFoundMeasurement(common_.name, common_.lower, common_.upper, "deg");
                }
            }

            ctx.set(out[0], std::vector<oi::Line2D>{result});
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
        ctx.set(out[0], std::vector<oi::Line2D>{});
        ctx.set(out[1], std::vector<oi::Measurement>{makeNotFoundMeasurement(
                            common_.name, common_.lower, common_.upper, "deg")});
        ctx.set(out[2], std::vector<oi::Pose2D>{});
        ctx.set(out[3], all_found);
    }

    bool fixtured_ = false;
    bool initialized_ = false;
    double start_x_ = 0.0;
    double start_y_ = 0.0;
    double end_x_ = 100.0;
    double end_y_ = 0.0;
    CommonFitParams common_;

    // 热路径复用的提取器、拟合器和工作缓冲区。
    oi::edge::EdgeExtractor extractor_;
    oi::geom::RobustLineFitter fitter_;
    std::vector<oi::Point2D> found_pts_;
    std::vector<oi::Pose2D> found_poses_;
    std::vector<std::uint8_t> inlier_mask_;
    std::vector<oi::Point2D> inlier_mm_pts_;
};

}  // namespace

std::unique_ptr<oi::IOperator> createFindLine() { return std::make_unique<FindLineOp>(false); }

std::unique_ptr<oi::IOperator> createFindLineFixtured() {
    return std::make_unique<FindLineOp>(true);
}

}  // namespace oi_measure_fit
