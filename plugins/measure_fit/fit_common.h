// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// measure_fit 插件内部的公共辅助函数与共享参数结构，供找线和找圆算子共用。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/calibration.h"
#include "oi/edge_core.h"
#include "oi/operator.h"

namespace oi_measure_fit {

constexpr double kPi = 3.14159265358979323846;

template <typename T>
inline oi::Status readTypedParam(const oi::Params& params, const char* key, const T& default_val,
                                 const char* type_desc, T* out) {
    const auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    const T* ptr = std::get_if<T>(&it->second);
    if (ptr == nullptr) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be " + type_desc};
    }
    *out = *ptr;
    return oi::Status::Ok();
}

// 读取数值型参数为 double（兼容整数输入），类型不符或非有限数时报错。
inline oi::Status readDoubleParam(const oi::Params& params, const char* key, double default_val,
                                  double* out) {
    const auto it = params.find(key);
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

inline oi::Status readIntParam(const oi::Params& params, const char* key, std::int64_t default_val,
                               std::int64_t* out) {
    return readTypedParam<std::int64_t>(params, key, default_val, "an integer", out);
}

inline oi::Status readStringParam(const oi::Params& params, const char* key,
                                  const std::string& default_val, std::string* out) {
    return readTypedParam<std::string>(params, key, default_val, "a string", out);
}

inline oi::Status checkRange(double v, double lo, double hi, const char* key, const char* desc) {
    if (v < lo || v > hi) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be in " + desc};
    }
    return oi::Status::Ok();
}

// 将角度归一化到 (-180, 180]。
inline double normalizeAngleDeg(double deg) {
    double r = std::fmod(deg, 360.0);
    if (r <= -180.0) r += 360.0;
    if (r > 180.0) r -= 360.0;
    if (r <= -180.0) r = 180.0;
    return r == 0.0 ? 0.0 : r;
}

// 向量 (dx, dy) 在图像或同手性测量平面中的角度（度），逆时针为正，范围 (-180, 180]。
inline double angleDegFromDelta(double dx, double dy) {
    double deg = std::atan2(-dy, dx) * (180.0 / kPi);
    if (deg <= -180.0) deg = 180.0;
    return deg == 0.0 ? 0.0 : deg;
}

// 夹具坐标换算：位姿参考点 + scale * R(pose.angle_deg) * (x, y)（图像上逆时针为正）。
inline oi::Point2D transformFixturedPoint(const oi::Pose2D& pose, double cos_p, double sin_p,
                                          double x, double y) {
    return {
        pose.x_px + pose.scale * (cos_p * x + sin_p * y),
        pose.y_px + pose.scale * (-sin_p * x + cos_p * y),
    };
}

// 构造未找到或换算失败时的 Measurement（值为 NaN，判定为 FAIL）。
inline oi::Measurement makeNotFoundMeasurement(const std::string& name, double lower, double upper,
                                               const char* unit) {
    return {name, std::numeric_limits<double>::quiet_NaN(), unit, lower, upper, oi::Verdict::kFail};
}

// 构造有效测量值对应的 Measurement，判定规则与卡尺一致：lower == 0 且 upper == 0 时不判定。
inline oi::Measurement makeValidMeasurement(const std::string& name, double value, double lower,
                                            double upper, const char* unit) {
    oi::Verdict verdict = oi::Verdict::kUnknown;
    if (lower != 0.0 || upper != 0.0) {
        verdict = (value >= lower && value <= upper) ? oi::Verdict::kPass : oi::Verdict::kFail;
    }
    return {name, value, unit, lower, upper, verdict};
}

// 核对单通道 U8 / U16 输入图像，以及标定时的图像尺寸与相机 ID。
inline oi::Status validateImageAndCalibration(const oi::Image& img, bool has_calibration,
                                              const oi::CameraCalibration& calib) {
    if (img.channels != 1 ||
        (img.depth != oi::PixelDepth::kU8 && img.depth != oi::PixelDepth::kU16)) {
        return {oi::StatusCode::kInvalidArgument, "expects single-channel U8 or U16 image"};
    }
    if (has_calibration) {
        if (img.width != calib.image_width || img.height != calib.image_height) {
            return {oi::StatusCode::kInvalidArgument,
                    "image size " + std::to_string(img.width) + "x" + std::to_string(img.height) +
                        " does not match the calibration (" + std::to_string(calib.image_width) +
                        "x" + std::to_string(calib.image_height) + ")"};
        }
        if (!img.camera_id.empty() && !calib.camera_id.empty() &&
            img.camera_id != calib.camera_id) {
            return {oi::StatusCode::kInvalidArgument,
                    "image camera_id \"" + img.camera_id +
                        "\" does not match the calibration's camera_id \"" + calib.camera_id +
                        "\""};
        }
    }
    return oi::Status::Ok();
}

