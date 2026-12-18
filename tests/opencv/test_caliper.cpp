// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 卡尺测量插件（measure.caliper 与 measure.caliper_fixtured）单元测试：
// 在内存中合成图像（不提交图片），覆盖全部精度断言、0°/90°/30°/135° 精确面积相位扫描、
// 噪声总误差回归、极性/选择策略、夹具位姿变换、越界/平坦/公差判定、参数报错及 oi::Flow 集成。
// 传入 --bench 时测量长 200、宽 40 卡尺的单次 run() 耗时；
// 传入 --sigma-table 时输出 sigma = 1.0/1.5/2.0 的最坏误差表与窄条最小可分间距表。

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <opencv2/core.hpp>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "oi/calibration.h"
#include "oi/cv_bridge.h"
#include "oi/flow.h"
#include "oi/plugin_loader.h"

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kSupersample = 16;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 用 16 倍超采样合成一维投影函数 f(s) 的灰度图，其中 s = (p - origin) · d(angle_deg)，
// d(angle_deg) = (cos θ, -sin θ) 与卡尺搜索方向一致。
template <typename ProfileFn>
cv::Mat render1DProfileSupersampled(int width, int height, double origin_x, double origin_y,
                                    double angle_deg, int cv_depth, ProfileFn profile_fn) {
    const double rad = angle_deg * kPi / 180.0;
    const double dx = std::cos(rad);
    const double dy = -std::sin(rad);

    cv::Mat img(height, width, cv_depth == CV_16U ? CV_16UC1 : CV_8UC1);
    const double inv_ss = 1.0 / static_cast<double>(kSupersample);
    const double inv_samples = 1.0 / static_cast<double>(kSupersample * kSupersample);
    const double max_val = cv_depth == CV_16U ? 65535.0 : 255.0;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            // 先检查像素中心附近 1.5 像素内是否可能跨越台阶；大部分平坦像素可快速路径直接求值。
            const double cx = static_cast<double>(x) - origin_x;
            const double cy = static_cast<double>(y) - origin_y;
            const double s_c = cx * dx + cy * dy;
            const double v_lo = profile_fn(s_c - 1.0);
            const double v_mid = profile_fn(s_c);
            const double v_hi = profile_fn(s_c + 1.0);
            double val = v_mid;
            if (v_lo != v_mid || v_hi != v_mid) {
                double acc = 0.0;
                for (int sy = 0; sy < kSupersample; ++sy) {
                    const double py =
                        static_cast<double>(y) - 0.5 + (static_cast<double>(sy) + 0.5) * inv_ss;
                    const double rdy = (py - origin_y) * dy;
                    for (int sx = 0; sx < kSupersample; ++sx) {
                        const double px =
                            static_cast<double>(x) - 0.5 + (static_cast<double>(sx) + 0.5) * inv_ss;
                        const double s = (px - origin_x) * dx + rdy;
                        acc += profile_fn(s);
                    }
                }
                val = acc * inv_samples;
            }
            const long long q = std::llround(std::clamp(val, 0.0, max_val));
            if (cv_depth == CV_16U) {
                img.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(q);
            } else {
                img.at<std::uint8_t>(y, x) = static_cast<std::uint8_t>(q);
            }
        }
    }
    return img;
}

// 辅助函数：把 cv::Mat 零拷贝包成 oi::Image，运行一次 measure.caliper 并返回测量与边缘结果。
oi::Status runCaliperOnce(oi::Registry& reg, const oi::Params& params, const cv::Mat& mat,
                          oi::Measurement* out_meas, std::vector<oi::Pose2D>* out_edges) {
    auto op = reg.create("measure.caliper");
    if (!op) return {oi::StatusCode::kNotFound, "measure.caliper not registered"};
    oi::Status st = op->init(params);
    if (!st.ok()) return st;

    oi::Image img;
    st = oi::fromMat(mat, &img);
    if (!st.ok()) return st;

    oi::Context ctx;
    ctx.set("cam.image", img);
    st = op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"});
    if (!st.ok()) return st;

    const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
    const auto* es = ctx.get<std::vector<oi::Pose2D>>("cal.edges");
    if (!ms || ms->size() != 1 || !es) {
        return {oi::StatusCode::kInternal, "unexpected output slot contents"};
    }
    *out_meas = ms->front();
    *out_edges = *es;
    return oi::Status::Ok();
}

// 测试 1：竖直台阶边（x = 100.3）极性与 180° 方向，以及 U16 图像支持。
void testVerticalStepEdge(oi::Registry& reg) {
    const cv::Mat step_u8 = render1DProfileSupersampled(
        220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) { return s >= 100.3 ? 210.0 : 40.0; });

    // angle_deg = 0，dark_to_light：测得 0.3，误差 < 0.05 px。
    // 取奇数长度 61 使采样中心点 u = 30 正好落在 center_x = 100.0 的像素中心上，避免 0°
    // 扫描出现半像素网格偏移。
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 61.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"mode", std::string("edge")},
                                                 {"select", std::string("first")},
                                                 {"sigma", 1.0},
                                                 {"min_contrast", 20.0},
                                                 {"name", std::string("step_pos")},
                                             },
                                             step_u8, &m, &edges);
        CHECK(st.ok());
        CHECK(m.name == "step_pos");
        CHECK(m.unit == "px");
        CHECK(std::abs(m.value - 0.3) < 0.05);
        CHECK(m.verdict == oi::Verdict::kUnknown);
        CHECK(edges.size() == 1);
        if (!edges.empty()) {
            CHECK(std::abs(edges[0].x_px - 100.3) < 0.05);
            CHECK(std::abs(edges[0].y_px - 60.0) < 1e-6);
            CHECK(edges[0].angle_deg == 0.0);
            CHECK(edges[0].score > 0.0 && edges[0].score <= 1.0);
        }
    }

    // angle_deg = 0，light_to_dark：找不到 -> NaN + FAIL + edges 为空
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 60.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("light_to_dark")},
                                                 {"mode", std::string("edge")},
                                             },
                                             step_u8, &m, &edges);
        CHECK(st.ok());
        CHECK(std::isnan(m.value));
        CHECK(m.verdict == oi::Verdict::kFail);
        CHECK(edges.empty());
    }

    // angle_deg = 180，light_to_dark：沿 -x 搜索由亮到暗，位置应为 -0.3
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 180.0},
                                                 {"length", 61.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("light_to_dark")},
                                                 {"mode", std::string("edge")},
                                             },
                                             step_u8, &m, &edges);
        CHECK(st.ok());
        CHECK(std::abs(m.value - (-0.3)) < 0.05);
        CHECK(edges.size() == 1);
        if (!edges.empty()) {
            CHECK(std::abs(edges[0].x_px - 100.3) < 0.05);
            CHECK(edges[0].angle_deg == 180.0);
        }
    }

    // U16 图像支持与得分满量程归一化（65535）
    const cv::Mat step_u16 = render1DProfileSupersampled(
        220, 120, 0.0, 0.0, 0.0, CV_16U, [](double s) { return s >= 100.3 ? 50000.0 : 10000.0; });
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 61.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"min_contrast", 5000.0},
                                             },
                                             step_u16, &m, &edges);
        CHECK(st.ok());
        CHECK(std::abs(m.value - 0.3) < 0.05);
        CHECK(edges.size() == 1);
        if (!edges.empty()) {
            CHECK(edges[0].score > 0.1 && edges[0].score <= 1.0);
        }
    }
}

// 测试 2：亮条（80.25~120.75）的 pair 宽度与 edge 模式下 first/last/strongest 选择。
void testBrightBarAndSelection(oi::Registry& reg) {
    // 亮条从 x = 80.25 到 120.75，中心 100.5，宽度 40.5
    const cv::Mat bar = render1DProfileSupersampled(220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
        return (s >= 80.25 && s <= 120.75) ? 220.0 : 30.0;
    });

    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.5},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 120.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"mode", std::string("pair")},
                                                 {"select", std::string("first")},
                                             },
                                             bar, &m, &edges);
        CHECK(st.ok());
        CHECK(std::abs(m.value - 40.5) < 0.05);
        CHECK(edges.size() == 2);
        if (edges.size() == 2) {
            CHECK(std::abs(edges[0].x_px - 80.25) < 0.05);
            CHECK(std::abs(edges[1].x_px - 120.75) < 0.05);
        }
    }

    // 暗条（亮背景上 80.25~120.75 为暗）：验证 pair + polarity=any 由前一条边自动决定极性
    const cv::Mat dark_bar = render1DProfileSupersampled(
        220, 120, 0.0, 0.0, 0.0, CV_8U,
        [](double s) { return (s >= 80.25 && s <= 120.75) ? 30.0 : 220.0; });
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.5},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 120.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("any")},
                                                 {"mode", std::string("pair")},
                                                 {"select", std::string("first")},
                                             },
                                             dark_bar, &m, &edges);
        CHECK(st.ok());
        CHECK(std::abs(m.value - 40.5) < 0.05);
        CHECK(edges.size() == 2);
    }

    // 构造三条对比度不同的边（x = 65 跳变 +70，x = 100 跳变 +150 最强，x = 135 跳变 -90），
    // 验证 edge 模式下 first、last、strongest 分别选中三条不同的边。
    const cv::Mat multi_edge =
        render1DProfileSupersampled(220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
            if (s < 65.0) return 20.0;
            if (s < 100.0) return 90.0;
            if (s < 135.0) return 240.0;
            return 150.0;
        });

    auto checkSelect = [&](const std::string& sel, double expected_x) {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 100.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 140.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("any")},
                                                 {"mode", std::string("edge")},
                                                 {"select", sel},
                                                 {"min_contrast", 15.0},
                                             },
                                             multi_edge, &m, &edges);
        CHECK(st.ok());
        CHECK(edges.size() == 1);
        CHECK(std::abs((100.0 + m.value) - expected_x) < 0.05);
    };
    checkSelect("first", 65.0);
    checkSelect("strongest", 100.0);
    checkSelect("last", 135.0);

    // 双亮条（前条弱对比、后条强对比）验证 pair 模式下的 first / last / strongest
    const cv::Mat two_bars =
        render1DProfileSupersampled(260, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
            if (s >= 50.0 && s <= 75.0) return 110.0;    // 宽 25，跳变 80
            if (s >= 140.0 && s <= 180.0) return 230.0;  // 宽 40，跳变 200
            return 30.0;
        });
    auto checkPairSelect = [&](const std::string& sel, double expected_w) {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", 120.0},
                                                 {"center_y", 60.0},
                                                 {"angle_deg", 0.0},
                                                 {"length", 200.0},
                                                 {"width", 20.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"mode", std::string("pair")},
                                                 {"select", sel},
                                                 {"min_contrast", 15.0},
                                             },
                                             two_bars, &m, &edges);
        CHECK(st.ok());
        CHECK(edges.size() == 2);
        CHECK(std::abs(m.value - expected_w) < 0.05);
    };
    checkPairSelect("first", 25.0);
    checkPairSelect("last", 40.0);
    checkPairSelect("strongest", 40.0);
}

