// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// measure_geometry 插件的单元测试（不依赖 OpenCV，数据在代码里构造）：
// 覆盖任务单 012 第 4 条的 1~7 项（两点距离、点到直线距离、线线距离、线线夹角、
// 线线交点、圆心提取、越界/缺物理坐标/公差判定/参数错误，以及 Flow::fromJson 流程测试）。
// 退出码 = 失败的检查数。

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "oi/flow.h"
#include "oi/plugin_loader.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

constexpr double kPi = 3.14159265358979323846;

bool near(double a, double b, double eps = 1e-9) { return std::fabs(a - b) < eps; }

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

oi::Pose2D makePose(double x_px, double y_px, bool has_mm = false, double x_mm = 0.0,
                    double y_mm = 0.0) {
    oi::Pose2D p;
    p.x_px = x_px;
    p.y_px = y_px;
    p.x_mm = x_mm;
    p.y_mm = y_mm;
    p.has_physical = has_mm;
    return p;
}

oi::Line2D makeLine(oi::Point2D p1_px, oi::Point2D p2_px, double score = 1.0, bool has_mm = false,
                    oi::Point2D p1_mm = {}, oi::Point2D p2_mm = {}) {
    oi::Line2D l;
    l.p1_px = p1_px;
    l.p2_px = p2_px;
    l.p1_mm = p1_mm;
    l.p2_mm = p2_mm;
    l.has_physical = has_mm;
    l.score = score;
    return l;
}

// 按图像坐标系下逆时针为正的角度 angle_deg 构造穿过 center、长度为 len 的直线。
oi::Line2D makeAngleLine(oi::Point2D center, double angle_deg, double len = 100.0,
                         double score = 1.0) {
    const double rad = angle_deg * kPi / 180.0;
    const double ux = std::cos(rad);
    const double uy = -std::sin(rad);
    const double half = 0.5 * len;
    return makeLine({center.x - half * ux, center.y - half * uy},
                    {center.x + half * ux, center.y + half * uy}, score);
}

oi::Circle2D makeCircle(oi::Point2D center_px, double radius_px, double score = 1.0,
                        bool has_mm = false, oi::Point2D center_mm = {}, double radius_mm = 0.0) {
    oi::Circle2D c;
    c.center_px = center_px;
    c.radius_px = radius_px;
    c.center_mm = center_mm;
    c.radius_mm = radius_mm;
    c.has_physical = has_mm;
    c.score = score;
    return c;
}

// 运行任一双输入、单 Measurement 输出的算子。
struct MeasureRun {
    oi::Status status;
    std::vector<oi::Measurement> measurements;
};

template <typename InputA, typename InputB>
MeasureRun runMeasure2(const oi::Registry& reg, const std::string& op_name,
                       const oi::Params& params, const InputA& in_a, const InputB& in_b) {
    MeasureRun r;
    std::unique_ptr<oi::IOperator> op = reg.create(op_name);
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, op_name + " is not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;
    oi::Context ctx;
    ctx.set("in.a", in_a);
    ctx.set("in.b", in_b);
    r.status = op->run(ctx, {"in.a", "in.b"}, {"out.m"});
    if (!r.status.ok()) return r;
    const auto* out = ctx.get<std::vector<oi::Measurement>>("out.m");
    if (out == nullptr) {
        r.status = {oi::StatusCode::kInternal, "no measurements output"};
        return r;
    }
    r.measurements = *out;
    return r;
}

// 运行输出 std::vector<Pose2D> 的算子（交点或圆心）。
struct PointsRun {
    oi::Status status;
    std::vector<oi::Pose2D> points;
};

PointsRun runIntersect(const oi::Registry& reg, const oi::Params& params,
                       const std::vector<oi::Line2D>& a, const std::vector<oi::Line2D>& b) {
    PointsRun r;
    std::unique_ptr<oi::IOperator> op = reg.create("measure.intersect_line_line");
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, "measure.intersect_line_line is not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;
    oi::Context ctx;
    ctx.set("in.a", a);
    ctx.set("in.b", b);
    r.status = op->run(ctx, {"in.a", "in.b"}, {"out.p"});
    if (!r.status.ok()) return r;
    const auto* out = ctx.get<std::vector<oi::Pose2D>>("out.p");
    if (out == nullptr) {
        r.status = {oi::StatusCode::kInternal, "no points output"};
        return r;
    }
    r.points = *out;
    return r;
}

