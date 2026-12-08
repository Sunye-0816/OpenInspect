// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素卡尺测量与公差判定插件：
// 在单个插件内注册两个算子：
//   - measure.caliper：按图像坐标定义卡尺矩形，测量单边位置或边对宽度并做公差判定。
//   - measure.caliper_fixtured：按位姿夹具坐标定义卡尺，自动随上游定位位姿平移、旋转、缩放。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <vector>

#include "oi/calibration.h"
#include "oi/cv_bridge.h"
#include "oi/plugin_api.h"

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kBoundsEps = 1e-9;

enum class Polarity { kAny, kDarkToLight, kLightToDark };
enum class Mode { kEdge, kPair };
enum class Select { kFirst, kLast, kStrongest };

struct EdgeCandidate {
    double pos = 0.0;   // 相对卡尺中心、沿搜索方向 d 的有符号亚像素距离
    double grad = 0.0;  // 抛物线顶点处的有符号梯度（灰度/像素）
};

// 读取数值型参数为 double（兼容整数输入），类型不符或为非有限数时返回错误。
oi::Status readDoubleParam(const oi::Params& params, const char* key, double default_val,
                           double* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    double v = 0.0;
    if (const auto* d = std::get_if<double>(&it->second)) {
        v = *d;
    } else if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        v = static_cast<double>(*i);
    } else {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be numeric"};
    }
    if (!std::isfinite(v)) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be finite"};
    }
    *out = v;
    return oi::Status::Ok();
}

// 读取整数参数，类型不符时返回错误。
oi::Status readIntParam(const oi::Params& params, const char* key, std::int64_t default_val,
                        std::int64_t* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        *out = *i;
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            std::string("parameter '") + key + "' must be an integer"};
}

// 读取字符串参数，类型不符时返回错误。
oi::Status readStringParam(const oi::Params& params, const char* key,
                           const std::string& default_val, std::string* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* s = std::get_if<std::string>(&it->second)) {
        *out = *s;
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            std::string("parameter '") + key + "' must be a string"};
}

// 构造未找到目标、越界或视线无交点时的 Measurement（值为 NaN，判定为 FAIL）。
oi::Measurement makeNotFoundMeasurement(const std::string& name, double lower, double upper,
                                        const char* unit) {
    oi::Measurement m;
    m.name = name;
    m.value = std::numeric_limits<double>::quiet_NaN();
    m.unit = unit;
    m.lower = lower;
    m.upper = upper;
    m.verdict = oi::Verdict::kFail;
    return m;
}

// 构造有效测量值对应的 Measurement，并按公差上下限给出 PASS / FAIL / kUnknown。
oi::Measurement makeValidMeasurement(const std::string& name, double value, double lower,
                                     double upper, const char* unit) {
    oi::Measurement m;
    m.name = name;
    m.value = value;
    m.unit = unit;
    m.lower = lower;
    m.upper = upper;
    if (lower == 0.0 && upper == 0.0) {
        m.verdict = oi::Verdict::kUnknown;
    } else {
        m.verdict = (value >= lower && value <= upper) ? oi::Verdict::kPass : oi::Verdict::kFail;
    }
    return m;
}

// 用核心的 oi::pixelToPlane 将位姿的像素坐标换算到测量平面毫米坐标；视线碰不到平面时填 NaN。
bool fillPhysicalCoord(const oi::CameraCalibration& calib, oi::Pose2D* pose) {
    oi::Point2D mm;
    if (std::isfinite(pose->x_px) && std::isfinite(pose->y_px) &&
        oi::pixelToPlane(calib, {pose->x_px, pose->y_px}, &mm)) {
        pose->x_mm = mm.x;
        pose->y_mm = mm.y;
        pose->has_physical = true;
        return true;
    }
    pose->x_mm = std::numeric_limits<double>::quiet_NaN();
    pose->y_mm = std::numeric_limits<double>::quiet_NaN();
    pose->has_physical = false;
    return false;
}