// 测试 3：多角度（0、13、30、45、77、135、200°）亚像素偏移亮条的宽度与中心精度，
// 并用 -θ 测同一根亮条验证角度方向约定（图像坐标系逆时针为正）。
void testRotatedBarsAndAngleDirection(oi::Registry& reg) {
    const std::vector<double> angles = {0.0, 13.0, 30.0, 45.0, 77.0, 135.0, 200.0};
    constexpr double kBarWidth = 36.4;
    constexpr double kCenterShift = 0.35;
    constexpr double kCaliperCx = 160.0;
    constexpr double kCaliperCy = 160.0;

    for (double theta : angles) {
        const cv::Mat img = render1DProfileSupersampled(
            320, 320, kCaliperCx, kCaliperCy, theta, CV_8U, [](double s) {
                const double half_w = 0.5 * kBarWidth;
                return (s >= kCenterShift - half_w && s <= kCenterShift + half_w) ? 220.0 : 30.0;
            });

        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        const oi::Status st = runCaliperOnce(reg,
                                             {
                                                 {"center_x", kCaliperCx},
                                                 {"center_y", kCaliperCy},
                                                 {"angle_deg", theta},
                                                 {"length", 120.0},
                                                 {"width", 24.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"mode", std::string("pair")},
                                                 {"select", std::string("first")},
                                                 {"sigma", 1.0},
                                                 {"min_contrast", 20.0},
                                             },
                                             img, &m, &edges);
        CHECK(st.ok());
        CHECK(edges.size() == 2);
        const double err_width = std::abs(m.value - kBarWidth);
        double err_center = 1e9;
        if (edges.size() == 2) {
            const double rad = theta * kPi / 180.0;
            const double dx = std::cos(rad);
            const double dy = -std::sin(rad);
            const double mid_x = 0.5 * (edges[0].x_px + edges[1].x_px);
            const double mid_y = 0.5 * (edges[0].y_px + edges[1].y_px);
            const double got_shift = (mid_x - kCaliperCx) * dx + (mid_y - kCaliperCy) * dy;
            err_center = std::abs(got_shift - kCenterShift);
        }
        std::cout << "angle " << theta << " deg: err_width=" << err_width
                  << " px, err_center=" << err_center << " px\n";
        CHECK(err_width < 0.1);
        CHECK(err_center < 0.1);

        // 对非 0° 倾斜亮条用 -θ 测量，由于卡尺斜穿亮条（夹角 2θ），测得宽度应明显不同或找不到。
        if (theta == 30.0 || theta == 45.0 || theta == 135.0) {
            oi::Measurement m_neg;
            std::vector<oi::Pose2D> edges_neg;
            const oi::Status st_neg = runCaliperOnce(reg,
                                                     {
                                                         {"center_x", kCaliperCx},
                                                         {"center_y", kCaliperCy},
                                                         {"angle_deg", -theta},
                                                         {"length", 120.0},
                                                         {"width", 24.0},
                                                         {"polarity", std::string("dark_to_light")},
                                                         {"mode", std::string("pair")},
                                                         {"select", std::string("first")},
                                                         {"sigma", 1.0},
                                                         {"min_contrast", 20.0},
                                                     },
                                                     img, &m_neg, &edges_neg);
            CHECK(st_neg.ok());
            const bool clearly_different =
                std::isnan(m_neg.value) || std::abs(m_neg.value - kBarWidth) > 5.0;
            CHECK(clearly_different);
        }
    }
}

// 测试 4：measure.caliper_fixtured 与手动换算到图像坐标后的 measure.caliper 完全一致，
// 且 pose_index 越界时返回 OK + NaN + FAIL。
void testCaliperFixtured(oi::Registry& reg) {
    constexpr double kFixCx = 24.5;
    constexpr double kFixCy = -16.25;
    constexpr double kFixAngle = 12.0;
    constexpr double kFixLen = 100.0;
    constexpr double kFixWid = 20.0;

    for (double scale : {1.0, 1.2}) {
        oi::Pose2D pose;
        pose.x_px = 200.4;
        pose.y_px = 150.7;
        pose.angle_deg = 25.0;
        pose.scale = scale;
        pose.score = 0.99;

        const double pose_rad = pose.angle_deg * kPi / 180.0;
        const double img_cx =
            pose.x_px + scale * (std::cos(pose_rad) * kFixCx + std::sin(pose_rad) * kFixCy);
        const double img_cy =
            pose.y_px + scale * (-std::sin(pose_rad) * kFixCx + std::cos(pose_rad) * kFixCy);
        const double img_angle = kFixAngle + pose.angle_deg;
        const double img_len = kFixLen * scale;
        const double img_wid = kFixWid * scale;

        const double bar_width = 32.0 * scale;
        const cv::Mat mat = render1DProfileSupersampled(
            420, 360, img_cx, img_cy, img_angle, CV_8U, [bar_width](double s) {
                return (s >= -0.5 * bar_width + 1.2 && s <= 0.5 * bar_width + 1.2) ? 225.0 : 35.0;
            });

        // 图像坐标版本
        oi::Measurement ref_m;
        std::vector<oi::Pose2D> ref_edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", img_cx},
                                 {"center_y", img_cy},
                                 {"angle_deg", img_angle},
                                 {"length", img_len},
                                 {"width", img_wid},
                                 {"polarity", std::string("dark_to_light")},
                                 {"mode", std::string("pair")},
                                 {"select", std::string("first")},
                             },
                             mat, &ref_m, &ref_edges)
                  .ok());
        CHECK(ref_edges.size() == 2);

        // 夹具坐标版本
        auto fix_op = reg.create("measure.caliper_fixtured");
        CHECK(fix_op != nullptr);
        if (!fix_op) return;
        CHECK(fix_op
                  ->init({
                      {"center_x", kFixCx},
                      {"center_y", kFixCy},
                      {"angle_deg", kFixAngle},
                      {"length", kFixLen},
                      {"width", kFixWid},
                      {"polarity", std::string("dark_to_light")},
                      {"mode", std::string("pair")},
                      {"select", std::string("first")},
                      {"pose_index", std::int64_t{0}},
                  })
                  .ok());

        oi::Image oi_img;
        CHECK(oi::fromMat(mat, &oi_img).ok());
        oi::Context ctx;
        ctx.set("cam.image", oi_img);
        ctx.set("loc.poses", std::vector<oi::Pose2D>{pose});
        CHECK(fix_op->run(ctx, {"cam.image", "loc.poses"}, {"cal.measurements", "cal.edges"}).ok());

        const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
        const auto* es = ctx.get<std::vector<oi::Pose2D>>("cal.edges");
        CHECK(ms != nullptr && ms->size() == 1);
        CHECK(es != nullptr && es->size() == 2);
        if (ms && !ms->empty() && es && es->size() == 2 && ref_edges.size() == 2) {
            CHECK(std::abs(ms->front().value - ref_m.value) < 0.001);
            CHECK(std::abs((*es)[0].x_px - ref_edges[0].x_px) < 0.001);
            CHECK(std::abs((*es)[0].y_px - ref_edges[0].y_px) < 0.001);
            CHECK(std::abs((*es)[1].x_px - ref_edges[1].x_px) < 0.001);
            CHECK(std::abs((*es)[1].y_px - ref_edges[1].y_px) < 0.001);
        }

        // pose_index 超出范围 -> 返回 OK，值为 NaN、判定为 FAIL、edges 为空
        CHECK(fix_op
                  ->init({
                      {"center_x", kFixCx},
                      {"center_y", kFixCy},
                      {"pose_index", std::int64_t{2}},
                  })
                  .ok());
        oi::Context ctx2;
        ctx2.set("cam.image", oi_img);
        ctx2.set("loc.poses", std::vector<oi::Pose2D>{pose});
        CHECK(
            fix_op->run(ctx2, {"cam.image", "loc.poses"}, {"cal.measurements", "cal.edges"}).ok());
        const auto* ms2 = ctx2.get<std::vector<oi::Measurement>>("cal.measurements");
        const auto* es2 = ctx2.get<std::vector<oi::Pose2D>>("cal.edges");
        CHECK(ms2 != nullptr && ms2->size() == 1 && std::isnan(ms2->front().value) &&
              ms2->front().verdict == oi::Verdict::kFail);
        CHECK(es2 != nullptr && es2->empty());
    }
}

// 测试 5：加 σ = 3 灰度高斯噪声重复 100 次（固定种子），宽度的均值误差与标准差均 < 0.05 px。
void testGaussianNoiseRepeatability(oi::Registry& reg) {
    constexpr double kTrueWidth = 40.5;
    const cv::Mat clean = render1DProfileSupersampled(220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
        return (s >= 80.25 && s <= 120.75) ? 215.0 : 40.0;
    });

    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({
                       {"center_x", 100.5},
                       {"center_y", 60.0},
                       {"angle_deg", 0.0},
                       {"length", 120.0},
                       {"width", 40.0},
                       {"polarity", std::string("dark_to_light")},
                       {"mode", std::string("pair")},
                       {"select", std::string("first")},
                       {"sigma", 1.0},
                       {"min_contrast", 20.0},
                   })
              .ok());

    std::mt19937 rng(20261208);
    std::normal_distribution<double> noise_dist(0.0, 3.0);
    cv::Mat noisy(clean.size(), CV_8UC1);
    std::vector<double> values;
    values.reserve(100);

    for (int iter = 0; iter < 100; ++iter) {
        for (int y = 0; y < clean.rows; ++y) {
            const auto* src_row = clean.ptr<std::uint8_t>(y);
            auto* dst_row = noisy.ptr<std::uint8_t>(y);
            for (int x = 0; x < clean.cols; ++x) {
                const double v = static_cast<double>(src_row[x]) + noise_dist(rng);
                dst_row[x] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
            }
        }
        oi::Image oi_img;
        CHECK(oi::fromMat(noisy, &oi_img).ok());
        oi::Context ctx;
        ctx.set("cam.image", oi_img);
        CHECK(op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"}).ok());
        const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
        CHECK(ms != nullptr && ms->size() == 1 && std::isfinite(ms->front().value));
        if (ms && !ms->empty() && std::isfinite(ms->front().value)) {
            values.push_back(ms->front().value);
        }
    }

    CHECK(values.size() == 100);
    if (values.size() == 100) {
        double sum = 0.0;
        for (double v : values) sum += v;
        const double mean = sum / static_cast<double>(values.size());
        double sq_sum = 0.0;
        for (double v : values) {
            const double d = v - mean;
            sq_sum += d * d;
        }
        const double stddev = std::sqrt(sq_sum / static_cast<double>(values.size()));
        const double mean_err = std::abs(mean - kTrueWidth);
        std::cout << "noise(sigma=3, N=100): mean=" << mean << ", mean_err=" << mean_err
                  << " px, stddev=" << stddev << " px\n";
        CHECK(mean_err < 0.05);
        CHECK(stddev < 0.05);
    }
}

// 测试 6：越界、平坦图像为 NaN + FAIL；公差 PASS / FAIL / kUnknown 判定。
void testOutOfBoundsFlatAndTolerances(oi::Registry& reg) {
    const cv::Mat bar = render1DProfileSupersampled(220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
        return (s >= 80.25 && s <= 120.75) ? 220.0 : 30.0;
    });

    // 越界：卡尺中心靠近左边界导致角点 x < 0
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", 10.0},
                                 {"center_y", 60.0},
                                 {"length", 60.0},
                                 {"width", 20.0},
                             },
                             bar, &m, &edges)
                  .ok());
        CHECK(std::isnan(m.value));
        CHECK(m.verdict == oi::Verdict::kFail);
        CHECK(edges.empty());
    }

    // 平坦图像：找不到边 -> NaN + FAIL
    {
        const cv::Mat flat(120, 220, CV_8UC1, cv::Scalar(128));
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", 100.0},
                                 {"center_y", 60.0},
                                 {"length", 80.0},
                                 {"width", 20.0},
                             },
                             flat, &m, &edges)
                  .ok());
        CHECK(std::isnan(m.value));
        CHECK(m.verdict == oi::Verdict::kFail);
        CHECK(edges.empty());
    }

    // 公差 PASS（40.5 落在 [40.0, 41.0] 内）
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", 100.0},
                                 {"center_y", 60.0},
                                 {"length", 120.0},
                                 {"width", 20.0},
                                 {"polarity", std::string("dark_to_light")},
                                 {"mode", std::string("pair")},
                                 {"lower", 40.0},
                                 {"upper", 41.0},
                             },
                             bar, &m, &edges)
                  .ok());
        CHECK(m.verdict == oi::Verdict::kPass);
        CHECK(m.lower == 40.0 && m.upper == 41.0);
    }

    // 公差 FAIL（40.5 超出 [41.0, 42.0]）
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", 100.0},
                                 {"center_y", 60.0},
                                 {"length", 120.0},
                                 {"width", 20.0},
                                 {"polarity", std::string("dark_to_light")},
                                 {"mode", std::string("pair")},
                                 {"lower", 41.0},
                                 {"upper", 42.0},
                             },
                             bar, &m, &edges)
                  .ok());
        CHECK(m.verdict == oi::Verdict::kFail);
    }

    // lower = upper = 0 且找到边 -> kUnknown
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> edges;
        CHECK(runCaliperOnce(reg,
                             {
                                 {"center_x", 100.0},
                                 {"center_y", 60.0},
                                 {"length", 120.0},
                                 {"width", 20.0},
                                 {"polarity", std::string("dark_to_light")},
                                 {"mode", std::string("pair")},
                                 {"lower", 0.0},
                                 {"upper", 0.0},
                             },
                             bar, &m, &edges)
                  .ok());
        CHECK(m.verdict == oi::Verdict::kUnknown);
    }
}