PointsRun runCircleCenters(const oi::Registry& reg, const std::vector<oi::Circle2D>& circles) {
    PointsRun r;
    std::unique_ptr<oi::IOperator> op = reg.create("measure.circle_centers");
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, "measure.circle_centers is not registered"};
        return r;
    }
    r.status = op->init({});
    if (!r.status.ok()) return r;
    oi::Context ctx;
    ctx.set("in.c", circles);
    r.status = op->run(ctx, {"in.c"}, {"out.p"});
    if (!r.status.ok()) return r;
    const auto* out = ctx.get<std::vector<oi::Pose2D>>("out.p");
    if (out == nullptr) {
        r.status = {oi::StatusCode::kInternal, "no points output"};
        return r;
    }
    r.points = *out;
    return r;
}

// 检查六个算子注册、许可证、端口和参数声明。
void testOperatorInfo(const oi::Registry& reg) {
    const std::vector<std::string> ops = {
        "measure.distance_point_point", "measure.distance_point_line", "measure.distance_line_line",
        "measure.angle_line_line",      "measure.intersect_line_line", "measure.circle_centers",
    };
    for (const std::string& name : ops) {
        std::unique_ptr<oi::IOperator> op = reg.create(name);
        CHECK(op != nullptr);
        if (!op) continue;
        const oi::OperatorInfo info = op->info();
        CHECK(info.name == name);
        CHECK(info.license == "Apache-2.0");
        CHECK(!info.summary.empty());
    }
    // 确认 measure.circle_centers 无参数、measure.intersect_line_line 只有两个下标参数。
    CHECK(reg.create("measure.circle_centers")->info().params.empty());
    CHECK(reg.create("measure.intersect_line_line")->info().params.size() == 2);
}

// 1. 两点距离 3-4-5；点到直线的有符号距离（水平向右的线，下方的点为正）。
void testPointPointAndPointLine(const oi::Registry& reg) {
    const std::vector<oi::Pose2D> pa = {makePose(1.0, 2.0), makePose(10.0, 20.0)};
    const std::vector<oi::Pose2D> pb = {makePose(4.0, 6.0), makePose(13.0, 24.0)};
    MeasureRun r = runMeasure2(reg, "measure.distance_point_point", {}, pa, pb);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) {
        CHECK(r.measurements[0].name == "distance");
        CHECK(r.measurements[0].unit == "px");
        CHECK(near(r.measurements[0].value, 5.0, 1e-12));
        CHECK(r.measurements[0].verdict == oi::Verdict::kUnknown);
    }
    // 使用非零下标 index_a=1, index_b=0：||(10, 20) - (4, 6)|| = hypot(6, 14)。
    r = runMeasure2(reg, "measure.distance_point_point",
                    {{"index_a", std::int64_t{1}}, {"index_b", std::int64_t{0}}}, pa, pb);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) {
        CHECK(near(r.measurements[0].value, std::hypot(6.0, 14.0), 1e-12));
    }

    // 水平向右的线 y = 10：下方点 y = 17.5 有符号距离为 +7.5，上方点 y = 2.5 为 -7.5。
    const std::vector<oi::Line2D> hline = {makeLine({0.0, 10.0}, {100.0, 10.0})};
    const std::vector<oi::Pose2D> pts = {makePose(30.0, 17.5), makePose(30.0, 2.5),
                                         makePose(250.0, 13.0)};

    // 下方点，signed = true -> +7.5
    r = runMeasure2(reg, "measure.distance_point_line",
                    {{"point_index", std::int64_t{0}}, {"signed", true}}, pts, hline);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) {
        CHECK(near(r.measurements[0].value, 7.5, 1e-12));
        CHECK(r.measurements[0].unit == "px");
    }

    // 上方点，signed = true -> -7.5；默认 signed = false -> +7.5
    r = runMeasure2(reg, "measure.distance_point_line",
                    {{"point_index", std::int64_t{1}}, {"signed", true}}, pts, hline);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) CHECK(near(r.measurements[0].value, -7.5, 1e-12));

    r = runMeasure2(reg, "measure.distance_point_line", {{"point_index", std::int64_t{1}}}, pts,
                    hline);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) CHECK(near(r.measurements[0].value, 7.5, 1e-12));

    // 超出线段端点（x = 250）：按无限长直线算，仍为 +3.0。
    r = runMeasure2(reg, "measure.distance_point_line",
                    {{"point_index", std::int64_t{2}}, {"signed", true}}, pts, hline);
    CHECK(r.status.ok() && r.measurements.size() == 1);
    if (r.measurements.size() == 1) CHECK(near(r.measurements[0].value, 3.0, 1e-12));

    // 斜向直线 u = (3/5, -4/5)，右法向 n = (4/5, 3/5)：
    // p1 = (10, 20)，点 P = p1 + 5 * n = (14, 23) -> s = +5；Q = p1 - 5 * n = (6, 17) -> s = -5。
    const std::vector<oi::Line2D> diag = {makeLine({10.0, 20.0}, {40.0, -20.0})};
    const std::vector<oi::Pose2D> diag_pts = {makePose(14.0, 23.0), makePose(6.0, 17.0)};
    r = runMeasure2(reg, "measure.distance_point_line",
                    {{"point_index", std::int64_t{0}}, {"signed", true}}, diag_pts, diag);
    CHECK(r.status.ok() && r.measurements.size() == 1 && near(r.measurements[0].value, 5.0, 1e-12));
    r = runMeasure2(reg, "measure.distance_point_line",
                    {{"point_index", std::int64_t{1}}, {"signed", true}}, diag_pts, diag);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, -5.0, 1e-12));
}

