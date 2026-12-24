// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读码插件（read.code、read.code_fixtured）的测试：参数、搜索区域、跟随定位、图像格式、输出顺序。
// 码读不读得出由 test_code_reader.cpp 查。
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "code_images.h"
#include "oi/cv_bridge.h"
#include "oi/plugin_loader.h"

namespace {

using namespace code_images;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct Output {
    oi::Status status = oi::Status::Ok();
    std::vector<oi::Detection> detections;
    std::int64_t count = -1;
    std::string text;
};

oi::Status initOnly(const oi::Registry& reg, const std::string& name, const oi::Params& params) {
    auto op = reg.create(name);
    if (op == nullptr) return {oi::StatusCode::kNotFound, "cannot create " + name};
    return op->init(params);
}

// poses 不为空指针时用 read.code_fixtured。
Output read(const oi::Registry& reg, const cv::Mat& image, oi::Params params,
            const std::vector<oi::Pose2D>* poses = nullptr) {
    Output out;
    if (params.count("timeout_ms") == 0) params["timeout_ms"] = std::int64_t{0};
    auto op = reg.create(poses != nullptr ? "read.code_fixtured" : "read.code");
    CHECK(op != nullptr);
    if (op == nullptr) return out;
    out.status = op->init(params);
    if (!out.status.ok()) return out;
    oi::Context ctx;
    oi::Image wrapped;
    CHECK(oi::fromMat(image, &wrapped).ok());
    ctx.set("image", wrapped);
    std::vector<std::string> inputs = {"image"};
    if (poses != nullptr) {
        ctx.set("poses", *poses);
        inputs.push_back("poses");
    }
    // 跑两次：第二次用的是第一次留下的缓冲，结果要一样。
    for (int i = 0; i < 2; ++i) {
        out.status = op->run(ctx, inputs, {"d", "n", "t"});
        if (!out.status.ok()) return out;
        const std::string before = out.text;
        out.detections = *ctx.get<std::vector<oi::Detection>>("d");
        out.count = *ctx.get<std::int64_t>("n");
        out.text = *ctx.get<std::string>("t");
        CHECK(i == 0 || out.text == before);
    }
    CHECK(out.count == static_cast<std::int64_t>(out.detections.size()));
    return out;
}

// 左上 QR，右上 Data Matrix，下面 Code 128。
cv::Mat threeCodes() {
    cv::Mat scene = background(900, 700, false, 1);
    Drawing d;
    d.quiet = 6.0;
    d.center = {180, 180};
    drawCode(kQr, d, &scene);
    d.center = {650, 190};
    drawCode(kDataMatrix, d, &scene);
    d.center = {450, 520};
    d.module = 3.0;
    drawCode(kCode128, d, &scene);
    return shoot(scene, 0.7, 3.0, 2);
}

void testOutputs(const oi::Registry& reg) {
    const cv::Mat image = threeCodes();
    const Output all = read(reg, image, {{"max_codes", std::int64_t{10}}});
    CHECK(all.status.ok());
    CHECK(all.count == 3);
    CHECK(all.text == "OI-QR-0036\nOI-DM-0036\nOI-128-36");

    // 单个码：各个字段。码转了 30 度。
    cv::Mat scene = background(800, 600, false, 3);
    Drawing d;
    d.angle_deg = 30.0;
    const auto corners = drawCode(kQr, d, &scene);
    const Output one = read(reg, scene, {});
    CHECK(one.count == 1 && one.text == "OI-QR-0036");
    if (one.count == 1) {
        const oi::Detection& det = one.detections[0];
        CHECK(det.text == "OI-QR-0036" && det.class_name == "QRCode" && det.class_id == 0);
        CHECK(det.confidence > 0.9f && det.confidence <= 1.0f);
        CHECK(det.box.kind == oi::Region::Kind::kRotatedRect);
        CHECK(std::abs(det.box.angle_deg - 30.0) < 1.5);
        CHECK(std::hypot(det.box.cx - 400.0, det.box.cy - 300.0) < 2.0);
        CHECK(std::abs(det.box.width - 105.0) < 4.0 && std::abs(det.box.height - 105.0) < 4.0);
        CHECK(det.contours.size() == 1 && det.contours[0].size() == 4);
        for (std::size_t i = 0; i < 4 && det.contours.size() == 1; ++i) {
            const auto& p = det.contours[0][i];
            CHECK(std::hypot(p.x - corners[i].x, p.y - corners[i].y) < 3.0);
        }
    }

    // 没有码不算出错。
    const Output none = read(reg, background(400, 300, false, 4), {});
    CHECK(none.status.ok() && none.count == 0 && none.text.empty());
}

void testRegion(const oi::Registry& reg) {
    const cv::Mat image = threeCodes();
    const auto within = [&](double x, double y, double w, double h, double angle) {
        const Output out = read(reg, image,
                                {{"center_x", x},
                                 {"center_y", y},
                                 {"width", w},
                                 {"height", h},
                                 {"angle_deg", angle},
                                 {"max_codes", std::int64_t{10}}});
        CHECK(out.status.ok());
        return out;
    };
    const Output right = within(650, 190, 220, 220, 0);
    CHECK(right.text == "OI-DM-0036");
    // 坐标换回了整张图。
    CHECK(right.count == 1 &&
          std::hypot(right.detections[0].box.cx - 650.0, right.detections[0].box.cy - 190.0) < 2.0);
    const Output turned = within(450, 520, 560, 160, 12);
    CHECK(turned.text == "OI-128-36");
    CHECK(turned.count == 1 && std::abs(turned.detections[0].box.angle_deg) < 2.0);
    CHECK(turned.count == 1 && std::hypot(turned.detections[0].box.cx - 450.0,
                                          turned.detections[0].box.cy - 520.0) < 5.0);
    CHECK(within(450, 340, 150, 100, 0).count == 0);
    CHECK(within(5000, 5000, 150, 100, 0).count == 0);
}

void testFixtured(const oi::Registry& reg) {
    // 码在工件上偏右 100，工件转了 40 度。旁边还有一个不该读的码。
    cv::Mat scene = background(900, 700, false, 5);
    const double rad = 40.0 * CV_PI / 180.0;
    oi::Pose2D pose;
    pose.x_px = 350.0;
    pose.y_px = 350.0;
    pose.angle_deg = 40.0;
    Drawing d;
    d.quiet = 5.0;
    d.angle_deg = 40.0;
    d.center = {350.0 + 100.0 * std::cos(rad), 350.0 - 100.0 * std::sin(rad)};
    drawCode(kDataMatrix, d, &scene);
    d.center = {720, 560};
    drawCode(kQr, d, &scene);
    const oi::Params params = {{"center_x", 100.0},
                               {"center_y", 0.0},
                               {"width", 160.0},
                               {"height", 160.0},
                               {"max_codes", std::int64_t{10}},
                               {"pose_index", std::int64_t{1}}};
    oi::Pose2D elsewhere;
    elsewhere.x_px = 100.0;
    elsewhere.y_px = 100.0;
    const std::vector<oi::Pose2D> poses = {elsewhere, pose};
    const Output out = read(reg, scene, params, &poses);
    CHECK(out.status.ok() && out.text == "OI-DM-0036");
    CHECK(out.count == 1 && std::abs(out.detections[0].box.angle_deg - 40.0) < 2.0);
    // 没有第 1 个位姿：什么也不读，不报错。
    const std::vector<oi::Pose2D> only_one = {pose};
    const Output missing = read(reg, scene, params, &only_one);
    CHECK(missing.status.ok() && missing.count == 0 && missing.text.empty());
}

void testImageFormats(const oi::Registry& reg) {
    cv::Mat gray = background(800, 600, false, 6);
    drawCode(kQr, Drawing{}, &gray);
    cv::Mat bgr, bgra, narrow, real;
    cv::cvtColor(gray, bgr, cv::COLOR_GRAY2BGR);
    cv::cvtColor(gray, bgra, cv::COLOR_GRAY2BGRA);
    gray.convertTo(narrow, CV_16U, 4.0);  // 10 位相机：最大 1023，不是 65535
    gray.convertTo(real, CV_32F, 1.0 / 255.0);
    for (const cv::Mat& image : {gray, bgr, bgra, narrow, real}) {
        const Output out = read(reg, image, {});
        CHECK(out.status.ok() && out.text == "OI-QR-0036");
    }
    const Output flat = read(reg, cv::Mat(300, 400, CV_16UC1, cv::Scalar(700)), {});
    CHECK(flat.status.ok() && flat.count == 0);
    CHECK(!read(reg, cv::Mat(300, 400, CV_8UC2, cv::Scalar::all(0)), {}).status.ok());
}

void testParams(const oi::Registry& reg) {
    const cv::Mat image = threeCodes();
    // 只勾 Code 128。
    const Output bars = read(reg, image,
                             {{"qr_code", false},
                              {"data_matrix", false},
                              {"max_codes", std::int64_t{10}},
                              {"effort", std::string("fast")}});
    CHECK(bars.text == "OI-128-36");

    const auto rejects = [&](const oi::Params& params) {
        return !initOnly(reg, "read.code", params).ok();
    };
    CHECK(rejects({{"effort", std::string("maximum")}}));
    CHECK(rejects({{"text_style", std::string("base64")}}));
    CHECK(rejects({{"max_codes", std::int64_t{0}}}));
    CHECK(rejects({{"timeout_ms", std::int64_t{-1}}}));
    CHECK(rejects({{"qr_code", std::string("yes")}}));
    CHECK(rejects({{"width", -5.0}}));
    CHECK(rejects({{"qr_code", false},
                   {"data_matrix", false},
                   {"code_128", false},
                   {"code_39", false},
                   {"ean_upc", false}}));
    CHECK(!initOnly(reg, "read.code_fixtured", {{"pose_index", std::int64_t{-1}}}).ok());

    auto op = reg.create("read.code");
    oi::Context ctx;
    CHECK(op->run(ctx, {"image"}, {"d", "n", "t"}).code() == oi::StatusCode::kFailedPrecondition);
    CHECK(op->init({}).ok());
    CHECK(!op->run(ctx, {"image"}, {"d", "n", "t"}).ok());  // 没有图
    CHECK(!op->run(ctx, {"image"}, {"d"}).ok());
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_READ_CODE_PLUGIN_PATH, reg);
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return 1;
    }
    testOutputs(reg);
    testRegion(reg);
    testFixtured(reg);
    testImageFormats(reg);
    testParams(reg);
    if (g_failures == 0) std::cout << "all read.code tests passed\n";
    return g_failures;
}
