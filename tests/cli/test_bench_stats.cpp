// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli bench 统计与字段提取（apps/oi_cli/bench_stats.h）的单元测试（不依赖 OpenCV）。
// 退出码 = 失败的检查数。
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "bench_stats.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool near(double a, double b, double tol) { return std::isfinite(a) && std::fabs(a - b) <= tol; }

const oi::cli::FieldSample* findSample(const std::vector<oi::cli::FieldSample>& fields, int index,
                                       const std::string& name) {
    for (const auto& f : fields) {
        if (f.index == index && f.name == name) return &f;
    }
    return nullptr;
}

void testMeanAndStd() {
    // 大均值小方差：1e6 + {0.001, 0.002, 0.003}。
    // 注：这三个数在 IEEE 754 double 下本身的 ULP(1e6)=2^-33≈1.16e-10，精确标准差约
    // 0.0009999999892897908（相对 0.001 误差约 1.07e-8，而朴素算法 Σx²-n·mean² 会得到 0）。
    oi::cli::RunningStats s1;
    s1.add(1e6 + 0.001);
    s1.add(1e6 + 0.002);
    s1.add(1e6 + 0.003);
    CHECK(s1.count() == 3);
    CHECK(s1.hasStd());
    CHECK(near(s1.mean(), 1e6 + 0.002, 1e-9));
    CHECK(std::fabs(s1.sampleStd() - 0.001) / 0.001 < 1e-7);
    CHECK(near(s1.range(), 0.002, 1e-9));

    // 用二进制下精确可表示的步长 1/1024（约 0.000977）验证平移 Welford 算法本身的相对误差 < 1e-12。
    const double step = 1.0 / 1024.0;
    oi::cli::RunningStats s2;
    s2.add(1e6 + step);
    s2.add(1e6 + 2.0 * step);
    s2.add(1e6 + 3.0 * step);
    CHECK(std::fabs(s2.sampleStd() - step) / step < 1e-12);

    // 1e6 + {0.01, 0.02, 0.03}：0.010000000009313226 是这三个 double 的精确有理数值算出的
    // 样本标准差，与它比较要求相对误差 < 1e-12。
    oi::cli::RunningStats s3;
    s3.add(1e6 + 0.01);
    s3.add(1e6 + 0.02);
    s3.add(1e6 + 0.03);
    constexpr double kExactS3Std = 0.010000000009313226;
    CHECK(std::fabs(s3.sampleStd() - kExactS3Std) / kExactS3Std < 1e-12);

    // 常规样本 {2, 4, 4, 4, 5, 5, 7, 9}：mean=5，样本方差=32/7。
    oi::cli::RunningStats s4;
    for (double v : {2.0, 4.0, 4.0, 4.0, 5.0, 5.0, 7.0, 9.0}) s4.add(v);
    CHECK(s4.count() == 8);
    CHECK(near(s4.mean(), 5.0, 1e-12));
    CHECK(near(s4.sampleStd(), std::sqrt(32.0 / 7.0), 1e-12));
    CHECK(near(s4.min(), 2.0, 1e-12));
    CHECK(near(s4.max(), 9.0, 1e-12));
    CHECK(near(s4.range(), 7.0, 1e-12));
}

void testSingleAndEmpty() {
    oi::cli::RunningStats s;
    CHECK(s.empty());
    CHECK(!s.hasStd());
    CHECK(std::isnan(s.mean()));
    CHECK(std::isnan(s.sampleStd()));

    s.add(42.5);
    CHECK(s.count() == 1);
    CHECK(!s.empty());
    CHECK(!s.hasStd());
    CHECK(std::isnan(s.sampleStd()));
    CHECK(near(s.mean(), 42.5, 1e-12));
    CHECK(near(s.min(), 42.5, 1e-12));
    CHECK(near(s.max(), 42.5, 1e-12));
    CHECK(near(s.range(), 0.0, 1e-12));
}

void testPercentiles() {
    // R = 1
    const std::vector<double> r1 = {7.0};
    CHECK(near(oi::cli::nearestRankPercentile(r1, 0.5), 7.0, 1e-12));
    CHECK(near(oi::cli::nearestRankPercentile(r1, 0.95), 7.0, 1e-12));

    // R = 2: ceil(0.5*2)=1 -> 第1小；ceil(0.95*2)=2 -> 第2小。
    const std::vector<double> r2 = {10.0, 20.0};
    CHECK(near(oi::cli::nearestRankPercentile(r2, 0.5), 10.0, 1e-12));
    CHECK(near(oi::cli::nearestRankPercentile(r2, 0.95), 20.0, 1e-12));

    // R = 20: ceil(0.5*20)=10 -> 第10小（10.0）；ceil(0.95*20)=19 -> 第19小（19.0）。
    std::vector<double> r20;
    for (int i = 1; i <= 20; ++i) r20.push_back(static_cast<double>(i));
    CHECK(near(oi::cli::nearestRankPercentile(r20, 0.5), 10.0, 1e-12));
    CHECK(near(oi::cli::nearestRankPercentile(r20, 0.95), 19.0, 1e-12));

    // summarizeTimings 接受乱序输入。
    const oi::cli::TimingSummary ts = oi::cli::summarizeTimings({20.0, 1.0, 10.0, 5.0});
    CHECK(near(ts.mean, 9.0, 1e-12));
    CHECK(near(ts.p50, 5.0, 1e-12));
    CHECK(near(ts.p95, 20.0, 1e-12));
    CHECK(near(ts.max, 20.0, 1e-12));
}