// 2. 平行线距离 12.5（同向、反向，误差 < 1e-12）；差 1° 时符合公式。
void testDistanceLineLine(const oi::Registry& reg) {
    // 水平平行线：相距 12.5，同向与反向结果相同。
    const std::vector<oi::Line2D> a = {makeLine({0.0, 10.0}, {100.0, 10.0})};
    const std::vector<oi::Line2D> b_same = {makeLine({20.0, 22.5}, {140.0, 22.5})};
    const std::vector<oi::Line2D> b_rev = {makeLine({140.0, 22.5}, {20.0, 22.5})};

    MeasureRun r = runMeasure2(reg, "measure.distance_line_line", {}, a, b_same);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, 12.5, 1e-12));
    r = runMeasure2(reg, "measure.distance_line_line", {}, a, b_rev);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, 12.5, 1e-12));

    // 斜向平行线（u = (3/5, -4/5), n = (4/5, 3/5)），沿法向平移 12.5：delta = (10.0, 7.5)。
    const std::vector<oi::Line2D> ta = {makeLine({0.0, 40.0}, {60.0, -40.0})};
    const std::vector<oi::Line2D> tb_same = {makeLine({10.0, 47.5}, {70.0, -32.5})};
    const std::vector<oi::Line2D> tb_rev = {makeLine({70.0, -32.5}, {10.0, 47.5})};
    r = runMeasure2(reg, "measure.distance_line_line", {}, ta, tb_same);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, 12.5, 1e-12));
    r = runMeasure2(reg, "measure.distance_line_line", {}, ta, tb_rev);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, 12.5, 1e-12));

    // 两条线差 1°：A 中点 (30, 0) 水平，B 中点 (80, 20) 方向 +1°（u_B = (cos1°, -sin1°),
    // n_B = (sin1°, cos1°)）。
    // |s(mid_B, A)| = 20，|s(mid_A, B)| = |(-50)*sin1° + (-20)*cos1°| = 50*sin1° + 20*cos1°。
    const std::vector<oi::Line2D> la = {makeAngleLine({30.0, 0.0}, 0.0, 100.0)};
    const std::vector<oi::Line2D> lb = {makeAngleLine({80.0, 20.0}, 1.0, 100.0)};
    const double rad = 1.0 * kPi / 180.0;
    const double expected = 0.5 * (20.0 + std::fabs(-50.0 * std::sin(rad) - 20.0 * std::cos(rad)));
    r = runMeasure2(reg, "measure.distance_line_line", {}, la, lb);
    CHECK(r.status.ok() && r.measurements.size() == 1 &&
          near(r.measurements[0].value, expected, 1e-12));
}