// 测试 7：非法参数（错误信息包含参数名）与三通道 / F32 图像报错。
void testInvalidParamsAndImageTypes(oi::Registry& reg) {
    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;

    const oi::OperatorInfo info = op->info();
    CHECK(info.name == "measure.caliper");
    CHECK(info.license == "Apache-2.0 AND Zlib");

    auto checkBadParam = [&](const oi::Params& p, const char* expected_name) {
        const oi::Status st = op->init(p);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find(expected_name) != std::string::npos);
    };

    checkBadParam({{"polarity", std::string("invalid")}}, "polarity");
    checkBadParam({{"mode", std::string("triple")}}, "mode");
    checkBadParam({{"select", std::string("middle")}}, "select");
    checkBadParam({{"lower", 10.0}, {"upper", 5.0}}, "lower");
    checkBadParam({{"length", 2.0}}, "length");
    checkBadParam({{"width", 0.5}}, "width");
    checkBadParam({{"sigma", 0.1}}, "sigma");
    checkBadParam({{"min_contrast", 0.5}}, "min_contrast");
    checkBadParam({{"angle_deg", 500.0}}, "angle_deg");
    checkBadParam({{"name", std::string("")}}, "name");

    // 采样总像素上限（4096² = 16777216）：4096×4096 允许，4097×4096 与 100000×100000 拒绝。
    {
        auto cap_op = reg.create("measure.caliper");
        CHECK(cap_op != nullptr);
        if (cap_op) {
            CHECK(cap_op->init({{"length", 4096.0}, {"width", 4096.0}}).ok());
            const oi::Status st1 = cap_op->init({{"length", 4097.0}, {"width", 4096.0}});
            CHECK(st1.code() == oi::StatusCode::kInvalidArgument);
            CHECK(st1.message().find("must not exceed") != std::string::npos);
            const oi::Status st2 = cap_op->init({{"length", 100000.0}, {"width", 100000.0}});
            CHECK(st2.code() == oi::StatusCode::kInvalidArgument);
            CHECK(st2.message().find("must not exceed") != std::string::npos);
        }
    }

    auto fix_op = reg.create("measure.caliper_fixtured");
    CHECK(fix_op != nullptr);
    if (fix_op) {
        const oi::Status st = fix_op->init({{"pose_index", std::int64_t{-1}}});
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find("pose_index") != std::string::npos);
    }

    // 三通道图像应返回 kInvalidArgument
    CHECK(op->init({{"center_x", 50.0}, {"center_y", 50.0}, {"length", 40.0}}).ok());
    const cv::Mat bgr(100, 100, CV_8UC3, cv::Scalar(10, 20, 30));
    oi::Image oi_bgr;
    CHECK(oi::fromMat(bgr, &oi_bgr).ok());
    oi::Context ctx;
    ctx.set("cam.image", oi_bgr);
    CHECK(op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"}).code() ==
          oi::StatusCode::kInvalidArgument);

    // 单通道 F32 图像应返回 kInvalidArgument
    const cv::Mat f32(100, 100, CV_32FC1, cv::Scalar(1.0f));
    oi::Image oi_f32;
    CHECK(oi::fromMat(f32, &oi_f32).ok());
    ctx.set("cam.image", oi_f32);
    CHECK(op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"}).code() ==
          oi::StatusCode::kInvalidArgument);
}

// 测试 8：通过 oi::Flow::fromJson 加载含 measure.caliper 的 JSON 流程并运行。
void testFlowIntegration(oi::Registry& reg) {
    const std::string flow_json = R"({
        "format": "openinspect.flow",
        "version": 1,
        "name": "卡尺宽度测试流程",
        "inputs": [{"name": "image", "type": "Image"}],
        "nodes": [
            {
                "id": "width_check",
                "op": "measure.caliper",
                "params": {
                    "center_x": 100.5,
                    "center_y": 60.0,
                    "angle_deg": 0.0,
                    "length": 120.0,
                    "width": 20.0,
                    "polarity": "dark_to_light",
                    "mode": "pair",
                    "select": "first",
                    "sigma": 1.0,
                    "min_contrast": 20.0,
                    "name": "bar_width",
                    "lower": 40.0,
                    "upper": 41.0
                },
                "inputs": {"image": "input.image"}
            }
        ],
        "outputs": ["width_check.measurements", "width_check.edges"]
    })";

    std::unique_ptr<oi::Flow> flow;
    const oi::Status load_st = oi::Flow::fromJson(flow_json, reg, &flow);
    if (!load_st.ok()) {
        std::cerr << "Flow::fromJson failed: " << load_st.message() << "\n";
    }
    CHECK(load_st.ok());
    CHECK(flow != nullptr);
    if (!flow) return;

    const cv::Mat bar = render1DProfileSupersampled(220, 120, 0.0, 0.0, 0.0, CV_8U, [](double s) {
        return (s >= 80.25 && s <= 120.75) ? 220.0 : 30.0;
    });
    oi::Image oi_img;
    CHECK(oi::fromMat(bar, &oi_img).ok());

    oi::Context ctx;
    ctx.set("input.image", oi_img);
    oi::FlowRunReport report;
    const oi::Status run_st = flow->run(ctx, &report);
    if (!run_st.ok()) {
        std::cerr << "Flow::run failed: " << run_st.message() << "\n";
    }
    CHECK(run_st.ok());

    const auto* ms = ctx.get<std::vector<oi::Measurement>>("width_check.measurements");
    const auto* es = ctx.get<std::vector<oi::Pose2D>>("width_check.edges");
    CHECK(ms != nullptr && ms->size() == 1);
    CHECK(es != nullptr && es->size() == 2);
    if (ms && !ms->empty()) {
        CHECK(ms->front().name == "bar_width");
        CHECK(std::abs(ms->front().value - 40.5) < 0.05);
        CHECK(ms->front().verdict == oi::Verdict::kPass);
    }

    // 同时验证 measure.caliper_fixtured 的端口和参数定义可通过 Flow::fromJson 校验并执行。
    const std::string fixtured_json = R"({
        "format": "openinspect.flow",
        "version": 1,
        "name": "夹具卡尺测试流程",
        "inputs": [
            {"name": "image", "type": "Image"},
            {"name": "poses", "type": "std::vector<Pose2D>"}
        ],
        "nodes": [
            {
                "id": "fix_width",
                "op": "measure.caliper_fixtured",
                "params": {
                    "center_x": 0.0,
                    "center_y": 0.0,
                    "angle_deg": 0.0,
                    "length": 120.0,
                    "width": 20.0,
                    "polarity": "dark_to_light",
                    "mode": "pair",
                    "select": "first",
                    "pose_index": 0,
                    "name": "fixtured_bar_width",
                    "lower": 40.0,
                    "upper": 41.0
                },
                "inputs": {
                    "image": "input.image",
                    "poses": "input.poses"
                }
            }
        ],
        "outputs": ["fix_width.measurements", "fix_width.edges"]
    })";
    std::unique_ptr<oi::Flow> fix_flow;
    const oi::Status fix_load_st = oi::Flow::fromJson(fixtured_json, reg, &fix_flow);
    CHECK(fix_load_st.ok());
    CHECK(fix_flow != nullptr);
    if (fix_flow) {
        oi::Pose2D p;
        p.x_px = 100.5;
        p.y_px = 60.0;
        p.angle_deg = 0.0;
        p.scale = 1.0;
        p.score = 1.0;
        oi::Context fix_ctx;
        fix_ctx.set("input.image", oi_img);
        fix_ctx.set("input.poses", std::vector<oi::Pose2D>{p});
        oi::FlowRunReport fix_report;
        CHECK(fix_flow->run(fix_ctx, &fix_report).ok());
        const auto* fms = fix_ctx.get<std::vector<oi::Measurement>>("fix_width.measurements");
        CHECK(fms != nullptr && fms->size() == 1);
        if (fms && !fms->empty()) {
            CHECK(std::abs(fms->front().value - 40.5) < 0.05);
            CHECK(fms->front().verdict == oi::Verdict::kPass);
        }
    }
}

// 对一维剖面做边界复制的高斯模糊（sigma <= 0 时原样返回），用于模拟镜头光学模糊。
std::vector<double> blurProfile1D(const std::vector<double>& src, double blur_sigma) {
    if (blur_sigma <= 0.0 || src.empty()) {
        return src;
    }
    const int radius = std::max(1, static_cast<int>(std::ceil(3.0 * blur_sigma)));
    std::vector<double> kernel(static_cast<std::size_t>(2 * radius + 1), 0.0);
    double sum = 0.0;
    const double inv_two_sigma2 = 0.5 / (blur_sigma * blur_sigma);
    for (int k = -radius; k <= radius; ++k) {
        const double w = std::exp(-static_cast<double>(k * k) * inv_two_sigma2);
        kernel[static_cast<std::size_t>(k + radius)] = w;
        sum += w;
    }
    for (double& w : kernel) {
        w /= sum;
    }

    const int n = static_cast<int>(src.size());
    std::vector<double> dst(src.size(), 0.0);
    for (int i = 0; i < n; ++i) {
        double acc = 0.0;
        for (int k = -radius; k <= radius; ++k) {
            const int idx = std::clamp(i + k, 0, n - 1);
            acc +=
                kernel[static_cast<std::size_t>(k + radius)] * src[static_cast<std::size_t>(idx)];
        }
        dst[static_cast<std::size_t>(i)] = acc;
    }
    return dst;
}

