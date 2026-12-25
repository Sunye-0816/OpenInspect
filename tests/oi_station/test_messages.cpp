// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务推给界面的数据（docs/api/service-api.md 第 5、6 节）：
// 1. 流程输出的 JSON：每种类型的写法、NaN 和无穷大写成 null、没标定时毫米字段为 null、
//    空掩膜为 null；
// 2. 图像的二进制消息：魔数、头的长度和补齐、像素紧排（去掉行距里的填充）；
// 3. 预览图的缩小和换 8 位：k 的取法、边上不满的块、U16 右移、F32 映射和 NaN、丢掉 A 通道；
// 4. 原图局部的裁剪：超出的部分裁掉、完全在图外、和原图共享缓冲区。
// 退出码 = 失败的检查数。
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "api_json.h"
#include "image_message.h"
#include "output_json.h"

namespace {

using oi::station::Json;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 输出写成 JSON 文本再解析回来，和界面收到的一样。
Json roundTrip(const oi::Value& value) {
    return Json::parse(oi::station::dumpJson(oi::station::outputToJson(value)));
}

bool sameJson(const Json& got, const char* expected) {
    const bool same = got == Json::parse(expected);
    if (!same) std::cerr << "  got:      " << got.dump() << "\n  expected: " << expected << "\n";
    return same;
}

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

// ---------------------------------------------------------------------------
// 1. 流程输出
// ---------------------------------------------------------------------------

void testScalars() {
    CHECK(sameJson(roundTrip(oi::Value(true)), R"({"type": "bool", "value": true})"));
    CHECK(sameJson(roundTrip(oi::Value(std::int64_t{-42})),
                   R"({"type": "std::int64_t", "value": -42})"));
    CHECK(sameJson(roundTrip(oi::Value(0.125)), R"({"type": "double", "value": 0.125})"));
    CHECK(sameJson(roundTrip(oi::Value(kNaN)), R"({"type": "double", "value": null})"));
    CHECK(sameJson(roundTrip(oi::Value(-kInf)), R"({"type": "double", "value": null})"));
    CHECK(sameJson(roundTrip(oi::Value(std::string(u8"合格"))),
                   R"({"type": "std::string", "value": "合格"})"));
    // 不合法的 UTF-8 换成 U+FFFD。
    const Json bad =
        roundTrip(oi::Value(std::string("a\xff"
                                        "b")));
    CHECK(bad["value"] == u8"a�b");
    CHECK(sameJson(roundTrip(oi::Value()), R"({"type": "std::monostate", "value": null})"));
}

void testImagesAndRegions() {
    oi::Image image = oi::Image::allocate(2448, 2048, 1, oi::PixelDepth::kU16);
    CHECK(sameJson(roundTrip(oi::Value(image)),
                   R"({"type": "Image", "value": {"width": 2448, "height": 2048, "channels": 1,
                       "depth": "u16"}})"));

    oi::Region rect;
    rect.kind = oi::Region::Kind::kRect;
    rect.cx = 300.0;
    rect.cy = 220.5;
    rect.width = 40.0;
    rect.height = 18.0;
    rect.angle_deg = 33.0;  // 正矩形不写角度
    CHECK(sameJson(roundTrip(oi::Value(rect)),
                   R"({"type": "Region", "value": {"kind": "rect", "cx": 300.0, "cy": 220.5,
                       "width": 40.0, "height": 18.0, "angle_deg": 0.0}})"));
    oi::Region rotated = rect;
    rotated.kind = oi::Region::Kind::kRotatedRect;
    rotated.angle_deg = 12.5;
    CHECK(sameJson(roundTrip(oi::Value(rotated))["value"],
                   R"({"kind": "rotated_rect", "cx": 300.0, "cy": 220.5, "width": 40.0,
                       "height": 18.0, "angle_deg": 12.5})"));
    oi::Region polygon;
    polygon.kind = oi::Region::Kind::kPolygon;
    polygon.polygon = {{10.0, 20.0}, {110.0, 20.0}, {60.0, 95.5}};
    CHECK(sameJson(roundTrip(oi::Value(polygon))["value"],
                   R"({"kind": "polygon", "points": [{"x": 10.0, "y": 20.0},
                       {"x": 110.0, "y": 20.0}, {"x": 60.0, "y": 95.5}]})"));
    oi::Region mask;
    mask.kind = oi::Region::Kind::kMask;
    mask.mask = oi::Image::allocate(64, 32, 1, oi::PixelDepth::kU8);
    CHECK(sameJson(roundTrip(oi::Value(mask))["value"],
                   R"({"kind": "mask", "mask": {"width": 64, "height": 32, "channels": 1,
                       "depth": "u8"}})"));
}

