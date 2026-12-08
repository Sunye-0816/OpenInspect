// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi::edge_core 的单元测试：
//   1. 圆弧采样在合成圆上测半径无曲率收缩偏差（W = 10、R = 60 时偏差 < 0.01 px），
//      同时对比矩形采样偏小约 W² / (24R) ≈ 0.0694 px（outward 与 inward 均测）。
//   2. 矩形采样在多角度、单边/边对、极性与选择策略下与 measure.caliper 插件结果逐位一致。
//   3. 参数校验、越界/非法图像清除候选、以及 reserve() 后多次复用缓冲区的行为检查。
// 退出码 = 失败的检查数。

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "oi/edge_core.h"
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

// 16×16 超采样合成亮盘（U8 或 U16）：圆内灰度 fg，圆外灰度 bg。
oi::Image renderCircleSupersampled(int w, int h, double cx, double cy, double r, double fg,
                                   double bg, oi::PixelDepth depth) {
    oi::Image img = oi::Image::allocate(w, h, 1, depth);
    constexpr int kSub = 16;
    constexpr double kInvSub = 1.0 / static_cast<double>(kSub);
    constexpr double kInvArea = 1.0 / static_cast<double>(kSub * kSub);
    const double r2 = r * r;
    const double r_inner2 = (r - 1.5) * (r - 1.5);
    const double r_outer2 = (r + 1.5) * (r + 1.5);

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row8 = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        auto* row16 = reinterpret_cast<std::uint16_t*>(row8);
        for (int x = 0; x < w; ++x) {
            const double dx0 = static_cast<double>(x) - cx;
            const double dy0 = static_cast<double>(y) - cy;
            const double d2 = dx0 * dx0 + dy0 * dy0;
            double frac = 0.0;
            if (d2 <= r_inner2) {
                frac = 1.0;
            } else if (d2 >= r_outer2) {
                frac = 0.0;
            } else {
                int inside = 0;
                for (int sy = 0; sy < kSub; ++sy) {
                    const double py = static_cast<double>(y) - 0.5 + (sy + 0.5) * kInvSub - cy;
                    const double py2 = py * py;
                    for (int sx = 0; sx < kSub; ++sx) {
                        const double px = static_cast<double>(x) - 0.5 + (sx + 0.5) * kInvSub - cx;
                        if (px * px + py2 <= r2) ++inside;
                    }
                }
                frac = static_cast<double>(inside) * kInvArea;
            }
            const double val = bg + frac * (fg - bg);
            if (depth == oi::PixelDepth::kU8) {
                row8[x] = static_cast<std::uint8_t>(std::lround(val));
            } else {
                row16[x] = static_cast<std::uint16_t>(std::lround(val));
            }
        }
    }
    return img;
}

// 16×16 超采样合成斜向亮条（U8）：中心 (cx, cy)，宽方向沿搜索角 theta_deg，亮条宽 bar_width。
oi::Image renderBarSupersampled(int w, int h, double cx, double cy, double theta_deg,
                                double bar_width, double fg, double bg) {
    oi::Image img = oi::Image::allocate(w, h, 1, oi::PixelDepth::kU8);
    const double rad = theta_deg * kPi / 180.0;
    const double dx = std::cos(rad);
    const double dy = -std::sin(rad);
    const double half_w = 0.5 * bar_width;
    constexpr int kSub = 16;
    constexpr double kInvSub = 1.0 / static_cast<double>(kSub);
    constexpr double kInvArea = 1.0 / static_cast<double>(kSub * kSub);

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        for (int x = 0; x < w; ++x) {
            const double s_center =
                (static_cast<double>(x) - cx) * dx + (static_cast<double>(y) - cy) * dy;
            double frac = 0.0;
            if (std::fabs(s_center) <= half_w - 1.5) {
                frac = 1.0;
            } else if (std::fabs(s_center) >= half_w + 1.5) {
                frac = 0.0;
            } else {
                int inside = 0;
                for (int sy = 0; sy < kSub; ++sy) {
                    const double py = static_cast<double>(y) - 0.5 + (sy + 0.5) * kInvSub - cy;
                    for (int sx = 0; sx < kSub; ++sx) {
                        const double px = static_cast<double>(x) - 0.5 + (sx + 0.5) * kInvSub - cx;
                        if (std::fabs(px * dx + py * dy) <= half_w) ++inside;
                    }
                }
                frac = static_cast<double>(inside) * kInvArea;
            }
            row[x] = static_cast<std::uint8_t>(std::lround(bg + frac * (fg - bg)));
        }
    }
    return img;
}

