// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// measure_fit 插件的单元测试（覆盖找线与找圆四个算子，对应任务单 011 第 6 条的精度、
// 噪声、离群点、夹具、毫米模式、参数错误和 Flow 测试）。
// 传入 --bench 时额外输出 20 把 30x10 找线与 24 把 30x10 找圆的耗时统计。退出码 = 失败的检查数。

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "oi/calibration.h"
#include "oi/flow.h"
#include "oi/geom_fit.h"
#include "oi/plugin_loader.h"

namespace fs = std::filesystem;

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

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

double wrapAngleDiffDeg(double a, double b) {
    double d = std::fmod(a - b, 360.0);
    if (d <= -180.0) d += 360.0;
    if (d > 180.0) d -= 360.0;
    return d;
}

// 计算半平面 nx*(x - px) + ny*(y - py) >= 0 与像素方格 [ix-0.5, ix+0.5] x [iy-0.5, iy+0.5]
// 的精确交集面积（Sutherland-Hodgman 多边形裁剪）。
double halfPlanePixelArea(int ix, int iy, double px, double py, double nx, double ny) {
    const double cx = static_cast<double>(ix);
    const double cy = static_cast<double>(iy);
    const double sd_center = (cx - px) * nx + (cy - py) * ny;
    if (sd_center >= 0.75) return 1.0;
    if (sd_center <= -0.75) return 0.0;

    struct Vec2 {
        double x, y;
    };
    Vec2 poly[8] = {
        {cx - 0.5, cy - 0.5},
        {cx + 0.5, cy - 0.5},
        {cx + 0.5, cy + 0.5},
        {cx - 0.5, cy + 0.5},
    };
    int n = 4;
    Vec2 out[8];
    int out_n = 0;

    auto eval = [&](const Vec2& v) { return (v.x - px) * nx + (v.y - py) * ny; };
    for (int i = 0; i < n; ++i) {
        const Vec2& a = poly[i];
        const Vec2& b = poly[(i + 1) % n];
        const double da = eval(a);
        const double db = eval(b);
        const bool in_a = da >= 0.0;
        const bool in_b = db >= 0.0;
        if (in_a) out[out_n++] = a;
        if (in_a != in_b) {
            const double t = da / (da - db);
            out[out_n++] = {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
        }
    }
    if (out_n < 3) return 0.0;
    double area2 = 0.0;
    for (int i = 0; i < out_n; ++i) {
        const Vec2& a = out[i];
        const Vec2& b = out[(i + 1) % out_n];
        area2 += a.x * b.y - a.y * b.x;
    }
    return 0.5 * std::fabs(area2);
}

// 精确面积渲染台阶边图像：过 (cx, cy)，线段方向角 alpha_deg（图像上逆时针为正），
// 搜索方向 d = (sin alpha, cos alpha)（从起点望向终点，从左往右）：
// d 负侧灰度 dark，d 正侧灰度 bright（dark_to_light）。
oi::Image renderStepLineExact(int w, int h, double cx, double cy, double alpha_deg, double dark,
                              double bright, oi::PixelDepth depth = oi::PixelDepth::kU8) {
    oi::Image img = oi::Image::allocate(w, h, 1, depth);
    const double rad = alpha_deg * kPi / 180.0;
    const double nx = std::sin(rad);
    const double ny = std::cos(rad);

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row8 = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        auto* row16 = reinterpret_cast<std::uint16_t*>(row8);
        for (int x = 0; x < w; ++x) {
            const double area = halfPlanePixelArea(x, y, cx, cy, nx, ny);
            const double val = dark + area * (bright - dark);
            if (depth == oi::PixelDepth::kU8) {
                row8[x] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0L, 255L));
            } else {
                row16[x] = static_cast<std::uint16_t>(std::clamp(std::lround(val), 0L, 65535L));
            }
        }
    }
    return img;
}

// 16x16 超采样合成亮盘（圆内灰度 fg，圆外灰度 bg）。
oi::Image renderCircleSupersampled(int w, int h, double cx, double cy, double r, double fg,
                                   double bg, oi::PixelDepth depth = oi::PixelDepth::kU8) {
    oi::Image img = oi::Image::allocate(w, h, 1, depth);
    constexpr int kSub = 16;
    constexpr double kInvSub = 1.0 / static_cast<double>(kSub);
    constexpr double kInvArea = 1.0 / static_cast<double>(kSub * kSub);
    const double r2 = r * r;
    const double r_in2 = (r - 1.5) * (r - 1.5);
    const double r_out2 = (r + 1.5) * (r + 1.5);

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row8 = img.data.get() + static_cast<std::size_t>(y) * img.stride;
        auto* row16 = reinterpret_cast<std::uint16_t*>(row8);
        for (int x = 0; x < w; ++x) {
            const double dx0 = static_cast<double>(x) - cx;
            const double dy0 = static_cast<double>(y) - cy;
            const double d2 = dx0 * dx0 + dy0 * dy0;
            double frac = 0.0;
            if (d2 <= r_in2) {
                frac = 1.0;
            } else if (d2 >= r_out2) {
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
                row8[x] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0L, 255L));
            } else {
                row16[x] = static_cast<std::uint16_t>(std::clamp(std::lround(val), 0L, 65535L));
            }
        }
    }
    return img;
}

// 绕 x、y、z 轴依次旋转（度），返回按行存放的 R = Rz·Ry·Rx。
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

// 正对测量平面的相机：距离 500 mm，焦距 1000 像素（0.5 mm/像素），主点 (200, 200)。
oi::CameraCalibration straightDownCalib(int w, int h) {
    oi::CameraCalibration c;
    c.camera_id = "cam1";
    c.image_width = w;
    c.image_height = h;
    c.fx = 1000.0;
    c.fy = 1000.0;
    c.cx = 200.0;
    c.cy = 200.0;
    c.rotation = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    c.translation = {0.0, 0.0, 500.0};
    return c;
}

// 倾斜且带畸变的相机标定。
oi::CameraCalibration tiltedCalib(int w, int h) {
    oi::CameraCalibration c;
    c.camera_id = "cam_tilted";
    c.image_width = w;
    c.image_height = h;
    c.fx = 900.0;
    c.fy = 898.0;
    c.cx = 205.0;
    c.cy = 195.0;
    c.distortion = {-0.08, 0.09, 0.0004, -0.0003, -0.02};
    c.rotation = rotationXYZ(18.0, -12.0, 15.0);
    c.translation = {-15.0, 10.0, 380.0};
    return c;
}

// 绕 x 轴倾斜 70° 的陡峭标定：画面下半部分视线与平面无交点。
oi::CameraCalibration steepCalib(int w, int h) {
    oi::CameraCalibration c = straightDownCalib(w, h);
    c.camera_id.clear();
    c.fx = 400.0;
    c.fy = 400.0;
    c.cx = 200.0;
    c.cy = 200.0;
    c.rotation = rotationXYZ(70.0, 0.0, 0.0);
    c.translation = {0.0, 0.0, 300.0};
    return c;
}

std::string writeCalibration(const fs::path& dir, const std::string& name,
                             const oi::CameraCalibration& calib) {
    const fs::path path = dir / fs::u8path(name);
    std::ofstream(path, std::ios::binary) << oi::calibrationToJson(calib);
    return path.u8string();
}

struct LineRunResult {
    oi::Status status;
    std::vector<oi::Line2D> lines;
    std::vector<oi::Measurement> measurements;
    std::vector<oi::Pose2D> edges;
    std::vector<oi::Pose2D> outliers;
};

LineRunResult runFindLine(const oi::Registry& reg, const oi::Params& params, const oi::Image& img,
                          bool fixtured = false, const std::vector<oi::Pose2D>* poses = nullptr) {
    LineRunResult r;
    const std::string op_name = fixtured ? "measure.find_line_fixtured" : "measure.find_line";
    std::unique_ptr<oi::IOperator> op = reg.create(op_name);
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, op_name + " not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;

    oi::Context ctx;
    ctx.set("in.image", img);
    std::vector<std::string> in_keys = {"in.image"};
    if (fixtured) {
        if (poses != nullptr) ctx.set("in.poses", *poses);
        in_keys.push_back("in.poses");
    }
    const std::vector<std::string> out_keys = {"out.lines", "out.meas", "out.edges",
                                               "out.outliers"};
    r.status = op->run(ctx, in_keys, out_keys);
    if (!r.status.ok()) return r;

    const auto* lines = ctx.get<std::vector<oi::Line2D>>("out.lines");
    const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.meas");
    const auto* edges = ctx.get<std::vector<oi::Pose2D>>("out.edges");
    const auto* outliers = ctx.get<std::vector<oi::Pose2D>>("out.outliers");
    if (!lines || !meas || !edges || !outliers) {
        r.status = {oi::StatusCode::kInternal, "missing output port"};
        return r;
    }
    r.lines = *lines;
    r.measurements = *meas;
    r.edges = *edges;
    r.outliers = *outliers;
    return r;
}

