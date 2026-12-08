// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标定文件读写和坐标换算（oi/calibration.h）的测试，不依赖 OpenCV。退出码 = 失败的检查数。
// 与 OpenCV 的对拍在 tests/opencv/test_calibration_cv.cpp。
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "oi/calibration.h"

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

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

constexpr double kPi = 3.14159265358979323846;

// 绕 x、y、z 轴依次旋转（角度），返回按行存放的 R = Rz·Ry·Rx。
std::array<double, 9> rotationXYZ(double ax_deg, double ay_deg, double az_deg) {
    const double ax = ax_deg * kPi / 180.0, ay = ay_deg * kPi / 180.0, az = az_deg * kPi / 180.0;
    const double cx = std::cos(ax), sx = std::sin(ax), cy = std::cos(ay), sy = std::sin(ay),
                 cz = std::cos(az), sz = std::sin(az);
    return {cz * cy,
            cz * sy * sx - sz * cx,
            cz * sy * cx + sz * sx,
            sz * cy,
            sz * sy * sx + cz * cx,
            sz * sy * cx - cz * sx,
            -sy,
            cy * sx,
            cy * cx};
}

// 正对测量平面、没有畸变的相机：fx = fy = 1000，主点 (640, 480)，平面在 500 mm 处。
oi::CameraCalibration straightDown() {
    oi::CameraCalibration c;
    c.image_width = 1280;
    c.image_height = 960;
    c.fx = 1000.0;
    c.fy = 1000.0;
    c.cx = 640.0;
    c.cy = 480.0;
    c.rotation = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    c.translation = {0.0, 0.0, 500.0};
    return c;
}

// 倾斜、畸变明显的相机，用来检查往返换算。
oi::CameraCalibration tiltedWithDistortion() {
    oi::CameraCalibration c;
    c.camera_id = "相机1";
    c.image_width = 2448;
    c.image_height = 2048;
    c.fx = 4012.5;
    c.fy = 4011.75;
    c.cx = 1225.3;
    c.cy = 1019.6;
    c.distortion = {-0.21, 0.13, 0.0012, -0.0008, -0.04};
    c.rotation = rotationXYZ(12.0, -7.0, 33.0);
    c.translation = {-48.7, -37.2, 402.9};
    c.rms_px = 0.087;
    c.description = "棋盘格 11x8，格子 5 mm\n第二行 \"引号\" \\ 反斜杠";
    return c;
}

const char* kDocExample = R"({
  "format": "openinspect.calibration",
  "version": 1,
  "model": "pinhole",
  "camera_id": "cam1",
  "image_size": {"width": 2448, "height": 2048},
  "intrinsics": {"fx": 4012.5, "fy": 4011.8, "cx": 1225.3, "cy": 1019.6},
  "distortion": [-0.081, 0.124, 0.0002, -0.0001, -0.03],
  "plane": {
    "rotation": [1, 0, 0, 0, 1, 0, 0, 0, 1],
    "translation_mm": [-48.7, -37.2, 402.9]
  },
  "rms_px": 0.09,
  "description": "棋盘格 11x8 内角点，格子 5 mm，2026-12-08 标定"
})";

void testParseDocExample() {
    oi::CameraCalibration c;
    const oi::Status st = oi::parseCalibration(kDocExample, &c);
    CHECK(st.ok());
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(c.camera_id == "cam1");
    CHECK(c.image_width == 2448 && c.image_height == 2048);
    CHECK(c.fx == 4012.5 && c.fy == 4011.8 && c.cx == 1225.3 && c.cy == 1019.6);
    CHECK(c.distortion[0] == -0.081 && c.distortion[4] == -0.03);
    CHECK(c.rotation[0] == 1.0 && c.rotation[4] == 1.0 && c.rotation[1] == 0.0);
    CHECK(c.translation[2] == 402.9);
    CHECK(c.rms_px == 0.09);
    CHECK(contains(c.description, "格子 5 mm"));
}

