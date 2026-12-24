// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读码测试用的码（# 是黑，. 是白，一维码只有一行）和画码的函数。码是用 ZXing
// 写码的工具生成的，内容是自己编的。
#pragma once

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

namespace code_images {

// QR，“OI-QR-0036”
inline const std::vector<std::string> kQr = {
    "#######...##..#######", "#.....#.#...#.#.....#", "#.###.#.#####.#.###.#",
    "#.###.#.#.#.#.#.###.#", "#.###.#.####..#.###.#", "#.....#.##....#.....#",
    "#######.#.#.#.#######", ".........#..#........", "..#..####.##.#.#####.",
    "#####...#.#..#...##.#", "#..#.####..#.#####.#.", "###.#....#...###..#..",
    "##..###....#..#...#.#", "........#.##..#..##..", "#######.##.#.###....#",
    "#.....#.####.#.....#.", "#.###.#...#.#.###...#", "#.###.#..####.....#..",
    "#.###.#.##.###.###.##", "#.....#..#....#.....#", "#######..#..#########",
};
// Data Matrix，“OI-DM-0036”
inline const std::vector<std::string> kDataMatrix = {
    "#.#.#.#.#.#.#.", "#...##.......#", "####..#....##.", "##..##...#.###", "#.####....#...",
    "#..##.#.##.#.#", "#.#...#....##.", "##..#.##.#####", "#..#..###.###.", "##..##.#.....#",
    "###..#..##.#..", "######.#.#####", "##.#.#..##.#..", "##############",
};
// Code 128，“OI-128-36”
inline const std::vector<std::string> kCode128 = {
    "##.#..#....#...###.##.##...#...#.#..##.###..#..###..##.##..###..#.###.#..##..#.."
    "##.###..#.###.####.#.##...#...##.##.##...##...###.#.##"};
// Code 39，“OI-39”
inline const std::vector<std::string> kCode39 = {
    "#..#.##.##.#.##.#.##.#..#.#.##.#..##.#.#..#.#.##.##.##.##..#.#.#.#.##..#.##.#.#."
    ".#.##.##.#"};
// EAN-13，“6901234567892”
inline const std::vector<std::string> kEan13 = {
    "#.#...#.##.#..###.##..##..##.##.####.#.#...##.#.#.#..###.#.#....#...#..#..#...##"
    "#.#..##.##..#.#"};
// EAN-8，“96385074”
inline const std::vector<std::string> kEan8 = {
    "#.#...#.##.#.####.####.#.##.###.#.#.#..###.###..#.#...#..#.###..#.#"};
// UPC-E，“01234565”
inline const std::vector<std::string> kUpcE = {
    "#.#.##..##..#..##.####.#..###.#.###..#.#.####.#.#.#"};
// ITF，“12345678901231”
inline const std::vector<std::string> kItf = {
    "#.#.###.#...#.#.###...###.###.#...#.#...###.#...###...#.#.#...#.#.###...###.#.##"
    "#.#...###...#.###.#...#.#.###...###...###.#.#.#...###.#"};
// GS1 Data Matrix，“(01)06901234567892(10)A36”
inline const std::vector<std::string> kGs1 = {
    "#.#.#.#.#.#.#.#.", "##.....##.##...#", "#...#.#..#.#.#..", "#.##..##.#.###.#",
    "###.##.#...####.", "#.#...###.######", "#.#.....###..#..", "####..#..#.....#",
    "##...##..###.##.", "####...####.#.##", "#.###..#..#.#...", "###.##.#####.#.#",
    "##.####..##.#.#.", "##.#.#..##.#.#.#", "#.##...####.#.#.", "################",
};

// 任意内容的 EAN-13。digits 是 13 位数字，最后一位是校验位。
inline std::string ean13Modules(const std::string& digits) {
    // 左边奇数组的数字，1 是条；偶数组是它反色再倒过来，右边的是它反色。
    static const char* const kOdd[10] = {"0001101", "0011001", "0010011", "0111101", "0100011",
                                         "0110001", "0101111", "0111011", "0110111", "0001011"};
    // 第一位数字不画出来，由左边六位各用哪一组表示：1 是偶数组。
    static const char* const kParity[10] = {"000000", "001011", "001101", "001110", "010011",
                                            "011001", "011100", "010101", "010110", "011010"};
    const auto digit = [&](std::size_t i) { return static_cast<std::size_t>(digits[i] - '0'); };
    const auto inverted = [](std::string s) {
        for (char& c : s) c = c == '0' ? '1' : '0';
        return s;
    };
    std::string bits = "101";
    for (std::size_t i = 1; i <= 6; ++i) {
        std::string s = kOdd[digit(i)];
        if (kParity[digit(0)][i - 1] == '1') {
            s = inverted(s);
            std::reverse(s.begin(), s.end());
        }
        bits += s;
    }
    bits += "01010";
    for (std::size_t i = 7; i <= 12; ++i) bits += inverted(kOdd[digit(i)]);
    bits += "101";
    std::replace(bits.begin(), bits.end(), '1', '#');
    std::replace(bits.begin(), bits.end(), '0', '.');
    return bits;
}

// 任意内容的 Code 39，宽条是窄条的两倍。
inline std::string code39Modules(const std::string& text) {
    static const std::string kChars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-. $/+%*";
    // 每个字符 5 条 4 空，从高位起，1 是宽的。
    static const int kWide[] = {0x034, 0x121, 0x061, 0x160, 0x031, 0x130, 0x070, 0x025, 0x124,
                                0x064, 0x109, 0x049, 0x148, 0x019, 0x118, 0x058, 0x00D, 0x10C,
                                0x04C, 0x01C, 0x103, 0x043, 0x142, 0x013, 0x112, 0x052, 0x007,
                                0x106, 0x046, 0x016, 0x181, 0x0C1, 0x1C0, 0x091, 0x190, 0x0D0,
                                0x085, 0x184, 0x0C4, 0x0A8, 0x0A2, 0x08A, 0x02A, 0x094};
    std::string modules;
    for (const char c : "*" + text + "*") {
        const int wide = kWide[kChars.find(c)];
        for (int i = 0; i < 9; ++i) {
            modules += std::string((wide >> (8 - i)) & 1 ? 2 : 1, i % 2 == 0 ? '#' : '.');
        }
        modules += '.';
    }
    modules.pop_back();
    return modules;
}

struct Drawing {
    cv::Point2d center{400.0, 300.0};
    double angle_deg = 0.0;     // 图像上看逆时针为正
    double module = 5.0;        // 一个小方格多少像素
    double bar_modules = 25.0;  // 一维码的条多高，单位也是小方格
    double contrast = 120.0;
    double quiet = 10.0;  // 四周留白多少个小方格；小于 0 时直接打在底上，没有白标签
    bool dots = false;   // 点阵码：每个小方格一个圆点
    bool light = false;  // 底暗码亮
};

// 把一个码画到 8 位灰度图 *image 上，返回四个角：从码自己的左上角起顺时针，像素中心为整数。
inline std::vector<cv::Point2d> drawCode(const std::vector<std::string>& modules, const Drawing& d,
                                         cv::Mat* image) {
    constexpr int k = 16;
    const int cols = static_cast<int>(modules[0].size());
    const bool linear = modules.size() == 1;
    const int rows = linear ? static_cast<int>(d.bar_modules) : static_cast<int>(modules.size());
    const int pad = d.quiet >= 0.0 ? static_cast<int>(d.quiet * k) : 0;
    // ink 是码的墨（0~1），label 是白标签盖住的地方，都放大 k 倍画，再缩到图上。
    cv::Mat ink(rows * k + 2 * pad, cols * k + 2 * pad, CV_32F, cv::Scalar(0));
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            if (modules[linear ? 0u : static_cast<std::size_t>(y)][static_cast<std::size_t>(x)] !=
                '#') {
                continue;
            }
            const cv::Rect cell(pad + x * k, pad + y * k, k, k);
            if (d.dots) {
                cv::circle(ink, {cell.x + k / 2, cell.y + k / 2}, static_cast<int>(0.38 * k),
                           cv::Scalar(1), cv::FILLED);
            } else {
                ink(cell).setTo(1);
            }
        }
    }
    const cv::Mat label(ink.size(), CV_32F, cv::Scalar(1));
    const double scale = d.module / k;
    cv::GaussianBlur(ink, ink, {0, 0}, std::max(0.6, 0.5 / scale));
    const double rad = d.angle_deg * CV_PI / 180.0;
    const cv::Point2d right(std::cos(rad), -std::sin(rad)), down(-right.y, right.x);
    // 放大图上像素 (u, v) 的中心在图上的位置。
    const auto place = [&](double u, double v) {
        return d.center + right * ((u - 0.5 * (ink.cols - 1)) * scale) +
               down * ((v - 0.5 * (ink.rows - 1)) * scale);
    };
    const cv::Point2d origin = place(0, 0);
    const cv::Matx23d map(right.x * scale, down.x * scale, origin.x,  //
                          right.y * scale, down.y * scale, origin.y);
    cv::Mat ink_on, label_on, f;
    cv::warpAffine(ink, ink_on, map, image->size(), cv::INTER_LINEAR);
    cv::warpAffine(label, label_on, map, image->size(), cv::INTER_LINEAR);
    image->convertTo(f, CV_32F);
    if (d.quiet >= 0.0) {
        const double paper = d.light ? 60.0 : 210.0;
        f = f.mul(1.0 - label_on) + label_on * paper;
    }
    f += ink_on * (d.light ? d.contrast : -d.contrast);
    f.convertTo(*image, CV_8U);
    const double l = pad - 0.5, t = pad - 0.5, r = pad + cols * k - 0.5, b = pad + rows * k - 0.5;
    return {place(l, t), place(r, t), place(r, b), place(l, b)};
}

