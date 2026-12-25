// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// acquire.aravis 用 USB3 Vision 相机的测试：真的插件和 Aravis，下面接假的
// libusb（fake_libusb.cpp）。
// 查找（能用的、打不开的、不是相机的）、打开和占用、取图、软件触发、丢帧和坏帧、拔掉重插、两台同时取图。
// 本程序不能直接链接 Aravis、libusb：要先加载假的 libusb，插件和 Aravis 才会用它。
// 退出码 = 失败的检查数。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "fake_libusb.h"
#include "oi/camera.h"
#include "oi/platform.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"

namespace {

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
using CameraPtr = std::unique_ptr<oi::ICamera>;

// libusb 的错误码（libusb.h 里的 LIBUSB_ERROR_*）
constexpr int kUsbIo = -1;
constexpr int kUsbAccess = -3;
constexpr int kUsbNotFound = -5;
constexpr int kUsbBusy = -6;
#ifdef _WIN32
constexpr int kUsbNotSupported = -12;
#endif

const FakeUsb* g_usb = nullptr;

struct Fixture {
    explicit Fixture(oi::Registry& registry) {
        g_usb->reset();
        CHECK_OK(registry.createCameraDriver("acquire.aravis", &driver));
    }

    // 只看 USB 相机：开发机上可能真的接着 GigE 相机。
    std::vector<oi::CameraDeviceInfo> usbCameras() {
        std::vector<oi::CameraDeviceInfo> all;
        CHECK_OK(driver->enumerate(&all));
        std::vector<oi::CameraDeviceInfo> usb;
        for (const auto& camera : all) {
            if (camera.transport == "usb3") usb.push_back(camera);
        }
        return usb;
    }

    oi::Status open(const std::string& id, CameraPtr* camera, int buffer_count = 0) {
        oi::CameraOpenSpec spec;
        spec.id = id;
        spec.buffer_count = buffer_count;
        return driver->open(spec, camera);
    }