// 1. 圆弧采样在合成圆上测半径无曲率偏差，对比矩形采样偏小约 W² / (24R)。
void testArcVsRectCircleBias() {
    const double cx = 180.37;
    const double cy = 160.62;
    const double r_true = 60.4;
    const double r_nom = 60.0;
    const double length = 30.0;
    const double width = 10.0;
    const double expected_rect_shrink = (width * width) / (24.0 * r_true);  // ≈ 0.0690 px

    const oi::Image img_u8 =
        renderCircleSupersampled(360, 320, cx, cy, r_true, 220.0, 40.0, oi::PixelDepth::kU8);
    const oi::Image img_u16 =
        renderCircleSupersampled(360, 320, cx, cy, r_true, 50000.0, 5000.0, oi::PixelDepth::kU16);

    oi::edge::EdgeExtractor ext;
    CHECK(ext.configure(1.5, 20.0));
    ext.reserve(30, 16, /*reserve_arc_maps=*/true);

    constexpr int kNumCalipers = 24;
    double sum_arc_out = 0.0;
    double sum_arc_in = 0.0;
    double sum_rect_out = 0.0;

    for (int k = 0; k < kNumCalipers; ++k) {
        const double phi_deg = (static_cast<double>(k) + 0.5) * (360.0 / kNumCalipers);
        const double phi = phi_deg * kPi / 180.0;

        // 圆弧向外（亮盘 -> 暗背景，light_to_dark）
        oi::edge::ArcSpec arc_out{cx, cy, r_nom, phi_deg, length, width, true};
        CHECK(ext.extractArc(img_u8, arc_out));
        const oi::edge::EdgeCandidate* e_out =
            ext.selectEdge(oi::edge::Polarity::kLightToDark, oi::edge::Select::kFirst);
        CHECK(e_out != nullptr);
        if (e_out) sum_arc_out += r_nom + e_out->pos;

        // 圆弧向内（暗背景 -> 亮盘，dark_to_light）
        oi::edge::ArcSpec arc_in{cx, cy, r_nom, phi_deg, length, width, false};
        CHECK(ext.extractArc(img_u8, arc_in));
        const oi::edge::EdgeCandidate* e_in =
            ext.selectEdge(oi::edge::Polarity::kDarkToLight, oi::edge::Select::kFirst);
        CHECK(e_in != nullptr);
        if (e_in) sum_arc_in += r_nom - e_in->pos;

        // 矩形采样放在同一圆周点、沿径向向外搜索，用于对比曲率收缩偏差。
        oi::edge::RectSpec rect_out{
            cx + r_nom * std::cos(phi), cy - r_nom * std::sin(phi), phi_deg, length, width,
        };
        CHECK(ext.extractRect(img_u8, rect_out));
        const oi::edge::EdgeCandidate* e_rect =
            ext.selectEdge(oi::edge::Polarity::kLightToDark, oi::edge::Select::kFirst);
        CHECK(e_rect != nullptr);
        if (e_rect) sum_rect_out += r_nom + e_rect->pos;
    }

    const double mean_arc_out = sum_arc_out / kNumCalipers;
    const double mean_arc_in = sum_arc_in / kNumCalipers;
    const double mean_rect_out = sum_rect_out / kNumCalipers;
    const double bias_arc_out = mean_arc_out - r_true;
    const double bias_arc_in = mean_arc_in - r_true;
    const double shrink_rect = r_true - mean_rect_out;

    std::cout << "circle W=10 R=60.4 (U8, 24 calipers): arc_out_bias=" << bias_arc_out
              << " px, arc_in_bias=" << bias_arc_in << " px, rect_shrink=" << shrink_rect
              << " px (theory W^2/(24R)=" << expected_rect_shrink << " px)\n";

    CHECK(std::fabs(bias_arc_out) < 0.01);
    CHECK(std::fabs(bias_arc_in) < 0.01);
    CHECK(std::fabs(shrink_rect - expected_rect_shrink) < 0.015);
    CHECK(shrink_rect > 0.05);

    // U16 图像、更大宽度 W = 16（理论矩形收缩 ≈ 0.177 px）：圆弧采样依然偏差 < 0.01 px。
    CHECK(ext.configure(1.5, 200.0));
    double sum_arc_u16 = 0.0;
    double sum_rect_u16 = 0.0;
    const double wide = 16.0;
    const double expected_wide_shrink = (wide * wide) / (24.0 * r_true);
    for (int k = 0; k < kNumCalipers; ++k) {
        const double phi_deg = (static_cast<double>(k) + 0.5) * (360.0 / kNumCalipers);
        const double phi = phi_deg * kPi / 180.0;
        CHECK(ext.extractArc(img_u16, {cx, cy, r_nom, phi_deg, length, wide, true}));
        const oi::edge::EdgeCandidate* ea =
            ext.selectEdge(oi::edge::Polarity::kLightToDark, oi::edge::Select::kStrongest);
        CHECK(ea != nullptr);
        if (ea) sum_arc_u16 += r_nom + ea->pos;

        CHECK(ext.extractRect(img_u16, {cx + r_nom * std::cos(phi), cy - r_nom * std::sin(phi),
                                        phi_deg, length, wide}));
        const oi::edge::EdgeCandidate* er =
            ext.selectEdge(oi::edge::Polarity::kLightToDark, oi::edge::Select::kStrongest);
        CHECK(er != nullptr);
        if (er) sum_rect_u16 += r_nom + er->pos;
    }
    const double bias_arc_u16 = sum_arc_u16 / kNumCalipers - r_true;
    const double shrink_rect_u16 = r_true - sum_rect_u16 / kNumCalipers;
    std::cout << "circle W=16 R=60.4 (U16, 24 calipers): arc_out_bias=" << bias_arc_u16
              << " px, rect_shrink=" << shrink_rect_u16
              << " px (theory W^2/(24R)=" << expected_wide_shrink << " px)\n";
    CHECK(std::fabs(bias_arc_u16) < 0.01);
    CHECK(std::fabs(shrink_rect_u16 - expected_wide_shrink) < 0.02);
}