struct CircleRunResult {
    oi::Status status;
    std::vector<oi::Circle2D> circles;
    std::vector<oi::Measurement> measurements;
    std::vector<oi::Pose2D> edges;
    std::vector<oi::Pose2D> outliers;
};

CircleRunResult runFindCircle(const oi::Registry& reg, const oi::Params& params,
                              const oi::Image& img, bool fixtured = false,
                              const std::vector<oi::Pose2D>* poses = nullptr) {
    CircleRunResult r;
    const std::string op_name = fixtured ? "measure.find_circle_fixtured" : "measure.find_circle";
    std::unique_ptr<oi::IOperator> op = reg.create(op_name);
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, op_name + " not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;

    oi::Context ctx;
    ctx.set("in.image", img);
    std::vector<std::string> in_keys = {"in.image"};
    if (fixtured) {
        if (poses != nullptr) ctx.set("in.poses", *poses);
        in_keys.push_back("in.poses");
    }
    const std::vector<std::string> out_keys = {"out.circles", "out.meas", "out.edges",
                                               "out.outliers"};
    r.status = op->run(ctx, in_keys, out_keys);
    if (!r.status.ok()) return r;

    const auto* circles = ctx.get<std::vector<oi::Circle2D>>("out.circles");
    const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.meas");
    const auto* edges = ctx.get<std::vector<oi::Pose2D>>("out.edges");
    const auto* outliers = ctx.get<std::vector<oi::Pose2D>>("out.outliers");
    if (!circles || !meas || !edges || !outliers) {
        r.status = {oi::StatusCode::kInternal, "missing output port"};
        return r;
    }
    r.circles = *circles;
    r.measurements = *meas;
    r.edges = *edges;
    r.outliers = *outliers;
    return r;
}

// 1. 找线：0、13、30、45、77、135、200 度的台阶边（精确面积渲染，带亚像素偏移），
// 线段长 200、20 把卡尺：中点位置误差 < 0.05 px，角度误差 < 0.02°；交换起点终点后角度差 180°。
void testLineAnglesAndSwap(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double seg_len = 200.0;
    const std::vector<double> angles = {0.0, 13.0, 30.0, 45.0, 77.0, 135.0, 200.0};

    double worst_pos = 0.0;
    double worst_ang = 0.0;

    for (double alpha : angles) {
        const oi::Image img = renderStepLineExact(400, 400, cx, cy, alpha, 40.0, 200.0);
        const double rad = alpha * kPi / 180.0;
        const double ux = std::cos(rad);
        const double uy = -std::sin(rad);
        const double nx = std::sin(rad);
        const double ny = std::cos(rad);

        // 搜索线段故意相对真边偏置 2.3 px，验证能准确找回真边。
        const double offset = 2.3;
        const double sx = cx + offset * nx - 0.5 * seg_len * ux;
        const double sy = cy + offset * ny - 0.5 * seg_len * uy;
        const double ex = cx + offset * nx + 0.5 * seg_len * ux;
        const double ey = cy + offset * ny + 0.5 * seg_len * uy;

        const oi::Params params = {
            {"start_x", sx},
            {"start_y", sy},
            {"end_x", ex},
            {"end_y", ey},
            {"num_calipers", std::int64_t{20}},
            {"search_length", 30.0},
            {"projection_length", 10.0},
            {"polarity", std::string("dark_to_light")},
        };
        const LineRunResult r = runFindLine(reg, params, img);
        CHECK(r.status.ok());
        CHECK(r.lines.size() == 1);
        CHECK(r.measurements.size() == 1);
        CHECK(r.edges.size() == 20 && r.outliers.empty());
        if (r.lines.size() == 1 && r.measurements.size() == 1) {
            const oi::Line2D& line = r.lines[0];
            const double mid_x = 0.5 * (line.p1_px.x + line.p2_px.x);
            const double mid_y = 0.5 * (line.p1_px.y + line.p2_px.y);
            const double pos_err = std::fabs((mid_x - cx) * nx + (mid_y - cy) * ny);
            const double ang_err = std::fabs(wrapAngleDiffDeg(r.measurements[0].value, alpha));
            worst_pos = std::max(worst_pos, pos_err);
            worst_ang = std::max(worst_ang, ang_err);
            CHECK(pos_err < 0.05);
            CHECK(ang_err < 0.02);
            CHECK(r.measurements[0].unit == "deg");
            CHECK(r.measurements[0].verdict == oi::Verdict::kUnknown);
            CHECK(std::fabs(line.score - 1.0) < 1e-12);

            // 交换起点和终点（polarity 改 light_to_dark 或 any）：角度应相差 180°。
            oi::Params swapped = params;
            swapped["start_x"] = ex;
            swapped["start_y"] = ey;
            swapped["end_x"] = sx;
            swapped["end_y"] = sy;
            swapped["polarity"] = std::string("any");
            const LineRunResult rs = runFindLine(reg, swapped, img);
            CHECK(rs.status.ok() && rs.lines.size() == 1 && rs.measurements.size() == 1);
            if (rs.measurements.size() == 1) {
                const double diff = std::fabs(
                    wrapAngleDiffDeg(rs.measurements[0].value - r.measurements[0].value, 180.0));
                CHECK(diff < 0.02);
            }
        }
    }
    std::cout << "find_line 7 angles (20 calipers): worst_pos=" << worst_pos
              << " px, worst_angle=" << worst_ang << " deg\n";
}

// 3. 噪声（8 位图、对比度 160、σ = 3，固定种子重复 100 次）：位置和角度标准差均 < 0.02。
void testLineNoise(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double alpha = 23.0;
    const double seg_len = 200.0;
    const oi::Image clean = renderStepLineExact(400, 400, cx, cy, alpha, 40.0, 200.0);

    const double rad = alpha * kPi / 180.0;
    const double ux = std::cos(rad);
    const double uy = -std::sin(rad);
    const double nx = std::sin(rad);
    const double ny = std::cos(rad);

    std::unique_ptr<oi::IOperator> op = reg.create("measure.find_line");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({
                       {"start_x", cx - 0.5 * seg_len * ux},
                       {"start_y", cy - 0.5 * seg_len * uy},
                       {"end_x", cx + 0.5 * seg_len * ux},
                       {"end_y", cy + 0.5 * seg_len * uy},
                       {"num_calipers", std::int64_t{20}},
                       {"search_length", 30.0},
                       {"projection_length", 10.0},
                       {"polarity", std::string("dark_to_light")},
                   })
              .ok());

    std::mt19937 rng(20261208);
    std::normal_distribution<double> dist(0.0, 3.0);
    constexpr int kTrials = 100;
    std::vector<double> pos_vals;
    std::vector<double> ang_vals;
    pos_vals.reserve(kTrials);
    ang_vals.reserve(kTrials);

    oi::Image noisy = oi::Image::allocate(clean.width, clean.height, 1, oi::PixelDepth::kU8);
    for (int t = 0; t < kTrials; ++t) {
        for (int y = 0; y < clean.height; ++y) {
            const std::uint8_t* src = clean.data.get() + static_cast<std::size_t>(y) * clean.stride;
            std::uint8_t* dst = noisy.data.get() + static_cast<std::size_t>(y) * noisy.stride;
            for (int x = 0; x < clean.width; ++x) {
                const long v = std::lround(static_cast<double>(src[x]) + dist(rng));
                dst[x] = static_cast<std::uint8_t>(std::clamp(v, 0L, 255L));
            }
        }
        oi::Context ctx;
        ctx.set("in.image", noisy);
        CHECK(op->run(ctx, {"in.image"}, {"out.l", "out.m", "out.e", "out.o"}).ok());
        const auto* lines = ctx.get<std::vector<oi::Line2D>>("out.l");
        const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.m");
        CHECK(lines != nullptr && lines->size() == 1 && meas != nullptr && meas->size() == 1);
        if (lines && lines->size() == 1 && meas && meas->size() == 1) {
            const double mid_x = 0.5 * ((*lines)[0].p1_px.x + (*lines)[0].p2_px.x);
            const double mid_y = 0.5 * ((*lines)[0].p1_px.y + (*lines)[0].p2_px.y);
            pos_vals.push_back((mid_x - cx) * nx + (mid_y - cy) * ny);
            ang_vals.push_back(wrapAngleDiffDeg((*meas)[0].value, alpha));
        }
    }

    auto stddev = [](const std::vector<double>& v) {
        if (v.size() < 2) return 999.0;
        double mean = 0.0;
        for (double x : v) mean += x;
        mean /= static_cast<double>(v.size());
        double var = 0.0;
        for (double x : v) var += (x - mean) * (x - mean);
        return std::sqrt(var / static_cast<double>(v.size() - 1));
    };

    const double sd_pos = stddev(pos_vals);
    const double sd_ang = stddev(ang_vals);
    std::cout << "find_line noise (sigma=3, N=100): std_pos=" << sd_pos
              << " px, std_angle=" << sd_ang << " deg\n";
    CHECK(sd_pos < 0.02);
    CHECK(sd_ang < 0.02);
}