    std::unique_ptr<oi::ICameraDriver> driver;
};

// 图像内容是 (x + y + 相机的帧号) & 255，驱动给的帧号比相机的大 1（重新开始取图以前）。
bool imageMatches(const oi::Image& image, std::uint64_t block) {
    if (image.empty() || image.channels != 1) return false;
    for (int y = 0; y < image.height; ++y) {
        const std::uint8_t* row = image.data.get() + static_cast<std::size_t>(y) * image.stride;
        for (int x = 0; x < image.width; ++x) {
            const auto expected = static_cast<std::uint8_t>(static_cast<std::uint64_t>(x) +
                                                            static_cast<std::uint64_t>(y) + block);
            if (row[x] != expected) return false;
        }
    }
    return true;
}

void testEnumerate(oi::Registry& registry) {
    Fixture f(registry);
    CHECK(f.usbCameras().empty());

    const int webcam = g_usb->plugWebcam();
    const int sleeping = g_usb->plugWebcam();
    g_usb->set(sleeping, "config_error", kUsbNotFound);  // 休眠的摄像头读不到描述符
    const int good = g_usb->plugCamera("Acme Vision", "U3-500M", "SN001");
    CHECK(good >= 0);
    // 名字两头有空格、没有序列号的
    g_usb->plugCamera(" Other ", "Cam\t2", "");

    auto cameras = f.usbCameras();
    CHECK(cameras.size() == 2);
    if (cameras.size() != 2) return;
    CHECK(cameras[0].id == "Acme Vision-U3-500M-SN001");
    CHECK(cameras[0].vendor == "Acme Vision");
    CHECK(cameras[0].model == "U3-500M");
    CHECK(cameras[0].serial == "SN001");
    CHECK(cameras[0].address.empty());
    CHECK(cameras[0].problem.ok());
    CHECK(cameras[1].id == "Other-Cam2");
    CHECK(cameras[1].problem.ok());
    // 查找不碰不是相机的设备，查完不留着相机不放。
    CHECK(g_usb->get(webcam, "opens") == 0);
    CHECK(g_usb->get(sleeping, "opens") == 0);
    CHECK(g_usb->get(good, "opens") == 1);
    CHECK(g_usb->get(good, "handles") == 0);

    CameraPtr camera;
    CHECK_OK(f.open("Other-Cam2", &camera));
    CHECK(camera && camera->device().id == "Other-Cam2");
}

// 接上了但是打不开：照样列出来，写明原因，open() 给一样的错误。
void testProblems(oi::Registry& registry) {
    Fixture f(registry);
    const int camera = g_usb->plugCamera("Acme", "U3-500M", "SN001");
    const std::string id = "Acme-U3-500M-SN001";

    struct Case {
        int error;
        oi::StatusCode code;
        const char* text;
    };
#ifdef _WIN32
    const Case cases[] = {
        {kUsbNotSupported, oi::StatusCode::kFailedPrecondition, "WinUSB"},
        {kUsbNotFound, oi::StatusCode::kFailedPrecondition, "WinUSB"},
        {kUsbAccess, oi::StatusCode::kUnavailable, "another program"},
        {kUsbIo, oi::StatusCode::kInternal, "cannot be opened"},
    };
#else
    const Case cases[] = {
        {kUsbAccess, oi::StatusCode::kFailedPrecondition, "udev"},
        {kUsbIo, oi::StatusCode::kInternal, "cannot be opened"},
    };
#endif
    for (const Case& c : cases) {
        g_usb->set(camera, "open_error", c.error);
        const auto cameras = f.usbCameras();
        CHECK(cameras.size() == 1);
        if (cameras.size() != 1) continue;
        CHECK(cameras[0].id == id);
        CHECK(cameras[0].problem.code() == c.code);
        CHECK(cameras[0].problem.message().find(c.text) != std::string::npos);

        CameraPtr opened;
        const oi::Status st = f.open(id, &opened);
        CHECK(st.code() == c.code);
        CHECK(st.message().find(id) != std::string::npos);
        CHECK(st.message().find(c.text) != std::string::npos);
        CHECK(!opened);
    }

    // 换好驱动、别的程序放开以后就能用。
    g_usb->set(camera, "open_error", 0);
    const auto cameras = f.usbCameras();
    CHECK(cameras.size() == 1 && cameras[0].problem.ok());

    // Linux 上打开时才知道别的程序占着。
    CameraPtr opened;
    g_usb->set(camera, "claim_error", kUsbBusy);
    const oi::Status st = f.open(id, &opened);
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(st.message().find("another program") != std::string::npos);
    g_usb->set(camera, "claim_error", 0);
    CHECK_OK(f.open(id, &opened));
}

void testOpenAndGrab(oi::Registry& registry) {
    Fixture f(registry);
    const int usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
    const std::string id = "Acme-U3-500M-SN001";

    CameraPtr camera;
    CHECK(f.open("Acme-U3-500M-SN999", &camera).code() == oi::StatusCode::kNotFound);
    CHECK_OK(f.open(id, &camera));
    if (!camera) return;
    const oi::CameraDeviceInfo info = camera->device();
    CHECK(info.id == id);
    CHECK(info.vendor == "Acme" && info.model == "U3-500M" && info.serial == "SN001");
    CHECK(info.transport == "usb3");

    // 开着时还列得出来，而且不去碰它；同一台不能再打开一次。
    const std::int64_t opens = g_usb->get(usb, "opens");
    const auto cameras = f.usbCameras();
    CHECK(cameras.size() == 1 && cameras[0].id == id && cameras[0].problem.ok());
    CameraPtr second;
    const oi::Status again = f.open(id, &second);
    CHECK(again.code() == oi::StatusCode::kUnavailable);
    CHECK(again.message().find("already open") != std::string::npos);
    CHECK(g_usb->get(usb, "opens") == opens);

    // 特性读写
    std::string value;
    CHECK_OK(camera->getFeature("Width", &value));
    CHECK(value == "64");
    CHECK_OK(camera->setFeature("Width", "32"));
    CHECK_OK(camera->setFeature("Height", "20"));
    CHECK_OK(camera->setFeature("PixelFormat", "Mono8"));

    // 范围：自己写着的照原样；增益是换算出来的，公式递减，上限、下限要掉个头，步长不能信。
    oi::CameraFeatureRange range;
    CHECK_OK(camera->getFeatureRange("ExposureTime", &range));
    CHECK(range.min == 20.0 && range.max == 1e6 && range.step == 10.0 && range.unit == "us");
    CHECK_OK(camera->getFeatureRange("Gain", &range));
    CHECK(range.min == 0.0 && range.max == 24.0 && range.step == 0.0 && range.unit == "dB");
    CHECK_OK(camera->getFeatureRange("GainRaw", &range));
    CHECK(range.min == 0.0 && range.max == 240.0 && range.step == 4.0 && range.unit.empty());
    CHECK_OK(camera->getFeatureRange("BlackLevel", &range));  // 相机什么都没写
    CHECK(std::isinf(range.min) && range.min < 0 && std::isinf(range.max) && range.max > 0);
    CHECK(range.step == 0.0);
    CHECK_OK(camera->setFeature("Gain", "6"));
    CHECK_OK(camera->getFeature("GainRaw", &value));
    CHECK(value == "180");

    // 停下再开始两次，帧号都从 1 开始。
    for (int run = 0; run < 2; ++run) {
        CHECK_OK(camera->start());
        CHECK(camera->setFeature("Width", "64").code() == oi::StatusCode::kFailedPrecondition);
        std::uint64_t last = 0;
        std::uint64_t last_ts = 0;
        for (int i = 0; i < 30; ++i) {
            oi::Frame frame;
            CHECK_OK(camera->grab(2000, &frame));
            CHECK(frame.image.width == 32 && frame.image.height == 20);
            CHECK(frame.image.camera_id == id);
            if (i == 0) CHECK(frame.frame_id == 1);
            CHECK(frame.frame_id > last);
            CHECK(imageMatches(frame.image, frame.frame_id - 1));
            CHECK(frame.device_timestamp > last_ts);
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now().time_since_epoch())
                                 .count();
            CHECK(frame.image.timestamp_ns <= now &&
                  now - frame.image.timestamp_ns < 2'000'000'000);
            last = frame.frame_id;
            last_ts = frame.device_timestamp;
        }
        CHECK_OK(camera->stop());
        CHECK(g_usb->get(usb, "streaming") == 0);
    }

    // 相机自己丢了两帧，帧号要看得出来。
    CHECK_OK(camera->start());
    oi::Frame frame;
    CHECK_OK(camera->grab(2000, &frame));
    std::uint64_t previous = frame.frame_id;
    g_usb->set(usb, "skip_frames", 2);
    bool gap = false;
    for (int i = 0; i < 20 && !gap; ++i) {
        CHECK_OK(camera->grab(2000, &frame));
        gap = frame.frame_id >= previous + 3;
        previous = frame.frame_id;
    }
    CHECK(gap);

    camera.reset();
    CHECK(g_usb->get(usb, "handles") == 0);
    CHECK_OK(f.open(id, &camera));
}

void testSoftwareTrigger(oi::Registry& registry) {
    Fixture f(registry);
    const int usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
    CameraPtr camera;
    CHECK_OK(f.open("Acme-U3-500M-SN001", &camera));
    if (!camera) return;
    CHECK_OK(camera->setFeature("TriggerMode", "On"));
    CHECK_OK(camera->setFeature("TriggerSource", "Software"));
    CHECK_OK(camera->start());
    oi::Frame frame;
    CHECK(camera->grab(0, &frame).code() == oi::StatusCode::kDeadlineExceeded);
    for (std::uint64_t i = 0; i < 20; ++i) {
        CHECK_OK(camera->executeCommand("TriggerSoftware"));
        CHECK_OK(camera->grab(2000, &frame));
        CHECK(frame.frame_id == i + 1);
        CHECK(imageMatches(frame.image, i));
        CHECK(camera->grab(1, &frame).code() == oi::StatusCode::kDeadlineExceeded);
    }

    // 很久没有触发时，驱动会问相机还在不在；相机在就一直只是等不到图。
    const auto until = Clock::now() + std::chrono::milliseconds(2500);
    while (Clock::now() < until) {
        CHECK(camera->grab(100, &frame).code() == oi::StatusCode::kDeadlineExceeded);
    }
    CHECK_OK(camera->executeCommand("TriggerSoftware"));
    CHECK_OK(camera->grab(2000, &frame));
    CHECK(frame.frame_id == 21);

    // 相机死机：设备还在，但是不答复。
    g_usb->set(usb, "silent", 1);
    oi::Status st;
    const auto start = Clock::now();
    do {
        st = camera->grab(100, &frame);
    } while (st.code() == oi::StatusCode::kDeadlineExceeded &&
             Clock::now() - start < std::chrono::seconds(20));
    CHECK(st.code() == oi::StatusCode::kUnavailable);
}

// 一帧少了一截：这一帧不交出去，后面的帧还是好的。少的正好是整数个 USB 包时后面的数据会一直错位，
// 大图分几次传、少了整整一次时也是，驱动要自己恢复。
void testBrokenFrames(oi::Registry& registry) {
    struct Case {
        int width;
        int height;
        int cut;       // 少多少字节
        bool restart;  // 要不要重新开始取图
    };
    const Case cases[] = {
        {64, 48, 1536, false},       {64, 48, 1024, true},
        {2048, 1200, 1100, false},   // 2.4 MB，分 3 次传，只有最后一次少
        {2048, 1200, 400000, true},  // 最后一次整个没有
        {2048, 1200, 1228800, true},
    };
    for (const Case& c : cases) {
        Fixture f(registry);
        const int usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
        CameraPtr camera;
        CHECK_OK(f.open("Acme-U3-500M-SN001", &camera));
        if (!camera) return;
        CHECK_OK(camera->setFeature("Width", std::to_string(c.width)));
        CHECK_OK(camera->setFeature("Height", std::to_string(c.height)));
        CHECK_OK(camera->setFeature("AcquisitionFrameRate", "50"));
        CHECK_OK(camera->start());

        oi::Frame frame;
        CHECK_OK(camera->grab(2000, &frame));
        CHECK(imageMatches(frame.image, frame.frame_id - 1));
        std::uint64_t last = frame.frame_id;
        g_usb->set(usb, "short_bytes", c.cut);
        for (int round = 0; round < 3; ++round) {
            g_usb->set(usb, "short_frames", 1);
            bool gap = false;
            for (int i = 0; i < 12; ++i) {
                const oi::Status st = camera->grab(1000, &frame);
                CHECK_OK(st);
                if (!st.ok()) break;
                CHECK(frame.image.width == c.width && frame.image.height == c.height);
                // 重新开始取图后相机的帧号从头数，只能看内容本身对不对得上
                CHECK(!frame.image.empty() && imageMatches(frame.image, frame.image.data[0]));
                CHECK(frame.frame_id > last);
                gap = gap || frame.frame_id > last + 1;
                last = frame.frame_id;
            }
            CHECK(gap);
        }
        CHECK((g_usb->get(usb, "stream_starts") > 1) == c.restart);
    }

    // 相机报的每帧字节数是 0：报错，不崩溃（原版 Aravis 会除以 0）。
    Fixture f(registry);
    const int usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
    CameraPtr camera;
    CHECK_OK(f.open("Acme-U3-500M-SN001", &camera));
    if (!camera) return;
    g_usb->set(usb, "req_payload", 0);
    CHECK(!camera->start().ok());
    g_usb->set(usb, "req_payload", -1);
    CHECK_OK(camera->start());
    oi::Frame frame;
    CHECK_OK(camera->grab(2000, &frame));
}

void testUnplug(oi::Registry& registry) {
    // 四种情况：系统通知到、没有通知；正在出图、在等触发信号。
    for (const bool notify : {true, false}) {
        for (const bool waiting : {false, true}) {
            Fixture f(registry);
            const std::string id = "Acme-U3-500M-SN001";
            int usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
            CameraPtr camera;
            CHECK_OK(f.open(id, &camera));
            if (!camera) return;
            oi::Frame frame;
            if (waiting) {
                CHECK_OK(camera->setFeature("TriggerMode", "On"));
                CHECK_OK(camera->start());
                CHECK(camera->grab(10, &frame).code() == oi::StatusCode::kDeadlineExceeded);
            } else {
                CHECK_OK(camera->start());
                CHECK_OK(camera->grab(2000, &frame));
            }

            g_usb->unplug(usb, notify);
            const auto start = Clock::now();
            oi::Status st;
            do {
                st = camera->grab(100, &frame);  // 已经收到的几帧还能取出来
            } while ((st.ok() || st.code() == oi::StatusCode::kDeadlineExceeded) &&
                     Clock::now() - start < std::chrono::seconds(10));
            CHECK(st.code() == oi::StatusCode::kUnavailable);
            CHECK(Clock::now() - start < std::chrono::seconds(5));
            CHECK(f.usbCameras().empty());

            // 拔着的时候重连找不到相机；插回来、旧的关掉以后能接着用。
            CameraPtr reopened;
            CHECK(f.open(id, &reopened).code() == oi::StatusCode::kNotFound);
            usb = g_usb->plugCamera("Acme", "U3-500M", "SN001");
            camera.reset();
            CHECK_OK(f.open(id, &reopened));
            if (!reopened) return;
            CHECK_OK(reopened->start());
            CHECK_OK(reopened->grab(2000, &frame));
            CHECK(frame.frame_id == 1);
            CHECK(imageMatches(frame.image, 0));
            CHECK(g_usb->get(usb, "handles") == 1);
        }
    }
}

// 两台同时取图，另一个线程一直在查相机。
void testTwoCameras(oi::Registry& registry) {
    Fixture f(registry);
    g_usb->plugCamera("Acme", "U3-500M", "SN001");
    g_usb->plugCamera("Acme", "U3-500M", "SN002");
    std::vector<CameraPtr> cameras(2);
    CHECK_OK(f.open("Acme-U3-500M-SN001", &cameras[0]));
    CHECK_OK(f.open("Acme-U3-500M-SN002", &cameras[1]));
    if (!cameras[0] || !cameras[1]) return;

    std::atomic<bool> done{false};
    std::vector<std::thread> threads;
    for (auto& camera : cameras) {
        threads.emplace_back([&camera] {
            CHECK_OK(camera->start());
            std::uint64_t last = 0;
            for (int i = 0; i < 200; ++i) {
                oi::Frame frame;
                CHECK_OK(camera->grab(2000, &frame));
                CHECK(frame.image.camera_id == camera->device().id);
                CHECK(frame.frame_id > last);
                CHECK(imageMatches(frame.image, frame.frame_id - 1));
                last = frame.frame_id;
            }
            CHECK_OK(camera->stop());
        });
    }
    std::thread lister([&f, &done] {
        while (!done.load()) CHECK(f.usbCameras().size() == 2);
    });
    for (auto& thread : threads) thread.join();
    done.store(true);
    lister.join();
}

// 电脑很忙时取图不能停下来。Aravis 0.8.36
// 有一处线程之间的竞争：缓冲区刚交出来又马上还回去时，偶尔会丢掉它，
// 丢光了就再也没有图（cmake/vcpkg-ports/aravis 的补丁修了）。这里只给一个缓冲区，丢一次就停。
void testBusyComputer(oi::Registry& registry) {
    constexpr int kCameras = 6;
    Fixture f(registry);
    std::vector<CameraPtr> cameras(kCameras);
    for (int i = 0; i < kCameras; ++i) {
        const std::string serial = "SN" + std::to_string(i);
        g_usb->plugCamera("Acme", "U3-500M", serial.c_str());
        CHECK_OK(f.open("Acme-U3-500M-" + serial, &cameras[static_cast<std::size_t>(i)], 1));
        if (!cameras[static_cast<std::size_t>(i)]) return;
    }

    std::atomic<bool> done{false};
    std::vector<std::thread> busy;
    for (unsigned int i = 0; i < 4 * std::max(1U, std::thread::hardware_concurrency()); ++i) {
        busy.emplace_back([&done] {
            while (!done.load(std::memory_order_relaxed)) {
            }
        });
    }
    std::vector<std::thread> grabbers;
    const auto end = Clock::now() + std::chrono::seconds(5);
    for (auto& camera : cameras) {
        grabbers.emplace_back([&camera, end] {
            CHECK_OK(camera->setFeature("AcquisitionFrameRate", "1000"));
            while (Clock::now() < end) {
                CHECK_OK(camera->start());
                for (int i = 0; i < 100; ++i) {
                    oi::Frame frame;
                    const oi::Status st = camera->grab(5000, &frame);
                    CHECK_OK(st);
                    if (!st.ok()) return;
                    CHECK(imageMatches(frame.image, frame.frame_id - 1));
                }
                CHECK_OK(camera->stop());
            }
        });
    }
    for (auto& thread : grabbers) thread.join();
    done.store(true);
    for (auto& thread : busy) thread.join();
}

}  // namespace