// 有噪声、有明暗变化的底；metal 时加上拉丝的横纹。
inline cv::Mat background(int width, int height, bool metal, std::uint64_t seed) {
    cv::RNG rng(seed);
    cv::Mat f(height, width, CV_32F);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            f.at<float>(y, x) = 120.0f + 25.0f * static_cast<float>(x) / static_cast<float>(width) -
                                15.0f * static_cast<float>(y) / static_cast<float>(height);
        }
    }
    if (metal) {
        cv::Mat lines(height, 1, CV_32F), grain(height, width, CV_32F);
        rng.fill(lines, cv::RNG::NORMAL, 0, 6);
        cv::GaussianBlur(lines, lines, {1, 3}, 0);
        rng.fill(grain, cv::RNG::NORMAL, 0, 14);
        cv::GaussianBlur(grain, grain, {0, 0}, 1.5);
        f += cv::repeat(lines, 1, width) + grain;
    }
    cv::Mat image;
    f.convertTo(image, CV_8U);
    return image;
}

// 拍出来的样子：先糊 blur 像素，再加噪声。
inline cv::Mat shoot(const cv::Mat& scene, double blur, double noise, std::uint64_t seed) {
    cv::RNG rng(seed);
    cv::Mat f, grain(scene.size(), CV_32F), image;
    scene.convertTo(f, CV_32F);
    if (blur > 0.0) cv::GaussianBlur(f, f, {0, 0}, blur);
    rng.fill(grain, cv::RNG::NORMAL, 0, noise);
    f += grain;
    f.convertTo(image, CV_8U);
    return image;
}

}  // namespace code_images