// 将一维剖面写入轴向 U16 图像：along_y == false 时剖面沿 x（0°），along_y == true 时沿 y（90°）。
cv::Mat profileToAxisU16Mat(const std::vector<double>& profile, int len_perp, bool along_y) {
    const int len_along = static_cast<int>(profile.size());
    if (!along_y) {
        cv::Mat img(len_perp, len_along, CV_16UC1);
        std::vector<std::uint16_t> row_vals(profile.size());
        for (int x = 0; x < len_along; ++x) {
            row_vals[static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(
                std::llround(std::clamp(profile[static_cast<std::size_t>(x)], 0.0, 65535.0)));
        }
        for (int y = 0; y < len_perp; ++y) {
            auto* dst = img.ptr<std::uint16_t>(y);
            std::copy(row_vals.begin(), row_vals.end(), dst);
        }
        return img;
    }
    cv::Mat img(len_along, len_perp, CV_16UC1);
    for (int y = 0; y < len_along; ++y) {
        const auto val = static_cast<std::uint16_t>(
            std::llround(std::clamp(profile[static_cast<std::size_t>(y)], 0.0, 65535.0)));
        auto* dst = img.ptr<std::uint16_t>(y);
        std::fill(dst, dst + len_perp, val);
    }
    return img;
}

// 按像素覆盖面积精确渲染轴向台阶边 U16 图（不使用超采样，避免超采样量化混入误差）。
// along_y == false（0°，d = (+1, 0)）：x >= edge_pos 为亮侧；
// along_y == true（90°，d = (0, -1)）：y <= edge_pos 为亮侧，沿 d 搜索由暗到亮。
cv::Mat renderExactAxisStepU16(int len_along, int len_perp, bool along_y, double edge_pos,
                               double low, double high, double blur_sigma = 0.0) {
    std::vector<double> profile(static_cast<std::size_t>(len_along), low);
    for (int i = 0; i < len_along; ++i) {
        const double frac = along_y
                                ? std::clamp(edge_pos - (static_cast<double>(i) - 0.5), 0.0, 1.0)
                                : std::clamp((static_cast<double>(i) + 0.5) - edge_pos, 0.0, 1.0);
        profile[static_cast<std::size_t>(i)] = low + (high - low) * frac;
    }
    if (blur_sigma > 0.0) {
        profile = blurProfile1D(profile, blur_sigma);
    }
    return profileToAxisU16Mat(profile, len_perp, along_y);
}

// 按像素覆盖面积精确渲染轴向亮条 U16 图（[e1, e2] 为亮区，e1 < e2）。
cv::Mat renderExactAxisBarU16(int len_along, int len_perp, bool along_y, double e1, double e2,
                              double low, double high, double blur_sigma = 0.0) {
    std::vector<double> profile(static_cast<std::size_t>(len_along), low);
    for (int i = 0; i < len_along; ++i) {
        const double lo = std::max(static_cast<double>(i) - 0.5, e1);
        const double hi = std::min(static_cast<double>(i) + 0.5, e2);
        const double frac = std::max(0.0, hi - lo);
        profile[static_cast<std::size_t>(i)] = low + (high - low) * frac;
    }
    if (blur_sigma > 0.0) {
        profile = blurProfile1D(profile, blur_sigma);
    }
    return profileToAxisU16Mat(profile, len_perp, along_y);
}

// 复用已有算子实例运行一次测量，减少相位扫描的重复构造开销。
oi::Status runCaliperWithOp(oi::IOperator& op, const oi::Params& params, const oi::Image& oi_img,
                            oi::Measurement* out_meas, std::vector<oi::Pose2D>* out_edges) {
    oi::Status st = op.init(params);
    if (!st.ok()) return st;
    oi::Context ctx;
    ctx.set("cam.image", oi_img);
    st = op.run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"});
    if (!st.ok()) return st;
    const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
    const auto* es = ctx.get<std::vector<oi::Pose2D>>("cal.edges");
    if (!ms || ms->size() != 1 || !es) {
        return {oi::StatusCode::kInternal, "unexpected output slot contents"};
    }
    *out_meas = ms->front();
    *out_edges = *es;
    return oi::Status::Ok();
}

// 辅助函数：按指定或默认 sigma 执行 0° 与 90° 台阶边/亮条相位扫描（精确面积 U16 渲染）。
// 验证采样点对齐像素中心时误差 < 0.001 px，以及任意采样相位下的最坏单边/宽度误差上限；
// explicit_sigma 为空时不传 "sigma" 参数，直接测试算子默认值（1.5）。
void runPhaseAccuracySweep(oi::Registry& reg, std::optional<double> explicit_sigma,
                           double max_edge_any, double max_width_any) {
    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;

    constexpr int kImgAlong = 220;
    constexpr int kImgPerp = 40;
    constexpr double kLow = 10000.0;
    constexpr double kHigh = 50000.0;
    constexpr double kMinContrast = 2000.0;
    constexpr double kLength = 121.0;  // 奇数长度使 phase = 0 时所有采样点正好落在整数像素中心
    constexpr double kWidth = 11.0;
    constexpr double kBaseCenter = 100.0;
    constexpr double kPerpCenter = 20.0;

    const std::vector<double> phases = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};
    const std::vector<double> step_fracs = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};
    const std::vector<double> bar_fracs = {0.0, 0.25, 0.5, 0.75};
    const std::string sigma_label =
        explicit_sigma ? ("sigma=" + std::to_string(*explicit_sigma)) : "default sigma";

    for (bool along_y : {false, true}) {
        const double angle_deg = along_y ? 90.0 : 0.0;
        double worst_edge_aligned = 0.0;
        double worst_edge_any = 0.0;
        double worst_width_aligned = 0.0;
        double worst_width_any = 0.0;

        // 1) 台阶边扫描
        for (double ef : step_fracs) {
            const double edge_pos = kBaseCenter + ef;
            const cv::Mat mat =
                renderExactAxisStepU16(kImgAlong, kImgPerp, along_y, edge_pos, kLow, kHigh);
            oi::Image oi_img;
            CHECK(oi::fromMat(mat, &oi_img).ok());

            for (double phase : phases) {
                const double cx = along_y ? kPerpCenter : (kBaseCenter + phase);
                const double cy = along_y ? (kBaseCenter - phase) : kPerpCenter;
                oi::Params params = {
                    {"center_x", cx},
                    {"center_y", cy},
                    {"angle_deg", angle_deg},
                    {"length", kLength},
                    {"width", kWidth},
                    {"polarity", std::string("dark_to_light")},
                    {"mode", std::string("edge")},
                    {"select", std::string("first")},
                    {"min_contrast", kMinContrast},
                };
                if (explicit_sigma) {
                    params["sigma"] = *explicit_sigma;
                }
                oi::Measurement m;
                std::vector<oi::Pose2D> edges;
                const oi::Status st = runCaliperWithOp(*op, params, oi_img, &m, &edges);
                CHECK(st.ok());
                CHECK(edges.size() == 1);
                if (edges.size() == 1) {
                    const double expected_pos = along_y ? (cy - edge_pos) : (edge_pos - cx);
                    const double err_pos = std::abs(m.value - expected_pos);
                    const double edge_coord = along_y ? edges[0].y_px : edges[0].x_px;
                    const double err_coord = std::abs(edge_coord - edge_pos);
                    const double err = std::max(err_pos, err_coord);
                    worst_edge_any = std::max(worst_edge_any, err);
                    if (phase == 0.0) {
                        worst_edge_aligned = std::max(worst_edge_aligned, err);
                    }
                }
            }
        }

        // 2) 亮条宽度扫描（覆盖两侧相位相反的最坏组合，例如 80.25 与 120.75 在半像素采样下）
        for (double f1 : bar_fracs) {
            for (double f2 : bar_fracs) {
                const double e1 = 80.0 + f1;
                const double e2 = 120.0 + f2;
                const double true_w = e2 - e1;
                const cv::Mat mat =
                    renderExactAxisBarU16(kImgAlong, kImgPerp, along_y, e1, e2, kLow, kHigh);
                oi::Image oi_img;
                CHECK(oi::fromMat(mat, &oi_img).ok());

                for (double phase : phases) {
                    const double cx = along_y ? kPerpCenter : (kBaseCenter + phase);
                    const double cy = along_y ? (kBaseCenter - phase) : kPerpCenter;
                    oi::Params params = {
                        {"center_x", cx},
                        {"center_y", cy},
                        {"angle_deg", angle_deg},
                        {"length", kLength},
                        {"width", kWidth},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("pair")},
                        {"select", std::string("first")},
                        {"min_contrast", kMinContrast},
                    };
                    if (explicit_sigma) {
                        params["sigma"] = *explicit_sigma;
                    }
                    oi::Measurement m;
                    std::vector<oi::Pose2D> edges;
                    const oi::Status st = runCaliperWithOp(*op, params, oi_img, &m, &edges);
                    CHECK(st.ok());
                    CHECK(edges.size() == 2);
                    if (edges.size() == 2) {
                        const double err = std::abs(m.value - true_w);
                        worst_width_any = std::max(worst_width_any, err);
                        if (phase == 0.0) {
                            worst_width_aligned = std::max(worst_width_aligned, err);
                        }
                    }
                }
            }
        }

        std::cout << std::fixed << std::setprecision(5) << "phase sweep (" << angle_deg << " deg, "
                  << sigma_label << ", U16 exact area): edge_aligned=" << worst_edge_aligned
                  << " px, edge_any=" << worst_edge_any
                  << " px, width_aligned=" << worst_width_aligned
                  << " px, width_any=" << worst_width_any << " px\n";

        CHECK(worst_edge_aligned < 0.001);
        CHECK(worst_edge_any < max_edge_any);
        CHECK(worst_width_aligned < 0.001);
        CHECK(worst_width_any < max_width_any);
    }
}

// 测试 9（任务 007 / 008）：任意采样相位扫描测试（分别验证显式 sigma = 1.0 与默认 sigma = 1.5）。
void testPhaseAccuracySweep(oi::Registry& reg) {
    runPhaseAccuracySweep(reg, 1.0, 0.06, 0.12);
    runPhaseAccuracySweep(reg, std::nullopt, 0.04, 0.07);
}

// 计算单位像素方格 [-0.5, 0.5]^2 与半平面 dx * u + dy * v + c >= 0 的精确相交面积（多边形裁剪）。
double clipUnitSquareHalfPlaneArea(double dx, double dy, double c) {
    const double half_span = 0.5 * (std::abs(dx) + std::abs(dy));
    if (c >= half_span) return 1.0;
    if (c <= -half_span) return 0.0;

    struct Pt {
        double x;
        double y;
    };
    constexpr Pt kSquare[4] = {{-0.5, -0.5}, {0.5, -0.5}, {0.5, 0.5}, {-0.5, 0.5}};
    Pt poly[6];
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        const Pt& a = kSquare[i];
        const Pt& b = kSquare[(i + 1) & 3];
        const double fa = dx * a.x + dy * a.y + c;
        const double fb = dx * b.x + dy * b.y + c;
        const bool in_a = (fa >= 0.0);
        const bool in_b = (fb >= 0.0);
        if (in_a) {
            poly[n++] = a;
        }
        if (in_a != in_b) {
            const double t = fa / (fa - fb);
            poly[n++] = Pt{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
        }
    }
    if (n < 3) return 0.0;
    double area2 = 0.0;
    for (int i = 0; i < n; ++i) {
        const Pt& p = poly[i];
        const Pt& q = poly[(i + 1) % n];
        area2 += p.x * q.y - q.x * p.y;
    }
    return std::clamp(0.5 * std::abs(area2), 0.0, 1.0);
}

// 按精确像素覆盖面积渲染任意角度斜向台阶边 U16 图（不使用超采样）。
// 搜索方向 d = (cos θ, -sin θ)，半平面 (p - origin) · d >= edge_s 为亮侧（high）。
cv::Mat renderExactObliqueStepU16(int width, int height, double origin_x, double origin_y,
                                  double angle_deg, double edge_s, double low, double high) {
    const double rad = angle_deg * kPi / 180.0;
    const double dx = std::cos(rad);
    const double dy = -std::sin(rad);

    cv::Mat img(height, width, CV_16UC1);
    for (int y = 0; y < height; ++y) {
        auto* row = img.ptr<std::uint16_t>(y);
        const double y_term = (static_cast<double>(y) - origin_y) * dy - edge_s;
        for (int x = 0; x < width; ++x) {
            const double c = (static_cast<double>(x) - origin_x) * dx + y_term;
            const double frac = clipUnitSquareHalfPlaneArea(dx, dy, c);
            const double val = low + (high - low) * frac;
            row[x] = static_cast<std::uint16_t>(std::llround(std::clamp(val, 0.0, 65535.0)));
        }
    }
    return img;
}

// 基于 std::mt19937 的确定性均匀分布与标准正态分布（Box-Muller），
// 保证 macOS / Linux / Windows 三平台生成逐位一致的噪声与随机相位样本。
struct DeterministicRng {
    explicit DeterministicRng(std::uint32_t seed) : rng(seed) {}

    double uniform01() {
        const std::uint64_t a = static_cast<std::uint64_t>(rng() >> 5);
        const std::uint64_t b = static_cast<std::uint64_t>(rng() >> 6);
        return static_cast<double>((a << 26) | b) * (1.0 / 9007199254740992.0);
    }

    double normal(double sigma) {
        if (has_spare) {
            has_spare = false;
            return spare * sigma;
        }
        double u1 = uniform01();
        if (u1 < 1e-12) u1 = 1e-12;
        const double u2 = uniform01();
        const double r = std::sqrt(-2.0 * std::log(u1));
        const double theta = 2.0 * kPi * u2;
        spare = r * std::sin(theta);
        has_spare = true;
        return r * std::cos(theta) * sigma;
    }