void testStructs() {
    oi::Pose2D pose;
    pose.x_px = 1224.5;
    pose.y_px = 1018.25;
    pose.angle_deg = -0.5;
    pose.scale = 1.0;
    pose.score = 0.75;
    CHECK(sameJson(roundTrip(oi::Value(pose)),
                   R"({"type": "Pose2D", "value": {"x_px": 1224.5, "y_px": 1018.25,
                       "angle_deg": -0.5, "scale": 1.0, "score": 0.75, "has_physical": false,
                       "x_mm": null, "y_mm": null}})"));
    // 字段顺序同接口文档。
    const Json pose_json = oi::station::outputToJson(oi::Value(pose))["value"];
    std::vector<std::string> keys;
    for (auto it = pose_json.begin(); it != pose_json.end(); ++it) keys.push_back(it.key());
    CHECK((keys == std::vector<std::string>{"x_px", "y_px", "angle_deg", "scale", "score",
                                            "has_physical", "x_mm", "y_mm"}));
    oi::Pose2D physical = pose;
    physical.has_physical = true;
    physical.x_mm = 61.25;
    physical.y_mm = kNaN;
    CHECK(sameJson(roundTrip(oi::Value(std::vector<oi::Pose2D>{physical})),
                   R"({"type": "std::vector<Pose2D>", "value": [{"x_px": 1224.5,
                       "y_px": 1018.25, "angle_deg": -0.5, "scale": 1.0, "score": 0.75,
                       "has_physical": true, "x_mm": 61.25, "y_mm": null}]})"));
    CHECK(sameJson(roundTrip(oi::Value(std::vector<oi::Pose2D>{})),
                   R"({"type": "std::vector<Pose2D>", "value": []})"));

    oi::Detection det;
    det.class_id = 2;
    det.class_name = "scratch";
    det.confidence = 0.5f;
    det.box.kind = oi::Region::Kind::kRect;
    det.box.cx = 300.0;
    det.box.cy = 220.0;
    det.box.width = 40.0;
    det.box.height = 18.0;
    oi::Detection segmented = det;
    segmented.mask = oi::Image::allocate(40, 18, 1, oi::PixelDepth::kU8);
    segmented.mask_x = 280;
    segmented.mask_y = 211;
    segmented.contours = {{{280.01, 211}, {319, 211.96}, {317.25, 228}, {281, 227.84}},
                          {{290, 215}, {296, 215}, {294, 220.06}}};
    const auto detections = roundTrip(oi::Value(std::vector<oi::Detection>{det, segmented}));
    CHECK(detections["value"][1]["contours"][0].dump() == "[280,211,319,212,317.3,228,281,227.8]");
    CHECK(sameJson(detections,
                   R"({"type": "std::vector<Detection>", "value": [
                       {"class_id": 2, "class_name": "scratch", "confidence": 0.5,
                        "box": {"kind": "rect", "cx": 300.0, "cy": 220.0, "width": 40.0,
                                "height": 18.0, "angle_deg": 0.0}, "mask": null, "contours": []},
                       {"class_id": 2, "class_name": "scratch", "confidence": 0.5,
                        "box": {"kind": "rect", "cx": 300.0, "cy": 220.0, "width": 40.0,
                                "height": 18.0, "angle_deg": 0.0},
                        "mask": {"x": 280, "y": 211, "width": 40, "height": 18, "channels": 1, "depth": "u8"},
                        "contours": [[280,211,319,212,317.3,228,281,227.8], [290,215,296,215,294,220.1]]}]})"));
    // 读码、OCR：只有这时才有 text。
    oi::Detection code = det;
    code.class_name = "QRCode";
    code.box.kind = oi::Region::Kind::kRotatedRect;
    code.box.angle_deg = 180.0;
    code.contours = {{{320, 229}, {280, 229}, {280, 211}, {320, 211}}};
    code.text = "批次 A\n\"1\"";
    CHECK(sameJson(roundTrip(oi::Value(std::vector<oi::Detection>{code}))["value"][0],
                   R"({"class_id": 2, "class_name": "QRCode", "confidence": 0.5,
                       "box": {"kind": "rotated_rect", "cx": 300.0, "cy": 220.0, "width": 40.0,
                               "height": 18.0, "angle_deg": 180.0}, "mask": null,
                       "contours": [[320,229,280,229,280,211,320,211]],
                       "text": "批次 A\n\"1\""})"));
    // float 转成 double 写，可能多出几位小数。
    det.confidence = 0.91f;
    const Json conf =
        roundTrip(oi::Value(std::vector<oi::Detection>{det}))["value"][0]["confidence"];
    CHECK(conf.is_number_float() && conf.get<double>() == static_cast<double>(0.91f));

    std::vector<oi::Measurement> measurements(3);
    measurements[0] = {"width", 12.034, "mm", 11.95, 12.05, oi::Verdict::kPass};
    measurements[1] = {"gap", 1.5, "px", 0.0, 1.0, oi::Verdict::kFail};
    measurements[2] = {"angle", kNaN, "deg", 0.0, 0.0, oi::Verdict::kUnknown};
    CHECK(sameJson(roundTrip(oi::Value(measurements)),
                   R"({"type": "std::vector<Measurement>", "value": [
                       {"name": "width", "value": 12.034, "unit": "mm", "lower": 11.95,
                        "upper": 12.05, "verdict": "pass"},
                       {"name": "gap", "value": 1.5, "unit": "px", "lower": 0.0, "upper": 1.0,
                        "verdict": "fail"},
                       {"name": "angle", "value": null, "unit": "deg", "lower": 0.0,
                        "upper": 0.0, "verdict": "unknown"}]})"));

    oi::AnomalyResult anomaly;
    anomaly.score = 0.75f;
    CHECK(sameJson(roundTrip(oi::Value(anomaly)),
                   R"({"type": "AnomalyResult", "value": {"score": 0.75, "heatmap": null}})"));
    anomaly.heatmap = oi::Image::allocate(392, 392, 1, oi::PixelDepth::kF32);
    CHECK(sameJson(roundTrip(oi::Value(anomaly))["value"],
                   R"({"score": 0.75, "heatmap": {"width": 392, "height": 392, "channels": 1,
                       "depth": "f32"}})"));

    oi::Line2D line;
    line.p1_px = {100.0, 200.5};
    line.p2_px = {900.0, 210.25};
    line.rms = 0.25;
    line.score = 0.95;
    oi::Line2D line_mm = line;
    line_mm.has_physical = true;
    line_mm.p1_mm = {5.0, 10.0};
    line_mm.p2_mm = {45.0, 10.5};
    CHECK(sameJson(roundTrip(oi::Value(std::vector<oi::Line2D>{line, line_mm})),
                   R"({"type": "std::vector<Line2D>", "value": [
                       {"p1_px": {"x": 100.0, "y": 200.5}, "p2_px": {"x": 900.0, "y": 210.25},
                        "has_physical": false, "p1_mm": null, "p2_mm": null, "rms": 0.25,
                        "score": 0.95},
                       {"p1_px": {"x": 100.0, "y": 200.5}, "p2_px": {"x": 900.0, "y": 210.25},
                        "has_physical": true, "p1_mm": {"x": 5.0, "y": 10.0},
                        "p2_mm": {"x": 45.0, "y": 10.5}, "rms": 0.25, "score": 0.95}]})"));

    oi::Circle2D circle;
    circle.center_px = {640.25, 480.5};
    circle.radius_px = 120.5;
    circle.rms = 0.25;
    circle.score = 1.0;
    oi::Circle2D circle_mm = circle;
    circle_mm.has_physical = true;
    circle_mm.center_mm = {32.0, 24.0};
    circle_mm.radius_mm = 6.0;
    CHECK(sameJson(roundTrip(oi::Value(std::vector<oi::Circle2D>{circle, circle_mm})),
                   R"({"type": "std::vector<Circle2D>", "value": [
                       {"center_px": {"x": 640.25, "y": 480.5}, "radius_px": 120.5,
                        "has_physical": false, "center_mm": null, "radius_mm": null,
                        "rms": 0.25, "score": 1.0},
                       {"center_px": {"x": 640.25, "y": 480.5}, "radius_px": 120.5,
                        "has_physical": true, "center_mm": {"x": 32.0, "y": 24.0},
                        "radius_mm": 6.0, "rms": 0.25, "score": 1.0}]})"));

    // 一件的全部输出按给的顺序。
    const Json all = oi::station::outputsToJson(
        {{"z.last", oi::Value(true)}, {"a.first", oi::Value(std::int64_t{1})}});
    std::vector<std::string> order;
    for (auto it = all.begin(); it != all.end(); ++it) order.push_back(it.key());
    CHECK((order == std::vector<std::string>{"z.last", "a.first"}));
    CHECK(oi::station::outputsToJson({}).is_object() && oi::station::outputsToJson({}).empty());
}

