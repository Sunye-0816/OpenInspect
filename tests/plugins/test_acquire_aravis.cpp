// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// acquire.aravis 插件测试：
// 1. 像素格式转换纯函数（全部 17 种格式、打包行对齐检查、4 种 Bayer 排列防红蓝反转）；
// 2. 通过 PluginLoader 按路径加载插件，检查注册信息与 enumerate() 不列出模拟相机；
// 3. 用模拟相机 Fake_1 测试 open 错误、特性读写与锁定、自由运行、生命周期、图像脱离相机后存活、
//    以及两线程并发取图（各 50 帧）；
// 4. 用 Aravis 内置回环 GigE 模拟器（ArvGvFakeCamera，127.0.0.1）测试 GigE 枚举、独占控制、
//    软件触发超时（kDeadlineExceeded）与 TriggerSoftware 触发取图。
// 退出码 = 失败的检查数。
#include <arv.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "oi/camera.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "pixel_convert.h"

#ifndef OI_ACQUIRE_ARAVIS_PLUGIN_PATH
#error "OI_ACQUIRE_ARAVIS_PLUGIN_PATH must be defined by CMake"
#endif

namespace {

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

using oi::acquire_aravis::convertPixelBuffer;
using oi::acquire_aravis::OutputFormat;
using oi::acquire_aravis::outputFormatOf;
using oi::acquire_aravis::parsePixelFormat;
using oi::acquire_aravis::PixelFormat;
using oi::acquire_aravis::validateDimensions;

constexpr char kExpectedLicense[] =
    "Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND LGPL-2.1-only AND MIT AND "
    "BSD-3-Clause AND Zlib";

std::uint16_t readU16(const oi::Image& img, int x, int y) {
    const auto* row = reinterpret_cast<const std::uint16_t*>(
        img.data.get() + static_cast<std::size_t>(y) * img.stride);
    return row[x];
}

void testPixelFormatsMono() {
    PixelFormat fmt = PixelFormat::kMono8;

    // 未知格式应拒绝
    CHECK(!parsePixelFormat("YUV422Packed", &fmt));
    CHECK(!parsePixelFormat("", &fmt));

    // Mono8（含源行填充）
    CHECK(parsePixelFormat("Mono8", &fmt) && fmt == PixelFormat::kMono8);
    {
        const std::vector<std::uint8_t> raw = {10, 20, 30, 99, 40, 50, 60, 88};
        oi::Image dst = oi::Image::allocate(3, 2, 1, oi::PixelDepth::kU8);
        oi::Status st = convertPixelBuffer(fmt, raw.data(), raw.size(), 3, 2, 4, &dst);
        CHECK(st.ok());
        CHECK(dst.data[0] == 10 && dst.data[1] == 20 && dst.data[2] == 30);
        CHECK(dst.data[3] == 40 && dst.data[4] == 50 && dst.data[5] == 60);
    }

    // Mono10（2 字节小端，左移 6 位）
    CHECK(parsePixelFormat("Mono10", &fmt) && fmt == PixelFormat::kMono10);
    {
        const std::vector<std::uint8_t> raw = {0xFF, 0x03, 0x5A, 0x02, 0x01, 0x00, 0x00, 0x00};
        oi::Image dst = oi::Image::allocate(4, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 4, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == static_cast<std::uint16_t>(0x03FFu << 6));  // 65472
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0x025Au << 6));  // 0x9680
        CHECK(readU16(dst, 2, 0) == static_cast<std::uint16_t>(1u << 6));       // 64
        CHECK(readU16(dst, 3, 0) == 0u);
    }

    // Mono12（2 字节小端，左移 4 位）
    CHECK(parsePixelFormat("Mono12", &fmt) && fmt == PixelFormat::kMono12);
    {
        const std::vector<std::uint8_t> raw = {0xFF, 0x0F, 0x23, 0x0A};
        oi::Image dst = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == 65520u);  // 4095 << 4
        CHECK(readU16(dst, 1, 0) == 0xA230u);
    }

    // Mono14（2 字节小端，左移 2 位）
    CHECK(parsePixelFormat("Mono14", &fmt) && fmt == PixelFormat::kMono14);
    {
        const std::vector<std::uint8_t> raw = {0xFF, 0x3F, 0x12, 0x34};
        oi::Image dst = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == 65532u);  // 16383 << 2
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0x3412u << 2));
    }

    // Mono16（2 字节小端，不移位）
    CHECK(parsePixelFormat("Mono16", &fmt) && fmt == PixelFormat::kMono16);
    {
        const std::vector<std::uint8_t> raw = {0x34, 0x12, 0xFF, 0xFF};
        oi::Image dst = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == 0x1234u);
        CHECK(readU16(dst, 1, 0) == 0xFFFFu);
    }

    // Mono10p（GenICam 打包，5 字节 = 4 像素，低位在前，解包后左移 6 位）
    // 像素值：0x3A5、0x2B6、0x1C7、0x0D8 -> 5 字节：0xA5, 0xDB, 0x7A, 0x1C, 0x36
    CHECK(parsePixelFormat("Mono10p", &fmt) && fmt == PixelFormat::kMono10p);
    {
        const std::vector<std::uint8_t> raw = {0xA5, 0xDB, 0x7A, 0x1C, 0x36,
                                               0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        oi::Image dst = oi::Image::allocate(4, 2, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 4, 2, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == static_cast<std::uint16_t>(0x3A5u << 6));
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0x2B6u << 6));
        CHECK(readU16(dst, 2, 0) == static_cast<std::uint16_t>(0x1C7u << 6));
        CHECK(readU16(dst, 3, 0) == static_cast<std::uint16_t>(0x0D8u << 6));
        for (int x = 0; x < 4; ++x) {
            CHECK(readU16(dst, x, 1) == static_cast<std::uint16_t>(0x3FFu << 6));
        }
        // 宽度 * 10 不是 8 的倍数应拒绝
        CHECK(validateDimensions(fmt, 2, 1, nullptr).code() == oi::StatusCode::kInvalidArgument);
        CHECK(validateDimensions(fmt, 3, 1, nullptr).code() == oi::StatusCode::kInvalidArgument);
        CHECK(validateDimensions(fmt, 4, 1, nullptr).ok());
    }

    // Mono12p（GenICam 打包，AB CD EF -> 0xDAB、0xEFC，再左移 4 位）
    CHECK(parsePixelFormat("Mono12p", &fmt) && fmt == PixelFormat::kMono12p);
    {
        const std::vector<std::uint8_t> raw = {0xAB, 0xCD, 0xEF};
        oi::Image dst = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == static_cast<std::uint16_t>(0xDABu << 4));
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0xEFCu << 4));
        CHECK(validateDimensions(fmt, 3, 1, nullptr).code() == oi::StatusCode::kInvalidArgument);
    }

    // Mono10Packed（GigE Vision 老格式，3 字节 = 2 像素，解包后左移 6 位）
    CHECK(parsePixelFormat("Mono10Packed", &fmt) && fmt == PixelFormat::kMono10Packed);
    {
        // b0=0xAB, b1=0x12 (p0 LSB=2, p1 LSB=1), b2=0xEF -> p0=0x2AE, p1=0x3BD
        const std::vector<std::uint8_t> raw = {0xAB, 0x12, 0xEF, 0xFF, 0x33, 0xFF};
        oi::Image dst = oi::Image::allocate(4, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 4, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == static_cast<std::uint16_t>(0x2AEu << 6));
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0x3BDu << 6));
        CHECK(readU16(dst, 2, 0) == static_cast<std::uint16_t>(0x3FFu << 6));
        CHECK(readU16(dst, 3, 0) == static_cast<std::uint16_t>(0x3FFu << 6));
        CHECK(validateDimensions(fmt, 3, 1, nullptr).code() == oi::StatusCode::kInvalidArgument);
    }

    // Mono12Packed（GigE Vision 老格式，AB CD EF -> 0xABD、0xEFC，再左移 4 位）
    CHECK(parsePixelFormat("Mono12Packed", &fmt) && fmt == PixelFormat::kMono12Packed);
    {
        const std::vector<std::uint8_t> raw = {0xAB, 0xCD, 0xEF};
        oi::Image dst = oi::Image::allocate(2, 1, 1, oi::PixelDepth::kU16);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(readU16(dst, 0, 0) == static_cast<std::uint16_t>(0xABDu << 4));
        CHECK(readU16(dst, 1, 0) == static_cast<std::uint16_t>(0xEFCu << 4));
        CHECK(validateDimensions(fmt, 1, 1, nullptr).code() == oi::StatusCode::kInvalidArgument);
        // 数据过短应报错
        CHECK(convertPixelBuffer(fmt, raw.data(), 2, 2, 1, 0, &dst).code() ==
              oi::StatusCode::kInvalidArgument);
    }
}