// 3. 夹角：多组角度（含 179° 与 -179° 跨过 ±180°）的 directed 和 acute；交换 A、B 后 directed
// 变号。
void testAngleLineLine(const oi::Registry& reg) {
    struct Case {
        double deg_a;
        double deg_b;
        double expected_directed;
        double expected_acute;
        bool check_swap_negates;
    };
    const std::vector<Case> cases = {
        {0.0, 0.0, 0.0, 0.0, true},        {0.0, 30.0, 30.0, 30.0, true},
        {0.0, -45.0, -45.0, 45.0, true},   {0.0, 90.0, 90.0, 90.0, true},
        {0.0, 135.0, 135.0, 45.0, true},   {0.0, -120.0, -120.0, 60.0, true},
        {0.0, 180.0, 180.0, 0.0, false},  // 180° 固定落在 (-180, 180] 的 +180°
        {179.0, -179.0, 2.0, 2.0, true},  // 跨过 ±180°
        {170.0, -160.0, 30.0, 30.0, true}, {-170.0, 20.0, -170.0, 10.0, true},
    };

    for (const Case& c : cases) {
        const std::vector<oi::Line2D> la = {makeAngleLine({50.0, 50.0}, c.deg_a)};
        const std::vector<oi::Line2D> lb = {makeAngleLine({80.0, 20.0}, c.deg_b)};

        // 默认 acute，默认名称 "angle"，单位 "deg"
        MeasureRun r_acute = runMeasure2(reg, "measure.angle_line_line", {}, la, lb);
        CHECK(r_acute.status.ok() && r_acute.measurements.size() == 1);
        if (r_acute.measurements.size() == 1) {
            CHECK(r_acute.measurements[0].name == "angle");
            CHECK(r_acute.measurements[0].unit == "deg");
            CHECK(near(r_acute.measurements[0].value, c.expected_acute, 1e-12));
        }

        // directed
        MeasureRun r_dir = runMeasure2(reg, "measure.angle_line_line",
                                       {{"range", std::string("directed")}}, la, lb);
        CHECK(r_dir.status.ok() && r_dir.measurements.size() == 1);
        if (r_dir.measurements.size() == 1) {
            CHECK(r_dir.measurements[0].unit == "deg");
            CHECK(near(r_dir.measurements[0].value, c.expected_directed, 1e-12));
        }

        // 交换 A、B：acute 不变；非 180° 时 directed 变号。
        MeasureRun r_swap_dir = runMeasure2(reg, "measure.angle_line_line",
                                            {{"range", std::string("directed")}}, lb, la);
        CHECK(r_swap_dir.status.ok() && r_swap_dir.measurements.size() == 1);
        if (r_swap_dir.measurements.size() == 1) {
            if (c.check_swap_negates) {
                CHECK(near(r_swap_dir.measurements[0].value, -c.expected_directed, 1e-12));
            } else {
                CHECK(near(r_swap_dir.measurements[0].value, 180.0, 1e-12));
            }
        }
        MeasureRun r_swap_acute = runMeasure2(reg, "measure.angle_line_line", {}, lb, la);
        CHECK(r_swap_acute.status.ok() && r_swap_acute.measurements.size() == 1 &&
              near(r_swap_acute.measurements[0].value, c.expected_acute, 1e-12));
    }

    // plane 空间下夹角使用毫米端点计算，单位仍为 "deg"。
    // 像素里两条线垂直（90°），毫米里设为 45°（模拟透视变形后的平面夹角）。
    const std::vector<oi::Line2D> pa = {
        makeLine({0.0, 0.0}, {10.0, 0.0}, 1.0, true, {0.0, 0.0}, {10.0, 0.0})};
    const std::vector<oi::Line2D> pb = {
        makeLine({0.0, 0.0}, {0.0, -10.0}, 1.0, true, {0.0, 0.0}, {10.0, -10.0})};
    MeasureRun r_plane =
        runMeasure2(reg, "measure.angle_line_line",
                    {{"space", std::string("plane")}, {"range", std::string("directed")}}, pa, pb);
    CHECK(r_plane.status.ok() && r_plane.measurements.size() == 1);
    if (r_plane.measurements.size() == 1) {
        CHECK(r_plane.measurements[0].unit == "deg");
        CHECK(near(r_plane.measurements[0].value, 45.0, 1e-12));
    }
}