    std::mt19937 rng;
    bool has_spare = false;
    double spare = 0.0;
};

// 辅助函数：按指定或默认 sigma 跑 8 位图噪声 RMSE 回归（9 格各 200 次，固定种子）。
// explicit_sigma 为空时不传 "sigma" 参数，验证算子默认值（1.5）。
void runNoiseRmseAcrossPhases(oi::Registry& reg, std::optional<double> explicit_sigma,
                              const double baseline_rmse[3][3]) {
    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;

    constexpr int kTrials = 200;
    constexpr int kImgW = 160;
    constexpr double kLow = 48.0;
    constexpr double kHigh = 208.0;  // 对比度 160，两侧各留 47~48 灰度余量避免 σ = 8 截断
    constexpr double kBaseEdge = 80.0;
    constexpr double kLength = 101.0;

    constexpr double kNoiseSigmas[3] = {1.0, 3.0, 8.0};
    constexpr int kCaliperWidths[3] = {1, 10, 40};
    const std::string sigma_label =
        explicit_sigma ? ("sigma=" + std::to_string(*explicit_sigma)) : "default sigma";

    std::cout << "noise RMSE (" << sigma_label << ", U8 contrast=160, N=" << kTrials
              << ", random edge_frac & phase in [0,1)):\n";
    for (int si = 0; si < 3; ++si) {
        const double noise_sigma = kNoiseSigmas[si];
        for (int wi = 0; wi < 3; ++wi) {
            const int cal_w = kCaliperWidths[wi];
            const int img_h = cal_w + 4;
            const double cy = 0.5 * static_cast<double>(img_h - 1);
            DeterministicRng rng(20261208u + static_cast<std::uint32_t>(si * 100 + wi));

            cv::Mat noisy(img_h, kImgW, CV_8UC1);
            double sq_err_sum = 0.0;
            int found_count = 0;

            for (int t = 0; t < kTrials; ++t) {
                const double edge_frac = rng.uniform01();
                const double phase = rng.uniform01();
                const double edge_x = kBaseEdge + edge_frac;
                const double cx = kBaseEdge + phase;

                for (int y = 0; y < img_h; ++y) {
                    auto* row = noisy.ptr<std::uint8_t>(y);
                    for (int x = 0; x < kImgW; ++x) {
                        const double frac =
                            std::clamp((static_cast<double>(x) + 0.5) - edge_x, 0.0, 1.0);
                        const double clean = kLow + (kHigh - kLow) * frac;
                        const double v = clean + rng.normal(noise_sigma);
                        row[x] = static_cast<std::uint8_t>(std::llround(std::clamp(v, 0.0, 255.0)));
                    }
                }

                oi::Image oi_img;
                CHECK(oi::fromMat(noisy, &oi_img).ok());
                oi::Params params = {
                    {"center_x", cx},
                    {"center_y", cy},
                    {"angle_deg", 0.0},
                    {"length", kLength},
                    {"width", static_cast<double>(cal_w)},
                    {"polarity", std::string("dark_to_light")},
                    {"mode", std::string("edge")},
                    {"select", std::string("strongest")},
                    {"min_contrast", 20.0},
                };
                if (explicit_sigma) {
                    params["sigma"] = *explicit_sigma;
                }
                oi::Measurement m;
                std::vector<oi::Pose2D> edges;
                const oi::Status st = runCaliperWithOp(*op, params, oi_img, &m, &edges);
                CHECK(st.ok());
                if (edges.size() == 1 && std::isfinite(edges[0].x_px)) {
                    const double err = edges[0].x_px - edge_x;
                    sq_err_sum += err * err;
                    ++found_count;
                }
            }

            CHECK(found_count == kTrials);
            const double rmse =
                found_count > 0 ? std::sqrt(sq_err_sum / static_cast<double>(found_count)) : 999.0;
            std::cout << std::fixed << std::setprecision(5) << "  noise_sigma=" << noise_sigma
                      << ", width=" << cal_w << ": rmse=" << rmse
                      << " px (baseline=" << baseline_rmse[si][wi] << " px)\n";
            CHECK(rmse <= baseline_rmse[si][wi] * 1.05);
        }
    }
}

// 测试 10（任务 008）：噪声下的总误差，分别验证显式 sigma = 1.0 与默认 sigma = 1.5 的基线。
void testNoiseRmseAcrossPhases(oi::Registry& reg) {
    // 显式 sigma = 1.0 的三点抛物线实测 RMSE 基线（px）
    constexpr double kSigma10BaselineRmse[3][3] = {
        {0.03326, 0.03240, 0.03316},
        {0.04167, 0.03125, 0.03203},
        {0.07902, 0.03562, 0.03612},
    };
    // 默认 sigma = 1.5 的三点抛物线实测 RMSE 基线（px，Mac 与 Linux 逐位一致）
    constexpr double kDefaultSigma15BaselineRmse[3][3] = {
        {0.02378, 0.02139, 0.02244},
        {0.03551, 0.02209, 0.02196},
        {0.08299, 0.03040, 0.02588},
    };
    runNoiseRmseAcrossPhases(reg, 1.0, kSigma10BaselineRmse);
    runNoiseRmseAcrossPhases(reg, std::nullopt, kDefaultSigma15BaselineRmse);
}

// 测试 12（任务 008 收尾 / 任务 010）：验证版本（0.3.0）、默认 sigma = 1.5、calibration_path
// 参数声明， 以及默认 sigma 下 6 像素窄条在任意相位下可稳定分开。
void testDefaultSigmaMetadataAndNarrowBar6Px(oi::Registry& reg) {
    for (const char* op_name : {"measure.caliper", "measure.caliper_fixtured"}) {
        auto op = reg.create(op_name);
        CHECK(op != nullptr);
        if (!op) return;
        const oi::OperatorInfo info = op->info();
        CHECK(info.version == "0.3.0");
        bool checked_sigma = false;
        bool checked_calib = false;
        for (const auto& p : info.params) {
            if (p.name == "sigma") {
                const auto* def = std::get_if<double>(&p.default_value);
                CHECK(def != nullptr && std::abs(*def - 1.5) < 1e-12);
                checked_sigma = true;
            } else if (p.name == "calibration_path") {
                const auto* def = std::get_if<std::string>(&p.default_value);
                CHECK(def != nullptr && def->empty());
                checked_calib = true;
            }
        }
        CHECK(checked_sigma);
        CHECK(checked_calib);
    }

    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;

    constexpr int kImgAlong = 220;
    constexpr int kImgPerp = 40;
    constexpr double kLow = 10000.0;
    constexpr double kHigh = 50000.0;
    constexpr double kMinContrast = 2000.0;
    constexpr double kLength = 121.0;
    constexpr double kWidth = 11.0;
    constexpr double kBaseCenter = 100.0;
    constexpr double kPerpCenter = 20.0;
    constexpr double kBarWidth = 6.0;

    const std::vector<double> phases = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};
    const std::vector<double> shifts = {0.0, 0.25, 0.5, 0.75};

    for (bool along_y : {false, true}) {
        const double angle_deg = along_y ? 90.0 : 0.0;
        double worst_err = 0.0;
        for (double f : shifts) {
            const double e1 = kBaseCenter - 0.5 * kBarWidth + f;
            const double e2 = kBaseCenter + 0.5 * kBarWidth + f;
            const cv::Mat mat =
                renderExactAxisBarU16(kImgAlong, kImgPerp, along_y, e1, e2, kLow, kHigh);
            oi::Image oi_img;
            CHECK(oi::fromMat(mat, &oi_img).ok());
            for (double phase : phases) {
                const double cx = along_y ? kPerpCenter : (kBaseCenter + phase);
                const double cy = along_y ? (kBaseCenter - phase) : kPerpCenter;
                oi::Measurement m;
                std::vector<oi::Pose2D> edges;
                // 不传 "sigma"，直接使用默认 1.5
                const oi::Status st =
                    runCaliperWithOp(*op,
                                     {
                                         {"center_x", cx},
                                         {"center_y", cy},
                                         {"angle_deg", angle_deg},
                                         {"length", kLength},
                                         {"width", kWidth},
                                         {"polarity", std::string("dark_to_light")},
                                         {"mode", std::string("pair")},
                                         {"select", std::string("first")},
                                         {"min_contrast", kMinContrast},
                                     },
                                     oi_img, &m, &edges);
                CHECK(st.ok());
                CHECK(edges.size() == 2);
                if (edges.size() == 2 && std::isfinite(m.value)) {
                    worst_err = std::max(worst_err, std::abs(m.value - kBarWidth));
                }
            }
        }
        std::cout << std::fixed << std::setprecision(5) << "default sigma narrow bar (" << angle_deg
                  << " deg, width=6 px, U16 exact): worst_err=" << worst_err << " px\n";
        CHECK(worst_err < 0.1);
    }
}

// 测试 11（任务 008）：30° 与 135° 斜向台阶边的精确面积相位扫描（U16，不用超采样）。
void testObliqueExactPhaseSweep(oi::Registry& reg) {
    auto op = reg.create("measure.caliper");
    CHECK(op != nullptr);
    if (!op) return;

    constexpr int kImgSize = 220;
    constexpr double kOriginX = 110.0;
    constexpr double kOriginY = 110.0;
    constexpr double kLow = 10000.0;
    constexpr double kHigh = 50000.0;
    constexpr double kMinContrast = 2000.0;
    constexpr double kLength = 121.0;
    constexpr double kWidth = 21.0;

    const std::vector<double> phases = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};
    const std::vector<double> edge_fracs = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};

    for (double angle_deg : {30.0, 135.0}) {
        const double rad = angle_deg * kPi / 180.0;
        const double dx = std::cos(rad);
        const double dy = -std::sin(rad);
        double worst_err = 0.0;

        for (double ef : edge_fracs) {
            const cv::Mat mat = renderExactObliqueStepU16(kImgSize, kImgSize, kOriginX, kOriginY,
                                                          angle_deg, ef, kLow, kHigh);
            oi::Image oi_img;
            CHECK(oi::fromMat(mat, &oi_img).ok());

            for (double phase : phases) {
                const double cx = kOriginX + phase * dx;
                const double cy = kOriginY + phase * dy;
                oi::Measurement m;
                std::vector<oi::Pose2D> edges;
                const oi::Status st =
                    runCaliperWithOp(*op,
                                     {
                                         {"center_x", cx},
                                         {"center_y", cy},
                                         {"angle_deg", angle_deg},
                                         {"length", kLength},
                                         {"width", kWidth},
                                         {"polarity", std::string("dark_to_light")},
                                         {"mode", std::string("edge")},
                                         {"select", std::string("first")},
                                         {"sigma", 1.0},
                                         {"min_contrast", kMinContrast},
                                     },
                                     oi_img, &m, &edges);
                CHECK(st.ok());
                CHECK(edges.size() == 1);
                if (edges.size() == 1) {
                    const double expected_pos = ef - phase;
                    const double err = std::abs(m.value - expected_pos);
                    worst_err = std::max(worst_err, err);
                }
            }
        }

        std::cout << std::fixed << std::setprecision(5) << "oblique phase sweep (" << angle_deg
                  << " deg, U16 exact area): worst_edge=" << worst_err << " px\n";
        // 旧三点抛物线（sigma = 1.0）实测 30° 为 0.03718 px、135° 为 0.03619 px，留余量断言 < 0.05
        // px
        CHECK(worst_err < 0.05);
    }
}

// 绕 x、y、z 轴依次旋转（角度），返回按行存放的 R = Rz·Ry·Rx（与 test_calib_to_world.cpp 一致）。
std::array<double, 9> rotationXYZ(double ax_deg, double ay_deg, double az_deg) {
    const double ax = ax_deg * kPi / 180.0;
    const double ay = ay_deg * kPi / 180.0;
    const double az = az_deg * kPi / 180.0;
    const double cx = std::cos(ax), sx = std::sin(ax);
    const double cy = std::cos(ay), sy = std::sin(ay);
    const double cz = std::cos(az), sz = std::sin(az);
    return {cz * cy,
            cz * sy * sx - sz * cx,
            cz * sy * cx + sz * sx,
            sz * cy,
            sz * sy * sx + cz * cx,
            sz * sy * cx - cz * sx,
            -sy,
            cy * sx,
            cy * cx};
}