// ---------------------------------------------------------------------------
// 2. 二进制消息
// ---------------------------------------------------------------------------

struct Decoded {
    bool ok = false;
    std::uint32_t header_bytes = 0;
    Json header;
    std::string pixels;
};

Decoded decode(const std::string& msg) {
    Decoded d;
    if (msg.size() < 8 || msg.compare(0, 4, "OIIM") != 0) return d;
    for (int i = 0; i < 4; ++i) {
        d.header_bytes |= static_cast<std::uint32_t>(static_cast<unsigned char>(msg[4 + i]))
                          << (8 * i);
    }
    if (8 + static_cast<std::size_t>(d.header_bytes) > msg.size()) return d;
    d.header = Json::parse(msg.substr(8, d.header_bytes), nullptr, false);
    d.pixels = msg.substr(8 + d.header_bytes);
    d.ok = !d.header.is_discarded();
    return d;
}

void testEncodeImageMessage() {
    // 3×2 的 U16 图，行距里多 4 个字节的填充（像个外部缓冲区），发出去时去掉。
    oi::Image img;
    img.width = 3;
    img.height = 2;
    img.channels = 1;
    img.depth = oi::PixelDepth::kU16;
    img.stride = 3 * 2 + 4;
    img.data = std::shared_ptr<std::uint8_t[]>(new std::uint8_t[img.stride * 2]());
    const std::uint16_t values[2][3] = {{1, 0x0102, 0xFFFF}, {7, 8, 9}};
    for (int y = 0; y < 2; ++y) {
        std::memcpy(img.data.get() + y * img.stride, values[y], sizeof(values[y]));
        std::memset(img.data.get() + y * img.stride + 6, 0xEE, 4);
    }
    for (int len = 0; len < 12; ++len) {
        Json header;
        header["type"] = "region";
        header["station"] = std::string(static_cast<std::size_t>(len), 'x');  // 头长度各不相同
        header["width"] = 3;
        const std::string msg = oi::station::encodeImageMessage(header, img);
        const Decoded d = decode(msg);
        CHECK(d.ok);
        CHECK((8 + d.header_bytes) % 8 == 0);
        CHECK(d.header == header);
        CHECK(d.pixels.size() == 12);
        CHECK(msg.size() == 8 + d.header_bytes + 12);
        if (d.pixels.size() == 12) {
            std::uint16_t got[6];
            std::memcpy(got, d.pixels.data(), sizeof(got));
            CHECK(got[0] == 1 && got[1] == 0x0102 && got[2] == 0xFFFF && got[3] == 7 &&
                  got[4] == 8 && got[5] == 9);
            // 小端
            CHECK(static_cast<unsigned char>(d.pixels[2]) == 0x02 &&
                  static_cast<unsigned char>(d.pixels[3]) == 0x01);
        }
        // 补齐用的是空格。
        const std::string raw_header = msg.substr(8, d.header_bytes);
        const std::string dumped = oi::station::dumpJson(header);
        CHECK(raw_header.compare(0, dumped.size(), dumped) == 0 &&
              raw_header.find_first_not_of(' ', dumped.size()) == std::string::npos);
    }
    // 空图只有头。
    const Decoded empty = decode(oi::station::encodeImageMessage(Json{{"type", "image"}}, {}));
    CHECK(empty.ok && empty.pixels.empty());
}

