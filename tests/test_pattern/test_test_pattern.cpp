// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试相机驱动 acquire.test_pattern 的测试：按路径加载插件，检查注册信息、open() 的错误、特性读写、
// 三种像素格式的图案、帧率节拍、超时、跟不上时不丢帧，以及停止后重新开始。退出码 = 失败的检查数。
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "oi/camera.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"

#ifndef OI_TEST_PATTERN_PLUGIN_PATH
#error "OI_TEST_PATTERN_PLUGIN_PATH must be defined by CMake"
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

using Clock = std::chrono::steady_clock;
using oi::StatusCode;

std::unique_ptr<oi::ICamera> openCamera(oi::ICameraDriver& driver, const std::string& id) {
    oi::CameraOpenSpec spec;
    spec.id = id;
    std::unique_ptr<oi::ICamera> camera;
    const oi::Status st = driver.open(spec, &camera);
    CHECK(st.ok());
    return camera;
}

void setFeatures(oi::ICamera& camera, int width, int height, const char* format, const char* rate) {
    CHECK(camera.setFeature("Width", std::to_string(width)).ok());
    CHECK(camera.setFeature("Height", std::to_string(height)).ok());
    CHECK(camera.setFeature("PixelFormat", format).ok());
    CHECK(camera.setFeature("AcquisitionFrameRate", rate).ok());
}

// 第 c 个通道的值（U8 或 U16）。
unsigned pixel(const oi::Image& img, int x, int y, int c = 0) {
    const std::uint8_t* row = img.data.get() + img.stride * static_cast<std::size_t>(y);
    const std::size_t i = static_cast<std::size_t>(x) * static_cast<std::size_t>(img.channels) +
                          static_cast<std::size_t>(c);
    if (img.depth == oi::PixelDepth::kU16) {
        std::uint16_t v = 0;
        std::memcpy(&v, row + i * 2, sizeof(v));
        return v;
    }
    return row[i];
}

// 亮块：每帧 7 像素往右走，平时 3×3，每 4 帧一次 4×4，竖直方向居中。
void checkBlock(const oi::Image& img, std::uint64_t frame_id, unsigned bright) {
    const int side = frame_id % 4 == 0 ? 4 : 3;
    const int bx =
        static_cast<int>(((frame_id - 1) * 7) % static_cast<std::uint64_t>(img.width - side + 1));
    const int by = (img.height - side) / 2;
    int count = 0, min_x = img.width, min_y = img.height, max_x = -1, max_y = -1;
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            if (pixel(img, x, y, img.channels == 3 ? 1 : 0) <= bright / 2) continue;
            ++count;
            if (x < min_x) min_x = x;
            if (y < min_y) min_y = y;
            if (x > max_x) max_x = x;
            if (y > max_y) max_y = y;
        }
    }
    CHECK(count == side * side);
    CHECK(min_x == bx && max_x == bx + side - 1);
    CHECK(min_y == by && max_y == by + side - 1);
}

void testDriver(oi::Registry& registry, std::unique_ptr<oi::ICameraDriver>* driver) {
    const std::vector<oi::CameraDriverInfo> drivers = registry.listCameraDrivers();
    CHECK(drivers.size() == 1);
    if (!drivers.empty()) {
        CHECK(drivers[0].name == "acquire.test_pattern");
        CHECK(drivers[0].license == "Apache-2.0");
    }
    CHECK(registry.createCameraDriver("acquire.test_pattern", driver).ok());
    if (!*driver) return;
    CHECK((*driver)->available());
    std::vector<oi::CameraDeviceInfo> devices(1);
    CHECK((*driver)->enumerate(&devices).ok());
    CHECK(devices.size() == 4);
    if (devices.size() == 4) {
        CHECK(devices[0].id == "pattern-1" && devices[3].id == "pattern-4");
        CHECK(devices[0].transport == "sim");
    }
}

void testOpenErrors(oi::ICameraDriver& driver) {
    std::unique_ptr<oi::ICamera> camera;
    for (const char* id : {"pattern-0", "pattern-65", "pattern-01", "pattern-", "Fake_1", ""}) {
        oi::CameraOpenSpec spec;
        spec.id = id;
        CHECK(driver.open(spec, &camera).code() == StatusCode::kNotFound);
    }
    oi::CameraOpenSpec spec;
    spec.id = "pattern-2";
    spec.buffer_count = -1;
    CHECK(driver.open(spec, &camera).code() == StatusCode::kInvalidArgument);
    spec.buffer_count = 0;
    spec.options["test_pattern.unknown"] = "1";
    CHECK(driver.open(spec, &camera).code() == StatusCode::kInvalidArgument);
    spec.options.clear();
    spec.options["aravis.packet_resend"] = "1";  // 别的驱动的选项不管
    CHECK(driver.open(spec, &camera).ok());
    std::unique_ptr<oi::ICamera> second;
    CHECK(driver.open(spec, &second).code() == StatusCode::kUnavailable);
    camera.reset();
    CHECK(driver.open(spec, &second).ok());
}