// 写出标定文件到指定目录（支持中文路径）并返回 UTF-8 路径字符串。
std::string writeCalibrationFile(const std::filesystem::path& dir, const std::string& name,
                                 const oi::CameraCalibration& calib) {
    const std::filesystem::path path = dir / std::filesystem::u8path(name);
    std::ofstream(path, std::ios::binary) << oi::calibrationToJson(calib);
    return path.u8string();
}

// 运行一次 measure.caliper 或 measure.caliper_fixtured（支持设置 camera_id 与夹具 poses）。
oi::Status runCaliperExt(oi::Registry& reg, const char* op_name, const oi::Params& params,
                         const cv::Mat& mat, const std::string& camera_id,
                         const std::optional<std::vector<oi::Pose2D>>& poses,
                         oi::Measurement* out_meas, std::vector<oi::Pose2D>* out_edges) {
    auto op = reg.create(op_name);
    if (!op) return {oi::StatusCode::kNotFound, std::string(op_name) + " not registered"};
    oi::Status st = op->init(params);
    if (!st.ok()) return st;

    oi::Image img;
    st = oi::fromMat(mat, &img);
    if (!st.ok()) return st;
    img.camera_id = camera_id;

    oi::Context ctx;
    ctx.set("cam.image", img);
    if (poses) {
        ctx.set("loc.poses", *poses);
        st = op->run(ctx, {"cam.image", "loc.poses"}, {"cal.measurements", "cal.edges"});
    } else {
        st = op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"});
    }
    if (!st.ok()) return st;

    const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
    const auto* es = ctx.get<std::vector<oi::Pose2D>>("cal.edges");
    if (!ms || ms->size() != 1 || !es) {
        return {oi::StatusCode::kInternal, "unexpected output slot contents"};
    }
    *out_meas = ms->front();
    *out_edges = *es;
    return oi::Status::Ok();
}