// 卡尺算子核心实现；通过 fixtured_ 区分 measure.caliper 与 measure.caliper_fixtured。
class CaliperOp : public oi::IOperator {
public:
    explicit CaliperOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "measure.caliper_fixtured" : "measure.caliper";
        i.version = "0.3.0";
        i.license = "Apache-2.0 AND Zlib";
        if (fixtured_) {
            i.summary =
                "Fixtured subpixel 1D caliper edge/pair measurement relative to poses[pose_index]; "
                "transforms center to (x_px, y_px) + scale * R(pose.angle_deg) * "
                "(center_x, center_y), search angle to angle_deg + pose.angle_deg, and scales "
                "length/width by scale; search direction d=(cos(theta), -sin(theta)) and normal "
                "n=(sin(theta), cos(theta)) (CCW-positive in image, same as "
                "cv::getRotationMatrix2D); outputs measurement in image px, or in "
                "measurement-plane "
                "mm when calibration_path is set (converting center and edges via oi::pixelToPlane "
                "to edge=sign(px_dist)*||P(edge)-P(center)|| and pair=||P(edge2)-P(edge1)||, "
                "filling Pose2D x_mm/y_mm); subpixel bias up to about 0.036 px per edge (0.061 px "
                "for pair width) at default sigma=1.5 when samples fall between pixels; set "
                "sigma=1.0 to separate narrow bars under 6 px";
            i.inputs = {{"image", "Image"}, {"poses", "std::vector<Pose2D>"}};
        } else {
            i.summary =
                "Subpixel 1D caliper edge/pair measurement in image coordinates; search direction "
                "d=(cos(angle_deg), -sin(angle_deg)) and normal "
                "n=(sin(angle_deg), cos(angle_deg)) (CCW-positive in image, same as "
                "cv::getRotationMatrix2D); edge mode returns signed distance along d from caliper "
                "center, pair mode returns distance between opposite-polarity edges (unit px, or "
                "measurement-plane mm when calibration_path is set via oi::pixelToPlane: "
                "edge=sign(px_dist)*||P(edge)-P(center)||, pair=||P(edge2)-P(edge1)||, filling "
                "Pose2D x_mm/y_mm); subpixel bias up to about 0.036 px per edge (0.061 px for "
                "pair width) at default sigma=1.5 when samples fall between pixels; set sigma=1.0 "
                "to separate narrow bars under 6 px";
            i.inputs = {{"image", "Image"}};
        }
        i.outputs = {{"measurements", "std::vector<Measurement>"},
                     {"edges", "std::vector<Pose2D>"}};
        i.params = {
            {"center_x", "Caliper center X (image px or fixture px)", 0.0, 0.0, 0.0},
            {"center_y", "Caliper center Y (image px or fixture px)", 0.0, 0.0, 0.0},
            {"angle_deg", "Search direction angle in degrees (CCW-positive in image)", 0.0, -360.0,
             360.0},
            {"length", "Caliper length along search direction (px)", 100.0, 3.0, 100000.0},
            {"width", "Projection width perpendicular to search direction (px)", 10.0, 1.0,
             100000.0},
            {"polarity", "Edge polarity along search direction: dark_to_light, light_to_dark, any",
             std::string("any"), 0.0, 0.0},
            {"mode", "Measurement mode: edge or pair", std::string("edge"), 0.0, 0.0},
            {"select", "Candidate selection: first, last, or strongest", std::string("first"), 0.0,
             0.0},
            {"sigma", "1D Gaussian smoothing sigma along search direction (px)", 1.5, 0.3, 20.0},
            {"min_contrast", "Minimum edge gradient magnitude (gray levels / px)", 20.0, 1.0,
             65535.0},
            {"name", "Output measurement name", std::string("caliper"), 0.0, 0.0},
            {"lower",
             "Lower tolerance limit in output units (px, or mm when calibration_path is set; "
             "lower == 0 and upper == 0 disables verdict)",
             0.0, 0.0, 0.0},
            {"upper",
             "Upper tolerance limit in output units (px, or mm when calibration_path is set; "
             "lower == 0 and upper == 0 disables verdict)",
             0.0, 0.0, 0.0},
            {"calibration_path",
             "Optional calibration file; when set, outputs measurement and edge coordinates in mm "
             "(relative paths are resolved against the flow file's directory)",
             std::string(), 0.0, 0.0},
        };
        if (fixtured_) {
            i.params.push_back({"pose_index", "Index of pose in poses input to use as fixture",
                                std::int64_t{0}, 0.0, 1000.0});
        }
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            has_calibration_ = false;

