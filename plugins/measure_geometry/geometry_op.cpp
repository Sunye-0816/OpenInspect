// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 几何测量插件（measure_geometry）：只依赖核心，不依赖 OpenCV。
// 在单个插件内注册六个算子：
//   - measure.distance_point_point：两点距离
//   - measure.distance_point_line：点到无限长直线的距离（可选有符号）
//   - measure.distance_line_line：两条接近平行直线的距离
//   - measure.angle_line_line：两条直线的夹角（锐角或有向转角）
//   - measure.intersect_line_line：两条无限长直线的交点
//   - measure.circle_centers：把圆列表转成圆心点列表

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/plugin_api.h"

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::int64_t kMaxIndex = 1000;
constexpr double kMinLineLength = 1e-12;
constexpr double kParallelSinEps = 1e-9;

enum class Space { kImage, kPlane };
enum class AngleRange { kAcute, kDirected };

// 归一化后的直线几何量：端点、单位方向向量 u、右法向 n = (-u_y, u_x)。
struct LineGeom {
    oi::Point2D p1, p2, u, n;
};

template <typename T>
oi::Status readTypedParam(const oi::Params& params, const char* key, const T& default_val,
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

// 读取数值型参数为 double（兼容整数输入），类型不符或为非有限数时返回错误。
oi::Status readDoubleParam(const oi::Params& params, const char* key, double default_val,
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

// 读取下标参数并校验范围 [0, 1000]。
oi::Status readIndexParam(const oi::Params& params, const char* key, std::size_t* out) {
    std::int64_t val = 0;
    const oi::Status st = readTypedParam<std::int64_t>(params, key, 0, "an integer", &val);
    if (!st.ok()) return st;
    if (val < 0 || val > kMaxIndex) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be in [0, 1000]"};
    }
    *out = static_cast<std::size_t>(val);
    return oi::Status::Ok();
}

// 从 Context 读取指定类型的输入端口，区分缺键与类型不符。
template <typename T>
oi::Status requireInput(const oi::Context& ctx, const std::string& key, const char* type_name,
                        const T** out) {
    const oi::Value* v = ctx.find(key);
    if (v == nullptr) return {oi::StatusCode::kNotFound, "missing input at " + key};
    const T* ptr = std::get_if<T>(v);
    if (ptr == nullptr) {
        return {oi::StatusCode::kInvalidArgument,
                "input at " + key + " must be " + std::string(type_name)};
    }
    *out = ptr;
    return oi::Status::Ok();
}

// 构造未找到或坐标缺失时的 Measurement（值为 NaN，判定为 FAIL）。
oi::Measurement makeNotFoundMeasurement(const std::string& name, const std::string& unit,
                                        double lower, double upper) {
    return {name, std::numeric_limits<double>::quiet_NaN(), unit, lower, upper, oi::Verdict::kFail};
}

// 构造有效测量值对应的 Measurement，判定规则与卡尺一致：lower == 0 且 upper == 0 时不判定。
oi::Measurement makeValidMeasurement(const std::string& name, double value, const std::string& unit,
                                     double lower, double upper) {
    oi::Verdict verdict = oi::Verdict::kUnknown;
    if (lower != 0.0 || upper != 0.0) {
        verdict = (value >= lower && value <= upper) ? oi::Verdict::kPass : oi::Verdict::kFail;
    }
    return {name, value, unit, lower, upper, verdict};
}

bool isFinitePoint(const oi::Point2D& p) { return std::isfinite(p.x) && std::isfinite(p.y); }
double cross2(const oi::Point2D& a, const oi::Point2D& b) { return a.x * b.y - a.y * b.x; }
double dot2(const oi::Point2D& a, const oi::Point2D& b) { return a.x * b.x + a.y * b.y; }

// 按 space 提取二维点；物理坐标不可用或为非有限数时返回 false。
bool extractPoint(const oi::Pose2D& pose, Space space, oi::Point2D* out) {
    if (space == Space::kPlane && !pose.has_physical) return false;
    const oi::Point2D p = (space == Space::kPlane) ? oi::Point2D{pose.x_mm, pose.y_mm}
                                                   : oi::Point2D{pose.x_px, pose.y_px};
    if (!isFinitePoint(p)) return false;
    *out = p;
    return true;
}

// 按 space 提取直线并计算单位方向 u 与右法向 n = (-u_y, u_x)；退化或无物理坐标时返回 false。
bool extractLine(const oi::Line2D& line, Space space, LineGeom* out) {
    if (space == Space::kPlane && !line.has_physical) return false;
    const oi::Point2D p1 = (space == Space::kPlane) ? line.p1_mm : line.p1_px;
    const oi::Point2D p2 = (space == Space::kPlane) ? line.p2_mm : line.p2_px;
    if (!isFinitePoint(p1) || !isFinitePoint(p2)) return false;
    const double dx = p2.x - p1.x;
    const double dy = p2.y - p1.y;
    const double len = std::hypot(dx, dy);
    if (!std::isfinite(len) || len <= kMinLineLength) return false;
    out->p1 = p1;
    out->p2 = p2;
    out->u = {dx / len, dy / len};
    out->n = {-out->u.y, out->u.x};
    return true;
}

// 点 P 到直线 L 的有符号距离 s(P, L) = (P - p1) · n。
double signedDistance(const oi::Point2D& p, const LineGeom& l) {
    return (p.x - l.p1.x) * l.n.x + (p.y - l.p1.y) * l.n.y;
}

// 单位向量 u_a 到 u_b 的有向转角（度），图像上逆时针为正，范围 (-180, 180]。
double directedAngleDeg(const oi::Point2D& u_a, const oi::Point2D& u_b) {
    double deg = std::atan2(-cross2(u_a, u_b), dot2(u_a, u_b)) * (180.0 / kPi);
    if (deg <= -180.0) deg = 180.0;
    return deg == 0.0 ? 0.0 : deg;
}

// 两条直线不考虑方向的锐角（度），范围 [0, 90]。
double acuteAngleDeg(const oi::Point2D& u_a, const oi::Point2D& u_b) {
    return std::atan2(std::fabs(cross2(u_a, u_b)), std::fabs(dot2(u_a, u_b))) * (180.0 / kPi);
}

// 单位方向向量在图像坐标系中的方向角（度），逆时针为正，范围 (-180, 180]。
double directionAngleDeg(const oi::Point2D& u) {
    double deg = std::atan2(-u.y, u.x) * (180.0 / kPi);
    if (deg <= -180.0) deg = 180.0;
    return deg == 0.0 ? 0.0 : deg;
}

// 计算两条无限长直线的交点；|sin θ| < 1e-9 或结果非有限时返回 false。
bool intersectLines(const LineGeom& a, const LineGeom& b, oi::Point2D* out) {
    const double denom = cross2(a.u, b.u);
    if (std::fabs(denom) < kParallelSinEps) return false;
    const double t = cross2({b.p1.x - a.p1.x, b.p1.y - a.p1.y}, b.u) / denom;
    const oi::Point2D pt{a.p1.x + t * a.u.x, a.p1.y + t * a.u.y};
    if (!isFinitePoint(pt)) return false;
    *out = pt;
    return true;
}

// 四个输出 Measurement 的几何算子的公共基类，统一处理参数校验、异常处理与结果写出。
class GeometryMeasureOp : public oi::IOperator {
public:
    oi::Status init(const oi::Params& params) final {
        try {
            initialized_ = false;
            std::size_t idx_a = 0;
            std::size_t idx_b = 0;
            std::string space_str;
            std::string name;
            double lower = 0.0;
            double upper = 0.0;

            oi::Status st = readIndexParam(params, idx_a_name_, &idx_a);
            if (!st.ok()) return st;
            st = readIndexParam(params, idx_b_name_, &idx_b);
            if (!st.ok()) return st;
            st = readTypedParam<std::string>(params, "space", "image", "a string", &space_str);
            if (!st.ok()) return st;
            Space space = Space::kImage;
            if (space_str == "plane") {
                space = Space::kPlane;
            } else if (space_str != "image") {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'space' must be 'image' or 'plane'"};
            }
            st = readTypedParam<std::string>(params, "name", default_name_, "a string", &name);
            if (!st.ok()) return st;
            if (name.empty()) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'name' must not be empty"};
            }
            st = readDoubleParam(params, "lower", 0.0, &lower);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "upper", 0.0, &upper);
            if (!st.ok()) return st;
            if (lower > upper) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'lower' must be <= parameter 'upper'"};
            }
            st = initExtra(params);
            if (!st.ok()) return st;

            idx_a_ = idx_a;
            idx_b_ = idx_b;
            space_ = space;
            name_ = std::move(name);
            lower_ = lower;
            upper_ = upper;
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) final {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition,
                        std::string(op_name_) + " must be initialized before run"};
            }
            if (in.size() != 2 || out.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects 2 inputs and 1 output (measurements)"};
            }
            double value = 0.0;
            bool found = false;
            const oi::Status st = compute(ctx, in, &found, &value);
            if (!st.ok()) return st;
            const std::string u = is_angle_ ? "deg" : (space_ == Space::kPlane ? "mm" : "px");
            const oi::Measurement m = (found && std::isfinite(value))
                                          ? makeValidMeasurement(name_, value, u, lower_, upper_)
                                          : makeNotFoundMeasurement(name_, u, lower_, upper_);
            ctx.set(out[0], std::vector<oi::Measurement>{m});
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

