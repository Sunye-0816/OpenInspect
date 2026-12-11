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
#include <string>
#include <utility>
#include <vector>

#include "oi/calibration.h"
#include "oi/edge_core.h"
#include "oi/plugin_api.h"

namespace {

constexpr double kPi = 3.14159265358979323846;

// 不常改的参数：界面的参数面板里默认收起。
oi::ParamDef advancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
}

using oi::edge::EdgeCandidate;
using oi::edge::EdgePair;
using oi::edge::Polarity;
using oi::edge::Select;

enum class Mode { kEdge, kPair };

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
        i.label = fixtured_ ? "卡尺测量（跟随定位）" : "卡尺测量";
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
            i.inputs = {{"image", "Image", "图像"}, {"poses", "std::vector<Pose2D>", "定位位姿"}};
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
            i.inputs = {{"image", "Image", "图像"}};
        }
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量值"},
                     {"edges", "std::vector<Pose2D>", "边缘点"}};
        const std::vector<oi::ParamChoice> polarity_choices = {
            {"dark_to_light", "暗到亮"}, {"light_to_dark", "亮到暗"}, {"any", "都可以"}};
        const std::vector<oi::ParamChoice> mode_choices = {{"edge", "单条边（到中心的距离）"},
                                                           {"pair", "一对边（两边之间的距离）"}};
        const std::vector<oi::ParamChoice> select_choices = {
            {"first", "第一条"}, {"last", "最后一条"}, {"strongest", "最强的"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        // 上下限的单位随有没有标定文件变（px 或 mm），所以不写单位。
        i.params = {
            {"center_x", "Caliper center X (image px or fixture px)", 0.0, 0.0, 0.0, "中心 X",
             "px"},
            {"center_y", "Caliper center Y (image px or fixture px)", 0.0, 0.0, 0.0, "中心 Y",
             "px"},
            {"angle_deg", "Search direction angle in degrees (CCW-positive in image)", 0.0, -360.0,
             360.0, "搜索方向", "°"},
            {"length", "Caliper length along search direction (px)", 100.0, 3.0, 100000.0, "长度",
             "px"},
            {"width", "Projection width perpendicular to search direction (px)", 10.0, 1.0,
             100000.0, "宽度", "px"},
            {"polarity", "Edge polarity along search direction: dark_to_light, light_to_dark, any",
             std::string("any"), 0.0, 0.0, "极性", "", polarity_choices},
            {"mode", "Measurement mode: edge or pair", std::string("edge"), 0.0, 0.0, "测量方式",
             "", mode_choices},
            {"select", "Candidate selection: first, last, or strongest", std::string("first"), 0.0,
             0.0, "选哪条边", "", select_choices},
            advancedParam({"sigma", "1D Gaussian smoothing sigma along search direction (px)", 1.5,
                           0.3, 20.0, "平滑", "px"}),
            {"min_contrast", "Minimum edge gradient magnitude (gray levels / px)", 20.0, 1.0,
             65535.0, "最小对比度", "灰度/px"},
            {"name", "Output measurement name", std::string("caliper"), 0.0, 0.0, "测量名"},
            {"lower",
             "Lower tolerance limit in output units (px, or mm when calibration_path is set; "
             "lower == 0 and upper == 0 disables verdict)",
             0.0, 0.0, 0.0, "下限"},
            {"upper",
             "Upper tolerance limit in output units (px, or mm when calibration_path is set; "
             "lower == 0 and upper == 0 disables verdict)",
             0.0, 0.0, 0.0, "上限"},
            {"calibration_path",
             "Optional calibration file; when set, outputs measurement and edge coordinates in mm "
             "(relative paths are resolved against the flow file's directory)",
             std::string(), 0.0, 0.0, "标定文件"},
        };
        if (fixtured_) {
            i.params.push_back({"pose_index", "Index of pose in poses input to use as fixture",
                                std::int64_t{0}, 0.0, 1000.0, "用第几个位姿（从 0 起）"});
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
            const std::uint64_t sample_pixels = static_cast<std::uint64_t>(std::llround(length_)) *
                                                static_cast<std::uint64_t>(std::llround(width_));
            if (sample_pixels > static_cast<std::uint64_t>(oi::edge::kMaxSamplePixels)) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameters 'length' x 'width' must not exceed " +
                            std::to_string(oi::edge::kMaxSamplePixels) + " pixels"};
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

            // 配置一维边缘提取器并预分配热路径缓冲区，保证正常帧处理时不触发新内存分配。
            if (!extractor_.configure(sigma_, min_contrast_)) {
                return {oi::StatusCode::kInvalidArgument,
                        "failed to configure edge extractor with sigma/min_contrast"};
            }
            extractor_.reserve(static_cast<int>(std::lround(length_)),
                               static_cast<int>(std::lround(width_)));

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

            // 矩形采样并提取全部候选边缘；越界或缩放后尺寸不合法时判为找不到。
            if (!extractor_.extractRect(*img, {cx, cy, theta_deg, len, wid})) {
                emitNotFound(ctx, output_keys);
                return oi::Status::Ok();
            }

            // 搜索方向 d = (cos θ, -sin θ)，用于把一维边缘位置换算回图像二维坐标。
            const double rad = theta_deg * kPi / 180.0;
            const double dx = std::cos(rad);
            const double dy = -std::sin(rad);

            const double full_scale = img->depth == oi::PixelDepth::kU16 ? 65535.0 : 255.0;
            if (mode_ == Mode::kEdge) {
                const EdgeCandidate* chosen = extractor_.selectEdge(polarity_, select_);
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
            EdgePair chosen_pair;
            if (!extractor_.selectPair(polarity_, select_, &chosen_pair)) {
                emitNotFound(ctx, output_keys);
                return oi::Status::Ok();
            }
            oi::Pose2D edge1 =
                makeEdgePose(chosen_pair.first, cx, cy, dx, dy, theta_deg, full_scale);
            oi::Pose2D edge2 =
                makeEdgePose(chosen_pair.second, cx, cy, dx, dy, theta_deg, full_scale);
            oi::Measurement meas;
            if (!has_calibration_) {
                const double distance_px = chosen_pair.second.pos - chosen_pair.first.pos;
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

    oi::edge::EdgeExtractor extractor_;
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