// ---------------------------------------------------------------------------
// 3. 缩小和换 8 位
// ---------------------------------------------------------------------------

std::uint8_t at(const oi::Image& img, int x, int y, int c = 0) {
    return img.data[static_cast<std::size_t>(y) * img.stride +
                    static_cast<std::size_t>(x * img.channels + c)];
}

void testDownscaleSizes() {
    struct Case {
        int w, h, max_side, out_w, out_h;
    };
    for (const Case& c : std::vector<Case>{{2448, 2048, 1024, 816, 683},
                                           {1024, 768, 1024, 1024, 768},
                                           {1025, 10, 1024, 513, 5},
                                           {100, 3000, 1000, 34, 1000},
                                           {10, 10, 3, 3, 3},
                                           {16, 16, 1, 1, 1}}) {
        const oi::Image src = oi::Image::allocate(c.w, c.h, 1, oi::PixelDepth::kU8);
        const oi::Image out = oi::station::downscaleTo8Bit(src, c.max_side);
        CHECK(out.width == c.out_w && out.height == c.out_h);
        CHECK(out.depth == oi::PixelDepth::kU8 && out.channels == 1);
        CHECK(std::max(out.width, out.height) <= c.max_side);
    }
    CHECK(oi::station::downscaleTo8Bit(oi::Image{}, 1024).empty());
    CHECK(
        oi::station::downscaleTo8Bit(oi::Image::allocate(4, 4, 1, oi::PixelDepth::kU8), 0).empty());
    CHECK(
        oi::station::downscaleTo8Bit(oi::Image::allocate(4, 4, 2, oi::PixelDepth::kU8), 8).empty());
}