// 4. 交点：像素交点、毫米交点、仅一线带物理坐标、平行线输出为空。
void testIntersectLineLine(const oi::Registry& reg) {
    // 两条不相交的线段，延长后在像素 (50, 20) 相交；毫米坐标在 (12.5, -4.0) 相交。
    // A 方向为 (1, -1)/sqrt(2)，图像方向角 +45°。
    const std::vector<oi::Line2D> la = {
        makeLine({10.0, 60.0}, {20.0, 50.0}, 0.85, true, {2.5, 6.0}, {7.5, 1.0})};
    const std::vector<oi::Line2D> lb = {
        makeLine({50.0, 100.0}, {50.0, 80.0}, 0.92, true, {12.5, 10.0}, {12.5, 20.0})};

    PointsRun r = runIntersect(reg, {}, la, lb);
    CHECK(r.status.ok() && r.points.size() == 1);
    if (r.points.size() == 1) {
        const oi::Pose2D& p = r.points[0];
        CHECK(near(p.x_px, 50.0, 1e-12) && near(p.y_px, 20.0, 1e-12));
        CHECK(p.has_physical);
        CHECK(near(p.x_mm, 12.5, 1e-12) && near(p.y_mm, -4.0, 1e-12));
        CHECK(near(p.angle_deg, 45.0, 1e-12));
        CHECK(p.scale == 1.0);
        CHECK(near(p.score, 0.85, 1e-12));
    }

    // 只有一条线有毫米坐标时：像素交点照算，has_physical 为 false。
    const std::vector<oi::Line2D> lb_no_mm = {makeLine({50.0, 100.0}, {50.0, 80.0}, 0.70, false)};
    r = runIntersect(reg, {}, la, lb_no_mm);
    CHECK(r.status.ok() && r.points.size() == 1);
    if (r.points.size() == 1) {
        CHECK(near(r.points[0].x_px, 50.0, 1e-12) && near(r.points[0].y_px, 20.0, 1e-12));
        CHECK(!r.points[0].has_physical);
        CHECK(near(r.points[0].score, 0.70, 1e-12));
    }

    // 平行与几乎平行（|sin θ| < 1e-9）：points 为空且返回 OK。
    const std::vector<oi::Line2D> p1 = {makeLine({0.0, 0.0}, {100.0, 0.0})};
    const std::vector<oi::Line2D> p2 = {makeLine({0.0, 10.0}, {100.0, 10.0})};
    const std::vector<oi::Line2D> p3 = {
        makeLine({0.0, 10.0}, {100.0, 10.0 + 1e-8})};  // sin ≈ 1e-10
    r = runIntersect(reg, {}, p1, p2);
    CHECK(r.status.ok() && r.points.empty());
    r = runIntersect(reg, {}, p1, p3);
    CHECK(r.status.ok() && r.points.empty());

    // 下标越界：points 为空且返回 OK。
    r = runIntersect(reg, {{"index_a", std::int64_t{3}}}, la, lb);
    CHECK(r.status.ok() && r.points.empty());
}

// 5. circle_centers 接 distance_point_point 算两孔间距；plane 空间用毫米坐标。
void testCircleCentersAndPlaneSpace(const oi::Registry& reg) {
    const std::vector<oi::Circle2D> circles = {
        makeCircle({100.0, 200.0}, 15.0, 0.91, true, {10.0, 20.0}, 1.5),
        makeCircle({130.0, 240.0}, 16.0, 0.88, true, {16.0, 28.0}, 1.6),
        makeCircle({50.0, 50.0}, 10.0, 0.75, false),
    };

    PointsRun cr = runCircleCenters(reg, circles);
    CHECK(cr.status.ok() && cr.points.size() == 3);
    if (cr.points.size() == 3) {
        CHECK(near(cr.points[0].x_px, 100.0, 1e-12) && near(cr.points[0].y_px, 200.0, 1e-12));
        CHECK(cr.points[0].has_physical && near(cr.points[0].x_mm, 10.0, 1e-12) &&
              near(cr.points[0].y_mm, 20.0, 1e-12));
        CHECK(cr.points[0].angle_deg == 0.0 && cr.points[0].scale == 1.0 &&
              near(cr.points[0].score, 0.91, 1e-12));
        CHECK(!cr.points[2].has_physical && near(cr.points[2].score, 0.75, 1e-12));
    }

    // 空输入 -> 空输出。
    PointsRun empty_cr = runCircleCenters(reg, {});
    CHECK(empty_cr.status.ok() && empty_cr.points.empty());

    // 两孔间距：像素距离 hypot(30, 40) = 50 px；毫米距离 hypot(6, 8) = 10 mm。
    MeasureRun d_px = runMeasure2(reg, "measure.distance_point_point",
                                  {{"index_a", std::int64_t{0}},
                                   {"index_b", std::int64_t{1}},
                                   {"space", std::string("image")}},
                                  cr.points, cr.points);
    CHECK(d_px.status.ok() && d_px.measurements.size() == 1);
    if (d_px.measurements.size() == 1) {
        CHECK(d_px.measurements[0].unit == "px");
        CHECK(near(d_px.measurements[0].value, 50.0, 1e-12));
    }

    MeasureRun d_mm = runMeasure2(reg, "measure.distance_point_point",
                                  {{"index_a", std::int64_t{0}},
                                   {"index_b", std::int64_t{1}},
                                   {"space", std::string("plane")}},
                                  cr.points, cr.points);
    CHECK(d_mm.status.ok() && d_mm.measurements.size() == 1);
    if (d_mm.measurements.size() == 1) {
        CHECK(d_mm.measurements[0].unit == "mm");
        CHECK(near(d_mm.measurements[0].value, 10.0, 1e-12));
    }

    // distance_point_line 和 distance_line_line 在 plane 空间下用毫米坐标。
    const std::vector<oi::Line2D> la = {
        makeLine({0.0, 0.0}, {100.0, 0.0}, 1.0, true, {0.0, 5.0}, {20.0, 5.0})};
    const std::vector<oi::Line2D> lb = {
        makeLine({0.0, 100.0}, {100.0, 100.0}, 1.0, true, {0.0, 17.5}, {20.0, 17.5})};
    MeasureRun pl_mm =
        runMeasure2(reg, "measure.distance_point_line",
                    {{"space", std::string("plane")}, {"signed", true}}, cr.points, la);
    CHECK(pl_mm.status.ok() && pl_mm.measurements.size() == 1 &&
          pl_mm.measurements[0].unit == "mm" && near(pl_mm.measurements[0].value, 15.0, 1e-12));

    MeasureRun ll_mm =
        runMeasure2(reg, "measure.distance_line_line", {{"space", std::string("plane")}}, la, lb);
    CHECK(ll_mm.status.ok() && ll_mm.measurements.size() == 1 &&
          ll_mm.measurements[0].unit == "mm" && near(ll_mm.measurements[0].value, 12.5, 1e-12));
}