            oi::Status st = readDoubleParam(params, "center_x", 0.0, &center_x_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "center_y", 0.0, &center_y_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "angle_deg", 0.0, &angle_deg_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "length", 100.0, &length_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "width", 10.0, &width_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "sigma", 1.5, &sigma_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "min_contrast", 20.0, &min_contrast_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "lower", 0.0, &lower_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "upper", 0.0, &upper_);
            if (!st.ok()) return st;

            std::string polarity_str;
            st = readStringParam(params, "polarity", "any", &polarity_str);
            if (!st.ok()) return st;
            std::string mode_str;
            st = readStringParam(params, "mode", "edge", &mode_str);
            if (!st.ok()) return st;
            std::string select_str;
            st = readStringParam(params, "select", "first", &select_str);
            if (!st.ok()) return st;
            st = readStringParam(params, "name", "caliper", &name_);
            if (!st.ok()) return st;

            std::string calibration_path;
            st = readStringParam(params, "calibration_path", "", &calibration_path);
            if (!st.ok()) return st;

            if (fixtured_) {
                st = readIntParam(params, "pose_index", 0, &pose_index_);
                if (!st.ok()) return st;
                if (pose_index_ < 0 || pose_index_ > 1000) {
                    return {oi::StatusCode::kInvalidArgument,
                            "parameter 'pose_index' must be in [0, 1000]"};
                }
            } else {
                pose_index_ = 0;
            }

