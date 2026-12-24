// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// read.ocr_font、read.ocr_font_fixtured 的测试（任务 037）。字用 OpenCV 自带的线条字体现画：
// 先教一张，再读明暗、大小、角度、噪声不一样的另一张。退出码 = 失败的检查数。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <system_error>
#include <vector>

#include "oi/cv_bridge.h"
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
#define CHECK_TEXT(actual, wanted)                                                         \
    do {                                                                                   \
        const std::string got = (actual);                                                  \
        if (got != (wanted)) {                                                             \
            ++g_failures;                                                                  \
            std::cerr << __FILE__ << ":" << __LINE__ << ": got \"" << got << "\", wanted " \
                      << (wanted) << "\n";                                                 \
        }                                                                                  \
    } while (0)

bool near(double a, double b, double tol) { return std::isfinite(a) && std::fabs(a - b) <= tol; }

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// ---------- 画字 ----------

struct Style {
    double paper = 200.0;
    double ink = 50.0;
    double scale = 1.3;  // 1.3 时大写字母约 28 像素高
    int thickness = 3;
};

int textWidth(const std::string& text, const Style& style) {
    int baseline = 0;
    return cv::getTextSize(text, cv::FONT_HERSHEY_DUPLEX, style.scale, style.thickness, &baseline)
        .width;
}

// (x, y) 是第一个字的左下角。
void drawText(cv::Mat* image, const std::string& text, int x, int y, const Style& style = {}) {
    cv::putText(*image, text, {x, y}, cv::FONT_HERSHEY_DUPLEX, style.scale,
                cv::Scalar::all(style.ink), style.thickness, cv::LINE_AA);
}

cv::Mat paper(int width, int height, const Style& style = {}) {
    return cv::Mat(height, width, CV_8UC1, cv::Scalar::all(style.paper));
}

cv::Mat picture(const std::vector<std::string>& lines, const Style& style = {}) {
    const int step = static_cast<int>(60 * style.scale / 1.3);
    int width = 0;
    for (const std::string& line : lines) width = std::max(width, textWidth(line, style));
    cv::Mat image = paper(width + 60, step * static_cast<int>(lines.size()) + 40, style);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        drawText(&image, lines[i], 30, step * static_cast<int>(i + 1), style);
    }
    return image;
}

// 绕中心逆时针转，图放大到装得下。
cv::Mat rotate(const cv::Mat& image, double angle_deg) {
    const int side = static_cast<int>(std::hypot(image.cols, image.rows)) + 20;
    cv::Mat map = cv::getRotationMatrix2D(
        {static_cast<float>(image.cols - 1) / 2.0f, static_cast<float>(image.rows - 1) / 2.0f},
        angle_deg, 1.0);
    map.at<double>(0, 2) += (side - image.cols) / 2.0;
    map.at<double>(1, 2) += (side - image.rows) / 2.0;
    cv::Mat out;
    cv::warpAffine(image, out, map, {side, side}, cv::INTER_LINEAR, cv::BORDER_REPLICATE);
    return out;
}

cv::Mat addNoise(const cv::Mat& image, double sigma, std::uint64_t seed) {
    cv::Mat noise(image.size(), CV_16S), sum;
    cv::RNG rng(seed);
    rng.fill(noise, cv::RNG::NORMAL, 0.0, sigma);
    image.convertTo(sum, CV_16S);
    sum += noise;
    sum.convertTo(sum, CV_8U);
    return sum;
}

// 5×7 点阵，每个点一个小圆。
cv::Mat dotPicture(const std::string& digits, int pitch) {
    static const char* const kDigits[10] = {
        "01110100011001110101110011000101110", "00100011000010000100001000010001110",
        "01110100010000100010001000100011111", "11111000100010000010000011000101110",
        "00010001100101010010111110001000010", "11111100001111000001000011000101110",
        "00110010001000011110100011000101110", "11111000010001000100010000100001000",
        "01110100011000101110100011000101110", "01110100011000101111000010001001100"};
    cv::Mat image(pitch * 7 + 60, static_cast<int>(digits.size()) * pitch * 6 + 60, CV_8UC1,
                  cv::Scalar::all(200));
    for (std::size_t i = 0; i < digits.size(); ++i) {
        for (int k = 0; k < 35; ++k) {
            if (kDigits[digits[i] - '0'][k] != '1') continue;
            const cv::Point center(30 + (static_cast<int>(i) * 6 + k % 5) * pitch,
                                   30 + (k / 5) * pitch);
            cv::circle(image, center, 2, cv::Scalar::all(60), cv::FILLED, cv::LINE_AA);
        }
    }
    return image;
}

