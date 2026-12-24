// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检查 vcpkg 编译的 Aravis 在本平台上能用（cmake/OiAravis.cmake 的 oi::aravis）：
// 1. 版本是 0.8；
// 2. Aravis、GLib 和 libusb 是动态库（LGPL 只能动态链接，AGENTS.md 第 1 节第 3 条）；
// 3. Windows、Linux 上带 USB3 Vision（没有 USB 相机也没有 USB 口时照样能查找）；
// 4. 用 Aravis 自带的模拟相机（Fake 接口，不需要真相机和网络）连续取几帧，检查尺寸和数据长度。
// 退出码 = 失败的检查数。
#include <arv.h>
#if ARAVIS_HAS_USB
#include <libusb.h>
#endif

#include <cstddef>
#include <iostream>
#include <string>

#include "oi/platform.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

constexpr int kWidth = 64;
constexpr int kHeight = 48;
constexpr int kFrames = 3;

// 本程序里的一个地址，用来和 Aravis、GLib 所在的模块比较。
const int kAnchor = 0;

// 有 GError 时打印、释放并返回 false。
bool arvOk(GError** error) {
    if (*error == nullptr) return true;
    std::cerr << "Aravis error: " << (*error)->message << "\n";
    g_clear_error(error);
    return false;
}

void testVersion() {
    std::cout << "Aravis " << arv_get_major_version() << "." << arv_get_minor_version() << "."
              << arv_get_micro_version() << ", GLib " << glib_major_version << "."
              << glib_minor_version << "." << glib_micro_version << "\n";
    CHECK(arv_get_major_version() == 0);
    CHECK(arv_get_minor_version() == 8);
}

// 静态链接时，库里的常量字符串会在本程序里；动态链接时在库自己的模块里。
void testDynamicLinkage() {
    const std::string self = oi::modulePath(&kAnchor);
    CHECK(!self.empty());

    // arv_get_interface_id() 返回 Aravis 库里的静态字符串（接口名）。
    const char* interface_id = arv_get_interface_id(0);
    CHECK(interface_id != nullptr);
    if (interface_id != nullptr) {
        const std::string aravis = oi::modulePath(interface_id);
        std::cout << "Aravis module: " << aravis << "\n";
        CHECK(!aravis.empty());
        CHECK(aravis != self);
    }

    // 要求的主版本比实际高时，glib_check_version() 返回 GLib 库里的静态字符串。
    const char* mismatch = glib_check_version(GLIB_MAJOR_VERSION + 1, 0, 0);
    CHECK(mismatch != nullptr);
    if (mismatch != nullptr) {
        const std::string glib = oi::modulePath(mismatch);
        std::cout << "GLib module: " << glib << "\n";
        CHECK(!glib.empty());
        CHECK(glib != self);
    }

#if ARAVIS_HAS_USB
    // libusb_error_name() 返回 libusb 库里的静态字符串。
    const std::string libusb = oi::modulePath(libusb_error_name(LIBUSB_ERROR_ACCESS));
    std::cout << "libusb module: " << libusb << "\n";
    CHECK(!libusb.empty());
    CHECK(libusb != self);
#endif
}

void testUsb3Vision() {
    bool found = false;
    for (unsigned int i = 0; i < arv_get_n_interfaces(); ++i) {
        const char* id = arv_get_interface_id(i);
        if (id != nullptr && std::string(id) == "USB3Vision") found = true;
    }
    CHECK(found == (ARAVIS_HAS_USB != 0));
#if ARAVIS_HAS_USB
    const libusb_version* version = libusb_get_version();
    std::cout << "libusb " << version->major << "." << version->minor << "." << version->micro
              << "\n";
#elif !defined(__APPLE__)
    CHECK(!"Aravis was built without USB3 Vision");
#endif
    arv_update_device_list();
}

void testFakeCamera() {
    arv_enable_interface("Fake");
    GError* error = nullptr;
    ArvCamera* camera = arv_camera_new("Fake_1", &error);
    CHECK(arvOk(&error));
    CHECK(camera != nullptr);
    if (camera == nullptr) return;

    arv_camera_set_region(camera, 0, 0, kWidth, kHeight, &error);
    CHECK(arvOk(&error));
    arv_camera_set_pixel_format(camera, ARV_PIXEL_FORMAT_MONO_8, &error);
    CHECK(arvOk(&error));
    arv_camera_set_acquisition_mode(camera, ARV_ACQUISITION_MODE_CONTINUOUS, &error);
    CHECK(arvOk(&error));
    const char* format = arv_camera_get_pixel_format_as_string(camera, &error);
    CHECK(arvOk(&error));
    CHECK(format != nullptr && std::string(format) == "Mono8");
    const guint payload = arv_camera_get_payload(camera, &error);
    CHECK(arvOk(&error));
    CHECK(payload >= static_cast<guint>(kWidth * kHeight));

    ArvStream* stream = arv_camera_create_stream(camera, nullptr, nullptr, &error);
    CHECK(arvOk(&error));
    CHECK(stream != nullptr);
    if (stream != nullptr && payload > 0) {
        for (int i = 0; i < kFrames + 1; ++i) {
            arv_stream_push_buffer(stream, arv_buffer_new(payload, nullptr));
        }
        arv_camera_start_acquisition(camera, &error);
        CHECK(arvOk(&error));

        int frames = 0;
        for (int i = 0; i < kFrames; ++i) {
            ArvBuffer* buffer = arv_stream_timeout_pop_buffer(stream, 2000000);  // 单位是微秒
            CHECK(buffer != nullptr);
            if (buffer == nullptr) break;
            CHECK(arv_buffer_get_status(buffer) == ARV_BUFFER_STATUS_SUCCESS);
            CHECK(arv_buffer_get_image_width(buffer) == kWidth);
            CHECK(arv_buffer_get_image_height(buffer) == kHeight);
            std::size_t size = 0;
            const void* data = arv_buffer_get_data(buffer, &size);
            CHECK(data != nullptr);
            CHECK(size >= static_cast<std::size_t>(kWidth * kHeight));
            ++frames;
            arv_stream_push_buffer(stream, buffer);  // 还给流，继续用
        }
        std::cout << "grabbed " << frames << " frame(s) from Fake_1\n";

        arv_camera_stop_acquisition(camera, &error);
        CHECK(arvOk(&error));
    }
    if (stream != nullptr) g_object_unref(stream);  // 也会释放还在流里的缓冲区
    g_object_unref(camera);
}
}  // namespace

int main() {
    testVersion();
    testDynamicLinkage();
    testUsb3Vision();
    testFakeCamera();
    arv_shutdown();
    if (g_failures == 0) std::cout << "all Aravis runtime checks passed\n";
    return g_failures;
}