// 2. 矩形采样与 measure.caliper 插件的结果逐位一致。
void testRectMatchesCaliperPlugin() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load = loader.load(OI_CALIPER_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load caliper plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return;

    const double cx = 120.3;
    const double cy = 110.7;
    const double bar_width = 32.6;
    const std::vector<double> angles = {0.0, 13.0, 30.0, 45.0, 135.0};

    oi::edge::EdgeExtractor ext;
    CHECK(ext.configure(1.5, 20.0));
    ext.reserve(100, 12);

    for (double theta : angles) {
        const oi::Image img =
            renderBarSupersampled(240, 220, cx, cy, theta, bar_width, 210.0, 30.0);
        const double caliper_cx = cx - 3.2;
        const double caliper_cy = cy + 1.4;

        CHECK(ext.extractRect(img, {caliper_cx, caliper_cy, theta, 100.0, 12.0}));

        // 单边模式：比对 first / last / strongest 与 dark_to_light / light_to_dark / any。
        struct EdgeCase {
            const char* pol_str;
            oi::edge::Polarity pol;
            const char* sel_str;
            oi::edge::Select sel;
        };
        const std::vector<EdgeCase> cases = {
            {"any", oi::edge::Polarity::kAny, "first", oi::edge::Select::kFirst},
            {"any", oi::edge::Polarity::kAny, "last", oi::edge::Select::kLast},
            {"dark_to_light", oi::edge::Polarity::kDarkToLight, "strongest",
             oi::edge::Select::kStrongest},
            {"light_to_dark", oi::edge::Polarity::kLightToDark, "first", oi::edge::Select::kFirst},
        };

        for (const EdgeCase& c : cases) {
            std::unique_ptr<oi::IOperator> op = reg.create("measure.caliper");
            CHECK(op != nullptr);
            if (!op) return;
            const oi::Params params = {
                {"center_x", caliper_cx},
                {"center_y", caliper_cy},
                {"angle_deg", theta},
                {"length", 100.0},
                {"width", 12.0},
                {"polarity", std::string(c.pol_str)},
                {"mode", std::string("edge")},
                {"select", std::string(c.sel_str)},
                {"sigma", 1.5},
                {"min_contrast", 20.0},
            };
            CHECK(op->init(params).ok());
            oi::Context ctx;
            ctx.set("in.image", img);
            CHECK(op->run(ctx, {"in.image"}, {"out.m", "out.e"}).ok());
            const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.m");
            CHECK(meas != nullptr && meas->size() == 1);
            const oi::edge::EdgeCandidate* e = ext.selectEdge(c.pol, c.sel);
            CHECK(e != nullptr);
            if (meas != nullptr && meas->size() == 1 && e != nullptr) {
                CHECK((*meas)[0].value == e->pos);
            }
        }

        // pair 模式：比对边对宽度。
        std::unique_ptr<oi::IOperator> op = reg.create("measure.caliper");
        CHECK(op != nullptr);
        if (!op) return;
        CHECK(op->init({
                           {"center_x", caliper_cx},
                           {"center_y", caliper_cy},
                           {"angle_deg", theta},
                           {"length", 100.0},
                           {"width", 12.0},
                           {"polarity", std::string("dark_to_light")},
                           {"mode", std::string("pair")},
                           {"select", std::string("strongest")},
                           {"sigma", 1.5},
                           {"min_contrast", 20.0},
                       })
                  .ok());
        oi::Context ctx;
        ctx.set("in.image", img);
        CHECK(op->run(ctx, {"in.image"}, {"out.m", "out.e"}).ok());
        const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.m");
        oi::edge::EdgePair pair;
        CHECK(
            ext.selectPair(oi::edge::Polarity::kDarkToLight, oi::edge::Select::kStrongest, &pair));
        CHECK(meas != nullptr && meas->size() == 1);
        if (meas != nullptr && meas->size() == 1) {
            CHECK((*meas)[0].value == (pair.second.pos - pair.first.pos));
        }
    }
}