void testAngleUnwrap() {
    oi::cli::RunningStats s(/*is_angle=*/true);
    s.add(179.99);
    s.add(-179.99);
    CHECK(s.count() == 2);
    CHECK(near(s.range(), 0.02, 1e-12));
    CHECK(near(s.mean(), 180.0, 1e-12));
    CHECK(near(s.min(), 179.99, 1e-12));
    CHECK(near(s.max(), 180.01, 1e-12));

    // 反向顺序，并在开头混入 NaN（首个有限值 -179.99 作为参考）。
    oi::cli::RunningStats s_rev(/*is_angle=*/true);
    s_rev.add(std::numeric_limits<double>::quiet_NaN());
    s_rev.add(-179.99);
    s_rev.add(179.99);
    CHECK(s_rev.count() == 2);
    CHECK(near(s_rev.range(), 0.02, 1e-12));
    CHECK(near(s_rev.mean(), -180.0, 1e-12));

    // 边界：-180 折算到 +180，落在 (-180, 180]。
    CHECK(near(oi::cli::wrapAngleDeltaDeg(-180.0), 180.0, 1e-12));
    CHECK(near(oi::cli::wrapAngleDeltaDeg(180.0), 180.0, 1e-12));
}

void testIgnoreNonFinite() {
    oi::cli::RunningStats s;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    s.add(nan);
    s.add(1.0);
    s.add(inf);
    s.add(-inf);
    s.add(3.0);
    s.add(nan);
    CHECK(s.count() == 2);
    CHECK(near(s.mean(), 2.0, 1e-12));
    CHECK(near(s.sampleStd(), std::sqrt(2.0), 1e-12));
    CHECK(near(s.min(), 1.0, 1e-12));
    CHECK(near(s.max(), 3.0, 1e-12));
    CHECK(near(s.range(), 2.0, 1e-12));
}

void testExtractPoseLineCircle() {
    // Pose2D：无物理坐标 vs 有物理坐标。
    oi::Pose2D p;
    p.x_px = 10.5;
    p.y_px = 20.25;
    p.angle_deg = -15.0;
    p.score = 0.98;
    p.has_physical = false;
    auto ev = oi::cli::extractValueFields(oi::Value(p));
    CHECK(ev.supported && !ev.is_vector);
    CHECK(ev.fields.size() == 4);
    CHECK(findSample(ev.fields, -1, "x_px") != nullptr);
    CHECK(findSample(ev.fields, -1, "x_mm") == nullptr);
    CHECK(findSample(ev.fields, -1, "angle_deg")->is_angle);

    p.has_physical = true;
    p.x_mm = 1.25;
    p.y_mm = -2.5;
    ev = oi::cli::extractValueFields(oi::Value(std::vector<oi::Pose2D>{p}));
    CHECK(ev.supported && ev.is_vector);
    CHECK(ev.fields.size() == 6);
    CHECK(near(findSample(ev.fields, 0, "x_mm")->value, 1.25, 1e-12));
    CHECK(findSample(ev.fields, 0, "y_mm")->unit == "mm");

    // Line2D：无物理坐标 vs 有物理坐标；角度同找线 atan2(-dy, dx)。
    oi::Line2D line;
    line.p1_px = {10.0, 20.0};
    line.p2_px = {20.0, 10.0};  // dx=10, dy=-10 -> atan2(10, 10) = +45 deg
    line.rms = 0.12;
    line.score = 0.9;
    line.has_physical = false;
    ev = oi::cli::extractValueFields(oi::Value(std::vector<oi::Line2D>{line}));
    CHECK(ev.supported && ev.is_vector);
    CHECK(ev.fields.size() == 5);
    CHECK(near(findSample(ev.fields, 0, "mid_x_px")->value, 15.0, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "mid_y_px")->value, 15.0, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "angle_deg")->value, 45.0, 1e-12));
    CHECK(findSample(ev.fields, 0, "angle_deg")->is_angle);
    CHECK(findSample(ev.fields, 0, "rms")->unit == "px");
    CHECK(findSample(ev.fields, 0, "mid_x_mm") == nullptr);

    line.has_physical = true;
    line.p1_mm = {1.0, 2.0};
    line.p2_mm = {3.0, 6.0};
    line.rms = 0.015;
    ev = oi::cli::extractValueFields(oi::Value(std::vector<oi::Line2D>{line}));
    CHECK(ev.fields.size() == 7);
    CHECK(near(findSample(ev.fields, 0, "mid_x_mm")->value, 2.0, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "mid_y_mm")->value, 4.0, 1e-12));
    CHECK(findSample(ev.fields, 0, "rms")->unit == "mm");

    // Circle2D：无物理坐标 vs 有物理坐标。
    oi::Circle2D circle;
    circle.center_px = {64.25, 64.75};
    circle.radius_px = 32.5;
    circle.rms = 0.08;
    circle.score = 1.0;
    circle.has_physical = false;
    ev = oi::cli::extractValueFields(oi::Value(std::vector<oi::Circle2D>{circle}));
    CHECK(ev.supported && ev.is_vector);
    CHECK(ev.fields.size() == 5);
    CHECK(near(findSample(ev.fields, 0, "center_x_px")->value, 64.25, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "radius_px")->value, 32.5, 1e-12));
    CHECK(findSample(ev.fields, 0, "radius_mm") == nullptr);

    circle.has_physical = true;
    circle.center_mm = {5.0, -3.0};
    circle.radius_mm = 12.25;
    ev = oi::cli::extractValueFields(oi::Value(std::vector<oi::Circle2D>{circle}));
    CHECK(ev.fields.size() == 8);
    CHECK(near(findSample(ev.fields, 0, "center_x_mm")->value, 5.0, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "center_y_mm")->value, -3.0, 1e-12));
    CHECK(near(findSample(ev.fields, 0, "radius_mm")->value, 12.25, 1e-12));
    CHECK(findSample(ev.fields, 0, "rms")->unit == "mm");
}