// k=4，末行和末列都不满一块，额外三字节使每行不一定对齐。
template <class T>
void checkBlocks(oi::PixelDepth depth) {
    std::mt19937 rng(40);
    for (int channels : {1, 3, 4}) {
        auto src = oi::Image::allocate(31, 19, channels, depth);
        src.stride += 3;
        src.data = std::shared_ptr<std::uint8_t[]>(new std::uint8_t[src.stride * 19]());
        std::vector<double> values;
        for (int y = 0; y < 19; ++y)
            for (int x = 0; x < 31 * channels; ++x) {
                const auto v =
                    static_cast<T>(depth == oi::PixelDepth::kF32
                                       ? static_cast<double>(rng() % 1024) / 1024.0
                                       : static_cast<double>(
                                             rng() % (depth == oi::PixelDepth::kU8 ? 256 : 65536)));
                values.push_back(v);
                std::memcpy(src.data.get() + static_cast<std::size_t>(y) * src.stride +
                                static_cast<std::size_t>(x) * sizeof(T),
                            &v, sizeof(v));
            }
        auto out = oi::station::downscaleTo8Bit(src, 8);
        CHECK(out.width == 8 && out.height == 5 && out.channels == std::min(3, channels));
        for (int y = 0; y < 19; y += 4)
            for (int x = 0; x < 31; x += 4)
                for (int c = 0; c < out.channels; ++c) {
                    double sum = 0;
                    int count = 0;
                    for (int j = y; j < std::min(19, y + 4); ++j)
                        for (int i = x; i < std::min(31, x + 4); ++i) {
                            sum += values[static_cast<std::size_t>((j * 31 + i) * channels + c)];
                            ++count;
                        }
                    const auto mean = sum / count;
                    const int expected = depth == oi::PixelDepth::kF32
                                             ? static_cast<int>(mean * 255 + 0.5)
                                             : static_cast<int>(mean + 0.5) /
                                                   (depth == oi::PixelDepth::kU16 ? 256 : 1);
                    CHECK(at(out, x / 4, y / 4, c) == expected);
                }
    }
}