// 测试 13（任务 010）：给定 calibration_path
// 时直接输出毫米（正对相机、倾斜带畸变、错误核对、视线无交点与中文目录流程）。
void testCalibrationMillimetres(oi::Registry& reg) {
    namespace fs = std::filesystem;
    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir =
        fs::temp_directory_path() / fs::u8path("oi_卡尺毫米测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    // 1) 正对测量平面：0.5 mm/像素、无畸变、带 camera_id
    oi::CameraCalibration straight;
    straight.camera_id = "cam_caliper";
    straight.image_width = 320;
    straight.image_height = 240;
    straight.fx = 1000.0;
    straight.fy = 1000.0;
    straight.cx = 160.0;
    straight.cy = 120.0;
    straight.rotation = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    straight.translation = {0.0, 0.0, 500.0};
    const std::string straight_path = writeCalibrationFile(dir, "正对相机.calib.json", straight);

    const cv::Mat bar = render1DProfileSupersampled(320, 240, 0.0, 0.0, 0.0, CV_8U, [](double s) {
        return (s >= 120.25 && s <= 160.75) ? 220.0 : 30.0;
    });

    auto verifyStraightCase = [&](const char* op_name, const oi::Params& base_params,
                                  const std::optional<std::vector<oi::Pose2D>>& poses) {
        oi::Measurement px_m;
        std::vector<oi::Pose2D> px_edges;
        CHECK(runCaliperExt(reg, op_name, base_params, bar, "cam_caliper", poses, &px_m, &px_edges)
                  .ok());
        CHECK(px_m.unit == "px");
        CHECK(!px_edges.empty());

        oi::Params mm_params = base_params;
        mm_params["calibration_path"] = straight_path;
        oi::Measurement mm_m;
        std::vector<oi::Pose2D> mm_edges;
        CHECK(runCaliperExt(reg, op_name, mm_params, bar, "cam_caliper", poses, &mm_m, &mm_edges)
                  .ok());
        CHECK(mm_m.unit == "mm");
        CHECK(std::abs(mm_m.value - px_m.value * 0.5) < 1e-9);
        CHECK(mm_edges.size() == px_edges.size());
        for (std::size_t k = 0; k < mm_edges.size() && k < px_edges.size(); ++k) {
            CHECK(mm_edges[k].has_physical);
            CHECK(mm_edges[k].x_px == px_edges[k].x_px);
            CHECK(mm_edges[k].y_px == px_edges[k].y_px);
            CHECK(mm_edges[k].angle_deg == px_edges[k].angle_deg);
            CHECK(std::abs(mm_edges[k].x_mm - (px_edges[k].x_px - 160.0) * 0.5) < 1e-9);
            CHECK(std::abs(mm_edges[k].y_mm - (px_edges[k].y_px - 120.0) * 0.5) < 1e-9);
        }
    };

    // measure.caliper：edge（正距离与负距离）与 pair
    verifyStraightCase("measure.caliper",
                       {{"center_x", 118.0},
                        {"center_y", 120.0},
                        {"length", 61.0},
                        {"width", 20.0},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("edge")}},
                       std::nullopt);
    verifyStraightCase("measure.caliper",
                       {{"center_x", 123.0},
                        {"center_y", 120.0},
                        {"length", 61.0},
                        {"width", 20.0},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("edge")}},
                       std::nullopt);
    verifyStraightCase("measure.caliper",
                       {{"center_x", 140.5},
                        {"center_y", 120.0},
                        {"length", 120.0},
                        {"width", 20.0},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("pair")}},
                       std::nullopt);

    // measure.caliper_fixtured：edge 与 pair
    oi::Pose2D fixture_pose;
    fixture_pose.x_px = 140.5;
    fixture_pose.y_px = 120.0;
    fixture_pose.angle_deg = 0.0;
    fixture_pose.scale = 1.0;
    fixture_pose.score = 1.0;
    const std::vector<oi::Pose2D> fixture_poses = {fixture_pose};
    verifyStraightCase("measure.caliper_fixtured",
                       {{"center_x", -18.0},
                        {"center_y", 0.0},
                        {"length", 61.0},
                        {"width", 20.0},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("edge")},
                        {"pose_index", std::int64_t{0}}},
                       fixture_poses);
    verifyStraightCase("measure.caliper_fixtured",
                       {{"center_x", 0.0},
                        {"center_y", 0.0},
                        {"length", 120.0},
                        {"width", 20.0},
                        {"polarity", std::string("dark_to_light")},
                        {"mode", std::string("pair")},
                        {"pose_index", std::int64_t{0}}},
                       fixture_poses);

    // 公差按毫米判定 PASS 与 FAIL（亮条宽 40.5 px = 20.25 mm）
    {
        oi::Measurement m_pass;
        std::vector<oi::Pose2D> es;
        CHECK(runCaliperExt(reg, "measure.caliper",
                            {{"center_x", 140.5},
                             {"center_y", 120.0},
                             {"length", 120.0},
                             {"width", 20.0},
                             {"polarity", std::string("dark_to_light")},
                             {"mode", std::string("pair")},
                             {"lower", 20.0},
                             {"upper", 20.5},
                             {"calibration_path", straight_path}},
                            bar, "cam_caliper", std::nullopt, &m_pass, &es)
                  .ok());
        CHECK(m_pass.unit == "mm");
        CHECK(m_pass.verdict == oi::Verdict::kPass);

        oi::Measurement m_fail;
        CHECK(runCaliperExt(reg, "measure.caliper",
                            {{"center_x", 140.5},
                             {"center_y", 120.0},
                             {"length", 120.0},
                             {"width", 20.0},
                             {"polarity", std::string("dark_to_light")},
                             {"mode", std::string("pair")},
                             {"lower", 20.5},
                             {"upper", 21.0},
                             {"calibration_path", straight_path}},
                            bar, "cam_caliper", std::nullopt, &m_fail, &es)
                  .ok());
        CHECK(m_fail.unit == "mm");
        CHECK(m_fail.verdict == oi::Verdict::kFail);
    }

    // 2) 倾斜且带畸变的标定：与 pixelToPlane 逐点手算结果一致（误差 < 1e-9 mm）
    oi::CameraCalibration tilted;
    tilted.image_width = 320;
    tilted.image_height = 240;
    tilted.fx = 600.0;
    tilted.fy = 598.0;
    tilted.cx = 162.0;
    tilted.cy = 118.0;
    tilted.distortion = {-0.08, 0.1, 0.0004, -0.0003, -0.02};
    tilted.rotation = rotationXYZ(20.0, -10.0, 30.0);
    tilted.translation = {-10.0, 8.0, 350.0};
    const std::string tilted_path = writeCalibrationFile(dir, "倾斜畸变.calib.json", tilted);

    const cv::Mat tilted_bar = render1DProfileSupersampled(
        320, 240, 160.0, 120.0, 25.0, CV_8U,
        [](double s) { return (s >= -18.2 && s <= 21.3) ? 225.0 : 30.0; });

    auto verifyTiltedEdge = [&](double cx, double cy) {
        const oi::Params base = {
            {"center_x", cx},
            {"center_y", cy},
            {"angle_deg", 25.0},
            {"length", 120.0},
            {"width", 20.0},
            {"polarity", std::string("dark_to_light")},
            {"mode", std::string("edge")},
        };
        oi::Measurement px_m;
        std::vector<oi::Pose2D> px_edges;
        CHECK(runCaliperExt(reg, "measure.caliper", base, tilted_bar, "", std::nullopt, &px_m,
                            &px_edges)
                  .ok());
        CHECK(px_edges.size() == 1);

        oi::Point2D center_mm;
        oi::Point2D edge_mm;
        CHECK(oi::pixelToPlane(tilted, {cx, cy}, &center_mm));
        CHECK(oi::pixelToPlane(tilted, {px_edges[0].x_px, px_edges[0].y_px}, &edge_mm));
        const double dist_mm = std::hypot(edge_mm.x - center_mm.x, edge_mm.y - center_mm.y);
        const double expected_mm = px_m.value < 0.0 ? -dist_mm : dist_mm;

        oi::Params mm_params = base;
        mm_params["calibration_path"] = tilted_path;
        oi::Measurement mm_m;
        std::vector<oi::Pose2D> mm_edges;
        CHECK(runCaliperExt(reg, "measure.caliper", mm_params, tilted_bar, "any_cam", std::nullopt,
                            &mm_m, &mm_edges)
                  .ok());
        CHECK(mm_m.unit == "mm");
        CHECK(std::abs(mm_m.value - expected_mm) < 1e-9);
        CHECK(mm_edges.size() == 1 && mm_edges[0].has_physical);
        if (mm_edges.size() == 1) {
            CHECK(std::abs(mm_edges[0].x_mm - edge_mm.x) < 1e-9);
            CHECK(std::abs(mm_edges[0].y_mm - edge_mm.y) < 1e-9);
        }
    };
    verifyTiltedEdge(160.0, 120.0);  // 负距离（左边缘在中心之前）
    verifyTiltedEdge(130.0, 134.0);  // 正距离（左边缘在中心之后）

    // 倾斜带畸变 pair 模式（同时覆盖 measure.caliper 与 measure.caliper_fixtured）
    {
        const oi::Params base = {
            {"center_x", 160.0},
            {"center_y", 120.0},
            {"angle_deg", 25.0},
            {"length", 120.0},
            {"width", 20.0},
            {"polarity", std::string("dark_to_light")},
            {"mode", std::string("pair")},
        };
        oi::Measurement px_m;
        std::vector<oi::Pose2D> px_edges;
        CHECK(runCaliperExt(reg, "measure.caliper", base, tilted_bar, "", std::nullopt, &px_m,
                            &px_edges)
                  .ok());
        CHECK(px_edges.size() == 2);

        oi::Point2D p1_mm;
        oi::Point2D p2_mm;
        CHECK(oi::pixelToPlane(tilted, {px_edges[0].x_px, px_edges[0].y_px}, &p1_mm));
        CHECK(oi::pixelToPlane(tilted, {px_edges[1].x_px, px_edges[1].y_px}, &p2_mm));
        const double expected_mm = std::hypot(p2_mm.x - p1_mm.x, p2_mm.y - p1_mm.y);

        oi::Params mm_params = base;
        mm_params["calibration_path"] = tilted_path;
        oi::Measurement mm_m;
        std::vector<oi::Pose2D> mm_edges;
        CHECK(runCaliperExt(reg, "measure.caliper", mm_params, tilted_bar, "", std::nullopt, &mm_m,
                            &mm_edges)
                  .ok());
        CHECK(mm_m.unit == "mm");
        CHECK(std::abs(mm_m.value - expected_mm) < 1e-9);
        CHECK(mm_edges.size() == 2);
        if (mm_edges.size() == 2) {
            CHECK(mm_edges[0].has_physical && mm_edges[1].has_physical);
            CHECK(std::abs(mm_edges[0].x_mm - p1_mm.x) < 1e-9);
            CHECK(std::abs(mm_edges[0].y_mm - p1_mm.y) < 1e-9);
            CHECK(std::abs(mm_edges[1].x_mm - p2_mm.x) < 1e-9);
            CHECK(std::abs(mm_edges[1].y_mm - p2_mm.y) < 1e-9);
        }

        // 夹具版本（等效于上面同一把卡尺）
        oi::Pose2D p;
        p.x_px = 160.0;
        p.y_px = 120.0;
        p.angle_deg = 25.0;
        p.scale = 1.0;
        p.score = 1.0;
        oi::Measurement fix_m;
        std::vector<oi::Pose2D> fix_edges;
        CHECK(runCaliperExt(reg, "measure.caliper_fixtured",
                            {{"center_x", 0.0},
                             {"center_y", 0.0},
                             {"angle_deg", 0.0},
                             {"length", 120.0},
                             {"width", 20.0},
                             {"polarity", std::string("dark_to_light")},
                             {"mode", std::string("pair")},
                             {"pose_index", std::int64_t{0}},
                             {"calibration_path", tilted_path}},
                            tilted_bar, "", std::vector<oi::Pose2D>{p}, &fix_m, &fix_edges)
                  .ok());
        CHECK(fix_m.unit == "mm");
        CHECK(std::abs(fix_m.value - expected_mm) < 1e-9);
    }

    // 3) 尺寸核对、camera_id 核对、标定文件错误
    {
        oi::Measurement m;
        std::vector<oi::Pose2D> es;
        const oi::Params valid_p = {
            {"center_x", 140.5},
            {"center_y", 120.0},
            {"length", 120.0},
            {"width", 20.0},
            {"calibration_path", straight_path},
        };
        // 图像尺寸不符 -> kInvalidArgument
        const cv::Mat wrong_size(240, 300, CV_8UC1, cv::Scalar(100));
        const oi::Status st_size = runCaliperExt(reg, "measure.caliper", valid_p, wrong_size,
                                                 "cam_caliper", std::nullopt, &m, &es);
        CHECK(st_size.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st_size.message().find("300x240") != std::string::npos);
        CHECK(st_size.message().find("320x240") != std::string::npos);

        // camera_id 不符 -> kInvalidArgument
        const oi::Status st_cam =
            runCaliperExt(reg, "measure.caliper", valid_p, bar, "cam_other", std::nullopt, &m, &es);
        CHECK(st_cam.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st_cam.message().find("cam_other") != std::string::npos);
        CHECK(st_cam.message().find("cam_caliper") != std::string::npos);

        // 图像 camera_id 为空时不报错
        CHECK(runCaliperExt(reg, "measure.caliper", valid_p, bar, "", std::nullopt, &m, &es).ok());

        // 标定文件不存在 / 格式错 / 参数类型错 -> init() 失败且消息带参数名
        auto op = reg.create("measure.caliper");
        CHECK(op != nullptr);
        if (op) {
            const std::string missing = (dir / fs::u8path("不存在.calib.json")).u8string();
            const oi::Status st_missing = op->init({{"calibration_path", missing}});
            CHECK(!st_missing.ok());
            CHECK(st_missing.message().find("calibration_path") != std::string::npos);

            const fs::path broken = dir / fs::u8path("坏的.calib.json");
            std::ofstream(broken, std::ios::binary) << R"({"format": "openinspect.calibration"})";
            const oi::Status st_broken = op->init({{"calibration_path", broken.u8string()}});
            CHECK(st_broken.code() == oi::StatusCode::kInvalidArgument);
            CHECK(st_broken.message().find("calibration_path") != std::string::npos);

            const oi::Status st_type = op->init({{"calibration_path", std::int64_t{42}}});
            CHECK(st_type.code() == oi::StatusCode::kInvalidArgument);
            CHECK(st_type.message().find("calibration_path") != std::string::npos);
        }

        // 带标定时找不到边：返回 OK，unit 仍为 mm，值为 NaN、判定 FAIL、edges 为空
        const cv::Mat flat(240, 320, CV_8UC1, cv::Scalar(128));
        CHECK(runCaliperExt(reg, "measure.caliper", valid_p, flat, "cam_caliper", std::nullopt, &m,
                            &es)
                  .ok());
        CHECK(m.unit == "mm");
        CHECK(std::isnan(m.value));
        CHECK(m.verdict == oi::Verdict::kFail);
        CHECK(es.empty());
    }

    // 4) 视线碰不到测量平面（倾斜 70° 的平面，1280x960 下 y >= 844 无交点）
    {
        oi::CameraCalibration steep;
        steep.image_width = 1280;
        steep.image_height = 960;
        steep.fx = 1000.0;
        steep.fy = 1000.0;
        steep.cx = 640.0;
        steep.cy = 480.0;
        steep.rotation = rotationXYZ(70.0, 0.0, 0.0);
        steep.translation = {0.0, 0.0, 300.0};
        const std::string steep_path = writeCalibrationFile(dir, "陡坡70度.calib.json", steep);

        // 水平亮条 y ∈ [750.25, 900.75]：y = 750.25 有交点，y = 900.75 视线碰不到平面
        cv::Mat steep_bar(960, 1280, CV_8UC1, cv::Scalar(30));
        for (int y = 0; y < 960; ++y) {
            const double lo = std::max(static_cast<double>(y) - 0.5, 750.25);
            const double hi = std::min(static_cast<double>(y) + 0.5, 900.75);
            const double frac = std::max(0.0, hi - lo);
            const auto val = static_cast<std::uint8_t>(std::llround(30.0 + 190.0 * frac));
            auto* row = steep_bar.ptr<std::uint8_t>(y);
            std::fill(row, row + 1280, val);
        }

        // pair 模式（90° 向上搜索）：edges[0] 在 y≈900.75（无交点），edges[1] 在 y≈750.25（有交点）
        oi::Measurement m_pair;
        std::vector<oi::Pose2D> es_pair;
        CHECK(runCaliperExt(reg, "measure.caliper",
                            {{"center_x", 640.0},
                             {"center_y", 825.0},
                             {"angle_deg", 90.0},
                             {"length", 221.0},
                             {"width", 11.0},
                             {"polarity", std::string("dark_to_light")},
                             {"mode", std::string("pair")},
                             {"calibration_path", steep_path}},
                            steep_bar, "", std::nullopt, &m_pair, &es_pair)
                  .ok());
        CHECK(m_pair.unit == "mm");
        CHECK(std::isnan(m_pair.value));
        CHECK(m_pair.verdict == oi::Verdict::kFail);
        CHECK(es_pair.size() == 2);
        if (es_pair.size() == 2) {
            CHECK(!es_pair[0].has_physical);
            CHECK(std::isnan(es_pair[0].x_mm) && std::isnan(es_pair[0].y_mm));
            CHECK(es_pair[1].has_physical);
            CHECK(std::isfinite(es_pair[1].x_mm) && std::isfinite(es_pair[1].y_mm));
        }

        // edge 模式：边缘在 y≈900.75（无交点）
        oi::Measurement m_edge;
        std::vector<oi::Pose2D> es_edge;
        CHECK(runCaliperExt(reg, "measure.caliper",
                            {{"center_x", 640.0},
                             {"center_y", 895.0},
                             {"angle_deg", 90.0},
                             {"length", 41.0},
                             {"width", 11.0},
                             {"polarity", std::string("dark_to_light")},
                             {"mode", std::string("edge")},
                             {"calibration_path", steep_path}},
                            steep_bar, "", std::nullopt, &m_edge, &es_edge)
                  .ok());
        CHECK(m_edge.unit == "mm");
        CHECK(std::isnan(m_edge.value));
        CHECK(m_edge.verdict == oi::Verdict::kFail);
        CHECK(es_edge.size() == 1);
        if (es_edge.size() == 1) {
            CHECK(!es_edge[0].has_physical);
            CHECK(std::isnan(es_edge[0].x_mm) && std::isnan(es_edge[0].y_mm));
        }

        // edge 模式：边缘有交点（y≈750.25），但卡尺中心在 y=850 无交点 -> 测量值
        // NaN/FAIL，边缘点仍有毫米坐标（采样范围 [743, 957] 完全在 960 高度内）
        oi::Measurement m_ctr;
        std::vector<oi::Pose2D> es_ctr;
        CHECK(runCaliperExt(reg, "measure.caliper",
                            {{"center_x", 640.0},
                             {"center_y", 850.0},
                             {"angle_deg", 90.0},
                             {"length", 215.0},
                             {"width", 11.0},
                             {"polarity", std::string("light_to_dark")},
                             {"mode", std::string("edge")},
                             {"calibration_path", steep_path}},
                            steep_bar, "", std::nullopt, &m_ctr, &es_ctr)
                  .ok());
        CHECK(m_ctr.unit == "mm");
        CHECK(std::isnan(m_ctr.value));
        CHECK(m_ctr.verdict == oi::Verdict::kFail);
        CHECK(es_ctr.size() == 1);
        if (es_ctr.size() == 1) {
            CHECK(es_ctr[0].has_physical);
            CHECK(std::isfinite(es_ctr[0].x_mm) && std::isfinite(es_ctr[0].y_mm));
        }
    }

    // 5) 流程文件用相对路径引用中文目录中的标定文件
    {
        const fs::path flow_path = dir / fs::u8path("直接毫米.json");
        std::ofstream(flow_path, std::ios::binary) << R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "卡尺直接毫米流程",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {
      "id": "cal",
      "op": "measure.caliper",
      "params": {
        "center_x": 140.5,
        "center_y": 120.0,
        "length": 120.0,
        "width": 20.0,
        "polarity": "dark_to_light",
        "mode": "pair",
        "lower": 20.0,
        "upper": 20.5,
        "calibration_path": "正对相机.calib.json",
        "name": "bar_mm"
      },
      "inputs": {"image": "input.image"}
    }
  ],
  "outputs": ["cal.measurements", "cal.edges"]
})";
        std::unique_ptr<oi::Flow> flow;
        const oi::Status load_st = oi::Flow::fromFile(flow_path.u8string(), reg, &flow);
        CHECK(load_st.ok());
        if (load_st.ok() && flow) {
            oi::Image oi_img;
            CHECK(oi::fromMat(bar, &oi_img).ok());
            oi_img.camera_id = "cam_caliper";
            oi::Context ctx;
            ctx.set("input.image", oi_img);
            oi::FlowRunReport report;
            CHECK(flow->run(ctx, &report).ok());
            const auto* ms = ctx.get<std::vector<oi::Measurement>>("cal.measurements");
            const auto* es = ctx.get<std::vector<oi::Pose2D>>("cal.edges");
            CHECK(ms != nullptr && ms->size() == 1);
            CHECK(es != nullptr && es->size() == 2);
            if (ms && !ms->empty()) {
                CHECK(ms->front().unit == "mm");
                CHECK(std::abs(ms->front().value - 20.25) < 0.05);
                CHECK(ms->front().verdict == oi::Verdict::kPass);
            }
            if (es && es->size() == 2) {
                CHECK((*es)[0].has_physical && (*es)[1].has_physical);
            }
        }
    }

    fs::remove_all(dir, ec);
}

