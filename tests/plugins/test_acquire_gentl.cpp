// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// acquire.gentl 的测试：真的插件和 Aravis，厂商的驱动换成假的（fake_gentl.cpp），复制几份当成
// 几家厂商。查找（几块网卡、几家驱动、坏的驱动）、打开和占用、描述文件的各种放法、取图、软件触发、
// 丢帧和坏帧、拔掉重插、几台同时取图。每项测完都要看假驱动有没有发现没按标准用、没关的东西。
// 退出码 = 失败的检查数。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "fake_genicam.h"
#include "fake_gentl.h"
#include "oi/camera.h"
#include "oi/platform.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"

namespace {

namespace fs = std::filesystem;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

#define CHECK_OK(expr)                                                             \
    do {                                                                           \
        const oi::Status check_status = (expr);                                    \
        if (!check_status.ok()) {                                                  \
            g_failures.fetch_add(1, std::memory_order_relaxed);                    \
            std::cerr << __FILE__ << ":" << __LINE__                               \
                      << ": " #expr " failed: " << check_status.message() << "\n"; \
        }                                                                          \
    } while (0)

using Clock = std::chrono::steady_clock;
using Code = oi::StatusCode;
using CameraPtr = std::unique_ptr<oi::ICamera>;
using Cameras = std::vector<oi::CameraDeviceInfo>;

#ifdef _WIN32
constexpr char kSeparator[] = ";";
#else
constexpr char kSeparator[] = ":";
#endif

// GenTL 的错误码（标准里的 GC_ERR_*）
constexpr int kNotImplemented = -1003;
constexpr int kResourceInUse = -1004;
constexpr int kAccessDenied = -1005;
constexpr int kIo = -1010;

// 相机接在哪（FakeGentl::plugCamera）
constexpr int kGigE = 0;
constexpr int kUsb3 = 1;
constexpr int kTwoNetworkCards = 2;
constexpr int kGrabber = 3;

struct Vendor {
    const FakeGentl* fake = nullptr;
    std::string directory;
};
Vendor g_acme;
Vendor g_other;
Vendor g_unlicensed;  // 只在 testBrokenDrivers 里用
fs::path g_temp;

void useDrivers(const std::string& list) {
    CHECK_OK(oi::setEnvironmentVariable("OI_GENTL_PATH", list));
}

bool contains(const oi::Status& status, const std::string& text) {
    if (status.message().find(text) != std::string::npos) return true;
    std::cerr << "message: " << status.message() << "\n";
    return false;
}

struct Fixture {
    explicit Fixture(oi::Registry& registry) {
        for (const Vendor* vendor : {&g_acme, &g_other}) vendor->fake->reset();
        g_other.fake->setText(-1, "tl_vendor", "Universal Drivers Inc");
        useDrivers(g_acme.directory + kSeparator + g_other.directory);
        CHECK_OK(registry.createCameraDriver("acquire.gentl", &driver));
    }
    ~Fixture() {
        for (const Vendor* vendor : {&g_acme, &g_other}) {
            CHECK(vendor->fake->get(-1, "opened") == 0);
            CHECK(vendor->fake->get(-1, "misuse") == 0);
        }
    }

    Cameras list() {
        Cameras cameras;
        CHECK_OK(driver->enumerate(&cameras));
        return cameras;
    }

    oi::Status open(const std::string& id, CameraPtr* camera, int buffer_count = 0) {
        oi::CameraOpenSpec spec;
        spec.id = id;
        spec.buffer_count = buffer_count;
        return driver->open(spec, camera);
    }

