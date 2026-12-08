// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi::geom_fit 的测试：最小二乘的精确还原、退化输入、稳健拟合抗离群点、结果确定。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <vector>

#include "oi/geom_fit.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

using oi::Point2D;
using oi::geom::Circle;
using oi::geom::Line;

constexpr double kPi = 3.14159265358979323846;

double deg2rad(double deg) { return deg * kPi / 180.0; }

// 确定性的测试噪声：线性同余发生器加 Box-Muller，不依赖标准库分布的实现。
class TestRng {
public:
    explicit TestRng(std::uint64_t seed) : state_(seed) {}

    double uniform() {
        state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL;
        return (static_cast<double>(state_ >> 11) + 0.5) * (1.0 / 9007199254740992.0);
    }

    double normal() {
        const double u1 = uniform();
        const double u2 = uniform();
        return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
    }

private:
    std::uint64_t state_;
};

// 以 (x0, y0) 为中心、沿 angle_deg 方向（图像上逆时针为正）等间距排开的 n 个点。
std::vector<Point2D> linePoints(double x0, double y0, double angle_deg, std::size_t n,
                                double spacing) {
    const double ux = std::cos(deg2rad(angle_deg));
    const double uy = -std::sin(deg2rad(angle_deg));
    std::vector<Point2D> pts(n);
    for (std::size_t k = 0; k < n; ++k) {
        const double s = (static_cast<double>(k) - 0.5 * static_cast<double>(n - 1)) * spacing;
        pts[k] = {x0 + s * ux, y0 + s * uy};
    }
    return pts;
}

// 圆弧上的 n 个点：φ_k = start + (k + 0.5)·span / n（图像上逆时针为正）。
std::vector<Point2D> arcPoints(double cx, double cy, double r, double start_deg, double span_deg,
                               std::size_t n) {
    std::vector<Point2D> pts(n);
    for (std::size_t k = 0; k < n; ++k) {
        const double phi =
            deg2rad(start_deg + (static_cast<double>(k) + 0.5) * span_deg / static_cast<double>(n));
        pts[k] = {cx + r * std::cos(phi), cy - r * std::sin(phi)};
    }
    return pts;
}

bool sameBits(double a, double b) { return std::memcmp(&a, &b, sizeof(double)) == 0; }

bool sameLine(const Line& a, const Line& b) {
    return sameBits(a.point.x, b.point.x) && sameBits(a.point.y, b.point.y) &&
           sameBits(a.direction.x, b.direction.x) && sameBits(a.direction.y, b.direction.y);
}

bool sameCircle(const Circle& a, const Circle& b) {
    return sameBits(a.center.x, b.center.x) && sameBits(a.center.y, b.center.y) &&
           sameBits(a.radius, b.radius);
}

// 每隔几个点挑一个当离群点：沿 normal 方向挪开 3~8 个单位，正负交替。返回每个点是否为内点。
std::vector<std::uint8_t> addOutliers(std::vector<Point2D>* pts, std::size_t num_outliers,
                                      bool radial, double cx, double cy, double nx, double ny) {
    const std::size_t n = pts->size();
    std::vector<std::uint8_t> inlier(n, 1);
    for (std::size_t j = 0; j < num_outliers; ++j) {
        const std::size_t i = (j * n) / num_outliers + 1;  // 分散开，避开第 0 个点
        const double amount =
            (3.0 + 5.0 * static_cast<double>(j % 4) / 3.0) * (j % 2 != 0 ? -1.0 : 1.0);
        Point2D& p = (*pts)[i % n];
        double dx = nx;
        double dy = ny;
        if (radial) {
            const double len = std::hypot(p.x - cx, p.y - cy);
            dx = (p.x - cx) / len;
            dy = (p.y - cy) / len;
        }
        p.x += amount * dx;
        p.y += amount * dy;
        inlier[i % n] = 0;
    }
    return inlier;
}

void addNoise(std::vector<Point2D>* pts, double sigma, std::uint64_t seed) {
    TestRng rng(seed);
    for (Point2D& p : *pts) {
        p.x += sigma * rng.normal();
        p.y += sigma * rng.normal();
    }
}

std::vector<Point2D> selectPoints(const std::vector<Point2D>& pts,
                                  const std::vector<std::uint8_t>& keep) {
    std::vector<Point2D> out;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (keep[i] != 0) out.push_back(pts[i]);
    }
    return out;
}