// ---------- 跑算子 ----------

oi::Registry g_registry;
fs::path g_dir;

struct Result {
    oi::Status status;
    std::vector<oi::Detection> lines;
    std::vector<oi::Detection> chars;
    std::int64_t count = -1;
    std::string text;
    std::string glyphs;
};

Result run(const cv::Mat& image, const oi::Params& params,
           const std::vector<oi::Pose2D>* poses = nullptr) {
    Result r;
    const auto op =
        g_registry.create(poses != nullptr ? "read.ocr_font_fixtured" : "read.ocr_font");
    if (op == nullptr) {
        r.status = {oi::StatusCode::kNotFound, "operator is not registered"};
        return r;
    }
    r.status = op->init(params);
    if (!r.status.ok()) return r;
    oi::Context ctx;
    oi::Image input;
    r.status = oi::fromMat(image, &input);
    if (!r.status.ok()) return r;
    ctx.set("image", input);
    std::vector<std::string> inputs = {"image"};
    if (poses != nullptr) {
        ctx.set("poses", *poses);
        inputs.push_back("poses");
    }
    const std::vector<std::string> outputs = {"lines", "count", "text", "chars", "glyphs"};
    // 跑两次：缓冲复用不能影响结果。
    for (int i = 0; i < 2 && r.status.ok(); ++i) r.status = op->run(ctx, inputs, outputs);
    if (!r.status.ok()) return r;
    if (const auto* v = ctx.get<std::vector<oi::Detection>>("lines")) r.lines = *v;
    if (const auto* v = ctx.get<std::vector<oi::Detection>>("chars")) r.chars = *v;
    if (const auto* v = ctx.get<std::int64_t>("count")) r.count = *v;
    if (const auto* v = ctx.get<std::string>("text")) r.text = *v;
    if (const auto* v = ctx.get<std::string>("glyphs")) r.glyphs = *v;
    CHECK(r.count == static_cast<std::int64_t>(r.lines.size()));
    return r;
}

std::string writeFile(const std::string& name, const std::string& content) {
    const fs::path path = g_dir / fs::u8path(name);
    std::ofstream(path, std::ios::binary) << content;
    return path.u8string();
}

std::string fontFile(const std::string& name, const std::string& glyphs) {
    return writeFile(name, R"({"format":"openinspect.ocr_font","version":1,"name":"t","glyphs":)" +
                               glyphs + "}");
}

std::string joined(const std::vector<oi::Detection>& chars) {
    std::string text;
    for (const oi::Detection& c : chars) text += c.text;
    return text;
}

// 教一张图，返回字模文件的路径。
std::string teach(const std::string& name, const cv::Mat& image,
                  const std::vector<std::string>& lines, oi::Params params = {}) {
    std::string text, plain;
    for (const std::string& line : lines) {
        if (!text.empty()) text += '\n';
        text += line;
        for (const char c : line) {
            if (c != ' ') plain += c;
        }
    }
    params["teach"] = true;
    params["teach_text"] = text;
    const Result r = run(image, params);
    CHECK(r.status.ok());
    CHECK_TEXT(joined(r.chars), plain);
    return fontFile(name, r.glyphs);
}

const std::vector<std::string> kAlphabet = {"0123456789", "ABCDEFGHJKLM", "NPQRSTUVWXYZ",
                                            "1-2/3:4.5"};
std::string g_font;  // 教过 kAlphabet 的字模

// ---------- 测试 ----------