    std::unique_ptr<oi::ICameraDriver> driver;
};

const oi::CameraDeviceInfo* find(const Cameras& cameras, const std::string& id) {
    for (const auto& camera : cameras) {
        if (camera.id == id) return &camera;
    }
    std::cerr << "camera " << id << " is not listed\n";
    return nullptr;
}

// 图像内容是 (x + y + 相机的帧数) & 255，16 位的在高位。驱动给的帧号比相机的帧数大 1。
bool imageMatches(const oi::Image& image, std::uint64_t block) {
    if (image.empty() || image.channels != 1) return false;
    const bool wide = image.depth == oi::PixelDepth::kU16;
    for (int y = 0; y < image.height; ++y) {
        const std::uint8_t* row = image.data.get() + static_cast<std::size_t>(y) * image.stride;
        for (int x = 0; x < image.width; ++x) {
            const auto expected = static_cast<std::uint8_t>(static_cast<std::uint64_t>(x) +
                                                            static_cast<std::uint64_t>(y) + block);
            const auto column = static_cast<std::size_t>(x);
            if (wide ? row[2 * column] != 0 || row[2 * column + 1] != expected
                     : row[column] != expected) {
                return false;
            }
        }
    }
    return true;
}

// 一直取到出错，最多等 10 秒。
oi::Status grabUntilError(oi::ICamera* camera) {
    const auto start = Clock::now();
    oi::Frame frame;
    for (;;) {
        const oi::Status st = camera->grab(100, &frame);
        const bool normal = st.ok() || st.code() == Code::kDeadlineExceeded;
        if (!normal || Clock::now() - start > std::chrono::seconds(10)) return st;
    }
}

// 没有装厂商的驱动：不算出错，就是没有相机。
void testNoDriver(oi::Registry& registry) {
    Fixture f(registry);
    const std::string empty = (g_temp / "empty").u8string();
    fs::create_directories(fs::u8path(empty));
    for (const std::string& list :
         {empty, (g_temp / "missing").u8string(), std::string(kSeparator) + " " + kSeparator}) {
        useDrivers(list);
        CHECK(!f.driver->available());
        CHECK(f.list().empty());
        CameraPtr camera;
        CHECK(f.open("Acme-GV-500M-SN001", &camera).code() == Code::kNotFound);
    }
    // 装了驱动，没有接相机
    useDrivers(g_acme.directory);
    CHECK(f.driver->available());
    CHECK(f.list().empty());
}

void testEnumerate(oi::Registry& registry) {
    Fixture f(registry);
    const FakeGentl* acme = g_acme.fake;
    acme->plugCamera(kGigE, "Acme Vision", "GV-500M", "SN001");
    const int busy = acme->plugCamera(kUsb3, "Acme Vision", "U3-500M", "SN002");
    const int remote = acme->plugCamera(kTwoNetworkCards, "Acme Vision", "GV-9", "SN003");
    acme->plugCamera(kGrabber, " Other ", "Cam\t2", "");
    // 不是 UTF-8 的名字
    const int odd = acme->plugCamera(kGigE, "\xC3\x28", "GV-1", "SN004");
    // 序列号都一样的两台，用驱动给的 ID 区分
    const int twin = acme->plugCamera(kGigE, "Acme Vision", "GV-0", "0");
    acme->plugCamera(kGigE, "Acme Vision", "GV-0", "0");
    acme->set(busy, "access", 4);
    acme->set(remote, "access", 3);

    const Cameras cameras = f.list();
    CHECK(cameras.size() == 7);
    if (const auto* camera = find(cameras, "Acme Vision-GV-500M-SN001")) {
        CHECK(camera->vendor == "Acme Vision");
        CHECK(camera->model == "GV-500M");
        CHECK(camera->serial == "SN001");
        CHECK(camera->transport == "gige");
        CHECK(camera->problem.ok());
    }
    if (const auto* camera = find(cameras, "Acme Vision-U3-500M-SN002")) {
        CHECK(camera->transport == "usb3");
        CHECK(camera->problem.code() == Code::kUnavailable);
        CHECK(contains(camera->problem, "in use by another program"));
    }
    if (const auto* camera = find(cameras, "Acme Vision-GV-9-SN003")) {
        CHECK(camera->problem.code() == Code::kFailedPrecondition);
        CHECK(contains(camera->problem, "subnet"));
    }
    if (const auto* camera = find(cameras, "FAKE::3")) {
        CHECK(camera->vendor == "Other" && camera->model == "Cam2" && camera->serial.empty());
        CHECK(camera->transport == "other");
    }
    CHECK(find(cameras, "FAKE::" + std::to_string(twin)) != nullptr);
    CHECK(find(cameras, "FAKE::" + std::to_string(twin + 1)) != nullptr);
    CHECK(acme->get(-1, "opened") == 0);

    // 名字换成 UTF-8 以后照样打得开，驱动自己的 ID 也认。
    const auto renamed = std::find_if(cameras.begin(), cameras.end(),
                                      [](const auto& camera) { return camera.serial == "SN004"; });
    CHECK(renamed != cameras.end());
    if (renamed == cameras.end()) return;
    CHECK(renamed->vendor != "\xC3\x28" && renamed->vendor.back() == '(');
    CameraPtr camera;
    CHECK_OK(f.open(renamed->id, &camera));
    CHECK(camera && camera->device().id == renamed->id);
    CHECK(acme->get(odd, "opens") == 1);
    camera.reset();
    CHECK_OK(f.open("FAKE::" + std::to_string(odd), &camera));
    CHECK(camera && camera->device().id == renamed->id);
    camera.reset();

    // 打不开的给一样的原因
    CHECK(contains(f.open("Acme Vision-U3-500M-SN002", &camera), "in use by another program"));
    CHECK(contains(f.open("Acme Vision-GV-9-SN003", &camera), "subnet"));
    CHECK(acme->get(busy, "opens") == 0 && acme->get(remote, "opens") == 0);
}

// 两家的驱动都看得到同一台相机：只列一次，用打得开的那家，都打得开时用相机厂商自己的。
void testTwoDriversOneCamera(oi::Registry& registry) {
    const std::string id = "Acme Vision-GV-500M-SN001";
    struct Case {
        int acme_access;
        int other_access;
        bool other_first;
        bool use_acme;
    };
    for (const Case& c : {Case{1, 1, false, true}, Case{1, 1, true, true}, Case{4, 1, false, false},
                          Case{1, 4, true, true}}) {
        Fixture f(registry);
        useDrivers(c.other_first ? g_other.directory + kSeparator + g_acme.directory
                                 : g_acme.directory + kSeparator + g_other.directory);
        const int a = g_acme.fake->plugCamera(kGigE, "Acme Vision", "GV-500M", "SN001");
        const int b = g_other.fake->plugCamera(kGigE, "Acme Vision", "GV-500M", "SN001");
        g_acme.fake->set(a, "access", c.acme_access);
        g_other.fake->set(b, "access", c.other_access);
        const Cameras cameras = f.list();
        CHECK(cameras.size() == 1 && cameras[0].id == id && cameras[0].problem.ok());

        CameraPtr camera;
        CHECK_OK(f.open(id, &camera));
        CHECK(g_acme.fake->get(a, "opens") == (c.use_acme ? 1 : 0));
        CHECK(g_other.fake->get(b, "opens") == (c.use_acme ? 0 : 1));

        // 开着以后，另一家的驱动说它被占用；列出来的还是开着的这台，不能再开一次。
        if (c.use_acme) g_other.fake->set(b, "access", 4);
        const Cameras again = f.list();
        CHECK(again.size() == 1 && again[0].problem.ok());
        CameraPtr second;
        const oi::Status st = f.open(id, &second);
        CHECK(st.code() == Code::kUnavailable && contains(st, "already open"));
    }
}

// 一家的驱动坏了，别家的相机照样列出来、照样能用，错误里写明是哪个文件。
void testBrokenDrivers(oi::Registry& registry) {
    Fixture f(registry);
    const fs::path broken = g_temp / "broken";
    fs::create_directories(broken);
    std::ofstream(broken / "text.cti") << "not a library";
    fs::copy_file(fs::u8path(OI_TEST_PLUGIN_PATH), broken / "empty.CTI",
                  fs::copy_options::overwrite_existing);
    std::ofstream(broken / "readme.txt") << "not a driver";
    fs::create_directories(broken / "directory.cti");
    useDrivers(broken.u8string() + kSeparator + "\"" + g_acme.directory + "\"" + kSeparator +
               g_unlicensed.directory + kSeparator + g_acme.directory);

    const int camera_index = g_acme.fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
    g_acme.fake->plugCamera(kUsb3, "Acme", "U3-500M", "SN002");
    g_acme.fake->set(-1, "interface_error", kIo);
    const FakeGentl* unlicensed = g_unlicensed.fake;
    unlicensed->plugCamera(kGigE, "Other", "GV-1", "SN003");
    unlicensed->set(-1, "init_error", kAccessDenied);

    Cameras cameras;
    const oi::Status st = f.driver->enumerate(&cameras);
    CHECK(!st.ok());
    CHECK(contains(st, "text.cti: "));
    CHECK(contains(st, "empty.CTI: not a usable GenTL producer: it does not export GCInitLib"));
    CHECK(contains(st, "no USB driver"));
    CHECK(contains(st, "no license for this driver"));
    CHECK(st.message().find("readme.txt") == std::string::npos);
    CHECK(st.message().find("directory.cti") == std::string::npos);
    CHECK(cameras.size() == 1 && cameras[0].id == "Acme-GV-500M-SN001");

    CameraPtr camera;
    CHECK_OK(f.open("Acme-GV-500M-SN001", &camera));
    CHECK(g_acme.fake->get(camera_index, "opens") == 1);
    // 找不到时说明有的驱动没能用
    CameraPtr missing;
    const oi::Status not_found = f.open("Other-GV-1-SN003", &missing);
    CHECK(not_found.code() == Code::kNotFound);
    CHECK(contains(not_found, "no license for this driver"));

    // 驱动修好以后不用重启
    unlicensed->set(-1, "init_error", 0);
    CHECK_OK(f.open("Other-GV-1-SN003", &missing));
    missing.reset();
    CHECK(unlicensed->get(-1, "loaded") == 1);

    // 用着用着坏了的，没有相机开着时关掉重开；开着相机的不去动它。
    unlicensed->set(-1, "can_reopen", 1);
    unlicensed->set(-1, "list_error", kIo);
    g_acme.fake->set(-1, "list_error", kIo);
    CHECK(contains(f.driver->enumerate(&cameras), "the driver is broken"));
    CHECK(cameras.empty());
    CHECK(unlicensed->get(-1, "loaded") == 0);
    CHECK(g_acme.fake->get(-1, "loaded") == 1);
    unlicensed->set(-1, "list_error", 0);
    g_acme.fake->set(-1, "list_error", 0);
    CHECK_OK(f.open("Other-GV-1-SN003", &missing));
    oi::Frame frame;
    CHECK_OK(camera->start());
    CHECK_OK(camera->grab(2000, &frame));
    missing.reset();
    CHECK(unlicensed->get(-1, "opened") == 0 && unlicensed->get(-1, "misuse") == 0);
}

void testOpen(oi::Registry& registry) {
    Fixture f(registry);
    const FakeGentl* fake = g_acme.fake;
    const int index = fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
    const std::string id = "Acme-GV-500M-SN001";

    CameraPtr camera;
    CHECK(f.open("", &camera).code() == Code::kInvalidArgument);
    CHECK(f.open(id, &camera, -1).code() == Code::kInvalidArgument);
    CHECK(f.open("Acme-GV-500M-SN999", &camera).code() == Code::kNotFound);
    oi::CameraOpenSpec spec;
    spec.id = id;
    spec.options["gentl.unknown"] = "1";
    CHECK(f.driver->open(spec, &camera).code() == Code::kInvalidArgument);
    spec.options.clear();
    spec.options["aravis.packet_size"] = "1500";  // 别的驱动的选项不管
    CHECK_OK(f.driver->open(spec, &camera));
    CHECK(fake->get(index, "exclusive") == 1);
    camera.reset();

    // 打开以后才知道别的程序占着
    for (const int error : {kResourceInUse, kAccessDenied}) {
        fake->set(index, "open_error", error);
        const oi::Status st = f.open(id, &camera);
        CHECK(st.code() == Code::kUnavailable);
        CHECK(contains(st, "another program") && contains(st, "cannot open the camera"));
        CHECK(!camera);
    }
    fake->set(index, "open_error", 0);

    // 只支持“控制”的驱动
    fake->set(index, "no_exclusive", 1);
    CHECK_OK(f.open(id, &camera));
    CHECK(fake->get(index, "exclusive") == 0);
    if (!camera) return;

    std::string value;
    CHECK_OK(camera->getFeature("Width", &value));
    CHECK(value == "64");
    CHECK_OK(camera->setFeature("ExposureTime", "1234"));
    CHECK_OK(camera->getFeature("ExposureTime", &value));
    CHECK(std::stod(value) == 1234.0);
    CHECK(!camera->setFeature("ExposureTime", "1").ok());  // 比下限小，不发给相机
    CHECK(camera->setFeature("NoSuchFeature", "1").code() == Code::kNotFound);
    oi::CameraFeatureRange range;
    CHECK_OK(camera->getFeatureRange("ExposureTime", &range));
    CHECK(range.min == 20.0 && range.max == 1e6 && range.unit == "us");

    oi::Frame frame;
    CHECK(camera->grab(0, &frame).code() == Code::kFailedPrecondition);
    CHECK(camera->grab(0, nullptr).code() == Code::kInvalidArgument);
    CHECK_OK(camera->stop());

    // 相机不答话了，读参数要报出来
    fake->set(index, "silent", 1);
    CHECK(camera->getFeature("Width", &value).code() == Code::kUnavailable);
    CHECK(!camera->start().ok());
    fake->set(index, "silent", 0);
    CHECK_OK(camera->start());
}

// 描述文件放在哪、是不是 zip、驱动一次能读多少，各家不一样。
void testDescriptions(oi::Registry& registry) {
    const std::string id = "Acme-GV-500M-SN001";
    const fs::path file = g_temp / fs::u8path("相机 描述 100%.xml");
    std::ofstream(file, std::ios::binary)
        << fake_genicam::makeXml("FakeGentl", {{"Mono8", fake_genicam::kPixelFormatMono8}});
    for (const int kind : {0, 1, 2, 3}) {
        for (const int max_read : {0, 512}) {
            for (const int old_standard : {0, 1}) {
                Fixture f(registry);
                const int index = g_acme.fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
                g_acme.fake->setText(index, "xml_file", file.u8string().c_str());
                g_acme.fake->set(index, "xml", kind);
                g_acme.fake->set(index, "max_read", max_read);
                g_acme.fake->set(-1, "vendor_only", old_standard);
                CameraPtr camera;
                const oi::Status st = f.open(id, &camera);
                if (kind == 3 && old_standard == 1) {  // 只给得出那个用不了的网址
                    CHECK(!st.ok() && contains(st, "http://example.com/Fake.xml"));
                    CHECK(!camera);
                    continue;
                }
                CHECK_OK(st);
                std::string value;
                if (camera) CHECK_OK(camera->getFeature("Height", &value));
                CHECK(value == "48");
            }
        }
    }

    // 描述文件是坏的、不在：说清楚，相机放掉，换好了马上能用。
    Fixture f(registry);
    const int index = g_acme.fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
    CameraPtr camera;
    g_acme.fake->set(index, "xml", 4);
    CHECK(contains(f.open(id, &camera), "cannot be parsed"));
    g_acme.fake->setText(index, "xml_file", (g_temp / "missing.xml").u8string().c_str());
    g_acme.fake->set(index, "xml", 2);
    CHECK(contains(f.open(id, &camera), "missing.xml"));
    CHECK(!camera);
    CHECK(g_acme.fake->get(-1, "opened") == 0);
    g_acme.fake->set(index, "xml", 0);
    CHECK_OK(f.open(id, &camera));
}

void testGrab(oi::Registry& registry) {
    struct Case {
        int where;
        int no_alloc;
        int min_buffers;
        int event_noise;
        std::int64_t buffers;  // 应该有几个
    };
    for (const Case& c : {Case{kGigE, 0, 0, 0, 5}, Case{kUsb3, 1, 0, 1, 5}, Case{kGigE, 0, 9, 2, 9},
                          Case{kUsb3, 1, 7, 0, 7}}) {
        Fixture f(registry);
        const FakeGentl* fake = g_acme.fake;
        const int index = fake->plugCamera(c.where, "Acme", "GV-500M", "SN001");
        fake->set(-1, "no_alloc", c.no_alloc);
        fake->set(-1, "min_buffers", c.min_buffers);
        fake->set(-1, "event_noise", c.event_noise);
        CameraPtr camera;
        CHECK_OK(f.open("Acme-GV-500M-SN001", &camera, 5));
        if (!camera) return;
        CHECK_OK(camera->setFeature("Width", "32"));
        CHECK_OK(camera->setFeature("Height", "20"));

        // 停下再开始两次，帧号都从 1 开始。
        for (int run = 0; run < 2; ++run) {
            CHECK_OK(camera->start());
            CHECK(fake->get(index, "buffers") == c.buffers);
            CHECK(camera->start().code() == Code::kFailedPrecondition);
            CHECK(camera->setFeature("Width", "64").code() == Code::kFailedPrecondition);
            std::uint64_t last = 0;
            std::uint64_t last_ts = 0;
            for (int i = 0; i < 30; ++i) {
                oi::Frame frame;
                CHECK_OK(camera->grab(2000, &frame));
                CHECK(frame.image.width == 32 && frame.image.height == 20);
                CHECK(frame.image.camera_id == "Acme-GV-500M-SN001");
                if (i == 0) CHECK(frame.frame_id == 1);
                CHECK(frame.frame_id > last);
                CHECK(imageMatches(frame.image, frame.frame_id - 1));
                CHECK(frame.device_timestamp > last_ts);
                // 假相机的时钟就是本机的，拿来核对换算：到达时间在拍照之后，差得不多。
                const auto taken = static_cast<std::int64_t>(frame.device_timestamp);
                if (i == 0) {
                    // GenTL 在整帧通知之后才给图像打时间戳，不能拿设备的拍摄时刻代替。
                    const auto event_ns = fake->get(index, "first_event_ns");
                    CHECK(event_ns >= taken);
                    CHECK(frame.image.timestamp_ns >= event_ns);
                }
                CHECK(frame.image.timestamp_ns >= taken &&
                      frame.image.timestamp_ns - taken < 2'000'000'000);
                last = frame.frame_id;
                last_ts = frame.device_timestamp;
            }
            CHECK_OK(camera->stop());
            CHECK(fake->get(index, "buffers") == 0);
            CHECK(fake->get(index, "streaming") == 0);
        }

        // 相机自己丢了两帧，帧号要看得出来。
        CHECK_OK(camera->start());
        oi::Frame frame;
        CHECK_OK(camera->grab(2000, &frame));
        std::uint64_t previous = frame.frame_id;
        fake->set(index, "skip_frames", 2);
        bool gap = false;
        for (int i = 0; i < 20 && !gap; ++i) {
            CHECK_OK(camera->grab(2000, &frame));
            gap = frame.frame_id >= previous + 3;
            previous = frame.frame_id;
        }
        CHECK(gap);
    }
}

void testSoftwareTrigger(oi::Registry& registry) {
    for (const bool register_zero : {true, false}) {
        Fixture f(registry);
        const int index = g_acme.fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
        g_acme.fake->set(index, "no_register_zero", register_zero ? 0 : 1);
        CameraPtr camera;
        CHECK_OK(f.open("Acme-GV-500M-SN001", &camera));
        if (!camera) return;
        CHECK_OK(camera->setFeature("TriggerMode", "On"));
        CHECK_OK(camera->setFeature("TriggerSource", "Software"));
        CHECK_OK(camera->start());
        oi::Frame frame;
        CHECK(camera->grab(0, &frame).code() == Code::kDeadlineExceeded);
        for (std::uint64_t i = 0; i < 20; ++i) {
            CHECK_OK(camera->executeCommand("TriggerSoftware"));
            CHECK_OK(camera->grab(2000, &frame));
            CHECK(frame.frame_id == i + 1);
            CHECK(imageMatches(frame.image, i));
            CHECK(camera->grab(1, &frame).code() == Code::kDeadlineExceeded);
        }

        // 很久没有触发时，驱动会问相机还在不在；相机在就一直只是等不到图。
        const auto until = Clock::now() + std::chrono::milliseconds(1200);
        while (Clock::now() < until) {
            CHECK(camera->grab(100, &frame).code() == Code::kDeadlineExceeded);
        }
        CHECK(camera->grab(1200, &frame).code() == Code::kDeadlineExceeded);
        CHECK_OK(camera->executeCommand("TriggerSoftware"));
        CHECK_OK(camera->grab(2000, &frame));
        CHECK(frame.frame_id == 21);

        // 相机死机：设备还在，但是不答复。
        g_acme.fake->set(index, "silent", 1);
        const oi::Status st = grabUntilError(camera.get());
        CHECK(st.code() == Code::kUnavailable && contains(st, "does not respond"));
    }
}

// 图像在缓冲区里的各种放法。
void testLayouts(oi::Registry& registry) {
    struct Setting {
        const char* key;
        std::int64_t value;
    };
    struct Case {
        const char* format;
        std::vector<Setting> camera;
        std::int64_t stream_payload;
        oi::StatusCode start;
        oi::StatusCode grab;
        const char* text;
    };
    const auto ok = Code::kOk;
    const auto invalid = Code::kInvalidArgument;
    const std::vector<Case> cases = {
        {"Mono8", {}, 0, ok, ok, ""},
        {"Mono16", {}, 0, ok, ok, ""},
        {"Mono8", {{"bare", 1}}, 0, ok, ok, ""},
        {"Mono16", {{"bare", 1}}, 0, ok, ok, ""},
        {"Mono8", {{"padding", 16}}, 8192, ok, ok, ""},
        {"Mono16", {{"padding", 6}, {"offset", 32}}, 8192, ok, ok, ""},
        {"Mono8", {{"payload_type", 4}}, 0, ok, ok, ""},
        {"Mono8", {{"payload_type", 10}, {"offset", 128}, {"padding", 8}}, 8192, ok, ok, ""},
        // 驱动把 16 位的图转成了 8 位的：以缓冲区里写的为准
        {"Mono16", {{"format", 0x01080001}}, 0, ok, ok, ""},
        {"YUV", {}, 0, invalid, ok, "unsupported PixelFormat 'YUV'"},
        {"Mono8", {{"format", 0x02100032}}, 8192, ok, invalid, "0x2100032"},
        {"Mono8", {{"payload_type", 6}}, 0, ok, invalid, "not a plain image"},
        {"Mono8", {{"payload_type", 8}}, 0, ok, Code::kDeadlineExceeded, ""},  // 没有图
    };
    for (const Case& c : cases) {
        Fixture f(registry);
        const FakeGentl* fake = g_acme.fake;
        const int index = fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
        fake->set(-1, "stream_payload", c.stream_payload);
        for (const Setting& setting : c.camera) fake->set(index, setting.key, setting.value);
        CameraPtr camera;
        CHECK_OK(f.open("Acme-GV-500M-SN001", &camera));
        if (!camera) return;
        CHECK_OK(camera->setFeature("PixelFormat", c.format));
        const oi::Status start = camera->start();
        CHECK(start.code() == c.start);
        if (!start.ok()) {
            CHECK(contains(start, c.text));
            CHECK(fake->get(index, "buffers") == 0);
            continue;
        }
        for (int i = 0; i < 12; ++i) {  // 比缓冲区多，看出错的那几帧有没有还回去
            oi::Frame frame;
            const oi::Status st =
                camera->grab(c.grab == Code::kDeadlineExceeded ? 50 : 2000, &frame);
            CHECK(st.code() == c.grab);
            CHECK(contains(st, c.text));
            if (!st.ok()) continue;
            CHECK(frame.image.width == 64 && frame.image.height == 48);
            CHECK(imageMatches(frame.image, frame.frame_id - 1));
        }
    }
}

// 坏帧不交出去，后面的帧还是好的；帧号看得出中间有丢的。
void testBrokenFrames(oi::Registry& registry) {
    Fixture f(registry);
    const FakeGentl* fake = g_acme.fake;
    const int index = fake->plugCamera(kUsb3, "Acme", "U3-500M", "SN001");
    CameraPtr camera;
    CHECK_OK(f.open("Acme-U3-500M-SN001", &camera));
    if (!camera) return;
    CHECK_OK(camera->start());
    oi::Frame frame;
    CHECK_OK(camera->grab(2000, &frame));
    std::uint64_t last = frame.frame_id;
    for (const char* key : {"incomplete_frames", "short_frames"}) {
        fake->set(index, key, 10);  // 比缓冲区多，看坏帧有没有还回去
        bool gap = false;
        for (int i = 0; i < 20; ++i) {
            CHECK_OK(camera->grab(2000, &frame));
            CHECK(imageMatches(frame.image, frame.frame_id - 1));
            CHECK(frame.frame_id > last);
            gap = gap || frame.frame_id > last + 10;
            last = frame.frame_id;
        }
        CHECK(gap);
    }
    CHECK_OK(camera->stop());

    // 不给帧号的驱动：帧号是 0，表示没有。
    fake->set(index, "no_frame_id", 1);
    CHECK_OK(camera->start());
    for (int i = 0; i < 3; ++i) {
        CHECK_OK(camera->grab(2000, &frame));
        CHECK(frame.frame_id == 0);
    }
    CHECK_OK(camera->stop());
    // 总是给 0 的：第一帧看不出来，后面当成没有。
    fake->set(index, "no_frame_id", 0);
    fake->set(index, "same_frame_id", 1);
    CHECK_OK(camera->start());
    CHECK_OK(camera->grab(2000, &frame));
    for (int i = 0; i < 3; ++i) {
        CHECK_OK(camera->grab(2000, &frame));
        CHECK(frame.frame_id == 0);
    }
    CHECK_OK(camera->stop());

    // 驱动自己坏了：报出来，停下再开始能接着用。
    fake->set(index, "same_frame_id", 0);
    CHECK_OK(camera->start());
    fake->set(-1, "event_error", kNotImplemented);
    const oi::Status st = grabUntilError(camera.get());
    CHECK(st.code() == Code::kUnavailable && contains(st, "the driver failed"));
    CHECK_OK(camera->stop());
    fake->set(-1, "event_error", 0);
    CHECK_OK(camera->start());
    CHECK_OK(camera->grab(2000, &frame));
    CHECK(imageMatches(frame.image, frame.frame_id - 1));
}

void testUnplug(oi::Registry& registry) {
    for (const bool waiting : {false, true}) {
        Fixture f(registry);
        const FakeGentl* fake = g_acme.fake;
        const std::string id = "Acme-GV-500M-SN001";
        int index = fake->plugCamera(kGigE, "Acme", "GV-500M", "SN001");
        CameraPtr camera;
        CHECK_OK(f.open(id, &camera));
        if (!camera) return;
        oi::Frame frame;
        if (waiting) CHECK_OK(camera->setFeature("TriggerMode", "On"));
        CHECK_OK(camera->start());
        CHECK(camera->grab(waiting ? 10 : 2000, &frame).ok() != waiting);

        fake->unplug(index);
        const auto start = Clock::now();
        const oi::Status st = grabUntilError(camera.get());
        CHECK(st.code() == Code::kUnavailable && contains(st, "does not respond"));
        CHECK(Clock::now() - start < std::chrono::seconds(5));
        CHECK(f.list().empty());

        // 拔着的时候重连找不到相机；插回来、旧的关掉以后能接着用，换个网口也行。
        CameraPtr reopened;
        CHECK(f.open(id, &reopened).code() == Code::kNotFound);
        camera.reset();
        CHECK(f.open(id, &reopened).code() == Code::kNotFound);
        index = fake->plugCamera(waiting ? kGigE : kTwoNetworkCards, "Acme", "GV-500M", "SN001");
        CHECK_OK(f.open(id, &reopened));
        if (!reopened) return;
        CHECK_OK(reopened->start());
        CHECK_OK(reopened->grab(2000, &frame));
        CHECK(frame.frame_id == 1);
        CHECK(imageMatches(frame.image, 0));
        CHECK(fake->get(index, "opens") == 1);
    }
}

// 几台相机、两家驱动同时取图，不停地开始、停下，另一个线程一直在查相机，处理器还很忙。
void testTogether(oi::Registry& registry) {
    Fixture f(registry);
    const FakeGentl* const fakes[] = {g_acme.fake, g_other.fake};
    std::vector<std::string> ids;
    for (int i = 0; i < 4; ++i) {
        const std::string serial = "SN" + std::to_string(i);
        fakes[i % 2]->plugCamera(i < 2 ? kGigE : kUsb3, "Acme", "GV-500M", serial.c_str());
        ids.push_back("Acme-GV-500M-" + serial);
    }
    std::atomic<bool> done{false};
    std::vector<std::thread> background;
    background.emplace_back([&f, &done] {
        while (!done.load()) {
            CHECK(f.list().size() == 4);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));  // 让别人拿得到锁
        }
    });
    for (unsigned int i = 0; i < std::max(1U, std::thread::hardware_concurrency()); ++i) {
        background.emplace_back([&done] {
            while (!done.load(std::memory_order_relaxed)) {
            }
        });
    }
    std::vector<std::thread> grabbers;
    for (const std::string& id : ids) {
        grabbers.emplace_back([&f, id] {
            for (int round = 0; round < 4; ++round) {
                CameraPtr camera;
                CHECK_OK(f.open(id, &camera, round % 2 == 0 ? 1 : 4));
                if (!camera) return;
                CHECK_OK(camera->setFeature("AcquisitionFrameRate", "1000"));
                CHECK_OK(camera->start());
                std::uint64_t last = 0;
                for (int i = 0; i < 40; ++i) {
                    oi::Frame frame;
                    const oi::Status st = camera->grab(5000, &frame);
                    CHECK_OK(st);
                    if (!st.ok()) return;
                    CHECK(frame.image.camera_id == id);
                    CHECK(frame.frame_id > last);
                    CHECK(imageMatches(frame.image, frame.frame_id - 1));
                    last = frame.frame_id;
                }
                if (round % 3 != 0) CHECK_OK(camera->stop());
            }
        });
    }
    for (auto& thread : grabbers) thread.join();
    done.store(true);
    for (auto& thread : background) thread.join();
}

