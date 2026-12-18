// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检查 OpenCV 的 PNG、JPEG 编解码（vcpkg.json 里的 png、jpeg 特性）和 oi/cv_imgio.h：
// 用中文文件名读写图片，确认 Windows 上的 UTF-8 路径也能用；解码内存里的内容。
// 退出码 = 失败的检查数。
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <random>
#include <string>
#include <vector>

#include "oi/cv_imgio.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 合成一张带渐变和方块的测试图。
cv::Mat makeTestImage(int type) {
    cv::Mat img(48, 64, type, cv::Scalar::all(0));
    const double max_value = CV_MAT_DEPTH(type) == CV_16U ? 65535.0 : 255.0;
    for (int y = 0; y < img.rows; ++y) {
        for (int x = 0; x < img.cols; ++x) {
            const double v = max_value * (x + y) / (img.cols + img.rows);
            if (img.channels() == 1 && img.depth() == CV_8U) {
                img.at<std::uint8_t>(y, x) = cv::saturate_cast<std::uint8_t>(v);
            } else if (img.channels() == 1) {
                img.at<std::uint16_t>(y, x) = cv::saturate_cast<std::uint16_t>(v);
            } else {
                img.at<cv::Vec3b>(y, x) =
                    cv::Vec3b(cv::saturate_cast<std::uint8_t>(v), static_cast<std::uint8_t>(x * 3),
                              static_cast<std::uint8_t>(y * 5));
            }
        }
    }
    img(cv::Rect(20, 12, 16, 16)).setTo(cv::Scalar::all(max_value));
    return img;
}

bool sameImage(const cv::Mat& a, const cv::Mat& b) {
    return a.size() == b.size() && a.type() == b.type() && cv::norm(a, b, cv::NORM_INF) == 0.0;
}

// PNG 无损：8 位灰度、16 位灰度、8 位彩色都能原样还原。
void testPngRoundTrip() {
    for (int type : {CV_8UC1, CV_16UC1, CV_8UC3}) {
        const cv::Mat src = makeTestImage(type);
        std::vector<unsigned char> bytes;
        CHECK(cv::imencode(".png", src, bytes));
        const cv::Mat back = cv::imdecode(bytes, cv::IMREAD_UNCHANGED);
        CHECK(sameImage(src, back));
    }
}

// JPEG 有损：解码后尺寸一致，平均误差很小。
void testJpegRoundTrip() {
    const cv::Mat src = makeTestImage(CV_8UC1);
    std::vector<unsigned char> bytes;
    CHECK(cv::imencode(".jpg", src, bytes, {cv::IMWRITE_JPEG_QUALITY, 95}));
    const cv::Mat back = cv::imdecode(bytes, cv::IMREAD_UNCHANGED);
    CHECK(back.size() == src.size() && back.type() == CV_8UC1);
    if (back.size() == src.size()) {
        CHECK(cv::norm(src, back, cv::NORM_L1) / static_cast<double>(src.total()) < 2.0);
    }
}

// 用中文目录名和文件名写入、读回。
void testUtf8Paths(const std::filesystem::path& dir) {
    const std::string dir_utf8 = dir.u8string();
    const cv::Mat src = makeTestImage(CV_8UC3);

    const std::string png_path = dir_utf8 + "/模板_测试.png";
    CHECK(oi::writeImageFile(png_path, src).ok());
    CHECK(std::filesystem::exists(std::filesystem::u8path(png_path)));
    cv::Mat png;
    CHECK(oi::readImageFile(png_path, &png).ok());
    CHECK(sameImage(src, png));

    const std::string jpg_path = dir_utf8 + "/产品图.jpg";
    CHECK(oi::writeImageFile(jpg_path, src, {cv::IMWRITE_JPEG_QUALITY, 95}).ok());
    cv::Mat gray;
    CHECK(oi::readImageFile(jpg_path, &gray, cv::IMREAD_GRAYSCALE).ok());
    CHECK(gray.size() == src.size() && gray.type() == CV_8UC1);
}

// 解码内存里的内容：16 位 PNG 原样解回来；空的、坏的报 kInvalidArgument，信息里带 what。
void testDecodeBytes() {
    const cv::Mat src = makeTestImage(CV_16UC1);
    std::vector<unsigned char> bytes;
    CHECK(cv::imencode(".png", src, bytes));
    cv::Mat back;
    CHECK(oi::decodeImageBytes(bytes.data(), bytes.size(), &back).ok());
    CHECK(sameImage(src, back));

    const std::string text = "not an image";
    const oi::Status bad =
        oi::decodeImageBytes(text.data(), text.size(), &back, cv::IMREAD_UNCHANGED, "样图");
    CHECK(bad.code() == oi::StatusCode::kInvalidArgument);
    CHECK(bad.message() == "unsupported or corrupt 样图");
    const oi::Status empty =
        oi::decodeImageBytes(text.data(), 0, &back, cv::IMREAD_UNCHANGED, "样图");
    CHECK(empty.code() == oi::StatusCode::kInvalidArgument && empty.message() == "样图 is empty");
    CHECK(!oi::decodeImageBytes(bytes.data(), bytes.size(), nullptr).ok());
}

// 出错时返回错误状态，不抛异常。
void testErrors(const std::filesystem::path& dir) {
    const std::string dir_utf8 = dir.u8string();
    cv::Mat img;
    CHECK(oi::readImageFile(dir_utf8 + "/不存在.png", &img).code() == oi::StatusCode::kNotFound);
    CHECK(!oi::readImageFile(dir_utf8 + "/模板_测试.png", nullptr).ok());

    const std::string not_image = dir_utf8 + "/不是图片.png";
    {
        std::ofstream file(std::filesystem::u8path(not_image), std::ios::binary);
        file << "not an image";
    }
    CHECK(oi::readImageFile(not_image, &img).code() == oi::StatusCode::kInvalidArgument);

    const cv::Mat src = makeTestImage(CV_8UC1);
    CHECK(!oi::writeImageFile(dir_utf8 + "/未知格式.xyz", src).ok());
    CHECK(!oi::writeImageFile(dir_utf8 + "/没有扩展名", src).ok());
    CHECK(!oi::writeImageFile(dir_utf8 + "/空图.png", cv::Mat()).ok());
}
}  // namespace

int main() {
    namespace fs = std::filesystem;
    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir =
        fs::temp_directory_path() / fs::u8path("oi_图片读写测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    testPngRoundTrip();
    testJpegRoundTrip();
    testUtf8Paths(dir);
    testErrors(dir);
    testDecodeBytes();

    fs::remove_all(dir, ec);
    std::cout << "OpenCV " << CV_VERSION
              << " imgcodecs: " << (g_failures == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