void testDistances() {
    Line line;
    line.point = {10.0, 5.0};
    line.direction = {0.6, 0.8};
    CHECK(std::abs(oi::geom::distanceToLine(line, {10.0, 5.0})) < 1e-15);
    CHECK(std::abs(oi::geom::distanceToLine(line, {10.8, 4.4}) - 1.0) < 1e-12);
    Circle c;
    c.center = {3.0, 4.0};
    c.radius = 2.0;
    CHECK(std::abs(oi::geom::distanceToCircle(c, {3.0, 4.0}) - 2.0) < 1e-15);
    CHECK(std::abs(oi::geom::distanceToCircle(c, {6.0, 8.0}) - 3.0) < 1e-12);
    CHECK(std::abs(oi::geom::distanceToCircle(c, {3.0, 6.0})) < 1e-15);
}

void testFitLineExact() {
    for (double angle : {0.0, 30.0, 90.0, 135.0, 179.9, -45.0}) {
        const auto pts = linePoints(2000.3, 1500.7, angle, 20, 10.0);
        Line line;
        double rms = -1.0;
        CHECK(oi::geom::fitLine(pts.data(), pts.size(), &line, &rms));
        double worst = 0.0;
        for (const Point2D& p : pts) worst = std::max(worst, oi::geom::distanceToLine(line, p));
        const double ux = std::cos(deg2rad(angle));
        const double uy = -std::sin(deg2rad(angle));
        CHECK(worst < 1e-9);
        CHECK(rms >= 0.0 && rms < 1e-9);
        CHECK(std::abs(line.direction.x * uy - line.direction.y * ux) < 1e-12);
        CHECK(std::abs(std::hypot(line.direction.x, line.direction.y) - 1.0) < 1e-15);
        CHECK(std::abs(line.point.x - 2000.3) < 1e-9 && std::abs(line.point.y - 1500.7) < 1e-9);
    }

    // 两排平行的点（y = 5.1 和 y = 4.9）：最佳直线是 y = 5，残差均方根正好 0.1。
    std::vector<Point2D> rows;
    for (int k = 0; k < 10; ++k) {
        rows.push_back({static_cast<double>(k), 5.1});
        rows.push_back({static_cast<double>(k), 4.9});
    }
    Line line;
    double rms = 0.0;
    CHECK(oi::geom::fitLine(rows.data(), rows.size(), &line, &rms));
    CHECK(std::abs(line.direction.y) < 1e-12);
    CHECK(std::abs(line.point.y - 5.0) < 1e-12);
    CHECK(std::abs(rms - 0.1) < 1e-12);
}

void testFitLineDegenerate() {
    Line line;
    line.point = {7.0, 8.0};
    const Point2D one[1] = {{1.0, 2.0}};
    CHECK(!oi::geom::fitLine(one, 1, &line, nullptr));
    const std::vector<Point2D> same(5, Point2D{3.0, 4.0});
    double rms = 42.0;
    CHECK(!oi::geom::fitLine(same.data(), same.size(), &line, &rms));
    CHECK(line.point.x == 7.0 && line.point.y == 8.0 && rms == 42.0);  // 失败时输出不变
    CHECK(!oi::geom::fitLine(nullptr, 3, &line, nullptr));
    CHECK(!oi::geom::fitLine(same.data(), same.size(), nullptr, nullptr));
    const Point2D with_nan[3] = {{0.0, 0.0}, {1.0, std::nan("")}, {2.0, 2.0}};
    CHECK(!oi::geom::fitLine(with_nan, 3, &line, nullptr));
}