void testDownscaleValues() {
    // 5×3 的 U8 图缩到长边 3：k = 2，结果 3×2；右边一列和下边一行是不满的块。
    oi::Image u8 = oi::Image::allocate(5, 3, 1, oi::PixelDepth::kU8);
    const std::uint8_t v8[3][5] = {{0, 1, 2, 3, 250}, {4, 5, 6, 8, 255}, {10, 20, 30, 40, 100}};
    for (int y = 0; y < 3; ++y) std::memcpy(u8.data.get() + y * u8.stride, v8[y], 5);
    oi::Image out = oi::station::downscaleTo8Bit(u8, 3);
    CHECK(out.width == 3 && out.height == 2);
    if (out.width == 3 && out.height == 2) {
        CHECK(at(out, 0, 0) == 3);    // (0+1+4+5)/4 = 2.5，四舍五入
        CHECK(at(out, 1, 0) == 5);    // (2+3+6+8)/4 = 4.75
        CHECK(at(out, 2, 0) == 253);  // (250+255)/2 = 252.5
        CHECK(at(out, 0, 1) == 15);   // (10+20)/2
        CHECK(at(out, 1, 1) == 35);   // (30+40)/2
        CHECK(at(out, 2, 1) == 100);
    }

    // U16：先平均再右移 8 位；k = 1 时就是取高 8 位。
    oi::Image u16 = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
    const std::uint16_t v16[2] = {0x12FF, 0xFFFF};
    std::memcpy(u16.data.get(), v16, sizeof(v16));
    out = oi::station::downscaleTo8Bit(u16, 4);
    CHECK(out.width == 2 && at(out, 0, 0) == 0x12 && at(out, 1, 0) == 0xFF);
    out = oi::station::downscaleTo8Bit(u16, 1);  // (0x12FF + 0xFFFF) / 2 = 0x897F
    CHECK(out.width == 1 && at(out, 0, 0) == 0x89);

    // F32：0~1 映射到 0~255，超出的截断，NaN 当 0。
    oi::Image f32 = oi::Image::allocate(6, 1, 1, oi::PixelDepth::kF32);
    const float vf[6] = {0.0f, 0.5f, 1.0f, -3.0f, 7.0f, std::numeric_limits<float>::quiet_NaN()};
    std::memcpy(f32.data.get(), vf, sizeof(vf));
    out = oi::station::downscaleTo8Bit(f32, 6);
    CHECK(out.width == 6);
    if (out.width == 6) {
        CHECK(at(out, 0, 0) == 0 && at(out, 1, 0) == 128 && at(out, 2, 0) == 255);
        CHECK(at(out, 3, 0) == 0 && at(out, 4, 0) == 255 && at(out, 5, 0) == 0);
    }

    // 4 通道（B、G、R、A）丢掉 A；3 通道按 B、G、R 各自平均。
    oi::Image bgra = oi::Image::allocate(2, 1, 4, oi::PixelDepth::kU8);
    const std::uint8_t vb[8] = {10, 20, 30, 255, 30, 40, 50, 0};
    std::memcpy(bgra.data.get(), vb, sizeof(vb));
    out = oi::station::downscaleTo8Bit(bgra, 1);
    CHECK(out.channels == 3 && out.width == 1);
    if (out.channels == 3 && out.width == 1) {
        CHECK(at(out, 0, 0, 0) == 20 && at(out, 0, 0, 1) == 30 && at(out, 0, 0, 2) == 40);
    }

    // 带行距填充的原图（比如裁剪出来的一块）照样按像素读。
    oi::Image padded;
    padded.width = 2;
    padded.height = 2;
    padded.channels = 1;
    padded.depth = oi::PixelDepth::kU8;
    padded.stride = 7;
    padded.data = std::shared_ptr<std::uint8_t[]>(new std::uint8_t[14]());
    std::memset(padded.data.get(), 0xAA, 14);
    padded.data[0] = 1;
    padded.data[1] = 2;
    padded.data[7] = 3;
    padded.data[8] = 4;
    out = oi::station::downscaleTo8Bit(padded, 2);
    CHECK(out.width == 2 && at(out, 0, 0) == 1 && at(out, 1, 0) == 2 && at(out, 0, 1) == 3 &&
          at(out, 1, 1) == 4);
}