void testPixelFormatsColorAndBayer() {
    // 4 种 Bayer 排列：按 GenICam 定义填 R=200、G=100、B=50，核对内部像素为 B=50、G=100、R=200。
    struct BayerCase {
        const char* name;
        PixelFormat expected_fmt;
        int r_x;
        int r_y;
        int b_x;
        int b_y;
    };
    const BayerCase cases[] = {
        {"BayerRG8", PixelFormat::kBayerRG8, 0, 0, 1, 1},
        {"BayerGR8", PixelFormat::kBayerGR8, 1, 0, 0, 1},
        {"BayerGB8", PixelFormat::kBayerGB8, 0, 1, 1, 0},
        {"BayerBG8", PixelFormat::kBayerBG8, 1, 1, 0, 0},
    };
    constexpr int kW = 8;
    constexpr int kH = 8;
    for (const auto& c : cases) {
        PixelFormat fmt = PixelFormat::kMono8;
        CHECK(parsePixelFormat(c.name, &fmt) && fmt == c.expected_fmt);
        const OutputFormat out_fmt = outputFormatOf(fmt);
        CHECK(out_fmt.channels == 3 && out_fmt.depth == oi::PixelDepth::kU8);

        std::vector<std::uint8_t> raw(static_cast<std::size_t>(kW * kH), 100);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                std::uint8_t val = 100;
                if ((x & 1) == c.r_x && (y & 1) == c.r_y) {
                    val = 200;
                } else if ((x & 1) == c.b_x && (y & 1) == c.b_y) {
                    val = 50;
                }
                raw[static_cast<std::size_t>(y * kW + x)] = val;
            }
        }

        oi::Image dst = oi::Image::allocate(kW, kH, 3, oi::PixelDepth::kU8);
        const std::uint8_t* ptr_before = dst.data.get();
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), kW, kH, 0, &dst).ok());
        CHECK(dst.data.get() == ptr_before);  // 原地写入，不重新分配

        for (int y = 2; y < kH - 2; ++y) {
            for (int x = 2; x < kW - 2; ++x) {
                const std::uint8_t* px = dst.data.get() + static_cast<std::size_t>(y) * dst.stride +
                                         static_cast<std::size_t>(x) * 3;
                CHECK(px[0] == 50);   // B
                CHECK(px[1] == 100);  // G
                CHECK(px[2] == 200);  // R
            }
        }
    }

    // RGB8 / RGB8Packed -> BGR
    for (const char* name : {"RGB8", "RGB8Packed"}) {
        PixelFormat fmt = PixelFormat::kMono8;
        CHECK(parsePixelFormat(name, &fmt) && fmt == PixelFormat::kRgb8);
        const std::vector<std::uint8_t> raw = {200, 100, 50, 10, 20, 30};
        oi::Image dst = oi::Image::allocate(2, 1, 3, oi::PixelDepth::kU8);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(dst.data[0] == 50 && dst.data[1] == 100 && dst.data[2] == 200);
        CHECK(dst.data[3] == 30 && dst.data[4] == 20 && dst.data[5] == 10);
    }

    // BGR8 / BGR8Packed -> BGR
    for (const char* name : {"BGR8", "BGR8Packed"}) {
        PixelFormat fmt = PixelFormat::kMono8;
        CHECK(parsePixelFormat(name, &fmt) && fmt == PixelFormat::kBgr8);
        const std::vector<std::uint8_t> raw = {50, 100, 200, 30, 20, 10};
        oi::Image dst = oi::Image::allocate(2, 1, 3, oi::PixelDepth::kU8);
        CHECK(convertPixelBuffer(fmt, raw.data(), raw.size(), 2, 1, 0, &dst).ok());
        CHECK(dst.data[0] == 50 && dst.data[1] == 100 && dst.data[2] == 200);
        CHECK(dst.data[3] == 30 && dst.data[4] == 20 && dst.data[5] == 10);
    }
}