// 复制一份假驱动，拿到它的控制接口。
bool installDriver(const std::string& directory, const std::string& file, Vendor* out) {
    const fs::path path = g_temp / fs::u8path(directory);
    fs::create_directories(path);
    fs::copy_file(fs::u8path(OI_FAKE_GENTL_PATH), path / fs::u8path(file));
    // 和插件加载的是同一份
    void* library = nullptr;
    const oi::Status st =
        oi::loadLibrary(fs::canonical(path / fs::u8path(file)).u8string(), &library);
    if (!st.ok()) {
        std::cerr << "Failed to load the fake driver: " << st.message() << "\n";
        return false;
    }
    const auto entry = reinterpret_cast<FakeGentlEntry>(oi::findSymbol(library, "oi_fake_gentl"));
    if (entry == nullptr) {
        std::cerr << "oi_fake_gentl not found\n";
        return false;
    }
    out->fake = entry();
    out->directory = path.u8string();
    return true;
}

}  // namespace

int main() {
    g_temp = fs::temp_directory_path() / ("oi_gentl_" + std::to_string(std::random_device{}()));
    fs::create_directories(g_temp);
    g_temp = fs::canonical(g_temp);
    if (!installDriver("甲 厂商", "驱动.cti", &g_acme) ||
        !installDriver("other", "other.cti", &g_other) || g_acme.fake == g_other.fake ||
        !installDriver("unlicensed", "unlicensed.cti", &g_unlicensed)) {
        return 1;
    }

    oi::Registry registry;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_ACQUIRE_GENTL_PLUGIN_PATH, registry);
    if (!load_st.ok()) {
        std::cerr << "Failed to load plugin: " << load_st.message() << "\n";
        return 1;
    }

    testNoDriver(registry);
    testEnumerate(registry);
    testTwoDriversOneCamera(registry);
    testBrokenDrivers(registry);
    testOpen(registry);
    testDescriptions(registry);
    testGrab(registry);
    testSoftwareTrigger(registry);
    testLayouts(registry);
    testBrokenFrames(registry);
    testUnplug(registry);
    testTogether(registry);

    std::error_code ec;
    fs::remove_all(g_temp, ec);  // Windows 上加载着的文件删不掉，留给系统清

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) std::cout << "all acquire.gentl tests passed\n";
    return failures;
}