// 4. 离群点：30%（6/20）的卡尺上放干扰亮斑导致选错边，结果仍满足精度指标且 outliers 正好是这 6
// 个点。
void testLineOutliers(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double alpha = 13.0;
    const double seg_len = 200.0;
    oi::Image img = renderStepLineExact(400, 400, cx, cy, alpha, 40.0, 200.0);

    const double rad = alpha * kPi / 180.0;
    const double ux = std::cos(rad);
    const double uy = -std::sin(rad);
    const double nx = std::sin(rad);
    const double ny = std::cos(rad);

    const double sx = cx - 0.5 * seg_len * ux;
    const double sy = cy - 0.5 * seg_len * uy;
    const double ex = cx + 0.5 * seg_len * ux;
    const double ey = cy + 0.5 * seg_len * uy;

    // 在 6 把卡尺（30%）搜索起点一侧（沿 d 偏移 -8 px）涂亮斑，让 select=first 命中假边。
    const std::vector<int> bad_calipers = {1, 4, 7, 11, 14, 17};
    for (int k : bad_calipers) {
        const double frac = (static_cast<double>(k) + 0.5) / 20.0;
        const double bx = sx + frac * (ex - sx) - 8.5 * nx;
        const double by = sy + frac * (ey - sy) - 8.5 * ny;
        for (int y = std::max(0, static_cast<int>(by) - 10);
             y <= std::min(img.height - 1, static_cast<int>(by) + 10); ++y) {
            std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
            for (int x = std::max(0, static_cast<int>(bx) - 10);
                 x <= std::min(img.width - 1, static_cast<int>(bx) + 10); ++x) {
                const double ds =
                    (static_cast<double>(x) - bx) * nx + (static_cast<double>(y) - by) * ny;
                const double dt =
                    (static_cast<double>(x) - bx) * ux + (static_cast<double>(y) - by) * uy;
                if (std::fabs(ds) <= 2.5 && std::fabs(dt) <= 4.5) {
                    row[x] = 220;
                }
            }
        }
    }

    const LineRunResult r = runFindLine(reg,
                                        {
                                            {"start_x", sx},
                                            {"start_y", sy},
                                            {"end_x", ex},
                                            {"end_y", ey},
                                            {"num_calipers", std::int64_t{20}},
                                            {"search_length", 30.0},
                                            {"projection_length", 10.0},
                                            {"polarity", std::string("dark_to_light")},
                                            {"select", std::string("first")},
                                            {"outlier_px", 1.0},
                                        },
                                        img);
    CHECK(r.status.ok() && r.lines.size() == 1 && r.measurements.size() == 1);
    CHECK(r.edges.size() == 14);
    CHECK(r.outliers.size() == 6);
    if (r.lines.size() == 1 && r.measurements.size() == 1) {
        const double mid_x = 0.5 * (r.lines[0].p1_px.x + r.lines[0].p2_px.x);
        const double mid_y = 0.5 * (r.lines[0].p1_px.y + r.lines[0].p2_px.y);
        const double pos_err = std::fabs((mid_x - cx) * nx + (mid_y - cy) * ny);
        const double ang_err = std::fabs(wrapAngleDiffDeg(r.measurements[0].value, alpha));
        CHECK(pos_err < 0.05);
        CHECK(ang_err < 0.02);
        CHECK(std::fabs(r.lines[0].score - 14.0 / 20.0) < 1e-12);
    }
    // 确认所有离群点都显著偏离真边、所有内点都在真边上。
    for (const oi::Pose2D& p : r.outliers) {
        const double d = std::fabs((p.x_px - cx) * nx + (p.y_px - cy) * ny);
        CHECK(d > 5.0);
    }
    for (const oi::Pose2D& p : r.edges) {
        const double d = std::fabs((p.x_px - cx) * nx + (p.y_px - cy) * ny);
        CHECK(d < 0.2);
    }
}

// 5. 带 _fixtured 的找线：位姿 (200.4, 150.7, 25°)，scale = 1.0 和 1.2 与手工换算一致；越界返回
// NaN/FAIL。
void testLineFixtured(const oi::Registry& reg) {
    const double pose_x = 200.4;
    const double pose_y = 150.7;
    const double pose_ang = 25.0;
    const double pose_rad = pose_ang * kPi / 180.0;
    const double cos_p = std::cos(pose_rad);
    const double sin_p = std::sin(pose_rad);

    // 夹具坐标系下的线段：(-80, 12) -> (80, 12)（沿夹具 x 轴）。
    const double local_sx = -80.0, local_sy = 12.0;
    const double local_ex = 80.0, local_ey = 12.0;

    for (double scale : {1.0, 1.2}) {
        const double sx = pose_x + scale * (cos_p * local_sx + sin_p * local_sy);
        const double sy = pose_y + scale * (-sin_p * local_sx + cos_p * local_sy);
        const double ex = pose_x + scale * (cos_p * local_ex + sin_p * local_ey);
        const double ey = pose_y + scale * (-sin_p * local_ex + cos_p * local_ey);
        const double mid_x = 0.5 * (sx + ex);
        const double mid_y = 0.5 * (sy + ey);

        const oi::Image img = renderStepLineExact(440, 360, mid_x, mid_y, pose_ang, 40.0, 200.0);

        oi::Pose2D pose;
        pose.x_px = pose_x;
        pose.y_px = pose_y;
        pose.angle_deg = pose_ang;
        pose.scale = scale;
        const std::vector<oi::Pose2D> poses = {pose};

        const LineRunResult rf = runFindLine(reg,
                                             {
                                                 {"start_x", local_sx},
                                                 {"start_y", local_sy},
                                                 {"end_x", local_ex},
                                                 {"end_y", local_ey},
                                                 {"num_calipers", std::int64_t{16}},
                                                 {"search_length", 30.0},
                                                 {"projection_length", 10.0},
                                                 {"polarity", std::string("dark_to_light")},
                                                 {"pose_index", std::int64_t{0}},
                                             },
                                             img, /*fixtured=*/true, &poses);
        const LineRunResult rd = runFindLine(reg,
                                             {
                                                 {"start_x", sx},
                                                 {"start_y", sy},
                                                 {"end_x", ex},
                                                 {"end_y", ey},
                                                 {"num_calipers", std::int64_t{16}},
                                                 {"search_length", 30.0 * scale},
                                                 {"projection_length", 10.0 * scale},
                                                 {"polarity", std::string("dark_to_light")},
                                             },
                                             img);
        CHECK(rf.status.ok() && rd.status.ok());
        CHECK(rf.lines.size() == 1 && rd.lines.size() == 1);
        if (rf.lines.size() == 1 && rd.lines.size() == 1) {
            CHECK(std::hypot(rf.lines[0].p1_px.x - rd.lines[0].p1_px.x,
                             rf.lines[0].p1_px.y - rd.lines[0].p1_px.y) < 0.001);
            CHECK(std::hypot(rf.lines[0].p2_px.x - rd.lines[0].p2_px.x,
                             rf.lines[0].p2_px.y - rd.lines[0].p2_px.y) < 0.001);
            CHECK(std::fabs(rf.measurements[0].value - rd.measurements[0].value) < 0.001);
        }

        // pose_index 超出范围 -> 返回 OK，lines 为空，NaN 且 FAIL。
        const LineRunResult roob = runFindLine(reg,
                                               {
                                                   {"start_x", local_sx},
                                                   {"start_y", local_sy},
                                                   {"end_x", local_ex},
                                                   {"end_y", local_ey},
                                                   {"pose_index", std::int64_t{3}},
                                               },
                                               img, /*fixtured=*/true, &poses);
        CHECK(roob.status.ok() && roob.lines.empty() && roob.edges.empty() &&
              roob.outliers.empty());
        CHECK(roob.measurements.size() == 1 && std::isnan(roob.measurements[0].value) &&
              roob.measurements[0].verdict == oi::Verdict::kFail);
    }
}