// 用核心 oi::pixelToPlane 填写位姿的毫米坐标；无解时填 NaN 并置 has_physical = false。
inline bool fillPhysicalCoord(const oi::CameraCalibration& calib, oi::Pose2D* pose) {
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

// 构造边缘点对应的 Pose2D（score 算法与卡尺相同）。
inline oi::Pose2D makeEdgePose(double x_px, double y_px, double search_angle_deg, double grad,
                               double full_scale) {
    oi::Pose2D p;
    p.x_px = x_px;
    p.y_px = y_px;
    p.angle_deg = search_angle_deg;
    p.scale = 1.0;
    p.score = std::min(1.0, std::abs(grad) / full_scale);
    return p;
}

// 找线和找圆四个算子共有的参数集合。
struct CommonFitParams {
    std::int64_t num_calipers = 10;
    double search_length = 30.0;
    double projection_length = 10.0;
    oi::edge::Polarity polarity = oi::edge::Polarity::kAny;
    oi::edge::Select select = oi::edge::Select::kFirst;
    double sigma = 1.5;
    double min_contrast = 20.0;
    double outlier_px = 1.0;
    std::int64_t min_points = 3;
    std::string name;
    double lower = 0.0;
    double upper = 0.0;
    bool has_calibration = false;
    oi::CameraCalibration calib;
    std::int64_t pose_index = 0;
};

// 不常改的参数：界面的参数面板里默认收起。
inline oi::ParamDef advancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
}

// tol_unit_desc 写进英文说明；tol_unit 是界面上上下限的单位，单位随标定变时传 ""。
// 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
inline void appendCommonParamDefs(std::vector<oi::ParamDef>* params,
                                  std::int64_t default_num_calipers, std::int64_t min_points_floor,
                                  std::int64_t default_min_points, const char* default_name,
                                  const char* tol_unit_desc, const char* tol_unit, bool fixtured) {
    const std::string tol_suffix =
        std::string(" (") + tol_unit_desc + "; lower == 0 and upper == 0 disables verdict)";
    const std::vector<oi::ParamChoice> polarity_choices = {
        {"dark_to_light", "暗到亮"}, {"light_to_dark", "亮到暗"}, {"any", "都可以"}};
    const std::vector<oi::ParamChoice> select_choices = {
        {"first", "第一条"}, {"last", "最后一条"}, {"strongest", "最强的"}};
    params->push_back({"num_calipers", "Number of calipers placed along the search region",
                       default_num_calipers, 3.0, 1000.0, "卡尺个数"});
    params->push_back({"search_length", "Caliper length along search direction (px)", 30.0, 3.0,
                       100000.0, "搜索长度", "px"});
    params->push_back({"projection_length", "Caliper projection width for averaging (px)", 10.0,
                       1.0, 100000.0, "投影宽度", "px"});
    params->push_back({"polarity", "Edge polarity: dark_to_light, light_to_dark, or any",
                       std::string("any"), 0.0, 0.0, "极性", "", polarity_choices});
    params->push_back({"select", "Edge selection per caliper: first, last, or strongest",
                       std::string("first"), 0.0, 0.0, "选哪条边", "", select_choices});
    params->push_back(
        advancedParam({"sigma", "1D Gaussian smoothing sigma along search direction (px)", 1.5, 0.3,
                       20.0, "平滑", "px"}));
    params->push_back({"min_contrast", "Minimum edge gradient magnitude (gray levels / px)", 20.0,
                       1.0, 65535.0, "最小对比度", "灰度/px"});
    params->push_back(advancedParam({"outlier_px", "Inlier distance threshold in image pixels", 1.0,
                                     0.01, 1000.0, "离群距离", "px"}));
    params->push_back(advancedParam(
        {"min_points", "Minimum number of inliers required for a valid fit", default_min_points,
         static_cast<double>(min_points_floor), 1000.0, "最少点数"}));
    params->push_back(
        {"name", "Output measurement name", std::string(default_name), 0.0, 0.0, "测量名"});
    params->push_back(
        {"lower", "Lower tolerance limit" + tol_suffix, 0.0, 0.0, 0.0, "下限", tol_unit});
    params->push_back(
        {"upper", "Upper tolerance limit" + tol_suffix, 0.0, 0.0, 0.0, "上限", tol_unit});
    params->push_back({"calibration_path",
                       "Optional calibration file; refits inliers in measurement-plane millimetres "
                       "(relative paths resolved against flow file directory)",
                       std::string(), 0.0, 0.0, "标定文件"});
    if (fixtured) {
        params->push_back({"pose_index", "Index of pose in poses input to use as fixture",
                           std::int64_t{0}, 0.0, 1000.0, "用第几个位姿（从 0 起）"});
    }
}

