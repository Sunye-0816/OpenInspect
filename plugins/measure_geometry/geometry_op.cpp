// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 几何测量插件（measure_geometry）：只依赖核心，不依赖 OpenCV。
// 当前注册四个输出 Measurement 的算子：
//   - measure.distance_point_point：两点距离
//   - measure.distance_point_line：点到无限长直线的距离（可选有符号）
//   - measure.distance_line_line：两条接近平行直线的距离
//   - measure.angle_line_line：两条直线的夹角（锐角或有向转角）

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

    oi::OperatorInfo makeInfo(std::string summary, std::vector<oi::PortDef> inputs,
                              std::vector<oi::ParamDef> extra_params = {}) const {
        oi::OperatorInfo i;
        i.name = op_name_;
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = std::move(summary);
        i.inputs = std::move(inputs);
        i.outputs = {{"measurements", "std::vector<Measurement>"}};
        i.params = {
            {idx_a_name_, "0-based element index in the first input list", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex)},
            {idx_b_name_, "0-based element index in the second input list", std::int64_t{0}, 0.0,
             static_cast<double>(kMaxIndex)},
            {"space", "Coordinate space: image (px) or plane (mm)", std::string("image"), 0.0, 0.0},
            {"name", "Output measurement name", std::string(default_name_), 0.0, 0.0},
            {"lower", "Lower tolerance limit (lower == 0 and upper == 0 disables verdict)", 0.0,
             0.0, 0.0},
            {"upper", "Upper tolerance limit (lower == 0 and upper == 0 disables verdict)", 0.0,
             0.0, 0.0},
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
            "Euclidean distance ||A - B|| between points_a[index_a] and points_b[index_b] in "
            "image (px) or plane (mm) coordinates; returns NaN with FAIL verdict when an index is "
            "out of range or physical coordinates are unavailable",
            {{"points_a", "std::vector<Pose2D>"}, {"points_b", "std::vector<Pose2D>"}});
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
            "Distance from points[point_index] to infinite line lines[line_index] in image (px) "
            "or plane (mm) coordinates; with u = (p2 - p1)/||p2 - p1|| and right-hand normal "
            "n = (-u_y, u_x), signed distance is s(P, L) = (P - p1).n (positive to the right of "
            "p1->p2, i.e. below a rightward horizontal line in image coordinates), returning s "
            "when signed=true or |s| when signed=false; returns NaN with FAIL verdict if "
            "unavailable or degenerate",
            {{"points", "std::vector<Pose2D>"}, {"lines", "std::vector<Line2D>"}},
            {{"signed", "Return signed distance s(P, L) when true, |s(P, L)| when false", false,
              0.0, 0.0}});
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
            "Distance between two nearly parallel lines lines_a[index_a] and lines_b[index_b] in "
            "image (px) or plane (mm) coordinates, computed as "
            "(|s(mid_A, B)| + |s(mid_B, A)|) / 2 where mid is each segment midpoint and "
            "s(P, L) = (P - p1).n; intended only for nearly parallel lines; returns NaN with FAIL "
            "verdict if unavailable or degenerate",
            {{"lines_a", "std::vector<Line2D>"}, {"lines_b", "std::vector<Line2D>"}});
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
        return makeInfo(
            "Angle in degrees between lines_a[index_a] and lines_b[index_b] in image or plane "
            "coordinates; directed angle theta = atan2(-(u_A x u_B), u_A.u_B) in (-180, 180] "
            "(CCW-positive in image and in the same-handed calibrated measurement plane); "
            "range='directed' outputs theta, range='acute' outputs the undirected acute angle in "
            "[0, 90]; returns NaN with FAIL verdict if unavailable or degenerate",
            {{"lines_a", "std::vector<Line2D>"}, {"lines_b", "std::vector<Line2D>"}},
            {{"range", "Angle range: acute ([0, 90]) or directed ((-180, 180])",
              std::string("acute"), 0.0, 0.0}});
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

template <typename Op>
std::unique_ptr<oi::IOperator> createOp() {
    return std::make_unique<Op>();
}

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    constexpr oi::OperatorFactory kFactories[] = {
        &createOp<DistancePointPointOp>,
        &createOp<DistancePointLineOp>,
        &createOp<DistanceLineLineOp>,
        &createOp<AngleLineLineOp>,
    };
    for (oi::OperatorFactory factory : kFactories) {
        const oi::Status st = registry->add(factory);
        if (!st.ok()) {
            *out_status = st;
            return;
        }
    }
    *out_status = oi::Status::Ok();
}