// 6. 越界、空输入、plane 缺毫米坐标、公差判定（PASS / FAIL / 不判定）与参数/运行错误。
void testNotFoundVerdictsAndErrors(const oi::Registry& reg) {
    const std::vector<oi::Pose2D> one_pt_no_mm = {makePose(0.0, 0.0, false)};
    const std::vector<oi::Pose2D> one_pt_mm = {makePose(0.0, 0.0, true, 0.0, 0.0)};
    const std::vector<oi::Line2D> one_line_no_mm = {makeLine({0.0, 0.0}, {10.0, 0.0}, 1.0, false)};
    const std::vector<oi::Line2D> one_line_mm = {
        makeLine({0.0, 0.0}, {10.0, 0.0}, 1.0, true, {0.0, 0.0}, {10.0, 0.0})};
    const std::vector<oi::Line2D> degen_line = {makeLine({5.0, 5.0}, {5.0, 5.0})};

    auto checkNotFound = [](const MeasureRun& r, const std::string& expected_unit) {
        CHECK(r.status.ok());
        CHECK(r.measurements.size() == 1);
        if (r.measurements.size() == 1) {
            CHECK(std::isnan(r.measurements[0].value));
            CHECK(r.measurements[0].verdict == oi::Verdict::kFail);
            CHECK(r.measurements[0].unit == expected_unit);
        }
    };

    // 下标越界
    checkNotFound(runMeasure2(reg, "measure.distance_point_point", {{"index_a", std::int64_t{2}}},
                              one_pt_mm, one_pt_mm),
                  "px");
    checkNotFound(runMeasure2(reg, "measure.distance_point_line", {{"line_index", std::int64_t{1}}},
                              one_pt_mm, one_line_mm),
                  "px");
    checkNotFound(runMeasure2(reg, "measure.distance_line_line", {{"index_b", std::int64_t{1}}},
                              one_line_mm, one_line_mm),
                  "px");
    checkNotFound(runMeasure2(reg, "measure.angle_line_line", {{"index_a", std::int64_t{1}}},
                              one_line_mm, one_line_mm),
                  "deg");

    // 空输入
    checkNotFound(
        runMeasure2(reg, "measure.distance_point_point", {}, std::vector<oi::Pose2D>{}, one_pt_mm),
        "px");
    checkNotFound(
        runMeasure2(reg, "measure.distance_point_line", {}, one_pt_mm, std::vector<oi::Line2D>{}),
        "px");
    checkNotFound(
        runMeasure2(reg, "measure.distance_line_line", {}, std::vector<oi::Line2D>{}, one_line_mm),
        "px");
    checkNotFound(
        runMeasure2(reg, "measure.angle_line_line", {}, one_line_mm, std::vector<oi::Line2D>{}),
        "deg");

    // plane 空间下缺少毫米坐标
    checkNotFound(runMeasure2(reg, "measure.distance_point_point",
                              {{"space", std::string("plane")}}, one_pt_no_mm, one_pt_mm),
                  "mm");
    checkNotFound(runMeasure2(reg, "measure.distance_point_line", {{"space", std::string("plane")}},
                              one_pt_mm, one_line_no_mm),
                  "mm");
    checkNotFound(runMeasure2(reg, "measure.distance_line_line", {{"space", std::string("plane")}},
                              one_line_mm, one_line_no_mm),
                  "mm");
    checkNotFound(runMeasure2(reg, "measure.angle_line_line", {{"space", std::string("plane")}},
                              one_line_no_mm, one_line_mm),
                  "deg");

    // 退化直线（两端点重合）
    checkNotFound(runMeasure2(reg, "measure.distance_point_line", {}, one_pt_mm, degen_line), "px");

    // 公差判定：PASS、FAIL、不判定（lower == 0 && upper == 0）
    const std::vector<oi::Pose2D> p0 = {makePose(0.0, 0.0)};
    const std::vector<oi::Pose2D> p5 = {makePose(3.0, 4.0)};
    MeasureRun pass_r =
        runMeasure2(reg, "measure.distance_point_point",
                    {{"name", std::string("gap")}, {"lower", 4.5}, {"upper", 5.5}}, p0, p5);
    CHECK(pass_r.status.ok() && pass_r.measurements.size() == 1 &&
          pass_r.measurements[0].name == "gap" &&
          pass_r.measurements[0].verdict == oi::Verdict::kPass);

    MeasureRun fail_r =
        runMeasure2(reg, "measure.distance_point_point", {{"lower", 5.1}, {"upper", 6.0}}, p0, p5);
    CHECK(fail_r.status.ok() && fail_r.measurements.size() == 1 &&
          fail_r.measurements[0].verdict == oi::Verdict::kFail);

    MeasureRun unk_r =
        runMeasure2(reg, "measure.distance_point_point", {{"lower", 0.0}, {"upper", 0.0}}, p0, p5);
    CHECK(unk_r.status.ok() && unk_r.measurements.size() == 1 &&
          unk_r.measurements[0].verdict == oi::Verdict::kUnknown);

    // 参数校验错误（消息必须带参数名）
    auto checkInitErr = [&reg](const std::string& op_name, const oi::Params& params,
                               const std::string& param_name) {
        std::unique_ptr<oi::IOperator> op = reg.create(op_name);
        CHECK(op != nullptr);
        if (!op) return;
        const oi::Status st = op->init(params);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(contains(st.message(), param_name));
    };

    checkInitErr("measure.distance_point_point", {{"space", std::string("world")}}, "space");
    checkInitErr("measure.angle_line_line", {{"range", std::string("obtuse")}}, "range");
    checkInitErr("measure.distance_point_point", {{"index_a", std::int64_t{-1}}}, "index_a");
    checkInitErr("measure.distance_point_point", {{"index_b", std::int64_t{1001}}}, "index_b");
    checkInitErr("measure.distance_point_line", {{"point_index", std::string("0")}}, "point_index");
    checkInitErr("measure.distance_point_line", {{"signed", std::int64_t{1}}}, "signed");
    checkInitErr("measure.distance_line_line", {{"lower", 10.0}, {"upper", 5.0}}, "lower");
    checkInitErr("measure.distance_line_line",
                 {{"lower", std::numeric_limits<double>::quiet_NaN()}}, "lower");
    checkInitErr("measure.distance_point_point", {{"name", std::string("")}}, "name");
    checkInitErr("measure.intersect_line_line", {{"index_b", std::int64_t{-2}}}, "index_b");

    // 未初始化就运行、端口数量不对、缺输入、输入类型不对。
    std::unique_ptr<oi::IOperator> op = reg.create("measure.distance_point_point");
    CHECK(op != nullptr);
    if (op) {
        oi::Context ctx;
        CHECK(op->run(ctx, {"a", "b"}, {"out"}).code() == oi::StatusCode::kFailedPrecondition);
        CHECK(op->init({}).ok());
        CHECK(op->run(ctx, {"a"}, {"out"}).code() == oi::StatusCode::kInvalidArgument);
        CHECK(op->run(ctx, {"a", "b"}, {"out"}).code() == oi::StatusCode::kNotFound);
        ctx.set("a", std::int64_t{42});
        ctx.set("b", one_pt_mm);
        CHECK(op->run(ctx, {"a", "b"}, {"out"}).code() == oi::StatusCode::kInvalidArgument);
    }
}