void testFeatures(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-3");
    if (!camera) return;
    std::string v;
    CHECK(camera->getFeature("Width", &v).ok() && v == "640");
    CHECK(camera->getFeature("Height", &v).ok() && v == "480");
    CHECK(camera->getFeature("PixelFormat", &v).ok() && v == "Mono8");
    CHECK(camera->getFeature("AcquisitionFrameRate", &v).ok() && v == "10");
    for (const char* bad : {"15", "4097", "-1", "+64", "64 ", "abc", ""}) {
        CHECK(camera->setFeature("Width", bad).code() == StatusCode::kInvalidArgument);
    }
    CHECK(camera->setFeature("PixelFormat", "RGB8").code() == StatusCode::kInvalidArgument);
    for (const char* bad : {"0", "0.05", "1e3", "2000", "-5", "1,5", ""}) {
        CHECK(camera->setFeature("AcquisitionFrameRate", bad).code() ==
              StatusCode::kInvalidArgument);
    }
    CHECK(camera->setFeature("AcquisitionFrameRate", "12.5").ok());
    CHECK(camera->getFeature("AcquisitionFrameRate", &v).ok() && v == "12.5");
    CHECK(camera->setFeature("NoSuch", "1").code() == StatusCode::kNotFound);
    CHECK(camera->getFeature("NoSuch", &v).code() == StatusCode::kNotFound);
    CHECK(camera->executeCommand("DeviceReset").code() == StatusCode::kNotFound);
    CHECK(camera->getFeature("Width", &v).ok() && v == "640");  // 失败的写入不改值

    oi::Frame frame;
    CHECK(camera->grab(0, &frame).code() == StatusCode::kFailedPrecondition);
    CHECK(camera->stop().ok());  // 没开始时 stop() 什么都不做
    CHECK(camera->start().ok());
    CHECK(camera->start().code() == StatusCode::kFailedPrecondition);
    CHECK(camera->setFeature("Width", "320").code() == StatusCode::kFailedPrecondition);
    CHECK(camera->setFeature("PixelFormat", "BGR8").code() == StatusCode::kFailedPrecondition);
    CHECK(camera->setFeature("AcquisitionFrameRate", "30").ok());  // 帧率采集中也能改
    CHECK(camera->stop().ok());
    CHECK(camera->setFeature("Width", "320").ok());
}

// Mono8：图案、帧号、时间戳；图像在相机析构后仍然有效。
void testMono8(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-1");
    if (!camera) return;
    setFeatures(*camera, 160, 120, "Mono8", "1000");
    CHECK(camera->start().ok());
    std::uint64_t last_ts = 0;
    oi::Frame frame;
    for (int i = 0; i < 12; ++i) {
        if (!camera->grab(1000, &frame).ok()) {
            CHECK(false);
            break;
        }
        CHECK(frame.image.width == 160 && frame.image.height == 120);
        CHECK(frame.image.channels == 1 && frame.image.depth == oi::PixelDepth::kU8);
        CHECK(frame.image.camera_id == "pattern-1");
        CHECK(frame.image.timestamp_ns > 0);
        CHECK(frame.frame_id == static_cast<std::uint64_t>(i) + 1);  // 从 1 起连续
        CHECK(i == 0 || frame.device_timestamp > last_ts);
        last_ts = frame.device_timestamp;
        checkBlock(frame.image, frame.frame_id, 220);
        CHECK(pixel(frame.image, 1, 1) == 20);    // 左上角最暗
        CHECK(pixel(frame.image, 64, 30) == 80);  // 网格线
        CHECK(pixel(frame.image, 158, 1) < 100);  // 背景都比 100 暗
    }
    camera.reset();
    CHECK(frame.image.data && pixel(frame.image, 64, 30) == 80);
}