// 3. 参数校验、越界与异常输入检查（失败时清空旧候选，避免读到脏数据）。
void testValidationAndBounds() {
    oi::edge::EdgeExtractor ext;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(!ext.configure(0.1, 20.0));
    CHECK(!ext.configure(25.0, 20.0));
    CHECK(!ext.configure(nan, 20.0));
    CHECK(!ext.configure(1.5, 0.5));
    CHECK(!ext.configure(1.5, 70000.0));
    CHECK(ext.configure(1.5, 20.0));

    // 先在有效图上提取出边缘，确认后续失败调用会清空 edges()。
    const oi::Image bar = renderBarSupersampled(120, 120, 60.0, 60.0, 0.0, 20.0, 200.0, 40.0);
    CHECK(ext.extractRect(bar, {60.0, 60.0, 0.0, 80.0, 10.0}));
    CHECK(ext.edges().size() == 2);

    // 越界矩形 -> 返回 false 且 edges() 清空。
    CHECK(!ext.extractRect(bar, {10.0, 60.0, 0.0, 80.0, 10.0}));
    CHECK(ext.edges().empty());

    // 越界圆弧 -> 返回 false 且 edges() 清空。
    CHECK(ext.extractRect(bar, {60.0, 60.0, 0.0, 80.0, 10.0}));
    CHECK(!ext.edges().empty());
    CHECK(!ext.extractArc(bar, {10.0, 60.0, 50.0, 180.0, 30.0, 10.0, true}));
    CHECK(ext.edges().empty());

    // 圆弧搜索线段穿过圆心（min(r_start, r_end) < 0）：R = 5、length = 30 返回 false 且清空候选。
    CHECK(ext.extractRect(bar, {60.0, 60.0, 0.0, 80.0, 10.0}));
    CHECK(!ext.edges().empty());
    CHECK(!ext.extractArc(bar, {60.0, 60.0, 5.0, 0.0, 30.0, 10.0, true}));
    CHECK(ext.edges().empty());
    CHECK(!ext.extractArc(bar, {60.0, 60.0, 5.0, 0.0, 30.0, 10.0, false}));
    CHECK(ext.edges().empty());
    // 边界：R = 5、length = 11 时 r_min = 0 允许，length = 12 时 r_min = -0.5 拒绝。
    CHECK(ext.extractArc(bar, {60.0, 60.0, 5.0, 0.0, 11.0, 5.0, true}));
    CHECK(!ext.extractArc(bar, {60.0, 60.0, 5.0, 0.0, 12.0, 5.0, true}));
    CHECK(ext.edges().empty());

    // 采样总像素超过 kMaxSamplePixels（4096²）时返回 false 且清空候选。
    CHECK(ext.extractRect(bar, {60.0, 60.0, 0.0, 80.0, 10.0}));
    CHECK(!ext.edges().empty());
    CHECK(!ext.extractRect(bar, {60.0, 60.0, 0.0, 4097.0, 4096.0}));
    CHECK(ext.edges().empty());
    CHECK(!ext.extractArc(bar, {60.0, 60.0, 60000.0, 0.0, 100000.0, 100000.0, true}));
    CHECK(ext.edges().empty());

    // 非法半径、非法图像类型（三通道、F32、空图）。
    CHECK(!ext.extractArc(bar, {60.0, 60.0, 0.0, 0.0, 20.0, 10.0, true}));
    CHECK(!ext.extractArc(bar, {60.0, 60.0, -10.0, 0.0, 20.0, 10.0, true}));
    CHECK(!ext.extractRect(oi::Image{}, {60.0, 60.0, 0.0, 20.0, 10.0}));
    const oi::Image rgb = oi::Image::allocate(64, 64, 3, oi::PixelDepth::kU8);
    CHECK(!ext.extractRect(rgb, {32.0, 32.0, 0.0, 20.0, 10.0}));
    const oi::Image f32 = oi::Image::allocate(64, 64, 1, oi::PixelDepth::kF32);
    CHECK(!ext.extractArc(f32, {32.0, 32.0, 15.0, 0.0, 10.0, 5.0, true}));
}

}  // namespace

int main() {
    testArcVsRectCircleBias();
    testRectMatchesCaliperPlugin();
    testValidationAndBounds();

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
