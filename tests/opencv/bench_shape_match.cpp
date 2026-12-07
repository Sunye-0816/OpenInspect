// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素形状匹配插件（locate.shape_match）性能基准程序（不加入 ctest）。
// 合成 500 万与 2000 万像素灰度图，统计 init() 与 run() 耗时，配合 /usr/bin/time -l 观察内存峰值。
//
// 用法：
//   oi_shape_match_bench [5mp|20mp|all] [--runs N]

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#include "oi/plugin_loader.h"

namespace {

constexpr double kPi = 3.14159265358979323846;

double angleDiffDeg(double a, double b) {
    double d = std::fmod(a - b + 180.0, 360.0);
    if (d < 0.0) d += 360.0;
    return d - 180.0;
}

double sdfBox(double x, double y, double cx, double cy, double hx, double hy) {
    const double dx = std::abs(x - cx) - hx;
    const double dy = std::abs(y - cy) - hy;
    const double outside = std::hypot(std::max(dx, 0.0), std::max(dy, 0.0));
    const double inside = std::min(std::max(dx, dy), 0.0);
    return outside + inside;
}

double sdfCircle(double x, double y, double cx, double cy, double r) {
    return std::hypot(x - cx, y - cy) - r;
}

// 非对称零件的有符号距离函数，与单元测试保持一致。
double sdfAsymmetricPart(double u, double v) {
    const double horiz = sdfBox(u, v, -4.0, 14.0, 34.0, 14.0);
    const double vert = sdfBox(u, v, -22.0, -8.0, 16.0, 34.0);
    double d = std::min(horiz, vert);
    const double tab = sdfBox(u, v, 32.0, 8.0, 8.0, 8.0);
    d = std::min(d, tab);
    const double hole = sdfCircle(u, v, -22.0, -20.0, 8.0);
    d = std::max(d, -hole);
    const double notch = sdfBox(u, v, 6.0, 26.0, 8.0, 6.0);
    d = std::max(d, -notch);
    return d;
}

struct BenchCase {
    std::string name;
    int width = 0;
    int height = 0;
    double gt_x = 0.0;
    double gt_y = 0.0;
    double gt_angle_deg = 0.0;
};

// 仅在目标局部包围盒内计算 SDF，避免合成 2000 万像素大图时浪费时间。
cv::Mat renderSyntheticSceneFast(int width, int height, double cx, double cy, double angle_deg,
                                 double scale) {
    constexpr std::uint8_t kBg = 30;
    constexpr double kBgF = 30.0;
    constexpr double kFgF = 225.0;
    cv::Mat img(height, width, CV_8UC1, cv::Scalar(kBg));

    const int half_extent = static_cast<int>(std::ceil(80.0 * scale)) + 4;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx)) - half_extent);
    const int x1 = std::min(width - 1, static_cast<int>(std::ceil(cx)) + half_extent);
    const int y0 = std::max(0, static_cast<int>(std::floor(cy)) - half_extent);
    const int y1 = std::min(height - 1, static_cast<int>(std::ceil(cy)) + half_extent);

    const double rad = angle_deg * kPi / 180.0;
    const double cos_a = std::cos(rad);
    const double sin_a = std::sin(rad);

    for (int y = y0; y <= y1; ++y) {
        auto* row = img.ptr<std::uint8_t>(y);
        const double dy = static_cast<double>(y) - cy;
        for (int x = x0; x <= x1; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double u = (cos_a * dx - sin_a * dy) / scale;
            const double v = (sin_a * dx + cos_a * dy) / scale;
            const double dist_px = sdfAsymmetricPart(u, v) * scale;
            const double cov = std::clamp(0.5 - dist_px, 0.0, 1.0);
            const double val = kBgF + (kFgF - kBgF) * cov;
            row[x] = static_cast<std::uint8_t>(std::lround(std::clamp(val, 0.0, 255.0)));
        }
    }
    return img;
}

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& utf8_name)
        : dir_(std::filesystem::temp_directory_path() / std::filesystem::u8path(utf8_name)) {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        ok_ = std::filesystem::create_directories(dir_, ec);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    bool ok() const { return ok_; }
    std::string fileUtf8(const std::string& name) const {
        return (dir_ / std::filesystem::u8path(name)).u8string();
    }

private:
    std::filesystem::path dir_;
    bool ok_ = false;
};