void testReadsWhatWasTaught() {
    // 换大小、反过来的明暗、加噪声、歪一点，都要读对。
    const std::vector<std::string> lines = {"BAT 7Q26Z", "EXP 2027-12-25", "SN 3841/0596"};
    const std::string wanted = "BAT 7Q26Z\nEXP 2027-12-25\nSN 3841/0596";
    const oi::Params params = {{"font_path", g_font}};
    CHECK_TEXT(run(picture(lines), params).text, wanted);

    Style big;
    big.scale = 2.6;
    big.thickness = 6;
    CHECK_TEXT(run(picture(lines, big), params).text, wanted);
    Style small;
    small.scale = 0.9;
    small.thickness = 2;
    CHECK_TEXT(run(picture(lines, small), params).text, wanted);

    Style light;
    light.paper = 60;
    light.ink = 140;
    CHECK_TEXT(run(addNoise(picture(lines, light), 6.0, 1), params).text, wanted);
    CHECK_TEXT(run(rotate(picture(lines), 3.5), params).text, wanted);
    CHECK_TEXT(run(rotate(picture(lines), -4.0), params).text, wanted);

    // 明暗写死了就不猜；写反了什么也读不对。
    CHECK_TEXT(
        run(picture(lines, light), {{"font_path", g_font}, {"polarity", std::string("light")}})
            .text,
        wanted);
    CHECK(run(picture(lines, light), {{"font_path", g_font}, {"polarity", std::string("dark")}})
              .text != wanted);
}

void testUnevenLight() {
    // 左边暗右边亮，右边的字比左边的背景还亮。
    cv::Mat image = picture({"BAT 7Q26Z 11:27"});
    for (int y = 0; y < image.rows; ++y) {
        for (int x = 0; x < image.cols; ++x) {
            const double gain = 0.25 + 1.0 * x / image.cols;
            image.at<std::uint8_t>(y, x) =
                cv::saturate_cast<std::uint8_t>(image.at<std::uint8_t>(y, x) * gain);
        }
    }
    CHECK_TEXT(run(image, {{"font_path", g_font}}).text, "BAT 7Q26Z 11:27");
}

void testPixelFormats() {
    const cv::Mat gray = picture({"BAT 7Q26Z"});
    const oi::Params params = {{"font_path", g_font}};
    cv::Mat other;
    cv::cvtColor(gray, other, cv::COLOR_GRAY2BGR);
    CHECK_TEXT(run(other, params).text, "BAT 7Q26Z");
    cv::cvtColor(gray, other, cv::COLOR_GRAY2BGRA);
    CHECK_TEXT(run(other, params).text, "BAT 7Q26Z");
    gray.convertTo(other, CV_16U, 257.0);
    CHECK_TEXT(run(other, params).text, "BAT 7Q26Z");
    gray.convertTo(other, CV_32F, 1.0 / 255.0);
    CHECK_TEXT(run(other, params).text, "BAT 7Q26Z");
}

void testResultGeometry() {
    // 一行在图上的位置：字框贴着墨。
    cv::Mat image = paper(500, 200);
    drawText(&image, "BAT 42", 120, 110);
    cv::Mat ink = image < 125;
    const cv::Rect truth = cv::boundingRect(ink);
    const Result r = run(image, {{"font_path", g_font}});
    CHECK(r.lines.size() == 1);
    if (r.lines.size() != 1) return;
    const oi::Detection& line = r.lines[0];
    CHECK(line.class_id == 0 && line.class_name == "text");
    CHECK(line.box.kind == oi::Region::Kind::kRotatedRect);
    CHECK(near(line.box.cx, truth.x + (truth.width - 1) / 2.0, 1.0));
    CHECK(near(line.box.cy, truth.y + (truth.height - 1) / 2.0, 1.0));
    CHECK(near(line.box.width, truth.width, 2.0) && near(line.box.height, truth.height, 2.0));
    CHECK(near(line.box.angle_deg, 0.0, 0.3));
    CHECK(line.contours.size() == 1 && line.contours[0].size() == 4);

    // 每个字也有自己的框，行的得分是最没把握的字的得分。
    CHECK_TEXT(joined(r.chars), "BAT42");
    float lowest = 1.0f;
    for (std::size_t i = 0; i < r.chars.size(); ++i) {
        const oi::Detection& c = r.chars[i];
        CHECK(c.class_name == "char" && c.confidence > 0.8f && c.confidence <= 1.0f);
        CHECK(i == 0 || c.box.cx > r.chars[i - 1].box.cx);
        lowest = std::min(lowest, c.confidence);
    }
    CHECK(line.confidence == lowest);
    CHECK(r.glyphs.empty());

    // 放大的图也换算回原图；歪着的字框跟着歪。
    const cv::Mat turned = rotate(image, 4.0);
    const Result t = run(turned, {{"font_path", g_font}});
    CHECK_TEXT(t.text, "BAT 42");
    if (t.lines.size() != 1) return;
    CHECK(near(t.lines[0].box.angle_deg, 4.0, 0.6));
    const cv::Rect tilted = cv::boundingRect(cv::Mat(turned < 125));
    CHECK(near(t.lines[0].box.cx, tilted.x + (tilted.width - 1) / 2.0, 1.5));
    CHECK(near(t.lines[0].box.cy, tilted.y + (tilted.height - 1) / 2.0, 1.5));
    CHECK(near(t.lines[0].box.width, truth.width, 3.0));
}