void testFitCircleExact() {
    struct Case {
        double cx, cy, r, span;
    };
    const Case cases[] = {{200.37, 150.62, 60.4, 360.0},  {200.37, 150.62, 60.4, 180.0},
                          {200.37, 150.62, 60.4, 90.0},   {200.37, 150.62, 60.4, 30.0},
                          {3000.5, 2000.25, 15.3, 360.0}, {3000.5, 2000.25, 15.3, 120.0}};
    for (const Case& c : cases) {
        const auto pts = arcPoints(c.cx, c.cy, c.r, 20.0, c.span, 12);
        Circle fit;
        double rms = -1.0;
        CHECK(oi::geom::fitCircle(pts.data(), pts.size(), nullptr, &fit, &rms));
        const double err = std::max({std::abs(fit.center.x - c.cx), std::abs(fit.center.y - c.cy),
                                     std::abs(fit.radius - c.r)});
        std::cout << "fitCircle exact: span=" << c.span << " r=" << c.r
                  << " err=" << std::scientific << std::setprecision(2) << err << std::defaultfloat
                  << std::setprecision(6) << "\n";
        CHECK(err < 1e-9);
        CHECK(rms >= 0.0 && rms < 1e-9);

        // 从偏开几个单位的初值出发，结果一样。
        Circle initial;
        initial.center = {c.cx + 3.0, c.cy - 2.0};
        initial.radius = c.r * 1.1;
        Circle from_initial;
        CHECK(oi::geom::fitCircle(pts.data(), pts.size(), &initial, &from_initial, nullptr));
        CHECK(std::abs(from_initial.center.x - c.cx) < 1e-9);
        CHECK(std::abs(from_initial.center.y - c.cy) < 1e-9);
        CHECK(std::abs(from_initial.radius - c.r) < 1e-9);
    }

    // 有噪声时，几何拟合的残差平方和不大于代数初值附近任何一点（这里只检查比真值小或相等）。
    auto noisy = arcPoints(100.0, 80.0, 40.0, 0.0, 360.0, 30);
    addNoise(&noisy, 0.3, 7);
    Circle fit;
    double rms = 0.0;
    CHECK(oi::geom::fitCircle(noisy.data(), noisy.size(), nullptr, &fit, &rms));
    double truth_sq = 0.0;
    Circle truth;
    truth.center = {100.0, 80.0};
    truth.radius = 40.0;
    for (const Point2D& p : noisy) {
        const double d = oi::geom::distanceToCircle(truth, p);
        truth_sq += d * d;
    }
    CHECK(rms * rms * static_cast<double>(noisy.size()) <= truth_sq);
    CHECK(std::abs(fit.center.x - 100.0) < 0.3 && std::abs(fit.radius - 40.0) < 0.3);
}

void testFitCircleDegenerate() {
    Circle c;
    c.radius = 9.0;
    const Point2D two[2] = {{0.0, 0.0}, {1.0, 1.0}};
    CHECK(!oi::geom::fitCircle(two, 2, nullptr, &c, nullptr));
    const auto collinear = linePoints(50.0, 60.0, 33.0, 6, 4.0);
    CHECK(!oi::geom::fitCircle(collinear.data(), collinear.size(), nullptr, &c, nullptr));
    Circle initial;
    initial.center = {0.0, 0.0};
    initial.radius = 10.0;
    CHECK(!oi::geom::fitCircle(collinear.data(), collinear.size(), &initial, &c, nullptr));
    const std::vector<Point2D> same(4, Point2D{3.0, 4.0});
    CHECK(!oi::geom::fitCircle(same.data(), same.size(), nullptr, &c, nullptr));
    CHECK(c.radius == 9.0);  // 失败时输出不变
}

void testRobustLine() {
    auto pts = linePoints(320.4, 240.6, 17.0, 20, 10.0);
    addNoise(&pts, 0.05, 11);
    const double nx = std::sin(deg2rad(17.0));
    const double ny = std::cos(deg2rad(17.0));
    const auto truth = addOutliers(&pts, 6, false, 0.0, 0.0, nx, ny);  // 30% 离群点

    oi::geom::RobustLineFitter fitter;
    fitter.reserve(pts.size());
    oi::geom::RobustOptions options;
    options.outlier_threshold = 1.0;
    options.min_inliers = 10;
    Line line;
    std::vector<std::uint8_t> mask(pts.size(), 7);
    oi::geom::RobustStats stats;
    CHECK(fitter.fit(pts.data(), pts.size(), options, &line, mask.data(), &stats));
    CHECK(mask == truth);
    CHECK(stats.num_inliers == 14);

    // 结果就是用真内点做正交最小二乘的结果，逐位相同。
    const auto inliers = selectPoints(pts, truth);
    Line expected;
    double expected_rms = 0.0;
    CHECK(oi::geom::fitLine(inliers.data(), inliers.size(), &expected, &expected_rms));
    CHECK(sameLine(line, expected));
    CHECK(sameBits(stats.rms, expected_rms));

    // 40% 离群点也能找对。
    auto pts40 = linePoints(320.4, 240.6, -62.0, 20, 10.0);
    const auto truth40 =
        addOutliers(&pts40, 8, false, 0.0, 0.0, std::sin(deg2rad(-62.0)), std::cos(deg2rad(-62.0)));
    CHECK(fitter.fit(pts40.data(), pts40.size(), options, &line, mask.data(), &stats));
    CHECK(mask == truth40);
}