void testWriteAndReadBack() {
    const oi::CameraCalibration c = tiltedWithDistortion();
    const std::string text = oi::calibrationToJson(c);
    oi::CameraCalibration r;
    const oi::Status st = oi::parseCalibration(text, &r);
    CHECK(st.ok());
    if (!st.ok()) std::cerr << st.message() << "\n" << text;
    CHECK(r.camera_id == c.camera_id && r.description == c.description);
    CHECK(r.image_width == c.image_width && r.image_height == c.image_height);
    CHECK(r.fx == c.fx && r.fy == c.fy && r.cx == c.cx && r.cy == c.cy);  // 17 位有效数字，完全相同
    CHECK(r.distortion == c.distortion);
    CHECK(r.rotation == c.rotation);
    CHECK(r.translation == c.translation);
    CHECK(r.rms_px == c.rms_px);

    // 没有可选字段时不写出来。
    const std::string minimal = oi::calibrationToJson(straightDown());
    CHECK(!contains(minimal, "camera_id") && !contains(minimal, "description"));
    CHECK(oi::parseCalibration(minimal, &r).ok());
}

void testStraightDownGeometry() {
    const oi::CameraCalibration c = straightDown();
    oi::Point2D mm;
    // 像素 (740, 480) 的视线方向 (0.1, 0, 1)，与 500 mm 处的平面交于 (50, 0)。
    CHECK(oi::pixelToPlane(c, {740.0, 480.0}, &mm));
    CHECK(std::fabs(mm.x - 50.0) < 1e-12 && std::fabs(mm.y) < 1e-12);
    CHECK(oi::pixelToPlane(c, {640.0, 380.0}, &mm));
    CHECK(std::fabs(mm.x) < 1e-12 && std::fabs(mm.y + 50.0) < 1e-12);
    oi::Point2D px;
    CHECK(oi::planeToPixel(c, {-25.0, 10.0}, &px));
    CHECK(std::fabs(px.x - 590.0) < 1e-12 && std::fabs(px.y - 500.0) < 1e-12);
}

void testRoundTrip() {
    const oi::CameraCalibration c = tiltedWithDistortion();
    double worst_mm = 0.0;
    double worst_px = 0.0;
    for (double y = 0.0; y <= 2047.0; y += 102.35) {
        for (double x = 0.0; x <= 2447.0; x += 122.35) {
            oi::Point2D mm;
            oi::Point2D px;
            CHECK(oi::pixelToPlane(c, {x, y}, &mm));
            CHECK(oi::planeToPixel(c, mm, &px));
            worst_px = std::fmax(worst_px, std::fabs(px.x - x) + std::fabs(px.y - y));
            oi::Point2D mm2;
            CHECK(oi::pixelToPlane(c, px, &mm2));
            worst_mm = std::fmax(worst_mm, std::fabs(mm2.x - mm.x) + std::fabs(mm2.y - mm.y));
        }
    }
    CHECK(worst_px < 1e-8);
    CHECK(worst_mm < 1e-9);
}

void testNoSolution() {
    oi::CameraCalibration c = straightDown();
    oi::Point2D mm{7.0, 8.0};
    // 强桶形畸变：r·(1 − 0.5 r²) 的最大值约 0.544，更远的像素没有对应的视线。
    c.distortion = {-0.5, 0.0, 0.0, 0.0, 0.0};
    CHECK(oi::pixelToPlane(c, {640.0 + 0.5 * 1000.0, 480.0}, &mm));
    CHECK(!oi::pixelToPlane(c, {640.0 + 0.8 * 1000.0, 480.0}, &mm));

    // 平面绕 x 轴倾斜 60°：往下看得太远的视线与平面交在相机后方。
    c = straightDown();
    c.rotation = rotationXYZ(60.0, 0.0, 0.0);
    oi::Point2D before{7.0, 8.0};
    mm = before;
    CHECK(oi::pixelToPlane(c, {640.0, 480.0 - 300.0}, &mm));
    mm = before;
    CHECK(!oi::pixelToPlane(c, {640.0, 480.0 + 700.0}, &mm));
    CHECK(mm.x == before.x && mm.y == before.y);  // 失败时不改输出

    // 点在相机后方时 planeToPixel 返回 false。
    c = straightDown();
    oi::Point2D px;
    c.rotation = rotationXYZ(80.0, 0.0, 0.0);
    CHECK(!oi::planeToPixel(c, {0.0, -5000.0}, &px));
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const std::size_t pos = text.find(from);
    if (pos == std::string::npos) {
        std::cerr << "test bug: \"" << from << "\" not in the example\n";
        ++g_failures;
        return text;
    }
    return text.replace(pos, from.size(), to);
}

// 把文档示例里的 from 换成 to，解析应当失败；返回错误信息。
std::string errorFor(const std::string& from, const std::string& to) {
    oi::CameraCalibration c;
    c.fx = 123.0;
    const oi::Status st = oi::parseCalibration(replaced(kDocExample, from, to), &c);
    CHECK(!st.ok());
    CHECK(c.fx == 123.0);  // 失败时 *out 不变
    return st.message();
}