void testRegion() {
    cv::Mat image = paper(900, 700);
    drawText(&image, "ABC 123", 60, 120);
    drawText(&image, "XYZ 789", 500, 120);
    drawText(&image, "BAT 42", 60, 172);  // 紧挨着上一行
    const cv::Rect truth = cv::boundingRect(cv::Mat(image(cv::Rect(0, 60, 450, 72)) < 125));
    oi::Params params = {{"font_path", g_font},
                         {"center_x", truth.x + (truth.width - 1) / 2.0},
                         {"center_y", 60 + truth.y + (truth.height - 1) / 2.0},
                         {"width", static_cast<double>(truth.width)},
                         {"height", static_cast<double>(truth.height)}};
    // 区域贴着字的边，旁边的字不读。
    CHECK_TEXT(run(image, params).text, "ABC 123");
    // 只框住前几个字：后面紧挨着的不读，连半个也不读。
    const double cut = 60 + textWidth("ABC 1", {});
    oi::Params left = params;
    left["center_x"] = (truth.x + cut) / 2.0;
    left["width"] = cut - truth.x;
    CHECK_TEXT(run(image, left).text, "ABC 1");

    // 斜着、倒着的区域：它的方向就是读的方向。
    for (const double angle : {30.0, 90.0, 180.0, -120.0}) {
        const cv::Mat turned = rotate(image, angle);
        const double rad = angle * CV_PI / 180.0;
        const double dx = std::get<double>(params["center_x"]) - (image.cols - 1) / 2.0;
        const double dy = std::get<double>(params["center_y"]) - (image.rows - 1) / 2.0;
        // rotate() 把图中心放到新图里的位置：getRotationMatrix2D 的中心加上平移。
        const double cx = (image.cols - 1) / 2.0 + (turned.cols - image.cols) / 2.0;
        const double cy = (image.rows - 1) / 2.0 + (turned.rows - image.rows) / 2.0;
        oi::Params p = params;
        p["center_x"] = cx + std::cos(rad) * dx + std::sin(rad) * dy;
        p["center_y"] = cy - std::sin(rad) * dx + std::cos(rad) * dy;
        p["angle_deg"] = angle;
        const Result r = run(turned, p);
        CHECK_TEXT(r.text, "ABC 123");
        if (r.lines.size() != 1) continue;
        CHECK(near(std::remainder(r.lines[0].box.angle_deg - angle, 360.0), 0.0, 0.6));
        CHECK(near(r.lines[0].box.cx, std::get<double>(p["center_x"]), 1.5));
        CHECK(near(r.lines[0].box.cy, std::get<double>(p["center_y"]), 1.5));
    }

    // 区域整个在图外：没有字，不是错误。
    params["center_x"] = 5000.0;
    const Result r = run(image, params);
    CHECK(r.status.ok() && r.lines.empty() && r.text.empty());
}

void testFollowsPose() {
    cv::Mat image = paper(900, 700);
    drawText(&image, "ABC 123", 300, 400);
    drawText(&image, "XYZ 789", 300, 200);
    const oi::Params params = {{"font_path", g_font}, {"center_x", 75.0},
                               {"center_y", -12.0},   {"width", 200.0},
                               {"height", 50.0},      {"pose_index", std::int64_t{1}}};
    oi::Pose2D far, pose;
    far.x_px = 10;
    pose.x_px = 300;
    pose.y_px = 400;
    std::vector<oi::Pose2D> poses = {far, pose};
    CHECK_TEXT(run(image, params, &poses).text, "ABC 123");
    poses[1].y_px = 200;
    CHECK_TEXT(run(image, params, &poses).text, "XYZ 789");
    // 没有定位到：没有字，不是错误。
    poses.pop_back();
    const Result r = run(image, params, &poses);
    CHECK(r.status.ok() && r.count == 0 && r.text.empty());
}