inline oi::Status parseCommonParams(const oi::Params& params, std::int64_t default_num_calipers,
                                    std::int64_t min_points_floor, std::int64_t default_min_points,
                                    const char* default_name, bool fixtured, CommonFitParams* out) {
    CommonFitParams p;
    std::string polarity_str, select_str, calibration_path;
    oi::Status st = readIntParam(params, "num_calipers", default_num_calipers, &p.num_calipers);
    if (!st.ok()) return st;
    if (!(st = readDoubleParam(params, "search_length", 30.0, &p.search_length)).ok()) return st;
    if (!(st = readDoubleParam(params, "projection_length", 10.0, &p.projection_length)).ok())
        return st;
    if (!(st = readDoubleParam(params, "sigma", 1.5, &p.sigma)).ok()) return st;
    if (!(st = readDoubleParam(params, "min_contrast", 20.0, &p.min_contrast)).ok()) return st;
    if (!(st = readDoubleParam(params, "outlier_px", 1.0, &p.outlier_px)).ok()) return st;
    if (!(st = readIntParam(params, "min_points", default_min_points, &p.min_points)).ok())
        return st;
    if (!(st = readStringParam(params, "name", default_name, &p.name)).ok()) return st;
    if (!(st = readDoubleParam(params, "lower", 0.0, &p.lower)).ok()) return st;
    if (!(st = readDoubleParam(params, "upper", 0.0, &p.upper)).ok()) return st;
    if (!(st = readStringParam(params, "polarity", "any", &polarity_str)).ok()) return st;
    if (!(st = readStringParam(params, "select", "first", &select_str)).ok()) return st;
    if (!(st = readStringParam(params, "calibration_path", "", &calibration_path)).ok()) return st;
    if (fixtured) {
        if (!(st = readIntParam(params, "pose_index", 0, &p.pose_index)).ok()) return st;
        if (!(st = checkRange(static_cast<double>(p.pose_index), 0.0, 1000.0, "pose_index",
                              "[0, 1000]"))
                 .ok()) {
            return st;
        }
    }

    const std::string min_pts_desc = "[" + std::to_string(min_points_floor) + ", 1000]";
    if (!(st = checkRange(static_cast<double>(p.num_calipers), 3.0, 1000.0, "num_calipers",
                          "[3, 1000]"))
             .ok()) {
        return st;
    }
    if (!(st = checkRange(p.search_length, 3.0, 100000.0, "search_length", "[3, 100000]")).ok())
        return st;
    if (!(st = checkRange(p.projection_length, 1.0, 100000.0, "projection_length", "[1, 100000]"))
             .ok()) {
        return st;
    }
    const std::uint64_t sample_pixels =
        static_cast<std::uint64_t>(std::llround(p.search_length)) *
        static_cast<std::uint64_t>(std::llround(p.projection_length));
    if (sample_pixels > static_cast<std::uint64_t>(oi::edge::kMaxSamplePixels)) {
        return {oi::StatusCode::kInvalidArgument,
                "parameters 'search_length' x 'projection_length' must not exceed " +
                    std::to_string(oi::edge::kMaxSamplePixels) + " pixels"};
    }
    if (!(st = checkRange(p.sigma, 0.3, 20.0, "sigma", "[0.3, 20]")).ok()) return st;
    if (!(st = checkRange(p.min_contrast, 1.0, 65535.0, "min_contrast", "[1, 65535]")).ok())
        return st;
    if (!(st = checkRange(p.outlier_px, 0.01, 1000.0, "outlier_px", "[0.01, 1000]")).ok())
        return st;
    if (!(st = checkRange(static_cast<double>(p.min_points), static_cast<double>(min_points_floor),
                          1000.0, "min_points", min_pts_desc.c_str()))
             .ok()) {
        return st;
    }
    if (p.min_points > p.num_calipers) {
        return {oi::StatusCode::kInvalidArgument,
                "parameter 'min_points' must be <= parameter 'num_calipers'"};
    }
    if (p.name.empty()) {
        return {oi::StatusCode::kInvalidArgument, "parameter 'name' must not be empty"};
    }
    if (p.lower > p.upper) {
        return {oi::StatusCode::kInvalidArgument, "parameter 'lower' must be <= parameter 'upper'"};
    }

    if (polarity_str == "any") {
        p.polarity = oi::edge::Polarity::kAny;
    } else if (polarity_str == "dark_to_light") {
        p.polarity = oi::edge::Polarity::kDarkToLight;
    } else if (polarity_str == "light_to_dark") {
        p.polarity = oi::edge::Polarity::kLightToDark;
    } else {
        return {oi::StatusCode::kInvalidArgument,
                "parameter 'polarity' must be 'dark_to_light', 'light_to_dark', or 'any'"};
    }

    if (select_str == "first") {
        p.select = oi::edge::Select::kFirst;
    } else if (select_str == "last") {
        p.select = oi::edge::Select::kLast;
    } else if (select_str == "strongest") {
        p.select = oi::edge::Select::kStrongest;
    } else {
        return {oi::StatusCode::kInvalidArgument,
                "parameter 'select' must be 'first', 'last', or 'strongest'"};
    }

    if (!calibration_path.empty()) {
        oi::CameraCalibration calib;
        st = oi::loadCalibrationFile(calibration_path, &calib);
        if (!st.ok()) return {st.code(), "parameter 'calibration_path': " + st.message()};
        p.calib = std::move(calib);
        p.has_calibration = true;
    }

    *out = std::move(p);
    return oi::Status::Ok();
}

// 工厂函数声明，由各算子源文件提供。
std::unique_ptr<oi::IOperator> createFindLine();
std::unique_ptr<oi::IOperator> createFindLineFixtured();
std::unique_ptr<oi::IOperator> createFindCircle();
std::unique_ptr<oi::IOperator> createFindCircleFixtured();

}  // namespace oi_measure_fit