void testOptionalKeys() {
    std::string text = replaced(kDocExample, "\"camera_id\": \"cam1\",\n", "");
    text = replaced(text,
                    ",\n  \"rms_px\": 0.09,\n  \"description\": \"棋盘格 11x8 内角点，格子 5 mm，"
                    "2026-12-08 标定\"",
                    "");
    oi::CameraCalibration c;
    const oi::Status st = oi::parseCalibration(text, &c);
    CHECK(st.ok());
    if (!st.ok()) std::cerr << st.message() << "\n" << text << "\n";
    CHECK(c.camera_id.empty() && c.description.empty() && c.rms_px == 0.0);
}

void testErrors() {
    CHECK(contains(errorFor("\"openinspect.calibration\"", "\"openinspect.flow\""),
                   "\"format\" must be"));
    CHECK(contains(errorFor("\"version\": 1", "\"version\": 2"), "version"));
    CHECK(contains(errorFor("\"pinhole\"", "\"telecentric\""), "unsupported camera model"));
    CHECK(contains(errorFor("\"rms_px\"", "\"rms\""), "unknown key \"rms\""));
    CHECK(contains(errorFor("\"cy\": 1019.6", "\"cy\": 1019.6, \"skew\": 0"),
                   "unknown key \"skew\" in \"intrinsics\""));
    CHECK(contains(errorFor("\"width\": 2448", "\"width\": 0"), "positive integer"));
    CHECK(contains(errorFor("\"height\": 2048", "\"height\": 20.5"), "positive integer"));
    CHECK(contains(errorFor("\"fx\": 4012.5", "\"fx\": -1"), "must be positive"));
    CHECK(contains(errorFor("\"fy\": 4011.8, ", ""), "needs \"fy\""));
    CHECK(contains(errorFor("-0.03]", "-0.03, 0]"), "array of 5 numbers"));
    CHECK(contains(errorFor("0.124", "\"x\""), "finite number"));
    CHECK(contains(errorFor("0.124", "1e999"), "number out of range"));  // JSON 解析器就拒绝
    CHECK(contains(errorFor("[1, 0, 0, 0, 1, 0, 0, 0, 1]", "[1.01, 0, 0, 0, 1, 0, 0, 0, 1]"),
                   "orthonormal"));
    CHECK(contains(errorFor("[1, 0, 0, 0, 1, 0, 0, 0, 1]", "[-1, 0, 0, 0, 1, 0, 0, 0, 1]"),
                   "determinant 1"));
    CHECK(contains(errorFor("402.9]", "-402.9]"), "in front of the camera"));
    CHECK(contains(errorFor("\"plane\": {", "\"plane\": 3, \"x\": {"), "unknown key \"x\""));
    // JSON 语法错误带行号和列号。
    CHECK(contains(errorFor("\"version\": 1,", "\"version\": 1"), "line 4, column 3"));
}

void testFiles() {
    const fs::path dir = fs::temp_directory_path() / fs::u8path("oi_标定测试");
    fs::create_directories(dir);
    const fs::path path = dir / fs::u8path("相机1.calib.json");
    {
        std::ofstream file(path, std::ios::binary);
        file << oi::calibrationToJson(tiltedWithDistortion());
    }
    oi::CameraCalibration c;
    CHECK(oi::loadCalibrationFile(path.u8string(), &c).ok());
    CHECK(c.camera_id == "相机1" && c.fx == 4012.5);

    const oi::Status missing =
        oi::loadCalibrationFile((dir / fs::u8path("不存在.json")).u8string(), &c);
    CHECK(missing.code() == oi::StatusCode::kNotFound);
    CHECK(contains(missing.message(), "cannot open calibration file"));

    {
        std::ofstream file(path, std::ios::binary);
        file << "{\"format\": \"openinspect.calibration\"}";
    }
    const oi::Status bad = oi::loadCalibrationFile(path.u8string(), &c);
    CHECK(!bad.ok() && contains(bad.message(), path.u8string()) &&
          contains(bad.message(), "needs \"version\""));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    testParseDocExample();
    testWriteAndReadBack();
    testStraightDownGeometry();
    testRoundTrip();
    testNoSolution();
    testOptionalKeys();
    testErrors();
    testFiles();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