protected:
    GeometryMeasureOp(const char* op_name, const char* idx_a_name, const char* idx_b_name,
                      const char* default_name, bool is_angle)
        : op_name_(op_name),
          idx_a_name_(idx_a_name),
          idx_b_name_(idx_b_name),
          default_name_(default_name),
          is_angle_(is_angle),
          name_(default_name) {}

    // label、idx_a_label、idx_b_label 是界面上显示的中文名。
    oi::OperatorInfo makeInfo(const char* label, std::string summary,
                              std::vector<oi::PortDef> inputs, const char* idx_a_label,
                              const char* idx_b_label,
                              std::vector<oi::ParamDef> extra_params = {}) const {
        oi::OperatorInfo i;
        i.name = op_name_;
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = std::move(summary);
        i.label = label;
        i.inputs = std::move(inputs);
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量值"}};
        const std::vector<oi::ParamChoice> space_choices = {
            {"image", "图像坐标（px）"}, {"plane", "测量平面坐标（mm，要有标定）"}};
        // 距离的单位随 space 变（px 或 mm），所以只有角度的上下限写单位。
        const char* tol_unit = is_angle_ ? "°" : "";
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {idx_a_name_, "0-based element index in the first input list", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex), idx_a_label},
            {idx_b_name_, "0-based element index in the second input list", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex), idx_b_label},
            {"space", "Coordinate space: image (px) or plane (mm)", std::string("image"), 0.0, 0.0,
             "坐标", "", space_choices},
            {"name", "Output measurement name", std::string(default_name_), 0.0, 0.0, "测量名"},
            {"lower", "Lower tolerance limit (lower == 0 and upper == 0 disables verdict)", 0.0,
             0.0, 0.0, "下限", tol_unit},
            {"upper", "Upper tolerance limit (lower == 0 and upper == 0 disables verdict)", 0.0,
             0.0, 0.0, "上限", tol_unit},
        };
        for (oi::ParamDef& p : extra_params) i.params.push_back(std::move(p));
        return i;
    }

    virtual oi::Status initExtra(const oi::Params& /*params*/) { return oi::Status::Ok(); }
    virtual oi::Status compute(const oi::Context& ctx, const std::vector<std::string>& in,
                               bool* found, double* value) const = 0;

    const char* op_name_;
    const char* idx_a_name_;
    const char* idx_b_name_;
    const char* default_name_;
    bool is_angle_;
    bool initialized_ = false;
    std::size_t idx_a_ = 0;
    std::size_t idx_b_ = 0;
    Space space_ = Space::kImage;
    std::string name_;
    double lower_ = 0.0;
    double upper_ = 0.0;
};