void testExtractMeasurementsAndOtherTypes() {
    // 测量重名时第二个起追加 #1、#2。
    const std::vector<oi::Measurement> ms = {
        {"width", 10.0, "mm", 9.0, 11.0, oi::Verdict::kPass},
        {"gap", 2.0, "mm", 0.0, 0.0, oi::Verdict::kUnknown},
        {"width", 12.0, "mm", 9.0, 11.0, oi::Verdict::kFail},
        {"width", std::numeric_limits<double>::quiet_NaN(), "mm", 9.0, 11.0, oi::Verdict::kFail},
    };
    const auto ev = oi::cli::extractValueFields(oi::Value(ms));
    CHECK(ev.supported && ev.is_vector);
    CHECK(ev.fields.size() == 4);
    CHECK(ev.fields[0].name == "width" && near(ev.fields[0].value, 10.0, 1e-12));
    CHECK(ev.fields[1].name == "gap" && near(ev.fields[1].value, 2.0, 1e-12));
    CHECK(ev.fields[2].name == "width#1" && near(ev.fields[2].value, 12.0, 1e-12));
    CHECK(ev.fields[3].name == "width#2" && std::isnan(ev.fields[3].value));

    // OutputAccumulator 计入判定，同时忽略 NaN 数值。
    oi::cli::OutputAccumulator acc;
    acc.key = "m.out";
    acc.addExtracted(ev);
    CHECK(acc.groups.size() == 1 && acc.groups[0].index == -1);
    CHECK(acc.groups[0].fields.size() == 4);
    CHECK(acc.groups[0].fields[0].pass_count == 1 && acc.groups[0].fields[0].stats.count() == 1);
    CHECK(acc.groups[0].fields[1].unknown_count == 1);
    CHECK(acc.groups[0].fields[2].fail_count == 1 && acc.groups[0].fields[2].stats.count() == 1);
    CHECK(acc.groups[0].fields[3].fail_count == 1 && acc.groups[0].fields[3].stats.count() == 0);

    // 标量 double / int64 与不支持的类型。
    const auto ev_d = oi::cli::extractValueFields(oi::Value(3.25));
    CHECK(ev_d.supported && ev_d.fields.size() == 1 && ev_d.fields[0].name == "value" &&
          near(ev_d.fields[0].value, 3.25, 1e-12));
    const auto ev_i = oi::cli::extractValueFields(oi::Value(std::int64_t{7}));
    CHECK(ev_i.supported && ev_i.fields.size() == 1 && near(ev_i.fields[0].value, 7.0, 1e-12));
    const auto ev_str = oi::cli::extractValueFields(oi::Value(std::string("ok")));
    CHECK(!ev_str.supported && ev_str.type_name == "std::string");
    const auto ev_img = oi::cli::extractValueFields(oi::Value(oi::Image{}));
    CHECK(!ev_img.supported && ev_img.type_name == "Image");
}

void testCsvEscape() {
    CHECK(oi::cli::csvEscape("plain") == "plain");
    CHECK(oi::cli::csvEscape("中文路径/样本.pgm") == "中文路径/样本.pgm");
    CHECK(oi::cli::csvEscape("a,b") == "\"a,b\"");
    CHECK(oi::cli::csvEscape("a\"b") == "\"a\"\"b\"");
    CHECK(oi::cli::csvEscape("line1\nline2") == "\"line1\nline2\"");
    CHECK(oi::cli::csvEscape("line1\r\nline2") == "\"line1\r\nline2\"");
}

}  // namespace

int main() {
    testMeanAndStd();
    testSingleAndEmpty();
    testPercentiles();
    testAngleUnwrap();
    testIgnoreNonFinite();
    testExtractPoseLineCircle();
    testExtractMeasurementsAndOtherTypes();
    testCsvEscape();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