void testTeachingFromNothing() {
    // 没有字模、也没说图上是什么：照空的地方分开，全是 ?。
    const cv::Mat image = picture({"BAT 42", "7Q"});
    Result r = run(image, {{"teach", true}});
    CHECK(r.status.ok());
    CHECK_TEXT(r.text, "??? ??\n??");
    CHECK(r.chars.size() == 7);
    CHECK(contains(r.glyphs, R"("char":"?")") && contains(r.glyphs, R"("pixels":[)"));

    // 说了图上是什么就标上；空格不算字，换行可以是 Windows 的。
    r = run(image, {{"teach", true}, {"teach_text", std::string("BAT42\r\n7 Q")}});
    CHECK_TEXT(joined(r.chars), "BAT427Q");
    // 行数对不上：不乱标。
    // 多按的回车不算一行。
    r = run(image, {{"teach", true}, {"teach_text", std::string("\nBAT42\n\n7 Q\n")}});
    CHECK_TEXT(r.text, "BAT 42\n7Q");
    r = run(image, {{"teach", true}, {"teach_text", std::string("BAT42\n7Q\nAB")}});
    CHECK_TEXT(joined(r.chars), "???????");
    // 字数比图上的多：也不乱标。
    r = run(picture({"I I"}), {{"teach", true}, {"teach_text", std::string("ABCDEFGH")}});
    CHECK_TEXT(joined(r.chars), "??");
    // 不教字时 teach_text 不起作用。
    r = run(image, {{"teach_text", std::string("BAT42\n7Q")}});
    CHECK_TEXT(r.text, "??? ??\n??");

    // 有个脏点凑成的行：标在最宽的行上。
    cv::Mat dirty = paper(400, 200);
    cv::rectangle(dirty, {30, 20}, {40, 45}, cv::Scalar::all(50), cv::FILLED);
    drawText(&dirty, "BAT42", 60, 140);
    r = run(dirty, {{"teach", true}, {"teach_text", std::string("BAT42")}});
    CHECK_TEXT(r.text, "BAT42");
}

void testTouchingAndBroken() {
    // 字和字连着：教的时候按字数切开，读的时候按字模切开。
    const auto touching = [](const std::string& text) {
        cv::Mat image = paper(500, 120);
        int x = 30;
        for (const char c : text) {
            const std::string one(1, c);
            drawText(&image, one, x, 80);
            x += textWidth(one, {}) - 5;
        }
        return image;
    };
    cv::Mat labels;
    CHECK(cv::connectedComponents(touching("EXP208"), labels) < 7);  // 真的连着
    const std::string font = teach("touching.json", touching("EXP208"), {"EXP208"});
    CHECK_TEXT(run(touching("802PXE"), {{"font_path", font}}).text, "802PXE");
    CHECK_TEXT(run(touching("802P"), {{"font_path", g_font}}).text, "802P");

    // 笔画断了：0 和 H 从中间竖着断开，还是一个字。
    cv::Mat broken = picture({"T0H4"});
    const cv::Mat ink = broken < 125;
    cv::Mat stats, centers;
    CHECK(cv::connectedComponentsWithStats(ink, labels, stats, centers) == 5);
    for (int i = 1; i < 5; ++i) {
        const cv::Rect box(stats.at<int>(i, 0), stats.at<int>(i, 1), stats.at<int>(i, 2),
                           stats.at<int>(i, 3));
        if (box.x < 45 || box.x > 100) continue;
        broken(cv::Rect(box.x + box.width / 2, 0, 2, broken.rows)).setTo(200);
    }
    CHECK(cv::connectedComponents(broken < 125, labels) == 7);  // 真的断了
    CHECK_TEXT(run(broken, {{"font_path", g_font}}).text, "T0H4");
}