// 手动开关（--sigma-table）：输出 sigma = 1.0、1.5、2.0 在有无镜头模糊（σ = 0.7）下的
// 最坏相位误差表，以及窄条（4、6、8、10 px 及 3~12 px 细扫）最小可分间距表，供 PR 描述引用。
void runSigmaTable(oi::Registry& reg) {
    auto op = reg.create("measure.caliper");
    if (!op) return;

    constexpr int kImgAlong = 220;
    constexpr int kImgPerp = 32;
    constexpr double kLow = 10000.0;
    constexpr double kHigh = 50000.0;
    constexpr double kMinContrast = 2000.0;
    constexpr double kLength = 121.0;
    constexpr double kWidth = 11.0;
    constexpr double kBaseCenter = 100.0;
    constexpr double kPerpCenter = 16.0;

    const std::vector<double> sigmas = {1.0, 1.5, 2.0};
    const std::vector<double> blurs = {0.0, 0.7};
    const std::vector<double> phases = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};
    const std::vector<double> bar_fracs = {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875};

    std::cout
        << "\n=== Table 1: Worst-case error over all sampling phases (0 deg, U16 exact) ===\n";
    std::cout << "sigma | blur | edge_aligned | edge_any | width_aligned | width_any\n";
    for (double blur : blurs) {
        for (double sigma : sigmas) {
            double worst_edge_aligned = 0.0;
            double worst_edge_any = 0.0;
            double worst_width_aligned = 0.0;
            double worst_width_any = 0.0;

            // 单边：边缘小数每 0.05 像素扫一次，卡尺相位每 0.125 像素扫一次
            for (int ei = 0; ei < 20; ++ei) {
                const double edge_pos = kBaseCenter + 0.05 * static_cast<double>(ei);
                const cv::Mat mat =
                    renderExactAxisStepU16(kImgAlong, kImgPerp, false, edge_pos, kLow, kHigh, blur);
                oi::Image oi_img;
                if (!oi::fromMat(mat, &oi_img).ok()) continue;
                for (double phase : phases) {
                    oi::Measurement m;
                    std::vector<oi::Pose2D> edges;
                    const double cx = kBaseCenter + phase;
                    if (!runCaliperWithOp(*op,
                                          {
                                              {"center_x", cx},
                                              {"center_y", kPerpCenter},
                                              {"angle_deg", 0.0},
                                              {"length", kLength},
                                              {"width", kWidth},
                                              {"polarity", std::string("dark_to_light")},
                                              {"mode", std::string("edge")},
                                              {"select", std::string("first")},
                                              {"sigma", sigma},
                                              {"min_contrast", kMinContrast},
                                          },
                                          oi_img, &m, &edges)
                             .ok() ||
                        edges.size() != 1) {
                        continue;
                    }
                    const double err = std::abs(edges[0].x_px - edge_pos);
                    worst_edge_any = std::max(worst_edge_any, err);
                    if (phase == 0.0) {
                        worst_edge_aligned = std::max(worst_edge_aligned, err);
                    }
                }
            }

            // 亮条：左右边小数各 8 个值 × 8 个卡尺相位
            for (double f1 : bar_fracs) {
                for (double f2 : bar_fracs) {
                    const double e1 = 80.0 + f1;
                    const double e2 = 120.0 + f2;
                    const double true_w = e2 - e1;
                    const cv::Mat mat = renderExactAxisBarU16(kImgAlong, kImgPerp, false, e1, e2,
                                                              kLow, kHigh, blur);
                    oi::Image oi_img;
                    if (!oi::fromMat(mat, &oi_img).ok()) continue;
                    for (double phase : phases) {
                        oi::Measurement m;
                        std::vector<oi::Pose2D> edges;
                        const double cx = kBaseCenter + phase;
                        if (!runCaliperWithOp(*op,
                                              {
                                                  {"center_x", cx},
                                                  {"center_y", kPerpCenter},
                                                  {"angle_deg", 0.0},
                                                  {"length", kLength},
                                                  {"width", kWidth},
                                                  {"polarity", std::string("dark_to_light")},
                                                  {"mode", std::string("pair")},
                                                  {"select", std::string("first")},
                                                  {"sigma", sigma},
                                                  {"min_contrast", kMinContrast},
                                              },
                                              oi_img, &m, &edges)
                                 .ok() ||
                            edges.size() != 2) {
                            continue;
                        }
                        const double err = std::abs(m.value - true_w);
                        worst_width_any = std::max(worst_width_any, err);
                        if (phase == 0.0) {
                            worst_width_aligned = std::max(worst_width_aligned, err);
                        }
                    }
                }
            }

            std::cout << std::fixed << std::setprecision(4) << sigma << " | " << blur << " | "
                      << worst_edge_aligned << " | " << worst_edge_any << " | "
                      << worst_width_aligned << " | " << worst_width_any << "\n";
        }
    }

    std::cout << "\n=== Table 2: Narrow bar separation (pair mode, error < 0.1 px) ===\n";
    std::cout << "sigma | blur | w=4 (aln/any) | w=6 (aln/any) | w=8 (aln/any) | w=10 (aln/any) | "
                 "min_in_{4,6,8,10} (aln/any) | min_int_3..12 (aln/any)\n";
    const std::vector<double> shift_fracs = {0.0, 0.25, 0.5, 0.75};
    for (double blur : blurs) {
        for (double sigma : sigmas) {
            auto measureBar = [&](int w, double* out_aligned_err, double* out_worst_err) {
                bool aligned_found = false;
                double aligned_err = 999.0;
                bool all_found = true;
                double worst_err = 0.0;
                for (double f : shift_fracs) {
                    const double e1 = kBaseCenter - 0.5 * static_cast<double>(w) + f;
                    const double e2 = kBaseCenter + 0.5 * static_cast<double>(w) + f;
                    const cv::Mat mat = renderExactAxisBarU16(kImgAlong, kImgPerp, false, e1, e2,
                                                              kLow, kHigh, blur);
                    oi::Image oi_img;
                    if (!oi::fromMat(mat, &oi_img).ok()) {
                        all_found = false;
                        continue;
                    }
                    for (double phase : phases) {
                        oi::Measurement m;
                        std::vector<oi::Pose2D> edges;
                        const double cx = kBaseCenter + phase;
                        const bool ok =
                            runCaliperWithOp(*op,
                                             {
                                                 {"center_x", cx},
                                                 {"center_y", kPerpCenter},
                                                 {"angle_deg", 0.0},
                                                 {"length", kLength},
                                                 {"width", kWidth},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"mode", std::string("pair")},
                                                 {"select", std::string("first")},
                                                 {"sigma", sigma},
                                                 {"min_contrast", kMinContrast},
                                             },
                                             oi_img, &m, &edges)
                                .ok() &&
                            edges.size() == 2 && std::isfinite(m.value);
                        if (!ok) {
                            all_found = false;
                        } else {
                            const double err = std::abs(m.value - static_cast<double>(w));
                            worst_err = std::max(worst_err, err);
                            if (f == 0.0 && phase == 0.0) {
                                aligned_found = true;
                                aligned_err = err;
                            }
                        }
                    }
                }
                *out_aligned_err = aligned_found ? aligned_err : -1.0;
                *out_worst_err = all_found ? worst_err : -1.0;
            };

            std::cout << std::fixed << std::setprecision(4) << sigma << " | " << blur;
            int min_grid_aln = -1;
            int min_grid_any = -1;
            for (int w : {4, 6, 8, 10}) {
                double aln = 0.0;
                double any = 0.0;
                measureBar(w, &aln, &any);
                if (aln >= 0.0 && aln < 0.1 && min_grid_aln < 0) min_grid_aln = w;
                if (any >= 0.0 && any < 0.1 && min_grid_any < 0) min_grid_any = w;
                std::cout << " | ";
                if (aln < 0.0) {
                    std::cout << "MISS";
                } else {
                    std::cout << aln;
                }
                std::cout << "/";
                if (any < 0.0) {
                    std::cout << "MISS";
                } else {
                    std::cout << any;
                }
            }
            int min_int_aln = -1;
            int min_int_any = -1;
            for (int w = 3; w <= 12; ++w) {
                double aln = 0.0;
                double any = 0.0;
                measureBar(w, &aln, &any);
                if (aln >= 0.0 && aln < 0.1 && min_int_aln < 0) min_int_aln = w;
                if (any >= 0.0 && any < 0.1 && min_int_any < 0) min_int_any = w;
            }
            std::cout << " | " << min_grid_aln << "/" << min_grid_any << " | " << min_int_aln << "/"
                      << min_int_any << "\n";
        }
    }
}

// 测量一把长 200、宽 40 卡尺每次 run() 的耗时（供手动加 --bench 运行）。
void runCaliperBenchmark(oi::Registry& reg) {
    const cv::Mat img = render1DProfileSupersampled(
        640, 480, 320.0, 240.0, 23.5, CV_8U,
        [](double s) { return (s >= -20.25 && s <= 20.25) ? 220.0 : 30.0; });
    oi::Image oi_img;
    if (!oi::fromMat(img, &oi_img).ok()) return;

    auto op = reg.create("measure.caliper");
    if (!op) return;
    if (!op->init({
                      {"center_x", 320.0},
                      {"center_y", 240.0},
                      {"angle_deg", 23.5},
                      {"length", 200.0},
                      {"width", 40.0},
                      {"polarity", std::string("dark_to_light")},
                      {"mode", std::string("pair")},
                      {"select", std::string("first")},
                      {"sigma", 1.0},
                      {"min_contrast", 20.0},
                  })
             .ok()) {
        return;
    }

    oi::Context ctx;
    ctx.set("cam.image", oi_img);
    // 预热
    for (int i = 0; i < 20; ++i) {
        (void)op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"});
    }

    constexpr int kIters = 1000;
    std::vector<double> us_samples;
    us_samples.reserve(kIters);
    const auto t_all0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        (void)op->run(ctx, {"cam.image"}, {"cal.measurements", "cal.edges"});
        const auto t1 = std::chrono::steady_clock::now();
        us_samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const auto t_all1 = std::chrono::steady_clock::now();
    std::sort(us_samples.begin(), us_samples.end());
    const double mean_us =
        std::chrono::duration<double, std::micro>(t_all1 - t_all0).count() / kIters;
    const double median_us = us_samples[us_samples.size() / 2];
    const double p95_us = us_samples[(us_samples.size() * 95) / 100];
    std::cout << std::fixed << std::setprecision(2)
              << "caliper bench (L=200, W=40, angle=23.5 deg, pair, N=" << kIters
              << "): median=" << median_us << " us (" << (median_us / 1000.0)
              << " ms), mean=" << mean_us << " us (" << (mean_us / 1000.0) << " ms), p95=" << p95_us
              << " us\n";
}

}  // namespace

int main(int argc, char** argv) {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_CALIPER_PLUGIN_PATH, reg);
    if (!load_st.ok()) {
        std::cerr << "failed to load plugin: " << load_st.message() << "\n";
    }
    CHECK(load_st.ok());
    if (!load_st.ok()) return g_failures;

    testVerticalStepEdge(reg);
    testBrightBarAndSelection(reg);
    testRotatedBarsAndAngleDirection(reg);
    testCaliperFixtured(reg);
    testGaussianNoiseRepeatability(reg);
    testOutOfBoundsFlatAndTolerances(reg);
    testInvalidParamsAndImageTypes(reg);
    testFlowIntegration(reg);
    testPhaseAccuracySweep(reg);
    testNoiseRmseAcrossPhases(reg);
    testObliqueExactPhaseSweep(reg);
    testDefaultSigmaMetadataAndNarrowBar6Px(reg);
    testCalibrationMillimetres(reg);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--bench") {
            runCaliperBenchmark(reg);
        } else if (arg == "--sigma-table") {
            runSigmaTable(reg);
        }
    }

    std::cout << "measure.caliper: " << (g_failures == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