            if (angle_deg_ < -360.0 || angle_deg_ > 360.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'angle_deg' must be in [-360, 360]"};
            }
            if (length_ < 3.0 || length_ > 100000.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'length' must be in [3, 100000]"};
            }
            if (width_ < 1.0 || width_ > 100000.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'width' must be in [1, 100000]"};
            }
            if (sigma_ < 0.3 || sigma_ > 20.0) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'sigma' must be in [0.3, 20]"};
            }
            if (min_contrast_ < 1.0 || min_contrast_ > 65535.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'min_contrast' must be in [1, 65535]"};
            }
            if (lower_ > upper_) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'lower' must be <= parameter 'upper'"};
            }
            if (name_.empty()) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'name' must not be empty"};
            }

            if (polarity_str == "any") {
                polarity_ = Polarity::kAny;
            } else if (polarity_str == "dark_to_light") {
                polarity_ = Polarity::kDarkToLight;
            } else if (polarity_str == "light_to_dark") {
                polarity_ = Polarity::kLightToDark;
            } else {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'polarity' must be 'dark_to_light', 'light_to_dark', or 'any'"};
            }

            if (mode_str == "edge") {
                mode_ = Mode::kEdge;
            } else if (mode_str == "pair") {
                mode_ = Mode::kPair;
            } else {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'mode' must be 'edge' or 'pair'"};
            }

            if (select_str == "first") {
                select_ = Select::kFirst;
            } else if (select_str == "last") {
                select_ = Select::kLast;
            } else if (select_str == "strongest") {
                select_ = Select::kStrongest;
            } else {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'select' must be 'first', 'last', or 'strongest'"};
            }

            if (!calibration_path.empty()) {
                oi::CameraCalibration calib;
                st = oi::loadCalibrationFile(calibration_path, &calib);
                if (!st.ok()) {
                    return {st.code(), "parameter 'calibration_path': " + st.message()};
                }
                calib_ = std::move(calib);
                has_calibration_ = true;
            }

            // 预计算一维高斯平滑核（±3σ），避免每次 run() 重复计算与分配内存。
            buildGaussianKernel();

            // 预先分配热路径缓冲区容量，保证正常帧处理时不触发新内存分配。
            const std::size_t init_len = static_cast<std::size_t>(std::lround(length_));
            const int init_w = static_cast<int>(std::lround(width_));
            patch_.create(init_w, static_cast<int>(init_len), CV_8UC1);
            profile_.reserve(init_len);
            smoothed_.reserve(init_len);
            gradient_.reserve(init_len);
            all_edges_.reserve(64);
            filtered_edges_.reserve(64);
            pairs_.reserve(32);

            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown error during measure.caliper init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "caliper operator must be initialized before run"};
            }
            const std::size_t expected_inputs = fixtured_ ? 2 : 1;
            if (input_keys.size() != expected_inputs || output_keys.size() != 2) {
                return {oi::StatusCode::kInvalidArgument,
                        fixtured_ ? "expects 2 inputs (image, poses) and 2 outputs"
                                  : "expects 1 input (image) and 2 outputs"};
            }

            const auto* img = ctx.get<oi::Image>(input_keys[0]);
            if (!img || img->empty()) {
                return {oi::StatusCode::kNotFound, "no image at " + input_keys[0]};
            }
            if (img->channels != 1 ||
                (img->depth != oi::PixelDepth::kU8 && img->depth != oi::PixelDepth::kU16)) {
                return {oi::StatusCode::kInvalidArgument, "expects single-channel U8 or U16 image"};
            }
            // 给定标定文件时，照 calib.to_world 的规则核对图像尺寸与相机 ID，防止拿错标定。
            if (has_calibration_) {
                if (img->width != calib_.image_width || img->height != calib_.image_height) {
                    return {oi::StatusCode::kInvalidArgument,
                            "image size " + std::to_string(img->width) + "x" +
                                std::to_string(img->height) + " does not match the calibration (" +
                                std::to_string(calib_.image_width) + "x" +
                                std::to_string(calib_.image_height) + ")"};
                }
                if (!img->camera_id.empty() && !calib_.camera_id.empty() &&
                    img->camera_id != calib_.camera_id) {
                    return {oi::StatusCode::kInvalidArgument,
                            "image camera_id \"" + img->camera_id +
                                "\" does not match the calibration's camera_id \"" +
                                calib_.camera_id + "\""};
                }
            }

            double cx = center_x_;
            double cy = center_y_;
            double theta_deg = angle_deg_;
            double len = length_;
            double wid = width_;

            if (fixtured_) {
                const auto* poses = ctx.get<std::vector<oi::Pose2D>>(input_keys[1]);
                if (!poses) {
                    return {oi::StatusCode::kNotFound, "no poses at " + input_keys[1]};
                }
                if (static_cast<std::size_t>(pose_index_) >= poses->size()) {
                    emitNotFound(ctx, output_keys);
                    return oi::Status::Ok();
                }
                const oi::Pose2D& pose = (*poses)[static_cast<std::size_t>(pose_index_)];
                if (!std::isfinite(pose.x_px) || !std::isfinite(pose.y_px) ||
                    !std::isfinite(pose.angle_deg) || !std::isfinite(pose.scale) ||
                    pose.scale <= 0.0) {
                    emitNotFound(ctx, output_keys);
                    return oi::Status::Ok();
                }
                // 夹具坐标换算：中心 = (x_px, y_px) + scale * R(pose.angle_deg) * (center_x,
                // center_y)， 搜索角度 = angle_deg + pose.angle_deg，长度与宽度按 scale 缩放。
                const double pose_rad = pose.angle_deg * kPi / 180.0;
                const double cos_p = std::cos(pose_rad);
                const double sin_p = std::sin(pose_rad);
                cx = pose.x_px + pose.scale * (cos_p * center_x_ + sin_p * center_y_);
                cy = pose.y_px + pose.scale * (-sin_p * center_x_ + cos_p * center_y_);
                theta_deg = angle_deg_ + pose.angle_deg;
                len = length_ * pose.scale;
                wid = width_ * pose.scale;
            }

            const long long sample_len_ll = std::llround(len);
            const long long sample_wid_ll = std::llround(wid);
            if (sample_len_ll < 3 || sample_wid_ll < 1 || sample_len_ll > 100000 ||
                sample_wid_ll > 100000) {
                emitNotFound(ctx, output_keys);
                return oi::Status::Ok();
            }
            const int sample_len = static_cast<int>(sample_len_ll);
            const int sample_wid = static_cast<int>(sample_wid_ll);

            // 搜索方向 d = (cos θ, -sin θ)，法向 n = (sin θ, cos θ)，逆时针为正。
            const double rad = theta_deg * kPi / 180.0;
            const double dx = std::cos(rad);
            const double dy = -std::sin(rad);
            const double nx = std::sin(rad);
            const double ny = std::cos(rad);

            const double half_u = 0.5 * static_cast<double>(sample_len - 1);
            const double half_v = 0.5 * static_cast<double>(sample_wid - 1);

            // 任一采样角点超出图像有效双线性采样范围 [0, width-1] x [0, height-1] 则判为找不到。
            const cv::Mat src = oi::toMat(*img);
            if (!cornersInsideImage(cx, cy, dx, dy, nx, ny, half_u, half_v, src.cols, src.rows)) {
                emitNotFound(ctx, output_keys);
                return oi::Status::Ok();
            }

            // 小图像素 (u, v) -> 图像坐标 中心 + (u - half_u) * d + (v - half_v) * n。
            double m_data[6] = {
                dx, nx, cx - half_u * dx - half_v * nx, dy, ny, cy - half_u * dy - half_v * ny,
            };
            const cv::Mat inv_map(2, 3, CV_64F, m_data);
            cv::warpAffine(src, patch_, inv_map, cv::Size(sample_len, sample_wid),
                           cv::INTER_LINEAR | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);

            // 沿宽度方向求平均得到一维灰度剖面，再做高斯平滑与中心差分梯度。
            computeProfile(patch_, sample_len, sample_wid);
            smoothProfile(sample_len);
            computeGradient(sample_len);
            detectAllEdges(sample_len, half_u);

            const double full_scale = img->depth == oi::PixelDepth::kU16 ? 65535.0 : 255.0;
            if (mode_ == Mode::kEdge) {
                const EdgeCandidate* chosen = selectEdge();
                if (!chosen) {
                    emitNotFound(ctx, output_keys);
                    return oi::Status::Ok();
                }
                oi::Pose2D edge_pose = makeEdgePose(*chosen, cx, cy, dx, dy, theta_deg, full_scale);
                oi::Measurement meas;
                if (!has_calibration_) {
                    meas = makeValidMeasurement(name_, chosen->pos, lower_, upper_, "px");
                } else {
                    const bool edge_ok = fillPhysicalCoord(calib_, &edge_pose);
                    oi::Point2D center_mm;
                    const bool center_ok = oi::pixelToPlane(calib_, {cx, cy}, &center_mm);
                    if (edge_ok && center_ok) {
                        const double dist_mm =
                            std::hypot(edge_pose.x_mm - center_mm.x, edge_pose.y_mm - center_mm.y);
                        const double signed_mm =
                            chosen->pos < 0.0 ? -dist_mm : (chosen->pos > 0.0 ? dist_mm : 0.0);
                        meas = makeValidMeasurement(name_, signed_mm, lower_, upper_, "mm");
                    } else {
                        meas = makeNotFoundMeasurement(name_, lower_, upper_, "mm");
                    }
                }
                std::vector<oi::Pose2D> edges;
                edges.push_back(edge_pose);
                ctx.set(output_keys[0], std::vector<oi::Measurement>{meas});
                ctx.set(output_keys[1], std::move(edges));
                return oi::Status::Ok();
            }

            // pair 模式：配对相反极性边，输出边对距离及前、后两个边缘点。
            const std::pair<EdgeCandidate, EdgeCandidate>* chosen_pair = selectPair();
            if (!chosen_pair) {
                emitNotFound(ctx, output_keys);
                return oi::Status::Ok();
            }
            oi::Pose2D edge1 =
                makeEdgePose(chosen_pair->first, cx, cy, dx, dy, theta_deg, full_scale);
            oi::Pose2D edge2 =
                makeEdgePose(chosen_pair->second, cx, cy, dx, dy, theta_deg, full_scale);
            oi::Measurement meas;
            if (!has_calibration_) {
                const double distance_px = chosen_pair->second.pos - chosen_pair->first.pos;
                meas = makeValidMeasurement(name_, distance_px, lower_, upper_, "px");
            } else {
                const bool ok1 = fillPhysicalCoord(calib_, &edge1);
                const bool ok2 = fillPhysicalCoord(calib_, &edge2);
                if (ok1 && ok2) {
                    const double dist_mm =
                        std::hypot(edge2.x_mm - edge1.x_mm, edge2.y_mm - edge1.y_mm);
                    meas = makeValidMeasurement(name_, dist_mm, lower_, upper_, "mm");
                } else {
                    meas = makeNotFoundMeasurement(name_, lower_, upper_, "mm");
                }
            }
            std::vector<oi::Pose2D> edges;
            edges.reserve(2);
            edges.push_back(edge1);
            edges.push_back(edge2);
            ctx.set(output_keys[0], std::vector<oi::Measurement>{meas});
            ctx.set(output_keys[1], std::move(edges));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown error during measure.caliper run"};
        }
    }

