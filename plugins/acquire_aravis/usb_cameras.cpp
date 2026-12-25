// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "usb_cameras.h"

#include <arv.h>
#if ARAVIS_HAS_USB
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX  // libusb.h 会包含 windows.h
#endif
#endif
#include <libusb.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <utility>

namespace oi {
namespace acquire_aravis {
namespace {

std::mutex& openCamerasMutex() {
    static std::mutex mutex;
    return mutex;
}

// 登记过的 USB 相机，对象没了就是关掉了。相机可以比驱动对象活得久，所以放在静态变量里。
std::vector<std::weak_ptr<const UsbCamera>>& openCameras() {
    static std::vector<std::weak_ptr<const UsbCamera>> cameras;
    return cameras;
}

#if ARAVIS_HAS_USB

// USB3 Vision 规定的类别代码：设备是“多功能设备”（用接口关联描述符），控制和数据各占一个接口。
constexpr std::uint8_t kDeviceClass = 0xEF;
constexpr std::uint8_t kDeviceSubClass = 0x02;
constexpr std::uint8_t kDeviceProtocol = 0x01;
constexpr std::uint8_t kInterfaceClass = 0xEF;
constexpr std::uint8_t kInterfaceSubClass = 0x05;
constexpr std::uint8_t kControlProtocol = 0x00;
constexpr std::uint8_t kDataProtocol = 0x02;

struct ContextDeleter {
    void operator()(libusb_context* context) const noexcept { libusb_exit(context); }
};
struct DeviceListDeleter {
    void operator()(libusb_device** list) const noexcept { libusb_free_device_list(list, 1); }
};
struct ConfigDeleter {
    void operator()(libusb_config_descriptor* config) const noexcept {
        libusb_free_config_descriptor(config);
    }
};
struct HandleDeleter {
    void operator()(libusb_device_handle* handle) const noexcept { libusb_close(handle); }
};

bool isUsb3VisionCamera(libusb_device* device, const libusb_device_descriptor& desc) {
    // 普通的 USB 摄像头也是“多功能设备”，要再看接口。
    if (desc.bDeviceClass != kDeviceClass || desc.bDeviceSubClass != kDeviceSubClass ||
        desc.bDeviceProtocol != kDeviceProtocol) {
        return false;
    }
    libusb_config_descriptor* raw = nullptr;
    if (libusb_get_config_descriptor(device, 0, &raw) != LIBUSB_SUCCESS || raw == nullptr) {
        return false;  // 休眠的设备等读不到，不是相机
    }
    const std::unique_ptr<libusb_config_descriptor, ConfigDeleter> config(raw);
    bool has_control = false;
    bool has_data = false;
    for (int i = 0; i < config->bNumInterfaces; ++i) {
        const libusb_interface& interface_group = config->interface[i];
        for (int j = 0; j < interface_group.num_altsetting; ++j) {
            const libusb_interface_descriptor& alt = interface_group.altsetting[j];
            if (alt.bInterfaceClass != kInterfaceClass ||
                alt.bInterfaceSubClass != kInterfaceSubClass) {
                continue;
            }
            has_control = has_control || alt.bInterfaceProtocol == kControlProtocol;
            has_data = has_data || alt.bInterfaceProtocol == kDataProtocol;
        }
    }
    return has_control && has_data;
}

std::string readString(libusb_device_handle* handle, std::uint8_t index) {
    if (index == 0) return "";
    unsigned char text[256] = {};  // 和 Aravis 打开相机时读的长度一样，两边比较的是同样的文字
    const int length = libusb_get_string_descriptor_ascii(handle, index, text, sizeof(text));
    if (length <= 0) return "";
    return std::string(reinterpret_cast<const char*>(text));
}

#if defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010C
// 读到的是 UTF-8，把 ASCII 以外的字换成“?”，和打开以后读到的一样。
std::string readCachedString(libusb_device* device, libusb_device_string_type which) {
    char text[LIBUSB_DEVICE_STRING_BYTES_MAX] = {};
    if (libusb_get_device_string(device, which, text, static_cast<int>(sizeof(text))) < 0) {
        return "";
    }
    std::string ascii;
    for (const char* p = text; *p != '\0'; ++p) {
        const auto byte = static_cast<unsigned char>(*p);
        if (byte < 0x80) {
            ascii.push_back(*p);
        } else if (byte >= 0xC0) {
            ascii.push_back('?');
        }
    }
    return ascii;
}
#endif

// 打不开的相机，从操作系统的记录里读名字。
void readCachedStrings(libusb_device* device, UsbCamera* camera) {
#if defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010C
    camera->vendor = readCachedString(device, LIBUSB_DEVICE_STRING_MANUFACTURER);
    camera->product = readCachedString(device, LIBUSB_DEVICE_STRING_PRODUCT);
    camera->serial = readCachedString(device, LIBUSB_DEVICE_STRING_SERIAL_NUMBER);
#else
    (void)device;
    (void)camera;
#endif
}

// libusb 打不开一台相机时，换成给人看的原因。
Status openProblem(int error) {
    const std::string detail = std::string(" (") + libusb_error_name(error) + ")";
#ifdef _WIN32
    // Windows 上 libusb 经过 WinUSB 驱动访问相机，WinUSB 同时只让一个程序打开。
    if (error == LIBUSB_ERROR_ACCESS) {
        return {StatusCode::kUnavailable, "the camera is in use by another program" + detail};
    }
    if (error == LIBUSB_ERROR_NOT_SUPPORTED || error == LIBUSB_ERROR_NOT_FOUND) {
        return {StatusCode::kFailedPrecondition,
                "the camera does not use the WinUSB driver, switch its driver to WinUSB in Device "
                "Manager" +
                    detail};
    }
#else
    if (error == LIBUSB_ERROR_ACCESS) {
        return {StatusCode::kFailedPrecondition,
                "no permission to open the USB device, add a udev rule for it" + detail};
    }
#endif
    return {StatusCode::kInternal, "the USB device cannot be opened" + detail};
}

// 本进程开着的相机里，总线和地址相同的那台；没有时返回空指针。
std::shared_ptr<const UsbCamera> findOpenCamera(int bus, int address) {
    std::lock_guard<std::mutex> lock(openCamerasMutex());
    for (const auto& entry : openCameras()) {
        const std::shared_ptr<const UsbCamera> camera = entry.lock();
        if (camera && camera->bus == bus && camera->address == address) return camera;
    }
    return nullptr;
}

// 去掉两头的空格和中间的控制字符。
std::string cleaned(const std::string& text) {
    std::string out;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte != 0x7F) out.push_back(c);
    }
    const std::size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return "";
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

std::string makeId(const CameraDeviceInfo& info) {
    std::string id;
    for (const std::string* part : {&info.vendor, &info.model, &info.serial}) {
        if (part->empty()) continue;
        if (!id.empty()) id += '-';
        id += *part;
    }
    return id;
}

#endif  // ARAVIS_HAS_USB

}  // namespace

#if ARAVIS_HAS_USB

Status listUsbCameras(std::vector<UsbCamera>* out) {
    out->clear();

    libusb_context* raw_context = nullptr;
    const int init = libusb_init(&raw_context);
    if (init != LIBUSB_SUCCESS) {
        return {StatusCode::kUnavailable,
                std::string("libusb cannot start: ") + libusb_error_name(init)};
    }
    const std::unique_ptr<libusb_context, ContextDeleter> context(raw_context);

    libusb_device** raw_devices = nullptr;
    const auto count = libusb_get_device_list(context.get(), &raw_devices);
    if (count < 0) {
        return {StatusCode::kUnavailable, std::string("cannot list USB devices: ") +
                                              libusb_error_name(static_cast<int>(count))};
    }
    const std::unique_ptr<libusb_device*, DeviceListDeleter> devices(raw_devices);

    for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
        libusb_device* device = raw_devices[i];
        libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(device, &desc) != LIBUSB_SUCCESS ||
            !isUsb3VisionCamera(device, desc)) {
            continue;
        }