class DistancePointPointOp : public GeometryMeasureOp {
public:
    DistancePointPointOp()
        : GeometryMeasureOp("measure.distance_point_point", "index_a", "index_b", "distance",
                            false) {}

    oi::OperatorInfo info() const override {
        return makeInfo(
            "点到点距离",
            "Euclidean distance ||A - B|| between points_a[index_a] and points_b[index_b] in "
            "image (px) or plane (mm) coordinates; returns NaN with FAIL verdict when an index is "
            "out of range or physical coordinates are unavailable",
            {{"points_a", "std::vector<Pose2D>", "点 A"},
             {"points_b", "std::vector<Pose2D>", "点 B"}},
            "点 A 的序号（从 0 起）", "点 B 的序号（从 0 起）");
    }

protected:
    oi::Status compute(const oi::Context& ctx, const std::vector<std::string>& in, bool* found,
                       double* value) const override {
        const std::vector<oi::Pose2D>* pts_a = nullptr;
        const std::vector<oi::Pose2D>* pts_b = nullptr;
        oi::Status st = requireInput(ctx, in[0], "std::vector<Pose2D>", &pts_a);
        if (!st.ok()) return st;
        st = requireInput(ctx, in[1], "std::vector<Pose2D>", &pts_b);
        if (!st.ok()) return st;

        oi::Point2D a, b;
        if (idx_a_ >= pts_a->size() || idx_b_ >= pts_b->size() ||
            !extractPoint((*pts_a)[idx_a_], space_, &a) ||
            !extractPoint((*pts_b)[idx_b_], space_, &b)) {
            return oi::Status::Ok();
        }
        *value = std::hypot(a.x - b.x, a.y - b.y);
        *found = true;
        return oi::Status::Ok();
    }
};