void testMono16AndBgr8(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-4");
    if (!camera) return;
    setFeatures(*camera, 64, 48, "Mono16", "100");
    CHECK(camera->start().ok());
    oi::Frame frame;
    CHECK(camera->grab(1000, &frame).ok());
    CHECK(frame.image.channels == 1 && frame.image.depth == oi::PixelDepth::kU16);
    CHECK(frame.image.stride == 64 * 2);
    CHECK(pixel(frame.image, 1, 1) == 20u << 8);
    checkBlock(frame.image, frame.frame_id, 220u << 8);
    CHECK(camera->stop().ok());

    CHECK(camera->setFeature("PixelFormat", "BGR8").ok());
    CHECK(camera->start().ok());
    CHECK(camera->grab(1000, &frame).ok());
    CHECK(frame.image.channels == 3 && frame.image.depth == oi::PixelDepth::kU8);
    CHECK(pixel(frame.image, 1, 1, 0) == 20 && pixel(frame.image, 1, 1, 1) == 20);
    CHECK(pixel(frame.image, 1, 1, 2) == 10);
    checkBlock(frame.image, frame.frame_id, 220);
    const int side = frame.frame_id % 4 == 0 ? 4 : 3;
    const int bx =
        static_cast<int>(((frame.frame_id - 1) * 7) % static_cast<std::uint64_t>(64 - side + 1));
    const int by = (48 - side) / 2;
    CHECK(pixel(frame.image, bx, by, 0) == 40 && pixel(frame.image, bx, by, 2) == 255);
}

// 节拍、超时、跟不上时不丢帧、重新开始后帧号从 1 起。只检查不会因为机器慢而失败的方向。
void testTiming(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-5");
    if (!camera) return;
    setFeatures(*camera, 32, 32, "Mono8", "20");
    oi::Frame frame;
    Clock::time_point t0 = Clock::now();
    CHECK(camera->start().ok());
    for (std::uint64_t id = 1; id <= 3; ++id) {
        CHECK(camera->grab(1000, &frame).ok() && frame.frame_id == id);
    }
    CHECK(Clock::now() - t0 >= std::chrono::milliseconds(95));  // 第 1 帧马上出，第 3 帧在 100 ms
    CHECK(camera->stop().ok());

    // 睡过 10 帧再取：帧号照样连续，这一帧马上给，下一帧从这时起再等一个周期（10 ms）。
    CHECK(camera->setFeature("AcquisitionFrameRate", "100").ok());
    CHECK(camera->start().ok());
    CHECK(camera->grab(1000, &frame).ok() && frame.frame_id == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    t0 = Clock::now();
    CHECK(camera->grab(1000, &frame).ok() && frame.frame_id == 2);
    CHECK(camera->grab(1000, &frame).ok() && frame.frame_id == 3);
    CHECK(Clock::now() - t0 >= std::chrono::milliseconds(9));
    CHECK(camera->stop().ok());

    CHECK(camera->setFeature("AcquisitionFrameRate", "0.1").ok());
    CHECK(camera->start().ok());
    CHECK(camera->grab(1000, &frame).ok());
    CHECK(frame.frame_id == 1);
    t0 = Clock::now();
    CHECK(camera->grab(0, &frame).code() == StatusCode::kDeadlineExceeded);
    CHECK(camera->grab(30, &frame).code() == StatusCode::kDeadlineExceeded);
    const auto waited = Clock::now() - t0;
    CHECK(waited >= std::chrono::milliseconds(25) && waited < std::chrono::seconds(5));
}

}  // namespace

// 触发模式：软件触发一次出一帧，过了曝光时间才到；别的触发源没有人给信号，不出图。
void testTrigger(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-6");
    if (!camera) return;
    setFeatures(*camera, 32, 32, "Mono8", "1000");
    for (const auto& f : {std::pair<const char*, const char*>{"TriggerSelector", "FrameBurstStart"},
                          {"TriggerMode", "on"},
                          {"TriggerSource", "Line9"},
                          {"ExposureTime", "0"}}) {
        CHECK(camera->setFeature(f.first, f.second).code() == StatusCode::kInvalidArgument);
    }
    for (const auto& f : {std::pair<const char*, const char*>{"TriggerSelector", "FrameStart"},
                          {"TriggerMode", "On"},
                          {"TriggerSource", "Software"},
                          {"ExposureTime", "30000"}}) {
        std::string v;
        CHECK(camera->setFeature(f.first, f.second).ok());
        CHECK(camera->getFeature(f.first, &v).ok() && v == f.second);
    }
    oi::Frame frame;
    CHECK(camera->executeCommand("TriggerSoftware").ok());  // 没在采集，不出图
    CHECK(camera->start().ok());
    CHECK(camera->grab(50, &frame).code() == StatusCode::kDeadlineExceeded);
    const auto begin = std::chrono::steady_clock::now();
    CHECK(camera->executeCommand("TriggerSoftware").ok());
    CHECK(camera->executeCommand("TriggerSoftware").ok());
    CHECK(camera->grab(5000, &frame).ok() && frame.frame_id == 1);
    CHECK(std::chrono::steady_clock::now() - begin >= std::chrono::milliseconds(30));
    CHECK(camera->grab(5000, &frame).ok() && frame.frame_id == 2);
    CHECK(camera->grab(0, &frame).code() == StatusCode::kDeadlineExceeded);
    // 重新开始采集，没到的那一帧作废。
    CHECK(camera->executeCommand("TriggerSoftware").ok());
    CHECK(camera->stop().ok() && camera->start().ok());
    CHECK(camera->grab(60, &frame).code() == StatusCode::kDeadlineExceeded);
    CHECK(camera->setFeature("TriggerSource", "Line1").ok());
    CHECK(camera->executeCommand("TriggerSoftware").ok());
    CHECK(camera->grab(60, &frame).code() == StatusCode::kDeadlineExceeded);
    // 关掉触发，接着自己出图。
    CHECK(camera->setFeature("TriggerMode", "Off").ok());
    CHECK(camera->grab(5000, &frame).ok() && frame.frame_id == 1);
}

