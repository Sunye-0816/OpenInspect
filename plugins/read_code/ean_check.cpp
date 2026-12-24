// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "ean_check.h"

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>
#include <vector>

namespace oi {
namespace code {
namespace {

// 比的时候每个模块画 8 个点，两头各多画 4 个模块。
constexpr int kStep = 8, kMargin = 4 * kStep;

// 画出来的码：每个模块一个字符，1 是条。digits 是每一位数字从第几个模块开始，每位 7 个模块。
struct Drawn {
    std::string modules;
    std::vector<int> digits;
};

enum Set { kOdd, kEven, kRight };

void addDigit(Drawn& drawn, char digit, Set set) {
    // 左边奇数组的数字；偶数组是它反色再倒过来，右边的是它反色。
    static const char* const kDigits[10] = {"0001101", "0011001", "0010011", "0111101", "0100011",
                                            "0110001", "0101111", "0111011", "0110111", "0001011"};
    std::string s = kDigits[digit - '0'];
    if (set != kOdd) {
        for (char& c : s) c = c == '0' ? '1' : '0';
    }
    if (set == kEven) std::reverse(s.begin(), s.end());
    drawn.digits.push_back(static_cast<int>(drawn.modules.size()));
    drawn.modules += s;
}

// digits 的位数：13 是 EAN-13，8 是 EAN-8，upce 时是 UPC-E 的 8 位。
Drawn draw(const std::string& digits, bool upce) {
    // 左边六位各用哪一组（1 是偶数组）：EAN-13 按第一位数字，UPC-E 按最后的校验位。
    static const char* const kEan13Sets[10] = {"000000", "001011", "001101", "001110", "010011",
                                               "011001", "011100", "010101", "010110", "011010"};
    static const char* const kUpceSets[10] = {"111000", "110100", "110010", "110001", "101100",
                                              "100110", "100011", "101010", "101001", "100101"};
    Drawn drawn{"101", {}};
    if (upce) {
        const char* sets = kUpceSets[digits[7] - '0'];
        for (std::size_t i = 0; i < 6; ++i) {
            // 第一位是 1 的，两组对调。
            const bool even = (sets[i] == '1') == (digits[0] == '0');
            addDigit(drawn, digits[i + 1], even ? kEven : kOdd);
        }
        drawn.modules += "010101";
        return drawn;
    }
    const std::size_t half = digits.size() / 2, first = digits.size() % 2;
    for (std::size_t i = 0; i < 2 * half; ++i) {
        if (i == half) drawn.modules += "01010";
        const bool even = first == 1 && i < half && kEan13Sets[digits[0] - '0'][i] == '1';
        addDigit(drawn, digits[first + i], i >= half ? kRight : even ? kEven : kOdd);
    }
    drawn.modules += "101";
    return drawn;
}

void blurModules(cv::Mat& row, double modules) {
    cv::GaussianBlur(row, row, {0, 1}, modules * kStep, 0.01, cv::BORDER_REPLICATE);
}

// 两行有多像，-1~1，和明暗、对比度无关。
double similarity(const cv::Mat& a, const cv::Mat& b) {
    const double n = static_cast<double>(a.total());
    const double mean_a = cv::mean(a)[0], mean_b = cv::mean(b)[0];
    const double ab = a.dot(b) - n * mean_a * mean_b;
    const double aa = a.dot(a) - n * mean_a * mean_a, bb = b.dot(b) - n * mean_b * mean_b;
    return aa > 1e-6 && bb > 1e-6 ? ab / std::sqrt(aa * bb) : 0.0;
}

// 横着拉伸：两头不动，lean 让中间往一边偏（斜着拍），bulge 让中间比两头宽（贴在圆柱面上）。
cv::Mat stretch(const cv::Mat& row, double lean, double bulge) {
    const int length = row.cols - 2 * kMargin;
    cv::Mat out(1, row.cols, CV_32F);
    const float* from = row.ptr<float>(0);
    float* to = out.ptr<float>(0);
    for (int x = 0; x < row.cols; ++x) {
        const double t = std::clamp((x - kMargin + 0.5) / length, 0.0, 1.0);
        const double at = x + length * t * (1.0 - t) * (lean + bulge * (1.0 - 2.0 * t));
        const int i = std::clamp(static_cast<int>(at), 0, row.cols - 2);
        const auto part = static_cast<float>(std::clamp(at - i, 0.0, 1.0));
        to[x] = from[i] * (1.0f - part) + from[i + 1] * part;
    }
    return out;
}

}  // namespace

bool looksLikeEan(const cv::Mat& image, const cv::Point2d (&corners)[4], const std::string& digits,
                  bool upce) {
    if (digits.find_first_not_of("0123456789") != std::string::npos ||
        (digits.size() != 8 && (upce || digits.size() != 13))) {
        return false;
    }
    const Drawn code = draw(digits, upce);
    const int modules = static_cast<int>(code.modules.size()), length = modules * kStep;

    // 图上读到的那几行，取平均。
    const cv::Point2d left = 0.5 * (corners[0] + corners[3]);
    const cv::Point2d right = 0.5 * (corners[1] + corners[2]);
    const cv::Point2d down = corners[3] - corners[0];
    const double height = cv::norm(down);
    const int rows = std::clamp(static_cast<int>(height), 1, 15);
    const cv::Point2d dx = (right - left) * (1.0 / length);
    const cv::Point2d dy = height > 0.0 ? down * (1.0 / height) : cv::Point2d();
    const cv::Point2d origin = left - dx * (kMargin - 0.5) - dy * (0.5 * (rows - 1));
    const cv::Matx23d to_image(dx.x, dy.x, origin.x, dx.y, dy.y, origin.y);
    cv::Mat band, seen;
    cv::warpAffine(image, band, to_image, {length + 2 * kMargin, rows},
                   cv::INTER_LINEAR | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);
    cv::reduce(band, seen, 0, cv::REDUCE_AVG, CV_32F);

    // 条是暗的，画成 0。两边都模糊一点：图有的清楚有的糊，不能因为这个不像。
    cv::Mat drawn(1, seen.cols, CV_32F, cv::Scalar(1));
    for (int i = 0; i < modules; ++i) {
        if (code.modules[static_cast<std::size_t>(i)] != '1') continue;
        drawn.colRange(kMargin + i * kStep, kMargin + (i + 1) * kStep).setTo(0);
    }
    blurModules(seen, 0.6);
    blurModules(drawn, 0.75);

    const cv::Range whole(kMargin, kMargin + length);
    double best = -1.0;
    cv::Mat fitted = seen;
    for (int i = -6; i <= 6; ++i) {
        for (int j = -6; j <= 6; ++j) {
            const cv::Mat tried = stretch(seen, 0.02 * i, 0.05 * j);
            const double s = similarity(tried.colRange(whole), drawn.colRange(whole));
            if (s <= best) continue;
            best = s;
            fitted = tried;
        }
    }
    // 每一位连同两边各两个模块单独比，左右再错开最多一个模块。合成图上读对的 99% 以上每一位都超过
    // 0.86， 读错的总有一位不到 0.82（docs/tasks/036-read-code.md）。
    constexpr double kAlike = 0.85;
    constexpr int kWidth = 11 * kStep;
    for (const int first : code.digits) {
        const int start = kMargin + (first - 2) * kStep;
        const cv::Mat digit = drawn.colRange(start, start + kWidth);
        double alike = -1.0;
        for (int shift = -kStep; shift <= kStep; shift += 2) {
            const cv::Mat there = fitted.colRange(start + shift, start + shift + kWidth);
            alike = std::max(alike, similarity(there, digit));
        }
        if (alike < kAlike) return false;
    }
    return true;
}

}  // namespace code
}  // namespace oi
