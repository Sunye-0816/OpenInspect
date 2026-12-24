// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读码算法（plugins/read_code/code_reader.h）的测试。图都是在内存里合成的。
// 传入 --bench 时量 2448×2048 的图各档的耗时，不检查结果。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "code_images.h"
#include "code_reader.h"
#include "ean_check.h"

namespace {

using namespace code_images;
using oi::code::Effort;
using oi::code::Options;
using oi::code::readCodes;
using oi::code::Result;
using oi::code::TextStyle;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

constexpr unsigned kAll = (1u << 11) - 1;

// 测试不看耗时：CI 的机器忙的时候也要一样的结果。
Options options(unsigned symbologies = kAll, Effort effort = Effort::kStandard) {
    Options o;
    o.symbologies = symbologies;
    o.effort = effort;
    o.timeout_ms = 0;
    return o;
}

struct Sample {
    const char* name;
    const std::vector<std::string>* modules;
    const char* symbology;
    const char* text;
};
const Sample kSamples[] = {
    {"qr", &kQr, "QRCode", "OI-QR-0036"},
    {"dm", &kDataMatrix, "DataMatrix", "OI-DM-0036"},
    {"code128", &kCode128, "Code128", "OI-128-36"},
    {"code39", &kCode39, "Code39", "OI-39"},
    {"ean13", &kEan13, "EAN13", "6901234567892"},
    {"ean8", &kEan8, "EAN8", "96385074"},
    {"upce", &kUpcE, "UPCE", "0012345000065"},
    {"itf", &kItf, "ITF", "12345678901231"},
};

double worstCorner(const Result& r, const std::vector<cv::Point2d>& truth) {
    double worst = 0.0;
    for (std::size_t i = 0; i < 4; ++i) {
        worst = std::max(worst, cv::norm(r.corners[i] - truth[i]));
    }
    return worst;
}

// 只读到这一个、内容对。
bool readsOnly(const std::vector<Result>& results, const Sample& s, const std::string& what) {
    const bool ok =
        results.size() == 1 && results[0].text == s.text && results[0].symbology == s.symbology;
    if (!ok) {
        std::cerr << "  " << s.name << " " << what << ": read " << results.size();
        for (const Result& r : results) std::cerr << " [" << r.symbology << " " << r.text << "]";
        std::cerr << "\n";
    }
    return ok;
}

void testAnyAngle() {
    std::cout << "-- testAnyAngle\n";
    for (const Sample& s : kSamples) {
        const bool linear = s.modules->size() == 1;
        for (int angle = -180; angle < 180; angle += 34) {
            Drawing d;
            d.angle_deg = angle;
            d.module = linear ? 3.0 : 5.0;
            cv::Mat scene = background(800, 600, false, 1);
            const auto truth = drawCode(*s.modules, d, &scene);
            const auto results = readCodes(shoot(scene, 0.7, 3.0, 2), options());
            const std::string what = "at " + std::to_string(angle);
            CHECK(readsOnly(results, s, what));
            if (results.size() != 1) continue;
            const double worst = worstCorner(results[0], truth);
            if (worst > (linear ? 6.0 : 3.0)) {
                std::cerr << "  " << s.name << " " << what << ": corner off by " << worst << "\n";
            }
            CHECK(worst <= (linear ? 6.0 : 3.0));
        }
    }
}

void testHardPrints() {
    std::cout << "-- testHardPrints\n";
    struct Case {
        const char* name;
        double linear_module, matrix_module, contrast, blur, noise, quiet;
    };
    // 模糊只查一维码：二维码糊到这个程度读不出多少，见任务单的实测。
    const Case cases[] = {{"small", 1.5, 2.0, 120.0, 0.5, 3.0, 10.0},
                          {"low contrast", 3.0, 5.0, 25.0, 0.7, 4.0, 10.0},
                          {"blurred", 3.0, 0.0, 120.0, 1.6, 3.0, 10.0},
                          {"tight quiet zone", 3.0, 5.0, 120.0, 0.7, 3.0, 4.0}};
    for (const Case& c : cases) {
        for (const Sample& s : kSamples) {
            const bool linear = s.modules->size() == 1;
            Drawing d;
            d.angle_deg = 28.0;
            d.module = linear ? c.linear_module : c.matrix_module;
            d.contrast = c.contrast;
            d.quiet = c.quiet;
            if (d.module <= 0.0) continue;
            cv::Mat scene = background(800, 600, false, 3);
            drawCode(*s.modules, d, &scene);
            CHECK(readsOnly(readCodes(shoot(scene, c.blur, c.noise, 4), options()), s, c.name));
        }
    }
}

// 点阵码：点距从 6 到 24 像素，深色和浅色的点。
void testDotPeened() {
    std::cout << "-- testDotPeened\n";
    int read = 0, total = 0;
    for (const double module : {6.0, 8.0, 10.0, 14.0, 18.0, 24.0}) {
        for (const bool light : {false, true}) {
            for (const double angle : {4.0, 131.0}) {
                Drawing d;
                d.angle_deg = angle;
                d.module = module;
                d.contrast = 75.0;
                d.quiet = -1.0;
                d.dots = true;
                d.light = light;
                cv::Mat scene = background(800, 600, true, 5);
                drawCode(kDataMatrix, d, &scene);
                const auto results = readCodes(shoot(scene, 0.7, 4.0, 6), options());
                ++total;
                for (const Result& r : results) {
                    CHECK(r.text == "OI-DM-0036");
                    if (r.text == "OI-DM-0036") ++read;
                }
            }
        }
    }
    std::cout << "  read " << read << " of " << total << "\n";
    CHECK(read * 10 >= total * 9);
}

// 没有码的图：条纹、字、方块、噪声。全部码制都开着也不能读出东西来。
void testNoCode() {
    std::cout << "-- testNoCode\n";
    for (std::uint64_t seed = 0; seed < 8; ++seed) {
        cv::RNG rng(seed + 100);
        cv::Mat scene = background(800, 600, seed % 2 == 0, seed);
        for (int i = 0; i < 8; ++i) {
            const cv::Point a(rng.uniform(0, 800), rng.uniform(0, 600));
            const cv::Point b(rng.uniform(0, 800), rng.uniform(0, 600));
            cv::rectangle(scene, a, b, cv::Scalar(rng.uniform(30, 220)), i % 2 == 0 ? 3 : 1);
            cv::putText(scene, "LOT 20261224-36", b, cv::FONT_HERSHEY_SIMPLEX,
                        rng.uniform(0.6, 2.0), cv::Scalar(rng.uniform(20, 240)), 2);
        }
        const double pitch = rng.uniform(4.0, 12.0);
        for (int i = 0; i < 30; ++i) {
            cv::rectangle(
                scene,
                cv::Rect(static_cast<int>(100 + i * pitch), 200, static_cast<int>(pitch / 2), 120),
                cv::Scalar(40), cv::FILLED);
        }
        const auto results = readCodes(shoot(scene, 0.7, 4.0, seed), options());
        for (const Result& r : results) {
            std::cerr << "  seed " << seed << " read " << r.symbology << " " << r.text << "\n";
        }
        CHECK(results.empty());
    }
    CHECK(readCodes(cv::Mat(), options()).empty());
    CHECK(readCodes(cv::Mat(5, 5, CV_8UC1, cv::Scalar(128)), options()).empty());
    CHECK(readCodes(cv::Mat(1, 400, CV_8UC1, cv::Scalar(128)), options()).empty());
}

// 30 条等宽的条纹（散热片、格栅），pitch 是间距，bar 是条占的比例。
cv::Mat evenStripes(double pitch, double bar, double angle_deg) {
    cv::Mat scene = background(800, 600, false, 11);
    const double c = std::cos(angle_deg * CV_PI / 180.0), s = std::sin(angle_deg * CV_PI / 180.0);
    for (int y = 0; y < scene.rows; ++y) {
        for (int x = 0; x < scene.cols; ++x) {
            const double u = (x - 400) * c + (y - 300) * s + 15.0 * pitch;
            const double v = (y - 300) * c - (x - 400) * s;
            if (u < 0.0 || u >= 30.0 * pitch || std::abs(v) > 60.0) continue;
            if (std::fmod(u, pitch) < bar * pitch) scene.at<std::uint8_t>(y, x) -= 80;
        }
    }
    return scene;
}

// 条数和 EAN-13 一样多，不能当成 EAN-13。不查这一条时，这些图里约四分之一会误读。
void testEvenStripes() {
    std::cout << "-- testEvenStripes\n";
    for (const double pitch : {7.0, 10.7, 11.3}) {
        for (const double bar : {0.35, 0.5}) {
            for (const double angle : {34.0, -56.0}) {
                const cv::Mat scene = evenStripes(pitch, bar, angle);
                for (std::uint64_t seed = 100; seed < 102; ++seed) {
                    const auto results = readCodes(shoot(scene, 0.7, 3.0, seed), options());
                    for (const Result& r : results) {
                        std::cerr << "  pitch " << pitch << " bar " << bar << " angle " << angle
                                  << " read " << r.symbology << " " << r.text << "\n";
                    }
                    CHECK(results.empty());
                }
            }
        }
    }
}

// 条宽变化最少的 EAN-13（几乎全是 1、全是 2）不能当成等宽的条纹丢掉。
void testEvenLookingEan13() {
    std::cout << "-- testEvenLookingEan13\n";
    for (const char* digits :
         {"0111111111117", "9111111111118", "0222222222224", "7121212121215"}) {
        for (const double angle : {0.0, 34.0}) {
            Drawing d;
            d.angle_deg = angle;
            d.module = 3.0;
            cv::Mat scene = background(800, 600, false, 12);
            drawCode({ean13Modules(digits)}, d, &scene);
            const Sample s{"ean13", nullptr, "EAN13", digits};
            CHECK(readsOnly(readCodes(shoot(scene, 0.7, 3.0, 13), options()), s,
                            digits + std::string(" at ") + std::to_string(angle)));
        }
    }
}

// EAN 的校验位只有一位，拍糊、有噪声时 1 和 7、2 和 8
// 容易弄混；大的码斜着时，扫描线穿过的一段还会凑出 一个
// UPC-E。这几张图以前都读错过：可以读不到，不能读错。
void testNoWrongEan13() {
    std::cout << "-- testNoWrongEan13\n";
    struct Case {
        const char* digits;
        double module, angle, contrast, quiet, bar_modules, blur, noise;
        std::uint64_t seed;
    };
    const Case cases[] = {
        {"9554501889448", 2.9906, -91.703, 46.325, -1.0, 26.05, 1.7360, 1.565, 1068},
        {"2717121711118", 1.7711, 0.0, 91.298, 10.089, 36.58, 0.6601, 1.646, 1396},
        {"7721777211729", 2.1092, 0.0, 124.038, 10.604, 16.85, 0.5080, 4.176, 2512},
        {"7271172777776", 5.8489, 110.882, 62.846, 3.291, 22.67, 2.0071, 1.718, 2375},
    };
    int read = 0;
    for (const Case& c : cases) {
        Drawing d;
        d.module = c.module;
        d.angle_deg = c.angle;
        d.contrast = c.contrast;
        d.quiet = c.quiet;
        d.bar_modules = c.bar_modules;
        cv::Mat scene = background(800, 600, false, c.seed);
        drawCode({ean13Modules(c.digits)}, d, &scene);
        for (const Result& r : readCodes(shoot(scene, c.blur, c.noise, c.seed), options())) {
            if (r.text != c.digits) {
                std::cerr << "  " << c.digits << " read as " << r.symbology << " " << r.text
                          << "\n";
            }
            CHECK(r.text == c.digits);
            ++read;
        }
    }
    std::cout << "  read " << read << " of " << std::size(cases) << "\n";
}

// 把一行条码画到图上，和各种内容比。
void testLooksLikeEan() {
    std::cout << "-- testLooksLikeEan\n";
    using oi::code::looksLikeEan;
    struct Case {
        std::string modules, digits;
        bool upce;
        std::vector<std::string> wrong;
    };
    const Case cases[] = {
        {ean13Modules("9554501889448"), "9554501889448", false, {"9554501229442", "6901234567892"}},
        {ean13Modules("7121717722177"), "7121717722177", false, {"8178225727124"}},
        {kEan8[0], "96385074", false, {"96325074", "12345670"}},
        {kUpcE[0], "01234565", true, {"07234565", "01834565"}},
    };
    for (const Case& c : cases) {
        for (const double blur : {0.1, 0.3, 0.5}) {
            const double module = 4.0;
            const int cols = static_cast<int>(c.modules.size() * 4) + 80;
            cv::Mat image(30, cols, CV_8UC1, cv::Scalar(180));
            for (std::size_t i = 0; i < c.modules.size(); ++i) {
                if (c.modules[i] != '#') continue;
                image.colRange(40 + static_cast<int>(i) * 4, 44 + static_cast<int>(i) * 4)
                    .setTo(cv::Scalar(90));
            }
            image = shoot(image, blur * module, 3.0, 21);
            const double right = cols - 41.0;
            const cv::Point2d corners[4] = {{40, 10}, {right, 10}, {right, 20}, {40, 20}};
            CHECK(looksLikeEan(image, corners, c.digits, c.upce));
            for (const std::string& digits : c.wrong) {
                CHECK(!looksLikeEan(image, corners, digits, c.upce));
            }
            // 贴在圆柱面上：两头窄，中间宽。
            cv::Mat from_x(image.size(), CV_32F), from_y(image.size(), CV_32F), curved;
            const double middle = 0.5 * (cols - 1), half = 0.5 * (right - 40.0);
            for (int y = 0; y < image.rows; ++y) {
                for (int x = 0; x < cols; ++x) {
                    const double t = std::clamp((x - middle) / half * std::sin(0.7), -1.0, 1.0);
                    from_x.at<float>(y, x) = static_cast<float>(middle + half * std::asin(t) / 0.7);
                    from_y.at<float>(y, x) = static_cast<float>(y);
                }
            }
            cv::remap(image, curved, from_x, from_y, cv::INTER_LINEAR);
            CHECK(looksLikeEan(curved, corners, c.digits, c.upce));
            for (const std::string& digits : c.wrong) {
                CHECK(!looksLikeEan(curved, corners, digits, c.upce));
            }
        }
    }
    const cv::Point2d corners[4] = {{10, 5}, {90, 5}, {90, 15}, {10, 15}};
    const cv::Mat blank(20, 100, CV_8UC1, cv::Scalar(128));
    CHECK(!looksLikeEan(blank, corners, "6901234567892", false));
    CHECK(!looksLikeEan(blank, corners, "", false));
    CHECK(!looksLikeEan(blank, corners, "69012345", false));
    CHECK(!looksLikeEan(blank, corners, "690123456789x", false));
}

// ITF 没有校验：扫描线斜着只穿过一段，也不能读出短的来。条很矮，斜着时没有一条横线能穿过整个码。
void testNoPartialItf() {
    std::cout << "-- testNoPartialItf\n";
    int read = 0, total = 0;
    for (int angle = 0; angle < 180; angle += 7) {
        Drawing d;
        d.angle_deg = angle;
        d.module = 3.0;
        d.bar_modules = 12.0;
        cv::Mat scene = background(800, 600, false, 7);
        drawCode(kItf, d, &scene);
        ++total;
        for (const Result& r : readCodes(shoot(scene, 0.7, 3.0, 8), options())) {
            if (r.text != "12345678901231") std::cerr << "  " << angle << ": " << r.text << "\n";
            CHECK(r.text == "12345678901231");
            ++read;
        }
    }
    std::cout << "  read " << read << " of " << total << "\n";
    CHECK(read * 10 >= total * 9);
}

// Code 39 读出来的就是条码里写的，不换算成药品码、全 ASCII。
void testPlainCode39() {
    std::cout << "-- testPlainCode39\n";
    for (const char* text : {"OI-39", "L7M0B7", "KSD4M6", "81QV22", "000014", "123417", "P/N12",
                             "A+B%C", "-12345000"}) {
        Drawing d;
        d.angle_deg = 25.0;
        d.module = 2.5;
        cv::Mat scene = background(800, 600, false, 14);
        drawCode({code39Modules(text)}, d, &scene);
        const Sample s{"code39", nullptr, "Code39", text};
        CHECK(readsOnly(readCodes(shoot(scene, 0.7, 3.0, 15), options()), s, text));
    }
}

void testSeveralCodes() {
    std::cout << "-- testSeveralCodes\n";
    cv::Mat scene = background(1000, 800, false, 9);
    Drawing d;
    d.quiet = 6.0;
    d.center = {200, 200};
    drawCode(kQr, d, &scene);
    d.center = {750, 200};
    d.angle_deg = 45.0;
    drawCode(kDataMatrix, d, &scene);
    d.center = {500, 580};
    d.angle_deg = 20.0;
    d.module = 3.0;
    drawCode(kCode128, d, &scene);
    const cv::Mat image = shoot(scene, 0.7, 3.0, 10);
    Options o = options();
    o.max_codes = 5;
    std::vector<std::string> texts;
    for (const Result& r : readCodes(image, o)) texts.push_back(r.text);
    std::sort(texts.begin(), texts.end());
    CHECK((texts == std::vector<std::string>{"OI-128-36", "OI-DM-0036", "OI-QR-0036"}));

    o.max_codes = 2;
    CHECK(readCodes(image, o).size() == 2);

    // 没勾的码制不读。
    o.max_codes = 5;
    o.symbologies = oi::code::kDataMatrix;
    const auto matrix = readCodes(image, o);
    CHECK(matrix.size() == 1 && matrix[0].text == "OI-DM-0036");
    CHECK(matrix.size() == 1 && matrix[0].class_id == 1);
    o.symbologies = oi::code::kPdf417 | oi::code::kEanUpc;
    CHECK(readCodes(image, o).empty());
}

// 标签上几条一维码上下挨着，内容不同，斜着放。
void testStackedBars() {
    std::cout << "-- testStackedBars\n";
    for (const double angle : {0.0, 24.0}) {
        cv::Mat scene(800, 1000, CV_8UC1, cv::Scalar(205));
        const double rad = angle * CV_PI / 180.0;
        const cv::Point2d down(std::sin(rad), std::cos(rad));
        Drawing d;
        d.angle_deg = angle;
        d.module = 3.0;
        d.bar_modules = 20.0;  // 条高 60 像素，码和码之间空 14 像素
        d.quiet = -1.0;
        d.contrast = 160.0;
        const std::vector<std::string>* codes[] = {&kCode128, &kCode39, &kEan13, &kItf};
        std::vector<cv::Point2d> centers;
        for (int i = 0; i < 4; ++i) {
            d.center = cv::Point2d(500, 400) + down * (74.0 * (i - 1.5));
            centers.push_back(d.center);
            drawCode(*codes[i], d, &scene);
        }
        Options o = options();
        o.max_codes = 10;
        const auto results = readCodes(shoot(scene, 0.7, 3.0, 17), o);
        std::vector<std::string> texts;
        for (const Result& r : results) {
            texts.push_back(r.text);
            // 每个的框只框住自己那一条。
            const cv::Point2d c = (r.corners[0] + r.corners[2]) * 0.5;
            double nearest = 1e9;
            for (const auto& center : centers) nearest = std::min(nearest, cv::norm(c - center));
            CHECK(nearest < 12.0);
            CHECK(cv::norm(r.corners[3] - r.corners[0]) < 80.0);
        }
        std::sort(texts.begin(), texts.end());
        const std::vector<std::string> expected = {"12345678901231", "6901234567892", "OI-128-36",
                                                   "OI-39"};
        if (texts != expected) {
            for (const auto& t : texts) std::cerr << "  " << angle << ": " << t << "\n";
        }
        CHECK(texts == expected);
    }
}

// 一块有纹理的金属上打了两个点阵码：读到一个以后还要接着找另一个。
void testTwoDotCodes() {
    std::cout << "-- testTwoDotCodes\n";
    cv::Mat scene = background(900, 700, true, 18);
    Drawing d;
    d.dots = true;
    d.quiet = -1.0;
    d.module = 9.0;
    d.contrast = 75.0;
    d.center = {450, 350};
    drawCode(kDataMatrix, d, &scene);
    d.center = {720, 180};
    drawCode(kGs1, d, &scene);
    Options o = options();
    o.max_codes = 5;
    CHECK(readCodes(shoot(scene, 0.7, 4.0, 19), o).size() == 2);
}

// 点阵码旁边有一张黑白分明的标签、画面边上是工件外面的黑底：它们的灰度变化比点阵码大几十倍，
// 点阵码不能因此被当成底纹跳过去。
void testDotsBesideLabel() {
    std::cout << "-- testDotsBesideLabel\n";
    for (const double module : {8.0, 11.0, 14.0}) {
        cv::Mat scene = background(1200, 900, true, 22);
        Drawing d;
        d.center = {500, 480};
        d.angle_deg = -20.0;
        d.module = module;
        d.contrast = 60.0;
        d.quiet = -1.0;
        d.dots = true;
        drawCode(kDataMatrix, d, &scene);
        Drawing label;
        label.center = {980, 200};
        label.quiet = 4.0;
        label.contrast = 190.0;
        drawCode(kQr, label, &scene);
        scene.colRange(0, 150).setTo(10);
        const cv::Mat image = shoot(scene, 0.7, 4.0, 23);
        const auto dots = readCodes(image, options(oi::code::kDataMatrix));
        CHECK(readsOnly(dots, kSamples[1], "module " + std::to_string(module)));
        Options o = options();
        o.max_codes = 5;
        CHECK(readCodes(image, o).size() == 2);
    }
}

void testTextStyle() {
    std::cout << "-- testTextStyle\n";
    cv::Mat scene = background(800, 600, false, 11);
    drawCode(kGs1, Drawing{}, &scene);
    const auto read = [&](TextStyle style) {
        Options o = options(oi::code::kDataMatrix);
        o.text_style = style;
        const auto results = readCodes(scene, o);
        return results.empty() ? std::string("(nothing)") : results[0].text;
    };
    CHECK(read(TextStyle::kReadable) == "(01)06901234567892(10)A36");
    CHECK(read(TextStyle::kRaw) == "010690123456789210A36");
    CHECK(read(TextStyle::kEscaped) == "010690123456789210A36");
    CHECK(read(TextStyle::kHex).rfind("30 31 30 36", 0) == 0);
}

void testQuality() {
    std::cout << "-- testQuality\n";
    cv::Mat scene = background(800, 600, false, 12);
    const auto corners = drawCode(kQr, Drawing{}, &scene);
    const auto clean = readCodes(scene, options());
    CHECK(clean.size() == 1 && clean[0].quality > 0.99f);
    // 右下角（没有定位图案的那个）弄脏一块。
    const cv::Point stain(static_cast<int>(corners[2].x) - 20, static_cast<int>(corners[2].y) - 20);
    cv::circle(scene, stain, 9, cv::Scalar(90), cv::FILLED);
    const auto dirty = readCodes(scene, options());
    CHECK(dirty.size() == 1 && dirty[0].text == "OI-QR-0036");
    CHECK(dirty.size() == 1 && dirty[0].quality < 0.99f);

    cv::Mat linear = background(800, 600, false, 12);
    Drawing d;
    d.module = 3.0;
    drawCode(kCode128, d, &linear);
    const auto bars = readCodes(linear, options());
    CHECK(bars.size() == 1 && bars[0].quality == 1.0f);
}

// 输入是调用方的图：一步一步处理时不能改到它；也可能是大图里的一块，行与行不连着。
void testInputUntouched() {
    std::cout << "-- testInputUntouched\n";
    Drawing d;
    d.dots = true;
    d.quiet = -1.0;
    d.module = 9.0;
    cv::Mat scene = background(900, 700, true, 13);
    drawCode(kDataMatrix, d, &scene);
    const cv::Mat image = shoot(scene, 0.7, 4.0, 14);
    const cv::Mat before = image.clone();
    const cv::Mat part = image(cv::Rect(50, 40, 800, 600));
    const auto results = readCodes(part, options(kAll, Effort::kThorough));
    CHECK(results.size() == 1 && results[0].text == "OI-DM-0036");
    readCodes(background(900, 700, true, 15), options(kAll, Effort::kThorough));
    CHECK(cv::norm(image, before, cv::NORM_INF) == 0.0);
}

// 到时间就停：不检查具体用了多久，只检查比不限时间少做了很多。
void testTimeout() {
    std::cout << "-- testTimeout\n";
    cv::Mat scene = background(1600, 1200, true, 16);
    const auto measure = [&](int timeout_ms) {
        Options o = options();
        o.timeout_ms = timeout_ms;
        const auto start = std::chrono::steady_clock::now();
        CHECK(readCodes(scene, o).empty());
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    CHECK(measure(1) < 0.5 * measure(0));
}

void bench() {
    struct Scene {
        const char* name;
        cv::Mat image;
    };
    std::vector<Scene> scenes;
    const auto add = [&](const char* name, const std::vector<std::string>* modules, Drawing d,
                         bool metal) {
        cv::Mat scene = background(2448, 2048, metal, 20);
        d.center = {1300, 1100};
        if (modules != nullptr) drawCode(*modules, d, &scene);
        scenes.push_back({name, shoot(scene, 0.7, 4.0, 21)});
    };
    Drawing print;
    print.module = 6.0;
    print.angle_deg = 17.0;
    Drawing dots = print;
    dots.dots = true;
    dots.quiet = -1.0;
    dots.module = 12.0;
    dots.contrast = 75.0;
    add("QR, printed", &kQr, print, false);
    add("Code 128, tilted", &kCode128, print, false);
    add("Data Matrix, dots", &kDataMatrix, dots, true);
    add("no code, brushed metal", nullptr, print, true);
    const std::pair<const char*, Effort> efforts[] = {
        {"fast", Effort::kFast}, {"standard", Effort::kStandard}, {"thorough", Effort::kThorough}};
    for (const Scene& s : scenes) {
        for (const auto& [name, effort] : efforts) {
            Options o;
            o.effort = effort;
            o.timeout_ms = 0;
            double best = 1e9;
            std::size_t found = 0;
            for (int i = 0; i < 3; ++i) {
                const auto start = std::chrono::steady_clock::now();
                found = readCodes(s.image, o).size();
                const std::chrono::duration<double, std::milli> ms =
                    std::chrono::steady_clock::now() - start;
                best = std::min(best, ms.count());
            }
            std::cout << std::left << std::setw(24) << s.name << std::setw(10) << name
                      << (found > 0 ? "read     " : "nothing  ") << std::fixed
                      << std::setprecision(0) << best << " ms\n";
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        bench();
        return 0;
    }
    testAnyAngle();
    testHardPrints();
    testDotPeened();
    testNoCode();
    testEvenStripes();
    testEvenLookingEan13();
    testNoWrongEan13();
    testLooksLikeEan();
    testNoPartialItf();
    testPlainCode39();
    testSeveralCodes();
    testStackedBars();
    testTwoDotCodes();
    testDotsBesideLabel();
    testTextStyle();
    testQuality();
    testInputUntouched();
    testTimeout();
    if (g_failures == 0) std::cout << "all code reader tests passed\n";
    return g_failures;
}
