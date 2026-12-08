// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 卡尺测量插件（measure.caliper 与 measure.caliper_fixtured）单元测试：
// 在内存中用 16 倍超采样合成任意角度台阶边与亮条图像（不提交图片），覆盖全部精度断言、
// 极性/选择策略、夹具位姿变换、高斯噪声鲁棒性、越界/平坦/公差判定、参数报错及 oi::Flow 集成。
// 传入 --bench 参数时额外测量长 200、宽 40 卡尺的单次 run() 耗时。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <opencv2/core.hpp>
#include <random>
#include <string>
#include <vector>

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

    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--bench") {
            runCaliperBenchmark(reg);
        }
    }

    std::cout << "measure.caliper: " << (g_failures == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
