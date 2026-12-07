// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi::cv_bridge 的测试，同时确认 OpenCV 的 core、imgproc、calib3d 都能正常链接。
// 退出码 = 失败的检查数。
#include <cmath>
#include <iostream>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>
#include <vector>

#include "oi/cv_bridge.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// toMat 返回的是视图：两边共享像素，并且尊重 stride。
void testToMatSharesPixels() {
    oi::Image img = oi::Image::allocate(5, 3, 1, oi::PixelDepth::kU8);
    cv::Mat view = oi::toMat(img);
    CHECK(view.rows == 3 && view.cols == 5 && view.type() == CV_8UC1);
    CHECK(view.data == img.data.get());
    view.at<std::uint8_t>(2, 4) = 77;
    CHECK(img.data[2 * img.stride + 4] == 77);

    oi::Image color = oi::Image::allocate(4, 2, 3, oi::PixelDepth::kF32);
    CHECK(oi::toMat(color).type() == CV_32FC3);
    CHECK(oi::toMat(oi::Image()).empty());
}

// fromMat 不拷贝数据，原 Mat 销毁后 Image 仍然有效。
void testFromMatKeepsMemoryAlive() {
    oi::Image img;
    const std::uint8_t* original = nullptr;
    {
        cv::Mat mat(6, 7, CV_16UC1, cv::Scalar(1234));
        original = mat.data;
        CHECK(oi::fromMat(mat, &img).ok());
    }  // mat 在这里销毁，但 img 仍持有引用
    CHECK(img.data.get() == original);
    CHECK(img.width == 7 && img.height == 6 && img.channels == 1);
    CHECK(img.depth == oi::PixelDepth::kU16);
    const auto* row = reinterpret_cast<const std::uint16_t*>(img.data.get() + 5 * img.stride);
    CHECK(row[6] == 1234);

    // 子矩阵（ROI）的 stride 大于宽度
    cv::Mat big(10, 10, CV_8UC1, cv::Scalar(0));
    big(cv::Rect(2, 3, 4, 5)).setTo(9);
    oi::Image roi;
    CHECK(oi::fromMat(big(cv::Rect(2, 3, 4, 5)), &roi).ok());
    CHECK(roi.stride == big.step[0]);
    CHECK(roi.data[4 * roi.stride + 3] == 9);
}

void testFromMatRejectsUnsupported() {
    oi::Image img;
    CHECK(!oi::fromMat(cv::Mat(), &img).ok());
    CHECK(!oi::fromMat(cv::Mat(2, 2, CV_64FC1), &img).ok());
    CHECK(!oi::fromMat(cv::Mat(2, 2, CV_8UC1), nullptr).ok());
}

// imgproc：在 oi::Image 上直接做阈值。
void testImgprocOnView() {
    oi::Image img = oi::Image::allocate(8, 8, 1, oi::PixelDepth::kU8);
    for (int i = 0; i < 8; ++i) img.data[i] = static_cast<std::uint8_t>(i * 30);
    cv::Mat view = oi::toMat(img);
    cv::threshold(view, view, 100, 255, cv::THRESH_BINARY);
    CHECK(img.data[3] == 0);    // 90 -> 0
    CHECK(img.data[4] == 255);  // 120 -> 255
}

// calib3d：四对精确对应点求单应矩阵，应还原出已知的平移。
void testCalib3dHomography() {
    std::vector<cv::Point2f> src = {{0, 0}, {100, 0}, {100, 100}, {0, 100}};
    std::vector<cv::Point2f> dst;
    for (const auto& p : src) dst.emplace_back(p.x + 12.5f, p.y - 3.0f);
    cv::Mat h = cv::findHomography(src, dst);
    CHECK(!h.empty());
    if (h.empty()) return;
    CHECK(std::abs(h.at<double>(0, 2) - 12.5) < 1e-6);
    CHECK(std::abs(h.at<double>(1, 2) + 3.0) < 1e-6);
}
}  // namespace

int main() {
    testToMatSharesPixels();
    testFromMatKeepsMemoryAlive();
    testFromMatRejectsUnsupported();
    testImgprocOnView();
    testCalib3dHomography();
    std::cout << "OpenCV " << CV_VERSION << ": "
              << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