void testUnknownCharacters() {
    // 没教过的字读成 ?，不能悄悄换成像的。
    const std::string digits = teach("digits.json", picture({"0123456789"}), {"0123456789"});
    Result r = run(picture({"42K7R1"}), {{"font_path", digits}});
    CHECK_TEXT(r.text, "42?7?1");
    CHECK(r.lines.size() == 1 && r.lines[0].confidence < 0.5f);
    // 整行都不认识，说明不是字。
    r = run(picture({"KWM", "4217"}), {{"font_path", digits}});
    CHECK_TEXT(r.text, "4217");
}

void testCharset() {
    // O 只有一笔的差别。限定数字以后读成 0，A 不在里面，读成 ?。
    const std::string font = teach("ovals.json", picture({"0O8BA123"}), {"0O8BA123"});
    CHECK_TEXT(run(picture({"1O2B3"}), {{"font_path", font}}).text, "1O2B3");
    const oi::Params digits = {
        {"font_path", font}, {"charset", std::string("0-9")}, {"min_score", 0.2}};
    CHECK_TEXT(run(picture({"1O23"}), digits).text, "1023");
    CHECK_TEXT(run(picture({"12A3"}), digits).text, "12?3");
}

void testPositionInTheLine() {
    // 逗号和撇号、短横和下划线，形状一样，靠高低分。
    const std::string font = teach("marks.json", picture({"A'B,C-D_E.F"}), {"A'B,C-D_E.F"});
    CHECK_TEXT(run(picture({"B,A'C_D-E.F"}), {{"font_path", font}}).text, "B,A'C_D-E.F");
    // 小写和大写的 o、s、x：和高的字在一行时分得开。
    const std::string both =
        teach("cases.json", picture({"OSXVZ019", "osxvzhkl"}), {"OSXVZ019", "osxvzhkl"});
    CHECK_TEXT(run(picture({"hOoSkszXxlZV0v"}), {{"font_path", both}}).text, "hOoSkszXxlZV0v");
    // 大多是矮的小写字母时，按它们估的字高偏小，也要读对。
    CHECK_TEXT(run(picture({"osxvosxv0h9"}), {{"font_path", both}}).text, "osxvosxv0h9");
}

void testStretched() {
    // 打印的走速和教的时候不一样，整行一起变宽：不扣分，照样有把握。
    const cv::Mat image = picture({"BAT7Q26Z"});
    cv::Mat wide;
    cv::resize(image, wide, {}, 1.4, 1.0, cv::INTER_LINEAR);
    const Result r = run(wide, {{"font_path", g_font}});
    CHECK_TEXT(r.text, "BAT7Q26Z");
    CHECK(r.lines.size() == 1 && r.lines[0].confidence > 0.9f);
}

void testDotMatrix() {
    const oi::Params dots = {{"dot_pitch", 8.0}};
    const std::string font = teach("dots.json", dotPicture("0123456789", 8), {"0123456789"}, dots);
    CHECK_TEXT(run(dotPicture("7302918546", 8), {{"font_path", font}, {"dot_pitch", 8.0}}).text,
               "7302918546");
    // 不说是点阵字就是一堆点。
    CHECK(run(dotPicture("7302918546", 8), {{"font_path", font}}).text != "7302918546");
}

void testSpaces() {
    // 1 的两边本来就空，不能当成空格。
    CHECK_TEXT(run(picture({"11 1171 4"}), {{"font_path", g_font}}).text, "11 1171 4");
}

void testHeightLimits() {
    cv::Mat image = paper(700, 260);
    drawText(&image, "BAT 42", 30, 60);
    Style big;
    big.scale = 3.0;
    big.thickness = 7;
    drawText(&image, "EXP 7", 30, 210, big);
    // 大的约 65 像素高，小的约 28。
    CHECK_TEXT(run(image, {{"font_path", g_font}, {"min_height", 45.0}}).text, "EXP 7");
    CHECK_TEXT(run(image, {{"font_path", g_font}, {"max_height", 45.0}}).text, "BAT 42");
}