void testRegistrationAndOpenErrors(const oi::Registry& registry) {
    const auto drivers = registry.listCameraDrivers();
    CHECK(drivers.size() == 1);
    if (!drivers.empty()) {
        CHECK(drivers[0].name == "acquire.aravis");
        CHECK(drivers[0].version == "0.3.0");
        CHECK(drivers[0].license == kExpectedLicense);
        CHECK(drivers[0].summary.find("GigE") != std::string::npos);
        CHECK(drivers[0].summary.find("nanosecond") != std::string::npos);
    }

    std::unique_ptr<oi::ICameraDriver> driver;
    CHECK(registry.createCameraDriver("acquire.aravis", &driver).ok());
    CHECK(driver != nullptr);
    if (!driver) return;
    CHECK(driver->available());

    // enumerate() 成功且不含模拟相机
    std::vector<oi::CameraDeviceInfo> devices;
    CHECK(driver->enumerate(&devices).ok());
    for (const auto& d : devices) {
        CHECK(d.id.rfind("Fake_", 0) != 0);
        CHECK(d.transport != "sim");
    }

    // open() 错误校验
    std::unique_ptr<oi::ICamera> cam;
    {
        oi::CameraOpenSpec spec;
        spec.id = "NoSuchCamera_OpenInspect_999";
        CHECK(driver->open(spec, &cam).code() == oi::StatusCode::kNotFound);
        CHECK(cam == nullptr);
    }
    {
        oi::CameraOpenSpec spec;
        spec.id = "Fake_1";
        spec.buffer_count = -1;
        CHECK(driver->open(spec, &cam).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::CameraOpenSpec spec;
        spec.id = "Fake_1";
        spec.options["aravis.nope"] = "1";
        CHECK(driver->open(spec, &cam).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::CameraOpenSpec spec;
        spec.id = "";
        CHECK(driver->open(spec, &cam).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        // 非本驱动前缀的选项应被忽略
        oi::CameraOpenSpec spec;
        spec.id = "Fake_1";
        spec.options["other_driver.flag"] = "on";
        CHECK(driver->open(spec, &cam).ok());
        CHECK(cam != nullptr);
        cam.reset();
    }

    // 打开过 Fake_1（已启用 Fake 接口）之后，enumerate() 仍然不列出模拟相机
    CHECK(driver->enumerate(&devices).ok());
    for (const auto& d : devices) {
        CHECK(d.id.rfind("Fake_", 0) != 0);
        CHECK(d.transport != "sim");
    }
}

void testFakeCameraFeaturesAndAcquisition(const oi::Registry& registry) {
    std::unique_ptr<oi::ICameraDriver> driver;
    CHECK(registry.createCameraDriver("acquire.aravis", &driver).ok());
    if (!driver) return;

    std::unique_ptr<oi::ICamera> cam;
    oi::CameraOpenSpec spec;
    spec.id = "Fake_1";
    CHECK(driver->open(spec, &cam).ok());
    if (!cam) return;

    const oi::CameraDeviceInfo info = cam->device();
    CHECK(info.id == "Fake_1");
    CHECK(info.vendor == "Aravis");
    CHECK(info.model == "Fake");
    CHECK(info.transport == "sim");

    // 读写 Width、Height、PixelFormat
    CHECK(cam->setFeature("Width", "64").ok());
    CHECK(cam->setFeature("Height", "48").ok());
    CHECK(cam->setFeature("PixelFormat", "Mono8").ok());

    std::string val;
    CHECK(cam->getFeature("Width", &val).ok() && val == "64");
    CHECK(cam->getFeature("Height", &val).ok() && val == "48");
    CHECK(cam->getFeature("PixelFormat", &val).ok() && val == "Mono8");

    // 浮点数回读精度（1000000 / 33333 = 30.00030000300003...）与整数/布尔/字符串特性
    CHECK(cam->setFeature("AcquisitionFramePeriod", "33333").ok());
    CHECK(cam->getFeature("AcquisitionFrameRate", &val).ok());
    const double fps_read = std::stod(val);
    CHECK(std::abs(fps_read - (1000000.0 / 33333.0)) < 1e-12);
    CHECK(cam->setFeature("ExposureTimeAbs", "5000").ok());
    CHECK(cam->getFeature("ExposureTimeAbs", &val).ok() && val == "5000");

    // 数值特性的范围：曝光是浮点数，没写步长；增益是整数。
    oi::CameraFeatureRange range;
    CHECK(cam->getFeatureRange("ExposureTimeAbs", &range).ok());
    CHECK(range.min == 10.0 && range.max == 10000000.0 && range.step == 0.0 && range.unit.empty());
    CHECK(cam->getFeatureRange("GainRaw", &range).ok());
    CHECK(range.min == 0.0 && range.max == 10.0 && range.step == 1.0);
    CHECK(cam->getFeatureRange("GainAuto", &range).code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->getFeatureRange("TestBoolean", &range).code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->getFeatureRange("TriggerSoftware", &range).code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(cam->getFeatureRange("NoSuchFeature", &range).code() == oi::StatusCode::kNotFound);
    CHECK(cam->getFeatureRange("GainRaw", nullptr).code() == oi::StatusCode::kInvalidArgument);

    CHECK(cam->setFeature("TestBoolean", "true").ok());
    CHECK(cam->getFeature("TestBoolean", &val).ok() && val == "true");
    CHECK(cam->setFeature("TestBoolean", "false").ok());
    CHECK(cam->getFeature("TestBoolean", &val).ok() && val == "false");
    CHECK(cam->setFeature("TestBoolean", "yes").code() == oi::StatusCode::kInvalidArgument);

    CHECK(cam->setFeature("TestStringReg", "oi_test_cam").ok());
    CHECK(cam->getFeature("TestStringReg", &val).ok() && val == "oi_test_cam");

    // 错误特性名、非法值、只读节点与命令节点
    CHECK(cam->getFeature("NoSuchFeature", &val).code() == oi::StatusCode::kNotFound);
    CHECK(cam->setFeature("NoSuchFeature", "1").code() == oi::StatusCode::kNotFound);
    CHECK(cam->executeCommand("NoSuchCommand").code() == oi::StatusCode::kNotFound);

    CHECK(cam->setFeature("Width", "not_a_number").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("Width", "0x40").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("Width", "0").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("Width", "999999").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("PixelFormat", "InvalidFormat").code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("ExposureTimeAbs", "abc").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->setFeature("SensorWidth", "100").code() == oi::StatusCode::kFailedPrecondition);
    CHECK(cam->setFeature("TriggerSoftware", "1").code() == oi::StatusCode::kInvalidArgument);
    CHECK(cam->executeCommand("Width").code() == oi::StatusCode::kInvalidArgument);

    // 生命周期检查：start() 之前 grab() 报错；未开始时 stop() 返回 Ok
    oi::Frame frame;
    CHECK(cam->grab(50, &frame).code() == oi::StatusCode::kFailedPrecondition);
    CHECK(cam->stop().ok());

    // 自由运行：设高帧率加速测试，取 10 帧
    CHECK(cam->setFeature("AcquisitionFramePeriod", "5000").ok());  // 200 fps
    CHECK(cam->start().ok());
    CHECK(cam->start().code() == oi::StatusCode::kFailedPrecondition);
    CHECK(cam->setFeature("Width", "32").code() == oi::StatusCode::kFailedPrecondition);
    CHECK(cam->setFeature("PixelFormat", "Mono16").code() == oi::StatusCode::kFailedPrecondition);

    std::uint64_t prev_frame_id = 0;
    std::int64_t prev_ts = 0;
    std::set<const std::uint8_t*> seen_ptrs;
    for (int i = 0; i < 10; ++i) {
        oi::Status st = cam->grab(2000, &frame);
        CHECK(st.ok());
        if (!st.ok()) break;
        CHECK(frame.image.width == 64);
        CHECK(frame.image.height == 48);
        CHECK(frame.image.channels == 1);
        CHECK(frame.image.depth == oi::PixelDepth::kU8);
        CHECK(frame.image.camera_id == info.id);
        CHECK(frame.frame_id > prev_frame_id);
        CHECK(frame.image.timestamp_ns > prev_ts);
        CHECK(frame.device_timestamp > 0);
        prev_frame_id = frame.frame_id;
        prev_ts = frame.image.timestamp_ns;
        seen_ptrs.insert(frame.image.data.get());
    }
    // 复用同一 Frame 变量连续取 10 帧时，图像池应复用少量缓冲区，不逐帧分配
    CHECK(seen_ptrs.size() <= 3);

    // stop() 两次都返回 Ok
    CHECK(cam->stop().ok());
    CHECK(cam->stop().ok());

    // 验证 Mono16、BayerRG8、RGB8 端到端取图
    struct FormatCheck {
        const char* name;
        int channels;
        oi::PixelDepth depth;
    };
    const FormatCheck fmt_checks[] = {
        {"Mono16", 1, oi::PixelDepth::kU16},
        {"BayerRG8", 3, oi::PixelDepth::kU8},
        {"RGB8", 3, oi::PixelDepth::kU8},
    };
    for (const auto& fc : fmt_checks) {
        CHECK(cam->setFeature("PixelFormat", fc.name).ok());
        CHECK(cam->start().ok());
        oi::Frame f;
        CHECK(cam->grab(2000, &f).ok());
        CHECK(f.image.width == 64 && f.image.height == 48);
        CHECK(f.image.channels == fc.channels && f.image.depth == fc.depth);
        CHECK(cam->stop().ok());
    }

    // 相机和驱动析构后，之前交出的图像仍然有效
    oi::Image detached;
    std::vector<std::uint8_t> snapshot;
    CHECK(cam->setFeature("PixelFormat", "Mono8").ok());
    CHECK(cam->start().ok());
    {
        oi::Frame f;
        CHECK(cam->grab(2000, &f).ok());
        detached = f.image;
        snapshot.assign(
            detached.data.get(),
            detached.data.get() + detached.stride * static_cast<std::size_t>(detached.height));
    }
    cam.reset();
    driver.reset();

    CHECK(!detached.empty());
    CHECK(detached.width == 64 && detached.height == 48);
    CHECK(std::memcmp(detached.data.get(), snapshot.data(), snapshot.size()) == 0);
}

void testFrameHostTimestamp(const oi::Registry& registry) {
    std::unique_ptr<oi::ICameraDriver> driver;
    CHECK(registry.createCameraDriver("acquire.aravis", &driver).ok());
    if (!driver) return;

    std::unique_ptr<oi::ICamera> cam;
    oi::CameraOpenSpec spec;
    spec.id = "Fake_1";
    CHECK(driver->open(spec, &cam).ok());
    if (!cam) return;

    // 使用默认 25 Hz（40 ms/帧），start() 后先睡 300 ms 再 grab()，第一帧已在队列里等过约 260 ms。
    CHECK(cam->setFeature("Width", "64").ok());
    CHECK(cam->setFeature("Height", "48").ok());
    CHECK(cam->setFeature("PixelFormat", "Mono8").ok());
    CHECK(cam->start().ok());

    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    using Clock = std::chrono::steady_clock;
    auto steadyNowNs = []() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count();
    };

    oi::Frame frame;
    CHECK(cam->grab(2000, &frame).ok());
    const std::int64_t first_after_ns = steadyNowNs();
    CHECK(frame.image.timestamp_ns <= first_after_ns);
    CHECK(first_after_ns - frame.image.timestamp_ns >= 100LL * 1000 * 1000);

    std::int64_t prev_ts = frame.image.timestamp_ns;
    for (int i = 0; i < 4; ++i) {
        CHECK(cam->grab(2000, &frame).ok());
        const std::int64_t after_ns = steadyNowNs();
        CHECK(frame.image.timestamp_ns > prev_ts);
        CHECK(frame.image.timestamp_ns <= after_ns);
        prev_ts = frame.image.timestamp_ns;
    }

    CHECK(cam->stop().ok());
}

void testGvOpenByIpMatchesEnumerate(const oi::Registry& registry) {
    // 构造回环 GigE 模拟器，并清空 GigE Vision 标准引导寄存器里的序列号（0x00d8，16 字节）：
    // 这样发现包里序列号为空，Aravis 的 enumerate() 会用 MAC 地址拼规范 ID；
    // 若不先调 enumerate() 就按 IP 打开且驱动不刷新设备列表，就只能退回成 "127.0.0.1"。
    ArvGvFakeCamera* sim = arv_gv_fake_camera_new("127.0.0.1", "GV02");
    CHECK(sim != nullptr);
    if (sim == nullptr) return;
    CHECK(arv_gv_fake_camera_is_running(sim));

    ArvFakeCamera* fake = arv_gv_fake_camera_get_fake_camera(sim);
    CHECK(fake != nullptr);
    if (fake != nullptr) {
        const char zeros[16] = {};
        CHECK(arv_fake_camera_write_memory(fake, 0x00d8, sizeof(zeros), zeros));
    }

    {
        std::unique_ptr<oi::ICameraDriver> driver;
        CHECK(registry.createCameraDriver("acquire.aravis", &driver).ok());
        if (driver) {
            std::unique_ptr<oi::ICamera> cam;
            oi::CameraOpenSpec spec;
            spec.id = "127.0.0.1";
            CHECK(driver->open(spec, &cam).ok());
            if (cam) {
                const std::string opened_id = cam->device().id;
                std::vector<oi::CameraDeviceInfo> listed;
                CHECK(driver->enumerate(&listed).ok());
                bool found_gv_sim = false;
                for (const auto& d : listed) {
                    if (d.address == "127.0.0.1") {
                        found_gv_sim = true;
                        CHECK(opened_id == d.id);
                    }
                }
                if (!found_gv_sim) {
                    std::cout << "note: enumerate() did not find 127.0.0.1 simulator; skipping "
                                 "IP-open ID consistency check\n";
                }
            }
        }
    }

    g_object_unref(sim);
}

void testSoftwareTriggerWithGvSimulator(const oi::Registry& registry) {
    // Aravis 0.8.36 的 Fake_1（ArvFakeStream）不检查 TriggerMode/TriggerSoftware，总是按 25Hz
    // 出图； 这里用 Aravis 自带的回环 GigE 模拟器（ArvGvFakeCamera，127.0.0.1）端到端测试软件触发、
    // GigE 枚举与独占控制权。
    ArvGvFakeCamera* sim = arv_gv_fake_camera_new("127.0.0.1", "GV01");
    CHECK(sim != nullptr);
    if (sim == nullptr) return;
    CHECK(arv_gv_fake_camera_is_running(sim));

    {
        std::unique_ptr<oi::ICameraDriver> driver;
        CHECK(registry.createCameraDriver("acquire.aravis", &driver).ok());
        if (driver) {
            std::unique_ptr<oi::ICamera> cam;
            oi::CameraOpenSpec spec;
            spec.id = "127.0.0.1";
            oi::Status open_st = driver->open(spec, &cam);
            CHECK(open_st.ok());

            if (cam) {
                const std::string opened_id = cam->device().id;
                CHECK(cam->device().transport == "gige");
                CHECK(cam->device().address == "127.0.0.1");

                // 没先调 enumerate() 就按 IP 打开时，device().id 应与 enumerate() 返回的规范 ID
                // 一致。
                std::vector<oi::CameraDeviceInfo> listed;
                CHECK(driver->enumerate(&listed).ok());
                bool found_gv_sim = false;
                for (const auto& d : listed) {
                    if (d.address == "127.0.0.1") {
                        found_gv_sim = true;
                        CHECK(opened_id == d.id);
                    }
                }
                if (!found_gv_sim) {
                    std::cout << "note: enumerate() did not find 127.0.0.1 simulator (listed "
                              << listed.size() << " device(s)); skipping IP-open ID check\n";
                }

                // 同一台 GigE 相机不能打开两次（控制权已被占用 -> kUnavailable）
                std::unique_ptr<oi::ICamera> cam2;
                CHECK(driver->open(spec, &cam2).code() == oi::StatusCode::kUnavailable);
                CHECK(cam2 == nullptr);

                CHECK(cam->setFeature("Width", "64").ok());
                CHECK(cam->setFeature("Height", "48").ok());
                CHECK(cam->setFeature("PixelFormat", "Mono8").ok());
                CHECK(cam->setFeature("TriggerMode", "On").ok());
                CHECK(cam->setFeature("TriggerSource", "Software").ok());
                CHECK(cam->start().ok());

                // 未触发时等待超时
                oi::Frame frame;
                CHECK(cam->grab(100, &frame).code() == oi::StatusCode::kDeadlineExceeded);

                // 软件触发一次后能取到一帧
                CHECK(cam->executeCommand("TriggerSoftware").ok());
                oi::Status grab_st = cam->grab(1500, &frame);
                CHECK(grab_st.ok());
                if (grab_st.ok()) {
                    CHECK(frame.image.width == 64 && frame.image.height == 48);
                    CHECK(frame.image.camera_id == cam->device().id);
                }

                // 不再触发应再次超时
                CHECK(cam->grab(100, &frame).code() == oi::StatusCode::kDeadlineExceeded);

                CHECK(cam->stop().ok());
            }
        }
    }

    g_object_unref(sim);
}

void testConcurrentMultiCamera(const oi::Registry& registry) {
    // Aravis 允许同时打开多个 Fake_1 实例（各自拥有独立的 ArvFakeDevice 和收流线程）。
    // 两个线程分别创建驱动、打开 Fake_1 并同时各取 50 帧，检查帧号各自递增且无数据竞争。
    constexpr int kNumFrames = 50;
    auto worker = [&registry](int thread_idx) {
        std::unique_ptr<oi::ICameraDriver> driver;
        oi::Status st = registry.createCameraDriver("acquire.aravis", &driver);
        CHECK(st.ok());
        if (!st.ok() || !driver) return;

        std::unique_ptr<oi::ICamera> cam;
        oi::CameraOpenSpec spec;
        spec.id = "Fake_1";
        st = driver->open(spec, &cam);
        CHECK(st.ok());
        if (!st.ok() || !cam) return;

        const std::string width = (thread_idx == 0) ? "64" : "80";
        const std::string height = (thread_idx == 0) ? "48" : "60";
        CHECK(cam->setFeature("Width", width).ok());
        CHECK(cam->setFeature("Height", height).ok());
        CHECK(cam->setFeature("PixelFormat", "Mono8").ok());
        CHECK(cam->setFeature("AcquisitionFramePeriod", "2000").ok());  // 500 fps
        CHECK(cam->start().ok());

        std::uint64_t prev_id = 0;
        oi::Frame frame;
        for (int i = 0; i < kNumFrames; ++i) {
            st = cam->grab(2000, &frame);
            CHECK(st.ok());
            if (!st.ok()) break;
            CHECK(frame.frame_id > prev_id);
            CHECK(frame.image.width == (thread_idx == 0 ? 64 : 80));
            CHECK(frame.image.height == (thread_idx == 0 ? 48 : 60));
            prev_id = frame.frame_id;
        }
        CHECK(cam->stop().ok());
    };

    std::atomic<bool> grabbing_done{false};
    auto enumerator = [&registry, &grabbing_done]() {
        std::unique_ptr<oi::ICameraDriver> driver;
        oi::Status st = registry.createCameraDriver("acquire.aravis", &driver);
        CHECK(st.ok());
        if (!st.ok() || !driver) return;
        std::vector<oi::CameraDeviceInfo> devices;
        for (int iter = 0; iter < 2 && !grabbing_done.load(std::memory_order_acquire); ++iter) {
            CHECK(driver->enumerate(&devices).ok());
            for (const auto& d : devices) {
                CHECK(d.id.rfind("Fake_", 0) != 0);
            }
        }
    };

    std::thread t0(worker, 0);
    std::thread t1(worker, 1);
    std::thread t2(enumerator);
    t0.join();
    t1.join();
    grabbing_done.store(true, std::memory_order_release);
    t2.join();
}

}  // namespace

int main() {
    testPixelFormatsMono();
    testPixelFormatsColorAndBayer();

    oi::Registry registry;
    oi::PluginLoader loader;
    oi::Status load_st = loader.load(OI_ACQUIRE_ARAVIS_PLUGIN_PATH, registry);
    CHECK(load_st.ok());
    if (!load_st.ok()) {
        std::cerr << "Failed to load plugin: " << load_st.message() << "\n";
        return 1;
    }

    testRegistrationAndOpenErrors(registry);
    testFakeCameraFeaturesAndAcquisition(registry);
    testFrameHostTimestamp(registry);
    testGvOpenByIpMatchesEnumerate(registry);
    testSoftwareTriggerWithGvSimulator(registry);
    testConcurrentMultiCamera(registry);

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) {
        std::cout << "all acquire.aravis tests passed\n";
    }
    return failures;
}