// ---------------------------------------------------------------------------
// 4. 原图局部
// ---------------------------------------------------------------------------

void testCrop() {
    oi::Image src = oi::Image::allocate(100, 50, 3, oi::PixelDepth::kU16);
    for (int y = 0; y < 50; ++y) {
        for (int x = 0; x < 100; ++x) {
            for (int c = 0; c < 3; ++c) {
                const std::uint16_t v = static_cast<std::uint16_t>(y * 1000 + x * 3 + c);
                std::memcpy(src.data.get() + y * src.stride + (x * 3 + c) * 2, &v, 2);
            }
        }
    }
    oi::Image out;
    int x = -1;
    int y = -1;
    CHECK(oi::station::cropImage(src, 10, 20, 5, 4, &out, &x, &y));
    CHECK(x == 10 && y == 20 && out.width == 5 && out.height == 4 && out.channels == 3 &&
          out.depth == oi::PixelDepth::kU16 && out.stride == src.stride);
    // 和原图共享缓冲区。
    CHECK(out.data.get() == src.data.get() + 20 * src.stride + 10 * 3 * 2);
    CHECK(out.data.use_count() == src.data.use_count());
    const oi::station::Json header{{"type", "region"}};
    const Decoded d = decode(oi::station::encodeImageMessage(header, out));
    CHECK(d.ok && d.pixels.size() == 5 * 4 * 3 * 2);
    if (d.pixels.size() == 5 * 4 * 3 * 2) {
        std::uint16_t first = 0;
        std::uint16_t last = 0;
        std::memcpy(&first, d.pixels.data(), 2);
        std::memcpy(&last, d.pixels.data() + d.pixels.size() - 2, 2);
        CHECK(first == 20 * 1000 + 10 * 3 && last == 23 * 1000 + 14 * 3 + 2);
    }

    // 超出原图的部分裁掉。
    CHECK(oi::station::cropImage(src, -5, 45, 10, 10, &out, &x, &y));
    CHECK(x == 0 && y == 45 && out.width == 5 && out.height == 5);
    CHECK(oi::station::cropImage(src, 95, -100, 1000, 1000, &out, &x, &y));
    CHECK(x == 95 && y == 0 && out.width == 5 && out.height == 50);
    // 完全在图外、宽高不对。
    out = oi::Image{};
    CHECK(!oi::station::cropImage(src, 100, 0, 10, 10, &out, &x, &y));
    CHECK(!oi::station::cropImage(src, -10, 0, 10, 10, &out, &x, &y));
    CHECK(!oi::station::cropImage(src, 0, 50, 10, 10, &out, &x, &y));
    CHECK(!oi::station::cropImage(src, 0, 0, 0, 10, &out, &x, &y));
    CHECK(!oi::station::cropImage(src, 0, 0, 10, -1, &out, &x, &y));
    CHECK(!oi::station::cropImage(src, 2147483000, 0, 2147483000, 10, &out, &x, &y));
    CHECK(!oi::station::cropImage(oi::Image{}, 0, 0, 1, 1, &out, &x, &y));
    CHECK(out.empty());
}

}  // namespace

int main() {
    testScalars();
    testImagesAndRegions();
    testStructs();
    testEncodeImageMessage();
    testDownscaleSizes();
    testDownscaleValues();
    checkBlocks<std::uint8_t>(oi::PixelDepth::kU8);
    checkBlocks<std::uint16_t>(oi::PixelDepth::kU16);
    checkBlocks<float>(oi::PixelDepth::kF32);
    testCrop();
    if (g_failures == 0) std::cout << "all tests passed (0 failures)\n";
    return g_failures;
}