void testNoText() {
    const oi::Params params = {{"font_path", g_font}};
    for (const cv::Mat& image :
         {paper(300, 200), addNoise(paper(300, 200), 8.0, 7), cv::Mat(1, 1, CV_8UC1, cv::Scalar(9)),
          cv::Mat(3, 400, CV_8UC1, cv::Scalar(9))}) {
        const Result r = run(image, params);
        CHECK(r.status.ok() && r.count == 0 && r.text.empty() && r.chars.empty());
    }
    CHECK_TEXT(run(paper(300, 200), {{"teach", true}}).glyphs, "[]");
    // 一条长线、一个框不是字，也不影响旁边的字。
    cv::Mat image = picture({"BAT 7Q26Z"});
    cv::copyMakeBorder(image, image, 30, 30, 30, 30, cv::BORDER_CONSTANT, cv::Scalar::all(200));
    cv::rectangle(image, {10, 10}, {image.cols - 11, image.rows - 11}, cv::Scalar::all(50), 2);
    CHECK_TEXT(run(image, params).text, "BAT 7Q26Z");
}

void testBadFonts() {
    const cv::Mat image = picture({"1"});
    const auto message = [&](const std::string& path) {
        const Result r = run(image, {{"font_path", path}});
        CHECK(!r.status.ok());
        return r.status.message();
    };
    CHECK(contains(message((g_dir / "missing.json").u8string()), "cannot read"));
    // 内容的检查在 oi_ocr_font_file_tests 里，这里只看错误带着文件名传出来。
    const std::string bad = message(fontFile("bad.json", "[7]"));
    CHECK(contains(bad, "bad.json: glyphs[0]"));
    CHECK(run(image, {{"font_path", fontFile("empty.json", "[]")}}).status.ok());
    // 中文文件名。
    const fs::path chinese = g_dir / fs::u8path("喷码机.json");
    fs::copy_file(fs::u8path(g_font), chinese);
    CHECK_TEXT(run(picture({"A1"}), {{"font_path", chinese.u8string()}}).text, "A1");
}

void testBadParams() {
    const cv::Mat image = picture({"1"});
    const auto invalid = [&](const std::string& key, const oi::ParamValue& value,
                             const std::string& what) {
        const Result r = run(image, {{"font_path", g_font}, {key, value}});
        CHECK(r.status.code() == oi::StatusCode::kInvalidArgument);
        CHECK(contains(r.status.message(), what));
    };
    invalid("polarity", std::string("red"), "polarity");
    invalid("charset", std::string("9-0"), "backwards");
    invalid("charset", std::string("%"), "no character");
    invalid("charset", std::string("\xff"), "UTF-8");
    invalid("min_score", 1.5, "min_score");
    invalid("dot_pitch", -1.0, "dot_pitch");
    invalid("min_height", 1.0, "min_height");
    invalid("max_height", 5.0, "max_height");
    invalid("teach", std::string("yes"), "teach");
    invalid("width", -1.0, "width");
    const Result r = run(image, {{"teach", true}, {"teach_text", std::string("\xff")}});
    CHECK(contains(r.status.message(), "teach_text"));

    // 没有 init、少了输入。
    const auto op = g_registry.create("read.ocr_font");
    if (op == nullptr) return;
    oi::Context ctx;
    const std::vector<std::string> outputs = {"a", "b", "c", "d", "e"};
    CHECK(op->run(ctx, {"image"}, outputs).code() == oi::StatusCode::kFailedPrecondition);
    CHECK(op->init({}).ok());
    CHECK(op->run(ctx, {"image"}, outputs).code() == oi::StatusCode::kInvalidArgument);
    CHECK(op->run(ctx, {"image"}, {"a"}).code() == oi::StatusCode::kInvalidArgument);
}

}  // namespace

int main() {
    std::error_code ec;
    g_dir = fs::temp_directory_path() /
            ("oi_read_ocr_font_" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(g_dir, ec);

    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_READ_OCR_FONT_PLUGIN_PATH, g_registry);
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return 1;
    }
    g_font = teach("alphabet.json", picture(kAlphabet), kAlphabet);
    testReadsWhatWasTaught();
    testUnevenLight();
    testPixelFormats();
    testResultGeometry();
    testRegion();
    testFollowsPose();
    testTeachingFromNothing();
    testTouchingAndBroken();
    testUnknownCharacters();
    testCharset();
    testPositionInTheLine();
    testStretched();
    testDotMatrix();
    testSpaces();
    testHeightLimits();
    testNoText();
    testBadFonts();
    testBadParams();

    fs::remove_all(g_dir, ec);
    if (g_failures == 0) std::cout << "all tests passed\n";
    return g_failures;
}