// 曝光和增益（调曝光用，任务 042）：范围、自动模式、图的亮度跟着变。
void testExposure(oi::ICameraDriver& driver) {
    auto camera = openCamera(driver, "pattern-7");
    if (!camera) return;
    setFeatures(*camera, 32, 32, "Mono8", "1000");
    oi::CameraFeatureRange range;
    CHECK(camera->getFeatureRange("ExposureTime", &range).ok());
    CHECK(range.min == 1.0 && range.max == 1e7 && range.step == 1.0 && range.unit == "us");
    CHECK(camera->getFeatureRange("Gain", &range).ok());
    CHECK(range.min == 0.0 && range.max == 24.0 && range.step == 0.0 && range.unit == "dB");
    CHECK(camera->getFeatureRange("GainAuto", &range).code() == StatusCode::kInvalidArgument);
    CHECK(camera->getFeatureRange("NoSuch", &range).code() == StatusCode::kNotFound);
    for (const char* bad : {"-1", "24.5", "x"}) {
        CHECK(camera->setFeature("Gain", bad).code() == StatusCode::kInvalidArgument);
    }
    CHECK(camera->setFeature("ExposureAuto", "on").code() == StatusCode::kInvalidArgument);

    // 看左上角的网格线：平时 80。
    CHECK(camera->start().ok());
    const auto corner = [&camera] {
        oi::Frame frame;
        CHECK(camera->grab(1000, &frame).ok());
        return frame.image.empty() ? -1 : static_cast<int>(frame.image.data[0]);
    };
    CHECK(camera->setFeature("ExposureTime", "10000").ok());
    CHECK(corner() == 80);  // 平时亮度不管曝光
    CHECK(camera->setFeature("SceneLight", "Real").ok());
    CHECK(corner() == 160);
    CHECK(camera->setFeature("Gain", "6.5").ok());  // 约 2.1 倍，到了最亮
    CHECK(corner() == 255);
    CHECK(camera->setFeature("ExposureTime", "2500").ok());
    CHECK(corner() == 85);

    // 自动的时候相机自己调，不让设；关掉以后停在那个值上。
    std::string value;
    CHECK(camera->setFeature("Gain", "0").ok());
    CHECK(camera->setFeature("GainAuto", "Continuous").ok());
    CHECK(camera->setFeature("Gain", "3").code() == StatusCode::kFailedPrecondition);
    CHECK(camera->setFeature("ExposureAuto", "Continuous").ok());
    CHECK(camera->setFeature("ExposureTime", "100").code() == StatusCode::kFailedPrecondition);
    CHECK(corner() == 180);
    CHECK(camera->getFeature("ExposureTime", &value).ok() && value == "11250");
    CHECK(camera->setFeature("ExposureAuto", "Off").ok());
    CHECK(corner() == 180);
    CHECK(camera->setFeature("ExposureTime", "5000").ok());
    CHECK(corner() == 80);
}

int main() {
    oi::Registry registry;
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_TEST_PATTERN_PLUGIN_PATH, registry);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return g_failures;
    }
    std::unique_ptr<oi::ICameraDriver> driver;
    testDriver(registry, &driver);
    if (driver) {
        testOpenErrors(*driver);
        testFeatures(*driver);
        testMono8(*driver);
        testMono16AndBgr8(*driver);
        testTiming(*driver);
        testTrigger(*driver);
        testExposure(*driver);
    }
    if (g_failures == 0) std::cout << "all test_pattern checks passed\n";
    return g_failures;
}