class DistancePointLineOp : public GeometryMeasureOp {
public:
    DistancePointLineOp()
        : GeometryMeasureOp("measure.distance_point_line", "point_index", "line_index", "distance",
                            false) {}

    oi::OperatorInfo info() const override {
        return makeInfo(
            "点到直线距离",
            "Distance from points[point_index] to infinite line lines[line_index] in image (px) "
            "or plane (mm) coordinates; with u = (p2 - p1)/||p2 - p1|| and right-hand normal "
            "n = (-u_y, u_x), signed distance is s(P, L) = (P - p1).n (positive to the right of "
            "p1->p2, i.e. below a rightward horizontal line in image coordinates), returning s "
            "when signed=true or |s| when signed=false; returns NaN with FAIL verdict if "
            "unavailable or degenerate",
            {{"points", "std::vector<Pose2D>", "点"}, {"lines", "std::vector<Line2D>", "直线"}},
            "点的序号（从 0 起）", "直线的序号（从 0 起）",
            {{"signed", "Return signed distance s(P, L) when true, |s(P, L)| when false", false,
              0.0, 0.0, "带正负号"}});
    }

protected:
    oi::Status initExtra(const oi::Params& params) override {
        return readTypedParam<bool>(params, "signed", false, "a bool", &signed_);
    }