        UsbCamera camera;
        camera.bus = libusb_get_bus_number(device);
        camera.address = libusb_get_device_address(device);
        // 本进程开着的不用再打开：Windows 上打不开第二次，别的系统上也不去打扰它。
        if (const auto open_camera = findOpenCamera(camera.bus, camera.address)) {
            out->push_back(*open_camera);
            continue;
        }

        libusb_device_handle* raw_handle = nullptr;
        const int opened = libusb_open(device, &raw_handle);
        if (opened == LIBUSB_ERROR_NO_DEVICE) continue;  // 刚刚拔掉
        if (opened == LIBUSB_SUCCESS) {
            const std::unique_ptr<libusb_device_handle, HandleDeleter> handle(raw_handle);
            camera.vendor = readString(handle.get(), desc.iManufacturer);
            camera.product = readString(handle.get(), desc.iProduct);
            camera.serial = readString(handle.get(), desc.iSerialNumber);
        } else {
            camera.info.problem = openProblem(opened);
            readCachedStrings(device, &camera);
        }

        camera.info.vendor = cleaned(camera.vendor);
        camera.info.model = cleaned(camera.product);
        camera.info.serial = cleaned(camera.serial);
        if (camera.info.vendor.empty() && camera.info.model.empty()) {
            char usb_id[16] = {};
            std::snprintf(usb_id, sizeof(usb_id), "%04x:%04x", desc.idVendor, desc.idProduct);
            camera.info.model = usb_id;
        }
        camera.info.transport = "usb3";
        camera.info.id = makeId(camera.info);
        out->push_back(std::move(camera));
    }
    return Status::Ok();
}

#else

Status listUsbCameras(std::vector<UsbCamera>* out) {
    out->clear();
    return Status::Ok();
}

#endif  // ARAVIS_HAS_USB

std::shared_ptr<const UsbCamera> markUsbCameraOpen(const UsbCamera& camera) {
    auto entry = std::make_shared<UsbCamera>(camera);
    entry->open_here = true;
    std::lock_guard<std::mutex> lock(openCamerasMutex());
    auto& cameras = openCameras();
    cameras.erase(std::remove_if(cameras.begin(), cameras.end(),
                                 [](const auto& old) { return old.expired(); }),
                  cameras.end());
    cameras.push_back(entry);
    return entry;
}

}  // namespace acquire_aravis
}  // namespace oi