void testRobustCircle() {
    auto pts = arcPoints(200.37, 150.62, 60.4, 0.0, 360.0, 24);
    addNoise(&pts, 0.05, 13);
    const auto truth = addOutliers(&pts, 7, true, 200.37, 150.62, 0.0, 0.0);  // 约 30% 离群点

    oi::geom::RobustCircleFitter fitter;
    fitter.reserve(pts.size());
    oi::geom::RobustOptions options;
    options.outlier_threshold = 1.0;
    options.min_inliers = 12;
    Circle circle;
    std::vector<std::uint8_t> mask(pts.size(), 7);
    oi::geom::RobustStats stats;
    CHECK(fitter.fit(pts.data(), pts.size(), options, &circle, mask.data(), &stats));
    CHECK(mask == truth);
    CHECK(stats.num_inliers == 17);

    const auto inliers = selectPoints(pts, truth);
    Circle expected;
    double expected_rms = 0.0;
    CHECK(oi::geom::fitCircle(inliers.data(), inliers.size(), nullptr, &expected, &expected_rms));
    CHECK(std::abs(circle.center.x - expected.center.x) < 1e-9);
    CHECK(std::abs(circle.center.y - expected.center.y) < 1e-9);
    CHECK(std::abs(circle.radius - expected.radius) < 1e-9);
    CHECK(std::abs(stats.rms - expected_rms) < 1e-9);
    CHECK(std::abs(circle.radius - 60.4) < 0.05);

    // 半圆上的点也行。
    auto half = arcPoints(50.0, 50.0, 30.0, 10.0, 180.0, 20);
    addNoise(&half, 0.05, 17);
    const auto truth_half = addOutliers(&half, 5, true, 50.0, 50.0, 0.0, 0.0);
    CHECK(fitter.fit(half.data(), half.size(), options, &circle, mask.data(), &stats));
    CHECK(std::equal(truth_half.begin(), truth_half.end(), mask.begin()));
    CHECK(std::abs(circle.radius - 30.0) < 0.1);
}

// 点数多到要抽样（直线超过 25 个点、圆超过 13 个点，组合数就超过 300）。
void testRobustManyPoints() {
    auto line_pts = linePoints(500.0, 400.0, 71.0, 200, 2.0);
    addNoise(&line_pts, 0.05, 19);
    const auto line_truth = addOutliers(&line_pts, 60, false, 0.0, 0.0, std::sin(deg2rad(71.0)),
                                        std::cos(deg2rad(71.0)));
    oi::geom::RobustLineFitter line_fitter;
    oi::geom::RobustOptions options;
    Line line;
    std::vector<std::uint8_t> mask(200, 0);
    CHECK(line_fitter.fit(line_pts.data(), line_pts.size(), options, &line, mask.data(), nullptr));
    CHECK(mask == line_truth);

    auto circle_pts = arcPoints(300.0, 250.0, 120.0, 0.0, 360.0, 200);
    addNoise(&circle_pts, 0.05, 23);
    const auto circle_truth = addOutliers(&circle_pts, 60, true, 300.0, 250.0, 0.0, 0.0);
    oi::geom::RobustCircleFitter circle_fitter;
    Circle circle;
    CHECK(circle_fitter.fit(circle_pts.data(), circle_pts.size(), options, &circle, mask.data(),
                            nullptr));
    CHECK(mask == circle_truth);
    CHECK(std::abs(circle.radius - 120.0) < 0.05);
}