    oi::Status compute(const oi::Context& ctx, const std::vector<std::string>& in, bool* found,
                       double* value) const override {
        const std::vector<oi::Pose2D>* pts = nullptr;
        const std::vector<oi::Line2D>* lines = nullptr;
        oi::Status st = requireInput(ctx, in[0], "std::vector<Pose2D>", &pts);
        if (!st.ok()) return st;
        st = requireInput(ctx, in[1], "std::vector<Line2D>", &lines);
        if (!st.ok()) return st;

        oi::Point2D p;
        LineGeom l;
        if (idx_a_ >= pts->size() || idx_b_ >= lines->size() ||
            !extractPoint((*pts)[idx_a_], space_, &p) ||
            !extractLine((*lines)[idx_b_], space_, &l)) {
            return oi::Status::Ok();
        }
        const double s = signedDistance(p, l);
        *value = signed_ ? s : std::fabs(s);
        *found = true;
        return oi::Status::Ok();
    }

private:
    bool signed_ = false;
};

class DistanceLineLineOp : public GeometryMeasureOp {
public:
    DistanceLineLineOp()
        : GeometryMeasureOp("measure.distance_line_line", "index_a", "index_b", "distance", false) {
    }

    oi::OperatorInfo info() const override {
        return makeInfo(
            "两线距离",
            "Distance between two nearly parallel lines lines_a[index_a] and lines_b[index_b] in "
            "image (px) or plane (mm) coordinates, computed as "
            "(|s(mid_A, B)| + |s(mid_B, A)|) / 2 where mid is each segment midpoint and "
            "s(P, L) = (P - p1).n; intended only for nearly parallel lines; returns NaN with FAIL "
            "verdict if unavailable or degenerate",
            {{"lines_a", "std::vector<Line2D>", "直线 A"},
             {"lines_b", "std::vector<Line2D>", "直线 B"}},
            "直线 A 的序号（从 0 起）", "直线 B 的序号（从 0 起）");
    }

protected:
    oi::Status compute(const oi::Context& ctx, const std::vector<std::string>& in, bool* found,
                       double* value) const override {
        const std::vector<oi::Line2D>* lines_a = nullptr;
        const std::vector<oi::Line2D>* lines_b = nullptr;
        oi::Status st = requireInput(ctx, in[0], "std::vector<Line2D>", &lines_a);
        if (!st.ok()) return st;
        st = requireInput(ctx, in[1], "std::vector<Line2D>", &lines_b);
        if (!st.ok()) return st;

        LineGeom a, b;
        if (idx_a_ >= lines_a->size() || idx_b_ >= lines_b->size() ||
            !extractLine((*lines_a)[idx_a_], space_, &a) ||
            !extractLine((*lines_b)[idx_b_], space_, &b)) {
            return oi::Status::Ok();
        }
        const oi::Point2D mid_a{0.5 * (a.p1.x + a.p2.x), 0.5 * (a.p1.y + a.p2.y)};
        const oi::Point2D mid_b{0.5 * (b.p1.x + b.p2.x), 0.5 * (b.p1.y + b.p2.y)};
        *value = 0.5 * (std::fabs(signedDistance(mid_a, b)) + std::fabs(signedDistance(mid_b, a)));
        *found = true;
        return oi::Status::Ok();
    }
};

class AngleLineLineOp : public GeometryMeasureOp {
public:
    AngleLineLineOp()
        : GeometryMeasureOp("measure.angle_line_line", "index_a", "index_b", "angle", true) {}

    oi::OperatorInfo info() const override {
        const std::vector<oi::ParamChoice> range_choices = {{"acute", "锐角（0~90°）"},
                                                            {"directed", "带方向（-180~180°）"}};
        return makeInfo(
            "两线夹角",
            "Angle in degrees between lines_a[index_a] and lines_b[index_b] in image or plane "
            "coordinates; directed angle theta = atan2(-(u_A x u_B), u_A.u_B) in (-180, 180] "
            "(CCW-positive in image and in the same-handed calibrated measurement plane); "
            "range='directed' outputs theta, range='acute' outputs the undirected acute angle in "
            "[0, 90]; returns NaN with FAIL verdict if unavailable or degenerate",
            {{"lines_a", "std::vector<Line2D>", "直线 A"},
             {"lines_b", "std::vector<Line2D>", "直线 B"}},
            "直线 A 的序号（从 0 起）", "直线 B 的序号（从 0 起）",
            {{"range", "Angle range: acute ([0, 90]) or directed ((-180, 180])",
              std::string("acute"), 0.0, 0.0, "角度范围", "", range_choices}});
    }

protected:
    oi::Status initExtra(const oi::Params& params) override {
        std::string range_str;
        const oi::Status st =
            readTypedParam<std::string>(params, "range", "acute", "a string", &range_str);
        if (!st.ok()) return st;
        if (range_str == "acute") {
            range_ = AngleRange::kAcute;
        } else if (range_str == "directed") {
            range_ = AngleRange::kDirected;
        } else {
            return {oi::StatusCode::kInvalidArgument,
                    "parameter 'range' must be 'acute' or 'directed'"};
        }
        return oi::Status::Ok();
    }