double elapsedMs(const std::chrono::steady_clock::time_point& start,
                 const std::chrono::steady_clock::time_point& end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

int runBenchCase(oi::IOperator& op, const BenchCase& c, int runs) {
    cv::Mat scene_mat =
        renderSyntheticSceneFast(c.width, c.height, c.gt_x, c.gt_y, c.gt_angle_deg, 1.0);
    oi::Image scene_img;
    if (!oi::fromMat(scene_mat, &scene_img).ok()) {
        std::cerr << "fromMat failed for " << c.name << "\n";
        return 1;
    }

    // 预热一次，排除首次缓存分配影响。
    {
        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        const oi::Status st = op.run(ctx, {"cam.image"}, {"locate.poses"});
        if (!st.ok()) {
            std::cerr << "warmup run failed for " << c.name << ": " << st.message() << "\n";
            return 1;
        }
    }

    std::vector<double> times_ms;
    times_ms.reserve(static_cast<std::size_t>(runs));
    oi::Pose2D last_pose;
    bool got_pose = false;

    for (int i = 0; i < runs; ++i) {
        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        const auto t0 = std::chrono::steady_clock::now();
        const oi::Status st = op.run(ctx, {"cam.image"}, {"locate.poses"});
        const auto t1 = std::chrono::steady_clock::now();
        if (!st.ok()) {
            std::cerr << "run failed for " << c.name << ": " << st.message() << "\n";
            return 1;
        }
        times_ms.push_back(elapsedMs(t0, t1));
        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        if (poses && !poses->empty()) {
            last_pose = poses->front();
            got_pose = true;
        }
    }

    std::vector<double> sorted = times_ms;
    std::sort(sorted.begin(), sorted.end());
    const double median_ms = sorted[sorted.size() / 2];
    const double mean_ms = std::accumulate(times_ms.begin(), times_ms.end(), 0.0) /
                           static_cast<double>(times_ms.size());
    const double mp = static_cast<double>(c.width) * static_cast<double>(c.height) / 1'000'000.0;

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "[" << c.name << "] " << c.width << "x" << c.height << " (" << mp
              << " MP), runs=" << runs << ", run_median=" << median_ms << " ms"
              << ", run_mean=" << mean_ms << " ms, min=" << sorted.front()
              << " ms, max=" << sorted.back() << " ms";
    if (got_pose) {
        const double err_pos = std::hypot(last_pose.x_px - c.gt_x, last_pose.y_px - c.gt_y);
        const double err_ang = std::abs(angleDiffDeg(last_pose.angle_deg, c.gt_angle_deg));
        std::cout << std::setprecision(4) << ", err_pos=" << err_pos << " px, err_ang=" << err_ang
                  << " deg, score=" << last_pose.score;
    } else {
        std::cout << ", NO MATCH";
    }
    std::cout << "\n";
    return got_pose ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = "all";
    int runs = 3;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "5mp" || arg == "20mp" || arg == "all") {
            mode = arg;
        } else if (arg == "--runs" && i + 1 < argc) {
            runs = std::max(1, std::atoi(argv[++i]));
        } else {
            std::cerr << "Usage: oi_shape_match_bench [5mp|20mp|all] [--runs N]\n";
            return 2;
        }
    }

    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_SHAPE_MATCH_PLUGIN_PATH, reg);
    if (!load_st.ok()) {
        std::cerr << "failed to load plugin: " << load_st.message() << "\n";
        return 1;
    }
    auto op = reg.create("locate.shape_match");
    if (!op) {
        std::cerr << "failed to create locate.shape_match\n";
        return 1;
    }

    TempDirGuard temp_dir("oi_shape_match_bench");
    if (!temp_dir.ok()) {
        std::cerr << "failed to create temp dir\n";
        return 1;
    }
    const cv::Mat tmpl_mat = renderSyntheticSceneFast(160, 160, 80.0, 80.0, 0.0, 1.0);
    const std::string tmpl_path = temp_dir.fileUtf8("template.png");
    const oi::Status write_st = oi::writeImageFile(tmpl_path, tmpl_mat);
    if (!write_st.ok()) {
        std::cerr << "failed to write template: " << write_st.message() << "\n";
        return 1;
    }

    const auto init_t0 = std::chrono::steady_clock::now();
    const oi::Status init_st = op->init({
        {"template_path", tmpl_path},
        {"angle_min", -45.0},
        {"angle_max", 45.0},
        {"angle_step", 5.0},
        {"scale_min", 1.0},
        {"scale_max", 1.0},
        {"min_score", 0.7},
        {"max_matches", std::int64_t{1}},
    });
    const auto init_t1 = std::chrono::steady_clock::now();
    if (!init_st.ok()) {
        std::cerr << "init failed: " << init_st.message() << "\n";
        return 1;
    }
    std::cout << std::fixed << std::setprecision(2) << "init: " << elapsedMs(init_t0, init_t1)
              << " ms\n";

    std::vector<BenchCase> cases;
    if (mode == "5mp" || mode == "all") {
        // 2592 x 1936 ≈ 5.02 MP（宽高为 16 的倍数）
        cases.push_back({"5mp", 2592, 1936, 1296.37, 968.68, 17.35});
    }
    if (mode == "20mp" || mode == "all") {
        // 5472 x 3648 ≈ 19.96 MP（工业 2000 万像素常见分辨率，宽高为 16 的倍数）
        cases.push_back({"20mp", 5472, 3648, 2736.37, 1824.68, -23.42});
    }

    int rc = 0;
    for (const auto& c : cases) {
        rc |= runBenchCase(*op, c, runs);
    }
    return rc;
}