// 7. 用 oi::Flow::fromJson 跑一个串联 circle_centers、distance_point_line 和 angle_line_line
// 的流程。
void testFlow(const oi::Registry& reg) {
    const std::string flow_json = R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "几何测量流程测试",
  "inputs": [
    {"name": "lines_a", "type": "std::vector<Line2D>"},
    {"name": "lines_b", "type": "std::vector<Line2D>"},
    {"name": "circles", "type": "std::vector<Circle2D>"}
  ],
  "nodes": [
    {
      "id": "centers",
      "op": "measure.circle_centers",
      "inputs": {"circles": "input.circles"}
    },
    {
      "id": "hole_to_edge",
      "op": "measure.distance_point_line",
      "params": {
        "point_index": 0,
        "line_index": 0,
        "space": "plane",
        "signed": true,
        "name": "hole_to_edge",
        "lower": 9.5,
        "upper": 10.5
      },
      "inputs": {"points": "centers.points", "lines": "input.lines_a"}
    },
    {
      "id": "edge_angle",
      "op": "measure.angle_line_line",
      "params": {
        "space": "plane",
        "range": "acute",
        "name": "corner_angle",
        "lower": 89.0,
        "upper": 91.0
      },
      "inputs": {"lines_a": "input.lines_a", "lines_b": "input.lines_b"}
    },
    {
      "id": "corner",
      "op": "measure.intersect_line_line",
      "inputs": {"lines_a": "input.lines_a", "lines_b": "input.lines_b"}
    },
    {
      "id": "hole_to_corner",
      "op": "measure.distance_point_point",
      "params": {
        "space": "plane",
        "name": "hole_to_corner",
        "lower": 24.5,
        "upper": 25.5
      },
      "inputs": {"points_a": "centers.points", "points_b": "corner.points"}
    }
  ],
  "outputs": [
    "hole_to_edge.measurements",
    "edge_angle.measurements",
    "hole_to_corner.measurements"
  ]
})";

    std::unique_ptr<oi::Flow> flow;
    const oi::Status st = oi::Flow::fromJson(flow_json, reg, &flow);
    if (!st.ok()) std::cerr << "Flow::fromJson failed: " << st.message() << "\n";
    CHECK(st.ok());
    if (!st.ok()) return;

    // 平面里：line_a 是 y = 0 水平向右，line_b 是 x = 0 竖直向下，交点在 (0, 0)；
    // 圆心在 (24, 10)（到 line_a 有符号距离 +10 mm，到交点距离 hypot(24, 10) = 26 mm -> 超出 25.5
    // FAIL）。
    oi::Context ctx;
    ctx.set("input.lines_a", std::vector<oi::Line2D>{makeLine({10.0, 20.0}, {210.0, 20.0}, 0.95,
                                                              true, {0.0, 0.0}, {40.0, 0.0})});
    ctx.set("input.lines_b", std::vector<oi::Line2D>{makeLine({10.0, 20.0}, {10.0, 220.0}, 0.90,
                                                              true, {0.0, 0.0}, {0.0, 40.0})});
    ctx.set("input.circles", std::vector<oi::Circle2D>{
                                 makeCircle({130.0, 70.0}, 20.0, 0.92, true, {24.0, 10.0}, 4.0)});

    oi::FlowRunReport report;
    const oi::Status run_st = flow->run(ctx, &report);
    if (!run_st.ok()) std::cerr << "flow->run failed: " << run_st.message() << "\n";
    CHECK(run_st.ok());
    if (!run_st.ok()) return;

    const auto* m_edge = ctx.get<std::vector<oi::Measurement>>("hole_to_edge.measurements");
    CHECK(m_edge != nullptr && m_edge->size() == 1);
    if (m_edge != nullptr && m_edge->size() == 1) {
        CHECK((*m_edge)[0].name == "hole_to_edge");
        CHECK((*m_edge)[0].unit == "mm");
        CHECK(near((*m_edge)[0].value, 10.0, 1e-12));
        CHECK((*m_edge)[0].verdict == oi::Verdict::kPass);
    }

    const auto* m_angle = ctx.get<std::vector<oi::Measurement>>("edge_angle.measurements");
    CHECK(m_angle != nullptr && m_angle->size() == 1);
    if (m_angle != nullptr && m_angle->size() == 1) {
        CHECK((*m_angle)[0].name == "corner_angle");
        CHECK((*m_angle)[0].unit == "deg");
        CHECK(near((*m_angle)[0].value, 90.0, 1e-12));
        CHECK((*m_angle)[0].verdict == oi::Verdict::kPass);
    }

    const auto* m_corner = ctx.get<std::vector<oi::Measurement>>("hole_to_corner.measurements");
    CHECK(m_corner != nullptr && m_corner->size() == 1);
    if (m_corner != nullptr && m_corner->size() == 1) {
        CHECK((*m_corner)[0].name == "hole_to_corner");
        CHECK((*m_corner)[0].unit == "mm");
        CHECK(near((*m_corner)[0].value, 26.0, 1e-12));
        CHECK((*m_corner)[0].verdict == oi::Verdict::kFail);
    }
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load = loader.load(OI_MEASURE_GEOMETRY_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return g_failures;

    testOperatorInfo(reg);
    testPointPointAndPointLine(reg);
    testDistanceLineLine(reg);
    testAngleLineLine(reg);
    testIntersectLineLine(reg);
    testCircleCentersAndPlaneSpace(reg);
    testNotFoundVerdictsAndErrors(reg);
    testFlow(reg);

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