void testRobustDeterministic() {
    auto pts = arcPoints(10.0, 20.0, 50.0, 30.0, 270.0, 40);
    addNoise(&pts, 0.1, 29);
    addOutliers(&pts, 10, true, 10.0, 20.0, 0.0, 0.0);
    oi::geom::RobustOptions options;
    options.outlier_threshold = 0.8;
    oi::geom::RobustCircleFitter a;
    oi::geom::RobustCircleFitter b;
    Circle ca;
    Circle cb;
    std::vector<std::uint8_t> ma(pts.size());
    std::vector<std::uint8_t> mb(pts.size());
    oi::geom::RobustStats sa;
    oi::geom::RobustStats sb;
    CHECK(a.fit(pts.data(), pts.size(), options, &ca, ma.data(), &sa));
    CHECK(b.fit(pts.data(), pts.size(), options, &cb, mb.data(), &sb));
    CHECK(sameCircle(ca, cb) && ma == mb && sameBits(sa.rms, sb.rms));
    CHECK(a.fit(pts.data(), pts.size(), options, &cb, mb.data(), &sb));  // 同一个对象再来一次
    CHECK(sameCircle(ca, cb) && ma == mb);

    auto line_pts = linePoints(0.0, 0.0, 5.0, 80, 3.0);
    addNoise(&line_pts, 0.1, 31);
    addOutliers(&line_pts, 20, false, 0.0, 0.0, std::sin(deg2rad(5.0)), std::cos(deg2rad(5.0)));
    oi::geom::RobustLineFitter la;
    oi::geom::RobustLineFitter lb;
    Line l1;
    Line l2;
    CHECK(la.fit(line_pts.data(), line_pts.size(), options, &l1, nullptr, nullptr));
    CHECK(lb.fit(line_pts.data(), line_pts.size(), options, &l2, nullptr, nullptr));
    CHECK(sameLine(l1, l2));
}

void testRobustNotFound() {
    auto pts = linePoints(320.4, 240.6, 17.0, 20, 10.0);
    addOutliers(&pts, 6, false, 0.0, 0.0, std::sin(deg2rad(17.0)), std::cos(deg2rad(17.0)));
    oi::geom::RobustLineFitter fitter;
    oi::geom::RobustOptions options;
    options.min_inliers = 15;  // 只有 14 个内点
    Line line;
    line.point = {-1.0, -2.0};
    std::vector<std::uint8_t> mask(pts.size(), 9);
    oi::geom::RobustStats stats;
    stats.num_inliers = 99;
    CHECK(!fitter.fit(pts.data(), pts.size(), options, &line, mask.data(), &stats));
    CHECK(std::all_of(mask.begin(), mask.end(), [](std::uint8_t m) { return m == 0; }));
    CHECK(line.point.x == -1.0 && stats.num_inliers == 99);  // 没找到时输出不变

    options.min_inliers = 0;
    CHECK(!fitter.fit(pts.data(), 1, options, &line, nullptr, nullptr));  // 点不够
    options.outlier_threshold = 0.0;
    CHECK(!fitter.fit(pts.data(), pts.size(), options, &line, nullptr, nullptr));
    options.outlier_threshold = std::nan("");
    CHECK(!fitter.fit(pts.data(), pts.size(), options, &line, nullptr, nullptr));
    options.outlier_threshold = 1.0;
    options.max_rounds = 0;
    CHECK(!fitter.fit(pts.data(), pts.size(), options, &line, nullptr, nullptr));

    // 圆：点全共线时没找到。
    const auto collinear = linePoints(0.0, 0.0, 10.0, 12, 5.0);
    oi::geom::RobustCircleFitter circle_fitter;
    oi::geom::RobustOptions circle_options;
    Circle circle;
    CHECK(!circle_fitter.fit(collinear.data(), collinear.size(), circle_options, &circle, nullptr,
                             nullptr));
    // 没调用 reserve 时也能用（会自己分配缓冲区）。
    const auto ring = arcPoints(0.0, 0.0, 10.0, 0.0, 360.0, 8);
    CHECK(circle_fitter.fit(ring.data(), ring.size(), circle_options, &circle, nullptr, nullptr));
    CHECK(std::abs(circle.radius - 10.0) < 1e-9);
}

}  // namespace

int main() {
    testDistances();
    testFitLineExact();
    testFitLineDegenerate();
    testFitCircleExact();
    testFitCircleDegenerate();
    testRobustLine();
    testRobustCircle();
    testRobustManyPoints();
    testRobustDeterministic();
    testRobustNotFound();
    if (g_failures == 0) {
        std::cout << "geom_fit: all tests passed\n";
    } else {
        std::cout << "geom_fit: " << g_failures << " failure(s)\n";
    }
    return g_failures;
}