    oi::Status compute(const oi::Context& ctx, const std::vector<std::string>& in, bool* found,
                       double* value) const override {
        const std::vector<oi::Line2D>* lines_a = nullptr;
        const std::vector<oi::Line2D>* lines_b = nullptr;
        oi::Status st = requireInput(ctx, in[0], "std::vector<Line2D>", &lines_a);
        if (!st.ok()) return st;
        st = requireInput(ctx, in[1], "std::vector<Line2D>", &lines_b);
        if (!st.ok()) return st;

        LineGeom a, b;
        if (idx_a_ >= lines_a->size() || idx_b_ >= lines_b->size() ||
            !extractLine((*lines_a)[idx_a_], space_, &a) ||
            !extractLine((*lines_b)[idx_b_], space_, &b)) {
            return oi::Status::Ok();
        }
        *value = (range_ == AngleRange::kDirected) ? directedAngleDeg(a.u, b.u)
                                                   : acuteAngleDeg(a.u, b.u);
        *found = true;
        return oi::Status::Ok();
    }

private:
    AngleRange range_ = AngleRange::kAcute;
};

class IntersectLineLineOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "measure.intersect_line_line";
        i.label = "两线交点";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary =
            "Intersection of infinite lines lines_a[index_a] and lines_b[index_b]; always "
            "computes pixel coordinates (x_px, y_px), and computes plane coordinates "
            "(x_mm, y_mm, has_physical=true) when both lines have physical coordinates and "
            "intersect in plane space; angle_deg is line A's image direction "
            "atan2(-u_A.y, u_A.x) in (-180, 180], scale=1, score=min(score_A, score_B); "
            "outputs empty points when out of range, degenerate, or parallel (|sin(theta)| < 1e-9)";
        i.inputs = {{"lines_a", "std::vector<Line2D>", "直线 A"},
                    {"lines_b", "std::vector<Line2D>", "直线 B"}};
        i.outputs = {{"points", "std::vector<Pose2D>", "交点"}};
        i.params = {
            {"index_a", "0-based element index in lines_a", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex), "直线 A 的序号（从 0 起）"},
            {"index_b", "0-based element index in lines_b", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex), "直线 B 的序号（从 0 起）"},
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            std::size_t idx_a = 0, idx_b = 0;
            oi::Status st = readIndexParam(params, "index_a", &idx_a);
            if (!st.ok()) return st;
            st = readIndexParam(params, "index_b", &idx_b);
            if (!st.ok()) return st;
            idx_a_ = idx_a;
            idx_b_ = idx_b;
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
                        "measure.intersect_line_line must be initialized before run"};
            }
            if (in.size() != 2 || out.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects 2 inputs (lines_a, lines_b) and 1 output (points)"};
            }
            const std::vector<oi::Line2D>* lines_a = nullptr;
            const std::vector<oi::Line2D>* lines_b = nullptr;
            oi::Status st = requireInput(ctx, in[0], "std::vector<Line2D>", &lines_a);
            if (!st.ok()) return st;
            st = requireInput(ctx, in[1], "std::vector<Line2D>", &lines_b);
            if (!st.ok()) return st;

            std::vector<oi::Pose2D> points;
            LineGeom a_px, b_px;
            oi::Point2D pt_px;
            if (idx_a_ < lines_a->size() && idx_b_ < lines_b->size() &&
                extractLine((*lines_a)[idx_a_], Space::kImage, &a_px) &&
                extractLine((*lines_b)[idx_b_], Space::kImage, &b_px) &&
                intersectLines(a_px, b_px, &pt_px)) {
                const oi::Line2D& raw_a = (*lines_a)[idx_a_];
                const oi::Line2D& raw_b = (*lines_b)[idx_b_];
                oi::Pose2D pose;
                pose.x_px = pt_px.x;
                pose.y_px = pt_px.y;
                pose.angle_deg = directionAngleDeg(a_px.u);
                pose.scale = 1.0;
                pose.score = std::min(raw_a.score, raw_b.score);
                // 两条线都带毫米坐标时，再在测量平面坐标系里求一次交点。
                LineGeom a_mm, b_mm;
                oi::Point2D pt_mm;
                if (extractLine(raw_a, Space::kPlane, &a_mm) &&
                    extractLine(raw_b, Space::kPlane, &b_mm) &&
                    intersectLines(a_mm, b_mm, &pt_mm)) {
                    pose.x_mm = pt_mm.x;
                    pose.y_mm = pt_mm.y;
                    pose.has_physical = true;
                }
                points.push_back(pose);
            }
            ctx.set(out[0], std::move(points));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

