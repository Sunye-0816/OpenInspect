// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标定换算（oi/calibration.h）与 OpenCV 对拍：planeToPixel 与 cv::projectPoints 的结果一致，
// pixelToPlane 把 OpenCV 投影出的像素换算回测量平面，应当回到原来的点。退出码 = 失败的检查数。
#include <array>
#include <cmath>
#include <iostream>
#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <vector>

#include "oi/calibration.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct Camera {
    int width;
    int height;
    double fx, fy, cx, cy;
    std::array<double, 5> distortion;
    cv::Vec3d rvec;
    cv::Vec3d tvec;
};

oi::CameraCalibration toCalibration(const Camera& cam) {
    oi::CameraCalibration c;
    c.image_width = cam.width;
    c.image_height = cam.height;
    c.fx = cam.fx;
    c.fy = cam.fy;
    c.cx = cam.cx;
    c.cy = cam.cy;
    c.distortion = cam.distortion;
    cv::Matx33d r;
    cv::Rodrigues(cam.rvec, r);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) c.rotation[static_cast<std::size_t>(i * 3 + j)] = r(i, j);
    }
    c.translation = {cam.tvec[0], cam.tvec[1], cam.tvec[2]};
    return c;
}

void checkAgainstOpenCV(const Camera& cam) {
    const oi::CameraCalibration c = toCalibration(cam);
    std::vector<cv::Point3d> world;
    for (double y = -60.0; y <= 60.0; y += 7.5) {
        for (double x = -80.0; x <= 80.0; x += 10.0) world.emplace_back(x, y, 0.0);
    }
    const cv::Matx33d k(cam.fx, 0.0, cam.cx, 0.0, cam.fy, cam.cy, 0.0, 0.0, 1.0);
    const std::vector<double> dist(cam.distortion.begin(), cam.distortion.end());
    std::vector<cv::Point2d> projected;
    cv::projectPoints(world, cam.rvec, cam.tvec, k, dist, projected);

    int tested = 0;
    double worst_px = 0.0;
    double worst_mm = 0.0;
    for (std::size_t i = 0; i < world.size(); ++i) {
        const cv::Point2d& p = projected[i];
        if (p.x < 0.0 || p.y < 0.0 || p.x > cam.width - 1.0 || p.y > cam.height - 1.0) continue;
        ++tested;
        oi::Point2D px;
        CHECK(oi::planeToPixel(c, {world[i].x, world[i].y}, &px));
        worst_px = std::fmax(worst_px, std::fabs(px.x - p.x) + std::fabs(px.y - p.y));
        oi::Point2D mm;
        CHECK(oi::pixelToPlane(c, {p.x, p.y}, &mm));
        worst_mm = std::fmax(worst_mm, std::fabs(mm.x - world[i].x) + std::fabs(mm.y - world[i].y));
    }
    std::cout << "tested " << tested << " points, worst pixel error " << worst_px
              << ", worst plane error " << worst_mm << " mm\n";
    CHECK(tested > 100);
    CHECK(worst_px < 1e-9);
    CHECK(worst_mm < 1e-9);
}

}  // namespace

int main() {
    // 500 万像素、12 mm 左右的镜头，平面倾斜，桶形畸变。
    checkAgainstOpenCV({2448,
                        2048,
                        4012.5,
                        4011.75,
                        1225.3,
                        1019.6,
                        {-0.21, 0.13, 0.0012, -0.0008, -0.04},
                        {0.21, -0.12, 0.57},
                        {-48.7, -37.2, 402.9}});
    // 广角一些、枕形畸变，平面转得更多。
    checkAgainstOpenCV({1920,
                        1080,
                        1200.0,
                        1199.0,
                        960.5,
                        540.25,
                        {0.08, -0.15, -0.0005, 0.0007, 0.06},
                        {-0.35, 0.18, -1.2},
                        {12.0, -8.0, 250.0}});
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
