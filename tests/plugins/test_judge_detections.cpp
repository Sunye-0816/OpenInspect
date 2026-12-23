// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "oi/calibration.h"
#include "oi/flow.h"
#include "oi/plugin_loader.h"
#ifdef OI_TEST_LIVE
#include "live_runner.h"
#endif

namespace {
using oi::Detection;
using oi::Verdict;
using Measurements = std::vector<oi::Measurement>;
int failures = 0;
#define CHECK(cond)                                   \
    do {                                              \
        if (!(cond)) {                                \
            ++failures;                               \
            std::cerr << __LINE__ << ": " #cond "\n"; \
        }                                             \
    } while (0)

oi::Image image() {
    auto img = oi::Image::allocate(1280, 960, 1, oi::PixelDepth::kU8);
    img.camera_id = "cam1";
    return img;
}

Detection box(std::string name, double w, double h) {
    Detection d;
    d.class_name = std::move(name);
    d.box.width = w;
    d.box.height = h;
    return d;
}

Detection masked(int width, int height) {
    auto d = box("划痕", 100, 100);
    d.mask = oi::Image::allocate(width, height, 1, oi::PixelDepth::kU8);
    for (int y = 0; y < height; ++y)
        std::fill_n(d.mask.data.get() + y * d.mask.stride, width, std::uint8_t{255});
    return d;
}

Measurements run(oi::IOperator& op, const oi::Params& params, const std::vector<Detection>& items) {
    const auto init = op.init(params);
    CHECK(init.ok());
    oi::Context ctx;
    ctx.set("image", image());
    ctx.set("detections", items);
    CHECK(op.run(ctx, {"image", "detections"}, {"out"}).ok());
    const auto* m = ctx.get<Measurements>("out");
    CHECK(m && m->size() == 3);
    return m && m->size() == 3 ? *m : Measurements(3);
}

void testLimits(oi::IOperator& op) {
    auto m = run(op, {}, {});
    CHECK(m[0].name == "count" && m[0].unit.empty() && m[0].lower == 0 && m[0].upper == 0);
    CHECK(m[0].value == 0 && m[0].verdict == Verdict::kPass);
    CHECK(m[1].name == "max_area" && m[2].name == "total_area");
    for (int i : {1, 2}) {
        CHECK(m[i].unit == "px²" && m[i].value == 0 && m[i].verdict == Verdict::kUnknown);
        CHECK(std::isinf(m[i].upper) && m[i].upper > 0);
    }
    auto d = masked(3, 3);
    d.mask.data[d.mask.stride + 1] = 0;
    m = run(op, {}, {d});
    CHECK(m[0].verdict == Verdict::kFail && m[1].value == 8);
    const std::vector<Detection> items{d, box("dent", 2.5, 4), box("划痕", 1, 7),
                                       box("other", 40, 50)};
    oi::Params p{{"classes", std::string(" dent, 划痕 ")},
                 {"min_area", 8.0},
                 {"min_count", std::int64_t{2}},
                 {"max_count", std::int64_t{2}},
                 {"max_area", 10.0},
                 {"max_total_area", 18.0}};
    m = run(op, p, items);
    CHECK(m[0].value == 2 && m[1].value == 10 && m[2].value == 18);
    for (const auto& v : m) CHECK(v.verdict == Verdict::kPass);
    p["max_count"] = std::int64_t{-1};
    p["max_area"] = 9.9;
    p["max_total_area"] = 17.9;
    m = run(op, p, items);
    CHECK(std::isinf(m[0].upper) && m[0].upper > 0 && m[0].verdict == Verdict::kPass);
    CHECK(m[1].verdict == Verdict::kFail && m[2].verdict == Verdict::kFail);
    CHECK(run(op, p, {d})[0].verdict == Verdict::kFail);
    CHECK(run(op, {{"max_count", std::int64_t{-1}}}, items)[0].value == 4);

    for (const auto* key : {"min_area", "max_area", "max_total_area"}) {
        CHECK(op.init({{key, -1.0}}).code() == oi::StatusCode::kInvalidArgument);
        CHECK(op.init({{key, std::numeric_limits<double>::quiet_NaN()}}).code() ==
              oi::StatusCode::kInvalidArgument);
    }
    for (const auto& bad : std::vector<oi::Params>{{{"min_count", std::int64_t{1}}},
                                                   {{"max_count", std::int64_t{-2}}},
                                                   {{"min_count", std::int64_t{-1}}},
                                                   {{"classes", true}},
                                                   {{"max_count", 1.5}}})
        CHECK(op.init(bad).code() == oi::StatusCode::kInvalidArgument);
}

void testCalibration(oi::IOperator& op) {
    oi::CameraCalibration c;
    c.image_width = 1280;
    c.image_height = 960;
    c.camera_id = "cam1";
    c.fx = c.fy = 1000;
    c.cx = 640;
    c.cy = 480;
    c.rotation = {1, 0, 0, 0, 0.6, -0.8, 0, 0.8, 0.6};
    c.translation = {0, 0, 500};
    const auto path = std::filesystem::current_path() / std::filesystem::u8path("judge-倾斜.json");
    std::ofstream(path) << oi::calibrationToJson(c);
    const oi::Params p{{"calibration_path", path.u8string()}};
    auto d = masked(150, 130);
    d.mask_x = 720;
    d.mask_y = 370;
    d.box.cx = 794.5;
    d.box.cy = 434.5;
    d.box.width = 150;
    d.box.height = 130;
    // 无畸变，绕 x 轴倾斜。归一化纵坐标 v 对应 Y=500v/(0.6-0.8v)，宽度随 Y 线性变化。
    const auto y = [](double v) { return 500 * v / (0.6 - 0.8 * v); };
    const double top = y(-110.5 / 1000), bottom = y(19.5 / 1000);
    const double expected = 0.15 * (500 + 0.8 * (top + bottom) / 2) * (bottom - top);
    auto m = run(op, p, {d});
    CHECK(m[1].unit == "mm²" && m[2].unit == "mm²");
    CHECK(std::abs(m[1].value / expected - 1) < 0.005 && m[1].value == m[2].value);
    d.mask = {};
    m = run(op, p, {d});
    CHECK(std::abs(m[1].value / expected - 1) < 1e-10);
    d.box.kind = oi::Region::Kind::kRotatedRect;
    d.box.angle_deg = 90;
    std::swap(d.box.width, d.box.height);
    CHECK(std::abs(run(op, p, {d})[1].value / expected - 1) < 1e-10);

    oi::Context ctx;
    ctx.set("d", std::vector<Detection>{});
    auto img = image();
    img.camera_id = "cam2";
    ctx.set("i", img);
    CHECK(op.run(ctx, {"i", "d"}, {"out"}).code() == oi::StatusCode::kInvalidArgument);
    img.camera_id.clear();
    ctx.set("i", img);
    CHECK(op.run(ctx, {"i", "d"}, {"out"}).ok());
    --img.width;
    ctx.set("i", img);
    CHECK(op.run(ctx, {"i", "d"}, {"out"}).code() == oi::StatusCode::kInvalidArgument);

    // 地平线落在图内。即使个数不限、面积不判、还有正常目标，也必须全部失败。
    c.fy = 400;
    std::ofstream(path) << oi::calibrationToJson(c);
    auto bad = masked(4, 4);
    bad.mask_y = 850;
    bad.box.cy = 850;
    for (int i = 0; i < 2; ++i) {
        auto limits = p;
        limits["min_area"] = 1.0;
        limits["max_count"] = std::int64_t{-1};
        m = run(op, limits, {bad, d});
        CHECK(std::isnan(m[1].value) && std::isnan(m[2].value));
        for (const auto& v : m) CHECK(v.verdict == Verdict::kFail);
        bad.mask = {};
    }
    std::filesystem::remove(path);
}

void testFlow(const oi::Registry& registry) {
    std::unique_ptr<oi::Flow> flow;
    const auto st = oi::Flow::fromJson(R"({
        "format":"openinspect.flow","version":1,"name":"分割结果判定",
        "inputs":[{"name":"image","type":"Image"},{"name":"detections","type":"std::vector<Detection>"}],
        "nodes":[{"id":"judge","op":"judge.detections",
            "inputs":{"image":"input.image","detections":"input.detections"}}],
        "outputs":["judge.measurements"]
    })",
                                       registry, &flow);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return;
    }
    oi::Context ctx;
    ctx.set("input.image", image());
    ctx.set("input.detections", std::vector<Detection>{masked(5, 6)});
    CHECK(flow->run(ctx).ok());
    const auto* m = ctx.get<Measurements>("judge.measurements");
    CHECK(m && m->size() == 3 && m->front().verdict == Verdict::kFail);
#ifdef OI_TEST_LIVE
    CHECK(oi::cli::overallVerdict(ctx, flow->outputs()) == Verdict::kFail);
#endif
}
}  // namespace

int main() {
    oi::Registry registry;
    oi::PluginLoader loader;
    const auto st = loader.load(OI_JUDGE_PLUGIN_PATH, registry);
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return 1;
    }
    auto op = registry.create("judge.detections");
    if (!op) return 1;
    CHECK(op->info().label == "检测结果判定" && op->info().license == "Apache-2.0");
    testLimits(*op);
    testCalibration(*op);
    testFlow(registry);
    return failures;
}