private:
    void buildGaussianKernel() {
        kernel_radius_ = std::max(1, static_cast<int>(std::ceil(3.0 * sigma_)));
        const int ksize = 2 * kernel_radius_ + 1;
        gaussian_kernel_.resize(static_cast<std::size_t>(ksize));
        double sum = 0.0;
        const double inv_two_sigma2 = 0.5 / (sigma_ * sigma_);
        for (int i = -kernel_radius_; i <= kernel_radius_; ++i) {
            const double w = std::exp(-static_cast<double>(i * i) * inv_two_sigma2);
            gaussian_kernel_[static_cast<std::size_t>(i + kernel_radius_)] = w;
            sum += w;
        }
        for (double& w : gaussian_kernel_) {
            w /= sum;
        }
    }

    static bool cornersInsideImage(double cx, double cy, double dx, double dy, double nx, double ny,
                                   double half_u, double half_v, int img_w, int img_h) {
        const double max_x = static_cast<double>(img_w - 1) + kBoundsEps;
        const double max_y = static_cast<double>(img_h - 1) + kBoundsEps;
        for (double su : {-1.0, 1.0}) {
            for (double sv : {-1.0, 1.0}) {
                const double px = cx + su * half_u * dx + sv * half_v * nx;
                const double py = cy + su * half_u * dy + sv * half_v * ny;
                if (px < -kBoundsEps || px > max_x || py < -kBoundsEps || py > max_y) {
                    return false;
                }
            }
        }
        return true;
    }

    void computeProfile(const cv::Mat& patch, int len, int wid) {
        profile_.assign(static_cast<std::size_t>(len), 0.0);
        double* const prof = profile_.data();
        if (patch.depth() == CV_8U) {
            for (int v = 0; v < wid; ++v) {
                const auto* row = patch.ptr<std::uint8_t>(v);
                for (int u = 0; u < len; ++u) {
                    prof[u] += static_cast<double>(row[u]);
                }
            }
        } else {
            for (int v = 0; v < wid; ++v) {
                const auto* row = patch.ptr<std::uint16_t>(v);
                for (int u = 0; u < len; ++u) {
                    prof[u] += static_cast<double>(row[u]);
                }
            }
        }
        const double inv_wid = 1.0 / static_cast<double>(wid);
        for (int u = 0; u < len; ++u) {
            prof[u] *= inv_wid;
        }
    }

    void smoothProfile(int len) {
        smoothed_.resize(static_cast<std::size_t>(len));
        const int r = kernel_radius_;
        const int last = len - 1;
        const double* const prof = profile_.data();
        const double* const kern = gaussian_kernel_.data();
        double* const sm = smoothed_.data();
        for (int i = 0; i < len; ++i) {
            double acc = 0.0;
            if (i >= r && i + r <= last) {
                const double* p = prof + (i - r);
                for (int k = 0; k <= 2 * r; ++k) {
                    acc += kern[k] * p[k];
                }
            } else {
                for (int k = -r; k <= r; ++k) {
                    const int idx = std::clamp(i + k, 0, last);
                    acc += kern[k + r] * prof[idx];
                }
            }
            sm[i] = acc;
        }
    }

    void computeGradient(int len) {
        gradient_.assign(static_cast<std::size_t>(len), 0.0);
        const double* const sm = smoothed_.data();
        double* const grad = gradient_.data();
        for (int i = 1; i < len - 1; ++i) {
            grad[i] = 0.5 * (sm[i + 1] - sm[i - 1]);
        }
    }

    void detectAllEdges(int len, double half_u) {
        all_edges_.clear();
        // 仅在相邻点都具备完整中心差分的内部点上寻峰，避免端点零填充引入假峰；
        // 当卡尺极短（len < 5）时退化到 [1, len - 2]。
        const int i_begin = len >= 5 ? 2 : 1;
        const int i_end = len >= 5 ? len - 2 : len - 1;
        for (int i = i_begin; i < i_end; ++i) {
            const double gm = gradient_[static_cast<std::size_t>(i - 1)];
            const double g0 = gradient_[static_cast<std::size_t>(i)];
            const double gp = gradient_[static_cast<std::size_t>(i + 1)];

            // 非对称不等号处理相邻两点相等的半像素平顶情况，确保同一边缘只触发一次。
            const bool is_pos_peak = (g0 > 0.0 && g0 >= gm && g0 > gp);
            const bool is_neg_peak = (g0 < 0.0 && g0 <= gm && g0 < gp);
            if (!is_pos_peak && !is_neg_peak) {
                continue;
            }

            const double denom = 2.0 * (gm - 2.0 * g0 + gp);
            double delta = 0.0;
            if (std::abs(denom) > 1e-12) {
                delta = std::clamp((gm - gp) / denom, -0.5, 0.5);
            }
            const double peak_grad = g0 - 0.25 * (gm - gp) * delta;
            if (std::abs(peak_grad) < min_contrast_) {
                continue;
            }

            const double sub_idx = static_cast<double>(i) + delta;
            all_edges_.push_back(EdgeCandidate{sub_idx - half_u, peak_grad});
        }
    }

    const EdgeCandidate* selectEdge() {
        filtered_edges_.clear();
        for (const auto& e : all_edges_) {
            if (polarity_ == Polarity::kDarkToLight && e.grad <= 0.0) continue;
            if (polarity_ == Polarity::kLightToDark && e.grad >= 0.0) continue;
            filtered_edges_.push_back(e);
        }
        if (filtered_edges_.empty()) return nullptr;

        if (select_ == Select::kFirst) {
            return &filtered_edges_.front();
        }
        if (select_ == Select::kLast) {
            return &filtered_edges_.back();
        }
        std::size_t best = 0;
        double best_mag = std::abs(filtered_edges_[0].grad);
        for (std::size_t i = 1; i < filtered_edges_.size(); ++i) {
            const double mag = std::abs(filtered_edges_[i].grad);
            if (mag > best_mag) {
                best_mag = mag;
                best = i;
            }
        }
        return &filtered_edges_[best];
    }

    const std::pair<EdgeCandidate, EdgeCandidate>* selectPair() {
        pairs_.clear();
        std::size_t i = 0;
        while (i < all_edges_.size()) {
            const EdgeCandidate& first = all_edges_[i];
            const bool first_pos = first.grad > 0.0;
            if ((polarity_ == Polarity::kDarkToLight && !first_pos) ||
                (polarity_ == Polarity::kLightToDark && first_pos)) {
                ++i;
                continue;
            }
            // 向后找第一条与起始边极性相反的边组成一对，配好后从后一条边之后继续找。
            std::size_t j = i + 1;
            while (j < all_edges_.size() && ((all_edges_[j].grad > 0.0) == first_pos)) {
                ++j;
            }
            if (j >= all_edges_.size()) {
                break;
            }
            pairs_.emplace_back(first, all_edges_[j]);
            i = j + 1;
        }
        if (pairs_.empty()) return nullptr;

        if (select_ == Select::kFirst) {
            return &pairs_.front();
        }
        if (select_ == Select::kLast) {
            return &pairs_.back();
        }
        std::size_t best = 0;
        double best_sum = std::abs(pairs_[0].first.grad) + std::abs(pairs_[0].second.grad);
        for (std::size_t k = 1; k < pairs_.size(); ++k) {
            const double sum = std::abs(pairs_[k].first.grad) + std::abs(pairs_[k].second.grad);
            if (sum > best_sum) {
                best_sum = sum;
                best = k;
            }
        }
        return &pairs_[best];
    }

    static oi::Pose2D makeEdgePose(const EdgeCandidate& e, double cx, double cy, double dx,
                                   double dy, double theta_deg, double full_scale) {
        oi::Pose2D p;
        p.x_px = cx + e.pos * dx;
        p.y_px = cy + e.pos * dy;
        p.has_physical = false;
        p.angle_deg = theta_deg;
        p.scale = 1.0;
        p.score = std::min(1.0, std::abs(e.grad) / full_scale);
        return p;
    }

    void emitNotFound(oi::Context& ctx, const std::vector<std::string>& output_keys) const {
        const char* unit = has_calibration_ ? "mm" : "px";
        ctx.set(output_keys[0],
                std::vector<oi::Measurement>{makeNotFoundMeasurement(name_, lower_, upper_, unit)});
        ctx.set(output_keys[1], std::vector<oi::Pose2D>{});
    }

    bool fixtured_ = false;
    bool initialized_ = false;
    bool has_calibration_ = false;
    oi::CameraCalibration calib_;

    double center_x_ = 0.0;
    double center_y_ = 0.0;
    double angle_deg_ = 0.0;
    double length_ = 100.0;
    double width_ = 10.0;
    Polarity polarity_ = Polarity::kAny;
    Mode mode_ = Mode::kEdge;
    Select select_ = Select::kFirst;
    double sigma_ = 1.5;
    double min_contrast_ = 20.0;
    std::string name_ = "caliper";
    double lower_ = 0.0;
    double upper_ = 0.0;
    std::int64_t pose_index_ = 0;

    int kernel_radius_ = 5;
    std::vector<double> gaussian_kernel_;

    // 热路径复用的工作缓冲区（避免每帧重复分配内存）。
    cv::Mat patch_;
    std::vector<double> profile_;
    std::vector<double> smoothed_;
    std::vector<double> gradient_;
    std::vector<EdgeCandidate> all_edges_;
    std::vector<EdgeCandidate> filtered_edges_;
    std::vector<std::pair<EdgeCandidate, EdgeCandidate>> pairs_;
};

std::unique_ptr<oi::IOperator> createCaliper() { return std::make_unique<CaliperOp>(false); }
std::unique_ptr<oi::IOperator> createCaliperFixtured() { return std::make_unique<CaliperOp>(true); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    oi::Status st = registry->add(&createCaliper);
    if (!st.ok()) {
        *out_status = st;
        return;
    }
    *out_status = registry->add(&createCaliperFixtured);
}