int main(int argc, char** argv) {
    void* library = nullptr;
    const oi::Status usb_st = oi::loadLibrary(OI_FAKE_LIBUSB_PATH, &library);
    if (!usb_st.ok()) {
        std::cerr << "Failed to load the fake libusb: " << usb_st.message() << "\n";
        return 1;
    }
    const auto entry = reinterpret_cast<FakeUsbEntry>(oi::findSymbol(library, "oi_fake_usb"));
    if (entry == nullptr) {
        std::cerr << "oi_fake_usb not found\n";
        return 1;
    }
    g_usb = entry();

    oi::Registry registry;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_ACQUIRE_ARAVIS_PLUGIN_PATH, registry);
    if (!load_st.ok()) {
        std::cerr << "Failed to load plugin: " << load_st.message() << "\n";
        return 1;
    }

    if (argc > 1 && std::string(argv[1]) == "busy") {
        testBusyComputer(registry);  // 占满处理器，单独跑，免得拖累同时跑的别的测试
    } else {
        testEnumerate(registry);
        testProblems(registry);
        testOpenAndGrab(registry);
        testSoftwareTrigger(registry);
        testBrokenFrames(registry);
        testUnplug(registry);
        testTwoCameras(registry);
    }

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) std::cout << "all acquire.aravis USB3 tests passed\n";
    return failures;
}