// 6. 毫米模式：正对相机 0.5 mm/px、倾斜带畸变对拍、部分内点无解、尺寸和相机 ID 不符报错。
void testLineMillimetreMode(const oi::Registry& reg, const fs::path& dir) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double alpha = 17.5;
    const double seg_len = 160.0;
    const double rad = alpha * kPi / 180.0;
    const double ux = std::cos(rad);
    const double uy = -std::sin(rad);
    const double sx = cx - 0.5 * seg_len * ux;
    const double sy = cy - 0.5 * seg_len * uy;
    const double ex = cx + 0.5 * seg_len * ux;
    const double ey = cy + 0.5 * seg_len * uy;

    oi::Image img = renderStepLineExact(400, 400, cx, cy, alpha, 40.0, 200.0);
    img.camera_id = "cam1";

    // (a) 正对相机 0.5 mm/px：毫米坐标 = (像素 - (200, 200)) * 0.5，rms_mm = rms_px * 0.5。
    const std::string straight_path =
        writeCalibration(dir, "正对.calib.json", straightDownCalib(400, 400));
    const oi::Params base_params = {
        {"start_x", sx},
        {"start_y", sy},
        {"end_x", ex},
        {"end_y", ey},
        {"num_calipers", std::int64_t{16}},
        {"search_length", 30.0},
        {"projection_length", 10.0},
        {"polarity", std::string("dark_to_light")},
    };
    const LineRunResult r_px = runFindLine(reg, base_params, img);
    oi::Params mm_params = base_params;
    mm_params["calibration_path"] = straight_path;
    const LineRunResult r_mm = runFindLine(reg, mm_params, img);

    CHECK(r_px.status.ok() && r_mm.status.ok());
    CHECK(r_px.lines.size() == 1 && r_mm.lines.size() == 1);
    if (r_px.lines.size() == 1 && r_mm.lines.size() == 1) {
        const oi::Line2D& lp = r_px.lines[0];
        const oi::Line2D& lm = r_mm.lines[0];
        CHECK(lm.has_physical);
        CHECK(std::fabs(lm.p1_mm.x - (lp.p1_px.x - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(lm.p1_mm.y - (lp.p1_px.y - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(lm.p2_mm.x - (lp.p2_px.x - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(lm.p2_mm.y - (lp.p2_px.y - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(lm.rms - lp.rms * 0.5) < 1e-9);
        CHECK(std::fabs(r_mm.measurements[0].value - r_px.measurements[0].value) < 1e-9);
        CHECK(r_mm.measurements[0].unit == "deg");
    }

    // (b) 倾斜带畸变：和测试里自己用 pixelToPlane + oi::geom::fitLine 算的一致（误差 < 1e-9 mm）。
    const oi::CameraCalibration tilt = tiltedCalib(400, 400);
    const std::string tilt_path = writeCalibration(dir, "倾斜.calib.json", tilt);
    img.camera_id = "cam_tilted";
    oi::Params tilt_params = base_params;
    tilt_params["calibration_path"] = tilt_path;
    const LineRunResult rt = runFindLine(reg, tilt_params, img);
    CHECK(rt.status.ok() && rt.lines.size() == 1 && rt.lines[0].has_physical);
    if (rt.lines.size() == 1 && rt.lines[0].has_physical) {
        std::vector<oi::Point2D> mm_pts;
        for (const oi::Pose2D& ep : rt.edges) {
            oi::Point2D p_mm;
            CHECK(oi::pixelToPlane(tilt, {ep.x_px, ep.y_px}, &p_mm));
            mm_pts.push_back(p_mm);
        }
        oi::geom::Line ref_line;
        double ref_rms = 0.0;
        CHECK(oi::geom::fitLine(mm_pts.data(), mm_pts.size(), &ref_line, &ref_rms));
        oi::Point2D s_mm, e_mm;
        CHECK(oi::pixelToPlane(tilt, {sx, sy}, &s_mm) && oi::pixelToPlane(tilt, {ex, ey}, &e_mm));
        auto proj = [&](const oi::Point2D& p) -> oi::Point2D {
            const double t = (p.x - ref_line.point.x) * ref_line.direction.x +
                             (p.y - ref_line.point.y) * ref_line.direction.y;
            return {ref_line.point.x + t * ref_line.direction.x,
                    ref_line.point.y + t * ref_line.direction.y};
        };
        const oi::Point2D ref_p1 = proj(s_mm);
        const oi::Point2D ref_p2 = proj(e_mm);
        const double ref_ang =
            std::atan2(-(ref_p2.y - ref_p1.y), ref_p2.x - ref_p1.x) * (180.0 / kPi);
        CHECK(std::hypot(rt.lines[0].p1_mm.x - ref_p1.x, rt.lines[0].p1_mm.y - ref_p1.y) < 1e-9);
        CHECK(std::hypot(rt.lines[0].p2_mm.x - ref_p2.x, rt.lines[0].p2_mm.y - ref_p2.y) < 1e-9);
        CHECK(std::fabs(rt.lines[0].rms - ref_rms) < 1e-9);
        CHECK(std::fabs(wrapAngleDiffDeg(rt.measurements[0].value, ref_ang)) < 1e-9);
    }

    // (c) 陡峭标定下有内点换算不了：测量值为 NaN/FAIL，几何结果只留像素字段（has_physical =
    // false）。
    const std::string steep_path = writeCalibration(dir, "陡.calib.json", steepCalib(400, 400));
    const oi::Image low_img = renderStepLineExact(400, 400, 200.0, 360.0, 0.0, 40.0, 200.0);
    const LineRunResult rs = runFindLine(reg,
                                         {
                                             {"start_x", 120.0},
                                             {"start_y", 360.0},
                                             {"end_x", 280.0},
                                             {"end_y", 360.0},
                                             {"calibration_path", steep_path},
                                         },
                                         low_img);
    CHECK(rs.status.ok() && rs.lines.size() == 1);
    if (rs.lines.size() == 1) {
        CHECK(!rs.lines[0].has_physical);
        CHECK(std::isnan(rs.measurements[0].value));
        CHECK(rs.measurements[0].verdict == oi::Verdict::kFail);
    }

    // (d) 图像尺寸与相机 ID 不符报错。
    oi::Image wrong_size = oi::Image::allocate(320, 240, 1, oi::PixelDepth::kU8);
    wrong_size.camera_id = "cam1";
    CHECK(runFindLine(reg, mm_params, wrong_size).status.code() ==
          oi::StatusCode::kInvalidArgument);
    img.camera_id = "cam_other";
    CHECK(runFindLine(reg, mm_params, img).status.code() == oi::StatusCode::kInvalidArgument);
}

// 7. 参数错误、三通道图像报错，以及内点不足时的输出检查。
void testLineErrorsAndNotFound(const oi::Registry& reg) {
    auto checkInitErr = [&reg](const std::string& op_name, const oi::Params& params,
                               const std::string& expect_sub) {
        std::unique_ptr<oi::IOperator> op = reg.create(op_name);
        CHECK(op != nullptr);
        if (!op) return;
        const oi::Status st = op->init(params);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(contains(st.message(), expect_sub));
    };

    checkInitErr("measure.find_line",
                 {{"min_points", std::int64_t{15}}, {"num_calipers", std::int64_t{10}}},
                 "min_points");
    checkInitErr("measure.find_line", {{"num_calipers", std::int64_t{2}}}, "num_calipers");
    checkInitErr("measure.find_line",
                 {{"start_x", 10.0}, {"start_y", 10.0}, {"end_x", 10.5}, {"end_y", 10.0}},
                 "start_x");
    checkInitErr("measure.find_line", {{"polarity", std::string("rising")}}, "polarity");
    checkInitErr("measure.find_line", {{"select", std::string("middle")}}, "select");
    checkInitErr("measure.find_line", {{"sigma", 0.1}}, "sigma");
    checkInitErr("measure.find_line", {{"outlier_px", 0.001}}, "outlier_px");
    checkInitErr("measure.find_line", {{"lower", 10.0}, {"upper", 5.0}}, "lower");
    checkInitErr("measure.find_line", {{"name", std::string("")}}, "name");
    checkInitErr("measure.find_line_fixtured", {{"pose_index", std::int64_t{-1}}}, "pose_index");

    // 采样总像素上限（4096²）：4096×4096 允许，4097×4096 与 100000×100000 返回 kInvalidArgument。
    {
        std::unique_ptr<oi::IOperator> op = reg.create("measure.find_line");
        CHECK(op != nullptr);
        if (op) {
            CHECK(op->init({{"search_length", 4096.0}, {"projection_length", 4096.0}}).ok());
        }
    }
    checkInitErr("measure.find_line", {{"search_length", 4097.0}, {"projection_length", 4096.0}},
                 "must not exceed");
    checkInitErr("measure.find_line",
                 {{"search_length", 100000.0}, {"projection_length", 100000.0}}, "must not exceed");

    // 三通道图像报错。
    const oi::Image rgb = oi::Image::allocate(120, 120, 3, oi::PixelDepth::kU8);
    CHECK(runFindLine(
              reg, {{"start_x", 20.0}, {"start_y", 60.0}, {"end_x", 100.0}, {"end_y", 60.0}}, rgb)
              .status.code() == oi::StatusCode::kInvalidArgument);

    // 空白图像（找不到边）：返回 OK，lines 与 edges 为空，NaN 且 FAIL。
    const oi::Image blank = oi::Image::allocate(120, 120, 1, oi::PixelDepth::kU8);
    std::memset(blank.data.get(), 100, static_cast<std::size_t>(blank.height) * blank.stride);
    const LineRunResult empty_r = runFindLine(
        reg, {{"start_x", 20.0}, {"start_y", 60.0}, {"end_x", 100.0}, {"end_y", 60.0}}, blank);
    CHECK(empty_r.status.ok() && empty_r.lines.empty() && empty_r.edges.empty() &&
          empty_r.outliers.empty());
    CHECK(empty_r.measurements.size() == 1 && std::isnan(empty_r.measurements[0].value) &&
          empty_r.measurements[0].verdict == oi::Verdict::kFail);

    // 找到点数不足 min_points：outliers 放所有找到的点，edges 和 lines 为空。
    oi::Image partial = renderStepLineExact(200, 120, 100.0, 60.0, 0.0, 40.0, 200.0);
    // 把右半边涂平，使 10 把卡尺里只有左半边 5 把找到边，再设 min_points = 8。
    for (int y = 0; y < partial.height; ++y) {
        std::uint8_t* row = partial.data.get() + static_cast<std::size_t>(y) * partial.stride;
        for (int x = 100; x < partial.width; ++x) row[x] = 100;
    }
    const LineRunResult few_r = runFindLine(reg,
                                            {
                                                {"start_x", 20.0},
                                                {"start_y", 60.0},
                                                {"end_x", 180.0},
                                                {"end_y", 60.0},
                                                {"num_calipers", std::int64_t{10}},
                                                {"min_points", std::int64_t{8}},
                                            },
                                            partial);
    CHECK(few_r.status.ok() && few_r.lines.empty() && few_r.edges.empty());
    CHECK(few_r.outliers.size() >= 3 && few_r.outliers.size() < 8);
    CHECK(few_r.measurements.size() == 1 && std::isnan(few_r.measurements[0].value) &&
          few_r.measurements[0].verdict == oi::Verdict::kFail);
}

// 8. 用 oi::Flow::fromJson 跑一个找线流程，验证端口类型与公差判定。
void testLineFlow(const oi::Registry& reg) {
    const std::string flow_json = R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "找线流程测试",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {
      "id": "top_edge",
      "op": "measure.find_line",
      "params": {
        "start_x": 60.0,
        "start_y": 100.0,
        "end_x": 260.0,
        "end_y": 100.0,
        "num_calipers": 16,
        "polarity": "dark_to_light",
        "name": "top_angle",
        "lower": -1.0,
        "upper": 1.0
      },
      "inputs": {"image": "input.image"}
    }
  ],
  "outputs": ["top_edge.lines", "top_edge.measurements", "top_edge.edges", "top_edge.outliers"]
})";

    std::unique_ptr<oi::Flow> flow;
    const oi::Status st = oi::Flow::fromJson(flow_json, reg, &flow);
    if (!st.ok()) std::cerr << "Flow::fromJson failed: " << st.message() << "\n";
    CHECK(st.ok());
    if (!st.ok()) return;

    const oi::Image img = renderStepLineExact(320, 200, 160.0, 100.4, 0.25, 40.0, 200.0);
    oi::Context ctx;
    ctx.set("input.image", img);
    oi::FlowRunReport report;
    CHECK(flow->run(ctx, &report).ok());

    const auto* lines = ctx.get<std::vector<oi::Line2D>>("top_edge.lines");
    const auto* meas = ctx.get<std::vector<oi::Measurement>>("top_edge.measurements");
    CHECK(lines != nullptr && lines->size() == 1);
    CHECK(meas != nullptr && meas->size() == 1);
    if (meas && meas->size() == 1) {
        CHECK((*meas)[0].name == "top_angle");
        CHECK(std::fabs((*meas)[0].value - 0.25) < 0.02);
        CHECK((*meas)[0].verdict == oi::Verdict::kPass);
    }
}

// 2. 找圆：圆心 (200.37, 150.62)、半径 60.4 的亮盘，24 把卡尺：
// 整圆（outward/inward，含圆心偏离 3 px）圆心 < 0.03、直径 < 0.05；
// 半圆（span_deg 180，outward/inward）圆心 < 0.05、直径 < 0.1。
void testCircleAccuracy(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 150.62;
    const double r_true = 60.4;
    const double d_true = 2.0 * r_true;
    const oi::Image img = renderCircleSupersampled(400, 320, cx, cy, r_true, 220.0, 40.0);

    auto runAndCheck = [&](const char* label, double init_cx, double init_cy, double span_deg,
                           const std::string& dir, const std::string& pol, double max_c_err,
                           double max_d_err) {
        const CircleRunResult r = runFindCircle(reg,
                                                {
                                                    {"center_x", init_cx},
                                                    {"center_y", init_cy},
                                                    {"radius", 60.0},
                                                    {"start_angle_deg", 15.0},
                                                    {"span_deg", span_deg},
                                                    {"search_direction", dir},
                                                    {"num_calipers", std::int64_t{24}},
                                                    {"search_length", 30.0},
                                                    {"projection_length", 10.0},
                                                    {"polarity", pol},
                                                },
                                                img);
        CHECK(r.status.ok() && r.circles.size() == 1 && r.measurements.size() == 1);
        CHECK(r.edges.size() == 24 && r.outliers.empty());
        if (r.circles.size() == 1 && r.measurements.size() == 1) {
            const double c_err =
                std::hypot(r.circles[0].center_px.x - cx, r.circles[0].center_px.y - cy);
            const double d_err = std::fabs(r.measurements[0].value - d_true);
            std::cout << "find_circle " << label << ": center_err=" << c_err
                      << " px, diam_err=" << d_err << " px\n";
            CHECK(c_err < max_c_err);
            CHECK(d_err < max_d_err);
            CHECK(r.measurements[0].unit == "px");
            CHECK(std::fabs(r.circles[0].score - 1.0) < 1e-12);
        }
    };

    runAndCheck("full outward", 200.0, 150.0, 360.0, "outward", "light_to_dark", 0.03, 0.05);
    runAndCheck("full inward", 200.0, 150.0, 360.0, "inward", "dark_to_light", 0.03, 0.05);
    runAndCheck("semi outward", 200.0, 150.0, 180.0, "outward", "light_to_dark", 0.05, 0.1);
    runAndCheck("semi inward", 200.0, 150.0, 180.0, "inward", "dark_to_light", 0.05, 0.1);
    // 期望圆心偏离真实圆心 3 像素（水平与斜向各一例），仍满足整圆精度指标。
    runAndCheck("offset3px outward", cx + 3.0, cy, 360.0, "outward", "light_to_dark", 0.03, 0.05);
    runAndCheck("offset3px inward", cx - 2.121, cy + 2.121, 360.0, "inward", "dark_to_light", 0.03,
                0.05);
}

// 3(圆). 噪声（8 位图、对比度 160、σ = 3，固定种子重复 100 次）：圆心和直径标准差均 < 0.02 px。
void testCircleNoise(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 150.62;
    const double r_true = 60.4;
    const oi::Image clean = renderCircleSupersampled(400, 320, cx, cy, r_true, 200.0, 40.0);

    std::unique_ptr<oi::IOperator> op = reg.create("measure.find_circle");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({
                       {"center_x", 200.0},
                       {"center_y", 150.0},
                       {"radius", 60.0},
                       {"num_calipers", std::int64_t{24}},
                       {"search_length", 30.0},
                       {"projection_length", 10.0},
                       {"polarity", std::string("light_to_dark")},
                   })
              .ok());

    std::mt19937 rng(20261209);
    std::normal_distribution<double> dist(0.0, 3.0);
    constexpr int kTrials = 100;
    std::vector<double> xs, ys, ds;
    xs.reserve(kTrials);
    ys.reserve(kTrials);
    ds.reserve(kTrials);

    oi::Image noisy = oi::Image::allocate(clean.width, clean.height, 1, oi::PixelDepth::kU8);
    for (int t = 0; t < kTrials; ++t) {
        for (int y = 0; y < clean.height; ++y) {
            const std::uint8_t* src = clean.data.get() + static_cast<std::size_t>(y) * clean.stride;
            std::uint8_t* dst = noisy.data.get() + static_cast<std::size_t>(y) * noisy.stride;
            for (int x = 0; x < clean.width; ++x) {
                const long v = std::lround(static_cast<double>(src[x]) + dist(rng));
                dst[x] = static_cast<std::uint8_t>(std::clamp(v, 0L, 255L));
            }
        }
        oi::Context ctx;
        ctx.set("in.image", noisy);
        CHECK(op->run(ctx, {"in.image"}, {"out.c", "out.m", "out.e", "out.o"}).ok());
        const auto* circles = ctx.get<std::vector<oi::Circle2D>>("out.c");
        const auto* meas = ctx.get<std::vector<oi::Measurement>>("out.m");
        CHECK(circles && circles->size() == 1 && meas && meas->size() == 1);
        if (circles && circles->size() == 1 && meas && meas->size() == 1) {
            xs.push_back((*circles)[0].center_px.x);
            ys.push_back((*circles)[0].center_px.y);
            ds.push_back((*meas)[0].value);
        }
    }

    auto stddev = [](const std::vector<double>& v) {
        if (v.size() < 2) return 999.0;
        double mean = 0.0;
        for (double x : v) mean += x;
        mean /= static_cast<double>(v.size());
        double var = 0.0;
        for (double x : v) var += (x - mean) * (x - mean);
        return std::sqrt(var / static_cast<double>(v.size() - 1));
    };

    const double sd_x = stddev(xs);
    const double sd_y = stddev(ys);
    const double sd_d = stddev(ds);
    std::cout << "find_circle noise (sigma=3, N=100): std_cx=" << sd_x << " px, std_cy=" << sd_y
              << " px, std_diam=" << sd_d << " px\n";
    CHECK(sd_x < 0.02 && sd_y < 0.02 && sd_d < 0.02);
}

// 4(圆). 离群点：30%+（8/24）卡尺上放暗干扰斑点，结果仍满足整圆指标，outliers 正好是这 8 个点。
void testCircleOutliers(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 150.62;
    const double r_true = 60.4;
    oi::Image img = renderCircleSupersampled(400, 320, cx, cy, r_true, 220.0, 40.0);

    // 在 8 把卡尺（33%）的圆内侧（r = 52 px）涂暗斑，让 outward + light_to_dark + first 命中假边。
    const std::vector<int> bad_calipers = {0, 3, 6, 9, 12, 15, 18, 21};
    for (int k : bad_calipers) {
        const double phi = (static_cast<double>(k) + 0.5) * (360.0 / 24.0) * kPi / 180.0;
        const double bx = cx + 52.0 * std::cos(phi);
        const double by = cy - 52.0 * std::sin(phi);
        for (int y = std::max(0, static_cast<int>(by) - 6);
             y <= std::min(img.height - 1, static_cast<int>(by) + 6); ++y) {
            std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
            for (int x = std::max(0, static_cast<int>(bx) - 6);
                 x <= std::min(img.width - 1, static_cast<int>(bx) + 6); ++x) {
                if (std::hypot(static_cast<double>(x) - bx, static_cast<double>(y) - by) <= 4.0) {
                    row[x] = 30;
                }
            }
        }
    }

    const CircleRunResult r = runFindCircle(reg,
                                            {
                                                {"center_x", 200.0},
                                                {"center_y", 150.0},
                                                {"radius", 60.0},
                                                {"num_calipers", std::int64_t{24}},
                                                {"search_length", 30.0},
                                                {"projection_length", 10.0},
                                                {"polarity", std::string("light_to_dark")},
                                                {"select", std::string("first")},
                                                {"outlier_px", 1.0},
                                            },
                                            img);
    CHECK(r.status.ok() && r.circles.size() == 1 && r.measurements.size() == 1);
    CHECK(r.edges.size() == 16 && r.outliers.size() == 8);
    if (r.circles.size() == 1 && r.measurements.size() == 1) {
        const double c_err =
            std::hypot(r.circles[0].center_px.x - cx, r.circles[0].center_px.y - cy);
        const double d_err = std::fabs(r.measurements[0].value - 2.0 * r_true);
        CHECK(c_err < 0.03);
        CHECK(d_err < 0.05);
        CHECK(std::fabs(r.circles[0].score - 16.0 / 24.0) < 1e-12);
    }
    for (const oi::Pose2D& p : r.outliers) {
        CHECK(std::fabs(std::hypot(p.x_px - cx, p.y_px - cy) - r_true) > 4.0);
    }
    for (const oi::Pose2D& p : r.edges) {
        CHECK(std::fabs(std::hypot(p.x_px - cx, p.y_px - cy) - r_true) < 0.2);
    }
}

// 5(圆). 带 _fixtured 的找圆：位姿 (200.4, 150.7, 25°)，scale = 1.0 和 1.2；越界返回 NaN/FAIL。
void testCircleFixtured(const oi::Registry& reg) {
    const double pose_x = 200.4;
    const double pose_y = 150.7;
    const double pose_ang = 25.0;
    const double pose_rad = pose_ang * kPi / 180.0;
    const double cos_p = std::cos(pose_rad);
    const double sin_p = std::sin(pose_rad);

    const double local_cx = 22.0, local_cy = -14.0, local_r = 45.0;

    for (double scale : {1.0, 1.2}) {
        const double cx = pose_x + scale * (cos_p * local_cx + sin_p * local_cy);
        const double cy = pose_y + scale * (-sin_p * local_cx + cos_p * local_cy);
        const double r_img = local_r * scale;
        const oi::Image img = renderCircleSupersampled(440, 360, cx, cy, r_img + 0.3, 220.0, 40.0);

        oi::Pose2D pose;
        pose.x_px = pose_x;
        pose.y_px = pose_y;
        pose.angle_deg = pose_ang;
        pose.scale = scale;
        const std::vector<oi::Pose2D> poses = {pose};

        const CircleRunResult rf = runFindCircle(reg,
                                                 {
                                                     {"center_x", local_cx},
                                                     {"center_y", local_cy},
                                                     {"radius", local_r},
                                                     {"start_angle_deg", 10.0},
                                                     {"span_deg", 240.0},
                                                     {"num_calipers", std::int64_t{20}},
                                                     {"search_length", 24.0},
                                                     {"projection_length", 8.0},
                                                     {"polarity", std::string("light_to_dark")},
                                                     {"pose_index", std::int64_t{0}},
                                                 },
                                                 img, /*fixtured=*/true, &poses);
        const CircleRunResult rd = runFindCircle(reg,
                                                 {
                                                     {"center_x", cx},
                                                     {"center_y", cy},
                                                     {"radius", r_img},
                                                     {"start_angle_deg", 10.0 + pose_ang},
                                                     {"span_deg", 240.0},
                                                     {"num_calipers", std::int64_t{20}},
                                                     {"search_length", 24.0 * scale},
                                                     {"projection_length", 8.0 * scale},
                                                     {"polarity", std::string("light_to_dark")},
                                                 },
                                                 img);
        CHECK(rf.status.ok() && rd.status.ok() && rf.circles.size() == 1 && rd.circles.size() == 1);
        if (rf.circles.size() == 1 && rd.circles.size() == 1) {
            CHECK(std::hypot(rf.circles[0].center_px.x - rd.circles[0].center_px.x,
                             rf.circles[0].center_px.y - rd.circles[0].center_px.y) < 0.001);
            CHECK(std::fabs(rf.circles[0].radius_px - rd.circles[0].radius_px) < 0.001);
            CHECK(std::fabs(rf.measurements[0].value - rd.measurements[0].value) < 0.001);
        }

        const CircleRunResult roob = runFindCircle(reg,
                                                   {
                                                       {"center_x", local_cx},
                                                       {"center_y", local_cy},
                                                       {"radius", local_r},
                                                       {"pose_index", std::int64_t{2}},
                                                   },
                                                   img, /*fixtured=*/true, &poses);
        CHECK(roob.status.ok() && roob.circles.empty() && roob.edges.empty() &&
              roob.outliers.empty());
        CHECK(roob.measurements.size() == 1 && std::isnan(roob.measurements[0].value) &&
              roob.measurements[0].verdict == oi::Verdict::kFail);
    }
}

// 6(圆). 毫米模式：正对 0.5 mm/px、倾斜带畸变对拍、部分内点无解、尺寸和相机 ID 不符报错。
void testCircleMillimetreMode(const oi::Registry& reg, const fs::path& dir) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double r_true = 60.4;
    oi::Image img = renderCircleSupersampled(400, 400, cx, cy, r_true, 220.0, 40.0);
    img.camera_id = "cam1";

    const oi::Params base_params = {
        {"center_x", 200.0},
        {"center_y", 200.0},
        {"radius", 60.0},
        {"num_calipers", std::int64_t{24}},
        {"search_length", 30.0},
        {"projection_length", 10.0},
        {"polarity", std::string("light_to_dark")},
    };

    const std::string straight_path =
        writeCalibration(dir, "圆正对.calib.json", straightDownCalib(400, 400));
    const CircleRunResult r_px = runFindCircle(reg, base_params, img);
    oi::Params mm_params = base_params;
    mm_params["calibration_path"] = straight_path;
    const CircleRunResult r_mm = runFindCircle(reg, mm_params, img);

    CHECK(r_px.status.ok() && r_mm.status.ok() && r_px.circles.size() == 1 &&
          r_mm.circles.size() == 1);
    if (r_px.circles.size() == 1 && r_mm.circles.size() == 1) {
        const oi::Circle2D& cp = r_px.circles[0];
        const oi::Circle2D& cm = r_mm.circles[0];
        CHECK(cm.has_physical);
        CHECK(std::fabs(cm.center_mm.x - (cp.center_px.x - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(cm.center_mm.y - (cp.center_px.y - 200.0) * 0.5) < 1e-9);
        CHECK(std::fabs(cm.radius_mm - cp.radius_px * 0.5) < 1e-9);
        CHECK(std::fabs(cm.rms - cp.rms * 0.5) < 1e-9);
        CHECK(std::fabs(r_mm.measurements[0].value - r_px.measurements[0].value * 0.5) < 1e-9);
        CHECK(r_mm.measurements[0].unit == "mm");
    }

    // 倾斜带畸变：与 pixelToPlane + oi::geom::fitCircle 对拍（误差 < 1e-9 mm）。
    const oi::CameraCalibration tilt = tiltedCalib(400, 400);
    const std::string tilt_path = writeCalibration(dir, "圆倾斜.calib.json", tilt);
    img.camera_id = "cam_tilted";
    oi::Params tilt_params = base_params;
    tilt_params["calibration_path"] = tilt_path;
    const CircleRunResult rt = runFindCircle(reg, tilt_params, img);
    CHECK(rt.status.ok() && rt.circles.size() == 1 && rt.circles[0].has_physical);
    if (rt.circles.size() == 1 && rt.circles[0].has_physical) {
        std::vector<oi::Point2D> mm_pts;
        for (const oi::Pose2D& ep : rt.edges) {
            oi::Point2D p_mm;
            CHECK(oi::pixelToPlane(tilt, {ep.x_px, ep.y_px}, &p_mm));
            mm_pts.push_back(p_mm);
        }
        oi::geom::Circle ref_c;
        double ref_rms = 0.0;
        CHECK(oi::geom::fitCircle(mm_pts.data(), mm_pts.size(), nullptr, &ref_c, &ref_rms));
        CHECK(std::hypot(rt.circles[0].center_mm.x - ref_c.center.x,
                         rt.circles[0].center_mm.y - ref_c.center.y) < 1e-9);
        CHECK(std::fabs(rt.circles[0].radius_mm - ref_c.radius) < 1e-9);
        CHECK(std::fabs(rt.circles[0].rms - ref_rms) < 1e-9);
        CHECK(std::fabs(rt.measurements[0].value - 2.0 * ref_c.radius) < 1e-9);
    }

    // 陡峭标定下有内点换算不了：测量值为 NaN/FAIL，几何结果只留像素字段。
    const std::string steep_path = writeCalibration(dir, "圆陡.calib.json", steepCalib(400, 400));
    const oi::Image low_c = renderCircleSupersampled(400, 400, 200.0, 320.0, 40.0, 220.0, 40.0);
    const CircleRunResult rs = runFindCircle(reg,
                                             {
                                                 {"center_x", 200.0},
                                                 {"center_y", 320.0},
                                                 {"radius", 40.0},
                                                 {"calibration_path", steep_path},
                                             },
                                             low_c);
    CHECK(rs.status.ok() && rs.circles.size() == 1);
    if (rs.circles.size() == 1) {
        CHECK(!rs.circles[0].has_physical);
        CHECK(std::isnan(rs.measurements[0].value));
        CHECK(rs.measurements[0].verdict == oi::Verdict::kFail);
        CHECK(rs.measurements[0].unit == "mm");
    }

    // 图像尺寸和相机 ID 不符报错。
    oi::Image wrong_size = oi::Image::allocate(320, 240, 1, oi::PixelDepth::kU8);
    wrong_size.camera_id = "cam1";
    CHECK(runFindCircle(reg, mm_params, wrong_size).status.code() ==
          oi::StatusCode::kInvalidArgument);
    img.camera_id = "cam_other";
    CHECK(runFindCircle(reg, mm_params, img).status.code() == oi::StatusCode::kInvalidArgument);
}

// 7(圆). 参数错误（含 search_length >= 2*radius）、三通道图像报错与内点不足检查。
void testCircleErrorsAndNotFound(const oi::Registry& reg) {
    auto checkInitErr = [&reg](const std::string& op_name, const oi::Params& params,
                               const std::string& expect_sub) {
        std::unique_ptr<oi::IOperator> op = reg.create(op_name);
        CHECK(op != nullptr);
        if (!op) return;
        const oi::Status st = op->init(params);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(contains(st.message(), expect_sub));
    };

    checkInitErr("measure.find_circle", {{"radius", 15.0}, {"search_length", 30.0}},
                 "search_length");
    checkInitErr("measure.find_circle", {{"radius", 10.0}, {"search_length", 30.0}}, "radius");
    checkInitErr("measure.find_circle",
                 {{"min_points", std::int64_t{20}}, {"num_calipers", std::int64_t{16}}},
                 "min_points");
    checkInitErr("measure.find_circle", {{"min_points", std::int64_t{2}}}, "min_points");
    checkInitErr("measure.find_circle", {{"radius", 0.5}}, "radius");
    checkInitErr("measure.find_circle", {{"span_deg", 361.0}}, "span_deg");
    checkInitErr("measure.find_circle", {{"search_direction", std::string("clockwise")}},
                 "search_direction");
    checkInitErr("measure.find_circle_fixtured", {{"pose_index", std::int64_t{1001}}},
                 "pose_index");

    // 采样总像素上限（4096²）：4096×4096（radius 满足 search_length < 2*radius）允许，超限拒绝。
    {
        std::unique_ptr<oi::IOperator> op = reg.create("measure.find_circle");
        CHECK(op != nullptr);
        if (op) {
            CHECK(op->init({{"radius", 3000.0},
                            {"search_length", 4096.0},
                            {"projection_length", 4096.0}})
                      .ok());
        }
    }
    checkInitErr("measure.find_circle",
                 {{"radius", 60000.0}, {"search_length", 4097.0}, {"projection_length", 4096.0}},
                 "must not exceed");
    checkInitErr(
        "measure.find_circle",
        {{"radius", 60000.0}, {"search_length", 100000.0}, {"projection_length", 100000.0}},
        "must not exceed");

    // 三通道图像报错。
    const oi::Image rgb = oi::Image::allocate(160, 160, 3, oi::PixelDepth::kU8);
    CHECK(runFindCircle(reg, {{"center_x", 80.0}, {"center_y", 80.0}, {"radius", 40.0}}, rgb)
              .status.code() == oi::StatusCode::kInvalidArgument);

    // 空白图像找不到圆 -> OK，circles/edges 为空，NaN 且 FAIL。
    const oi::Image blank = oi::Image::allocate(160, 160, 1, oi::PixelDepth::kU8);
    std::memset(blank.data.get(), 80, static_cast<std::size_t>(blank.height) * blank.stride);
    const CircleRunResult empty_r =
        runFindCircle(reg, {{"center_x", 80.0}, {"center_y", 80.0}, {"radius", 40.0}}, blank);
    CHECK(empty_r.status.ok() && empty_r.circles.empty() && empty_r.edges.empty() &&
          empty_r.outliers.empty());
    CHECK(empty_r.measurements.size() == 1 && std::isnan(empty_r.measurements[0].value) &&
          empty_r.measurements[0].verdict == oi::Verdict::kFail);
}

// 8(圆). 用 oi::Flow::fromJson 跑一个找圆流程。
void testCircleFlow(const oi::Registry& reg) {
    const std::string flow_json = R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "找圆流程测试",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {
      "id": "hole",
      "op": "measure.find_circle",
      "params": {
        "center_x": 100.0,
        "center_y": 100.0,
        "radius": 40.0,
        "num_calipers": 24,
        "search_length": 20.0,
        "projection_length": 8.0,
        "polarity": "light_to_dark",
        "name": "hole_diam",
        "lower": 80.5,
        "upper": 81.5
      },
      "inputs": {"image": "input.image"}
    }
  ],
  "outputs": ["hole.circles", "hole.measurements"]
})";

    std::unique_ptr<oi::Flow> flow;
    const oi::Status st = oi::Flow::fromJson(flow_json, reg, &flow);
    if (!st.ok()) std::cerr << "Flow::fromJson failed: " << st.message() << "\n";
    CHECK(st.ok());
    if (!st.ok()) return;

    const oi::Image img = renderCircleSupersampled(200, 200, 100.3, 99.7, 40.5, 220.0, 30.0);
    oi::Context ctx;
    ctx.set("input.image", img);
    oi::FlowRunReport report;
    CHECK(flow->run(ctx, &report).ok());

    const auto* circles = ctx.get<std::vector<oi::Circle2D>>("hole.circles");
    const auto* meas = ctx.get<std::vector<oi::Measurement>>("hole.measurements");
    CHECK(circles != nullptr && circles->size() == 1);
    CHECK(meas != nullptr && meas->size() == 1);
    if (meas && meas->size() == 1) {
        CHECK((*meas)[0].name == "hole_diam");
        CHECK(std::fabs((*meas)[0].value - 81.0) < 0.05);
        CHECK((*meas)[0].verdict == oi::Verdict::kPass);
    }
}

// 9. 找线与找圆 U16 图像精度用例：灰度与 min_contrast 均乘 257，误差上限沿用对应 U8 用例。
void testLineU16(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 200.62;
    const double seg_len = 200.0;
    const std::vector<double> angles = {0.0, 13.0, 45.0, 135.0};

    double worst_pos = 0.0;
    double worst_ang = 0.0;
    for (double alpha : angles) {
        const oi::Image img = renderStepLineExact(400, 400, cx, cy, alpha, 40.0 * 257.0,
                                                  200.0 * 257.0, oi::PixelDepth::kU16);
        const double rad = alpha * kPi / 180.0;
        const double ux = std::cos(rad);
        const double uy = -std::sin(rad);
        const double nx = std::sin(rad);
        const double ny = std::cos(rad);
        const double offset = 2.3;
        const oi::Params params = {
            {"start_x", cx + offset * nx - 0.5 * seg_len * ux},
            {"start_y", cy + offset * ny - 0.5 * seg_len * uy},
            {"end_x", cx + offset * nx + 0.5 * seg_len * ux},
            {"end_y", cy + offset * ny + 0.5 * seg_len * uy},
            {"num_calipers", std::int64_t{20}},
            {"search_length", 30.0},
            {"projection_length", 10.0},
            {"polarity", std::string("dark_to_light")},
            {"min_contrast", 20.0 * 257.0},
        };
        const LineRunResult r = runFindLine(reg, params, img);
        CHECK(r.status.ok() && r.lines.size() == 1 && r.measurements.size() == 1);
        CHECK(r.edges.size() == 20 && r.outliers.empty());
        if (r.lines.size() == 1 && r.measurements.size() == 1) {
            const double mid_x = 0.5 * (r.lines[0].p1_px.x + r.lines[0].p2_px.x);
            const double mid_y = 0.5 * (r.lines[0].p1_px.y + r.lines[0].p2_px.y);
            const double pos_err = std::fabs((mid_x - cx) * nx + (mid_y - cy) * ny);
            const double ang_err = std::fabs(wrapAngleDiffDeg(r.measurements[0].value, alpha));
            worst_pos = std::max(worst_pos, pos_err);
            worst_ang = std::max(worst_ang, ang_err);
            CHECK(pos_err < 0.05);
            CHECK(ang_err < 0.02);
        }
    }
    std::cout << "find_line U16 (4 angles, 20 calipers): worst_pos=" << worst_pos
              << " px, worst_angle=" << worst_ang << " deg\n";
}

void testCircleU16(const oi::Registry& reg) {
    const double cx = 200.37;
    const double cy = 150.62;
    const double r_true = 60.4;
    const double d_true = 2.0 * r_true;
    const oi::Image img = renderCircleSupersampled(400, 320, cx, cy, r_true, 220.0 * 257.0,
                                                   40.0 * 257.0, oi::PixelDepth::kU16);

    auto runAndCheck = [&](const char* label, double span_deg, const std::string& dir,
                           const std::string& pol, double max_c_err, double max_d_err) {
        const CircleRunResult r = runFindCircle(reg,
                                                {
                                                    {"center_x", 200.0},
                                                    {"center_y", 150.0},
                                                    {"radius", 60.0},
                                                    {"start_angle_deg", 15.0},
                                                    {"span_deg", span_deg},
                                                    {"search_direction", dir},
                                                    {"num_calipers", std::int64_t{24}},
                                                    {"search_length", 30.0},
                                                    {"projection_length", 10.0},
                                                    {"polarity", pol},
                                                    {"min_contrast", 20.0 * 257.0},
                                                },
                                                img);
        CHECK(r.status.ok() && r.circles.size() == 1 && r.measurements.size() == 1);
        CHECK(r.edges.size() == 24 && r.outliers.empty());
        if (r.circles.size() == 1 && r.measurements.size() == 1) {
            const double c_err =
                std::hypot(r.circles[0].center_px.x - cx, r.circles[0].center_px.y - cy);
            const double d_err = std::fabs(r.measurements[0].value - d_true);
            std::cout << "find_circle U16 " << label << ": center_err=" << c_err
                      << " px, diam_err=" << d_err << " px\n";
            CHECK(c_err < max_c_err);
            CHECK(d_err < max_d_err);
        }
    };

    runAndCheck("full outward", 360.0, "outward", "light_to_dark", 0.03, 0.05);
    runAndCheck("full inward", 360.0, "inward", "dark_to_light", 0.03, 0.05);
    runAndCheck("semi outward", 180.0, "outward", "light_to_dark", 0.05, 0.1);
}

void runBench(const oi::Registry& reg) {
    const oi::Image img = renderStepLineExact(1280, 960, 640.37, 480.62, 13.0, 40.0, 200.0);
    const double rad = 13.0 * kPi / 180.0;
    const double ux = std::cos(rad);
    const double uy = -std::sin(rad);

    std::unique_ptr<oi::IOperator> op = reg.create("measure.find_line");
    if (!op) return;
    op->init({
        {"start_x", 640.37 - 100.0 * ux},
        {"start_y", 480.62 - 100.0 * uy},
        {"end_x", 640.37 + 100.0 * ux},
        {"end_y", 480.62 + 100.0 * uy},
        {"num_calipers", std::int64_t{20}},
        {"search_length", 30.0},
        {"projection_length", 10.0},
        {"polarity", std::string("dark_to_light")},
    });

    oi::Context ctx;
    ctx.set("in.image", img);
    const std::vector<std::string> in = {"in.image"};
    const std::vector<std::string> out = {"out.l", "out.m", "out.e", "out.o"};

    for (int i = 0; i < 200; ++i) op->run(ctx, in, out);

    constexpr int kIters = 2000;
    std::vector<double> times_ms;
    times_ms.reserve(kIters);
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        op->run(ctx, in, out);
        const auto t1 = std::chrono::steady_clock::now();
        times_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(times_ms.begin(), times_ms.end());
    double mean = 0.0;
    for (double t : times_ms) mean += t;
    mean /= static_cast<double>(kIters);
    std::cout << "bench find_line (20 calipers 30x10 on 1280x960, N=" << kIters
              << "): median=" << times_ms[kIters / 2]
              << " ms, p95=" << times_ms[static_cast<std::size_t>(kIters * 0.95)]
              << " ms, mean=" << mean << " ms\n";

    // 找圆基准（24 把 30x10 圆弧卡尺，1280x960 图像）
    const oi::Image cimg = renderCircleSupersampled(1280, 960, 640.37, 480.62, 60.4, 220.0, 40.0);
    std::unique_ptr<oi::IOperator> cop = reg.create("measure.find_circle");
    if (!cop) return;
    cop->init({
        {"center_x", 640.0},
        {"center_y", 480.0},
        {"radius", 60.0},
        {"num_calipers", std::int64_t{24}},
        {"search_length", 30.0},
        {"projection_length", 10.0},
        {"polarity", std::string("light_to_dark")},
    });
    oi::Context cctx;
    cctx.set("in.image", cimg);
    for (int i = 0; i < 200; ++i) cop->run(cctx, in, out);
    times_ms.clear();
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        cop->run(cctx, in, out);
        const auto t1 = std::chrono::steady_clock::now();
        times_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(times_ms.begin(), times_ms.end());
    mean = 0.0;
    for (double t : times_ms) mean += t;
    mean /= static_cast<double>(kIters);
    std::cout << "bench find_circle (24 calipers 30x10 on 1280x960, N=" << kIters
              << "): median=" << times_ms[kIters / 2]
              << " ms, p95=" << times_ms[static_cast<std::size_t>(kIters * 0.95)]
              << " ms, mean=" << mean << " ms\n";
}

}  // namespace

int main(int argc, char** argv) {
    bool do_bench = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--bench") do_bench = true;
    }

    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load = loader.load(OI_MEASURE_FIT_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return g_failures;

    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir =
        fs::temp_directory_path() / fs::u8path("oi_找线找圆测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    testLineAnglesAndSwap(reg);
    testLineNoise(reg);
    testLineOutliers(reg);
    testLineFixtured(reg);
    testLineMillimetreMode(reg, dir);
    testLineErrorsAndNotFound(reg);
    testLineFlow(reg);
    testLineU16(reg);
    testCircleAccuracy(reg);
    testCircleNoise(reg);
    testCircleOutliers(reg);
    testCircleFixtured(reg);
    testCircleMillimetreMode(reg, dir);
    testCircleErrorsAndNotFound(reg);
    testCircleFlow(reg);
    testCircleU16(reg);

    fs::remove_all(dir, ec);

    if (do_bench) runBench(reg);

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