private:
    bool initialized_ = false;
    std::size_t idx_a_ = 0;
    std::size_t idx_b_ = 0;
};

class CircleCentersOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "measure.circle_centers";
        i.label = "取圆心";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary =
            "Convert each Circle2D in circles into a Pose2D at its center: "
            "center_px -> (x_px, y_px), center_mm -> (x_mm, y_mm) when has_physical is true, "
            "angle_deg=0, scale=1, score=circle.score; outputs empty points when circles is empty";
        i.inputs = {{"circles", "std::vector<Circle2D>", "圆"}};
        i.outputs = {{"points", "std::vector<Pose2D>", "圆心"}};
        return i;
    }

    oi::Status init(const oi::Params& /*params*/) override {
        initialized_ = true;
        return oi::Status::Ok();
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "measure.circle_centers must be initialized before run"};
            }
            if (in.size() != 1 || out.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects 1 input (circles) and 1 output (points)"};
            }
            const std::vector<oi::Circle2D>* circles = nullptr;
            const oi::Status st = requireInput(ctx, in[0], "std::vector<Circle2D>", &circles);
            if (!st.ok()) return st;

            std::vector<oi::Pose2D> points;
            points.reserve(circles->size());
            for (const oi::Circle2D& c : *circles) {
                oi::Pose2D p;
                p.x_px = c.center_px.x;
                p.y_px = c.center_px.y;
                if (c.has_physical) {
                    p.x_mm = c.center_mm.x;
                    p.y_mm = c.center_mm.y;
                    p.has_physical = true;
                }
                p.angle_deg = 0.0;
                p.scale = 1.0;
                p.score = c.score;
                points.push_back(p);
            }
            ctx.set(out[0], std::move(points));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        }
    }

private:
    bool initialized_ = false;
};

template <typename Op>
std::unique_ptr<oi::IOperator> createOp() {
    return std::make_unique<Op>();
}

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    const oi::OperatorFactory kFactories[] = {
        &createOp<DistancePointPointOp>, &createOp<DistancePointLineOp>,
        &createOp<DistanceLineLineOp>,   &createOp<AngleLineLineOp>,
        &createOp<IntersectLineLineOp>,  &createOp<CircleCentersOp>,
    };
    for (const oi::OperatorFactory& factory : kFactories) {
        const oi::Status st = registry->add(factory);
        if (!st.ok()) {
            *out_status = st;
            return;
        }
    }
    *out_status = oi::Status::Ok();
}
