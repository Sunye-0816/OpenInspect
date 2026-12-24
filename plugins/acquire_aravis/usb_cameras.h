// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 列出 USB3 Vision 相机（acquire.aravis 用）。Aravis 自己的列表只有能打开的相机；这里直接用
// libusb 查，相机接上了但是打不开时也列出来，并写明原因。Aravis 不带 USB3 Vision 时（macOS）
// 总是空的。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "oi/camera.h"
#include "oi/status.h"

namespace oi {
namespace acquire_aravis {

struct UsbCamera {
    CameraDeviceInfo info;  // problem 写明能不能打开；transport 是 "usb3"，address 为空
    // USB 描述符里的原文，按它们打开相机。
    std::string vendor;
    std::string product;
    std::string serial;
    // 在哪个总线的哪个地址上，拔掉再插回来会变。
    int bus = 0;
    int address = 0;
    bool open_here = false;  // 本进程正开着
};

// 查这台电脑上的 USB3 Vision 相机。要逐台打开、读出名字再关掉；本进程正开着的不碰，直接用登记的
// 信息。libusb 用不了时返回错误，out 为空。调用方加锁：不同时查两次，查的时候也不打开相机。
Status listUsbCameras(std::vector<UsbCamera>* out);

// 登记本进程开着的相机：返回的对象还在就算开着，所以要先关掉相机，再放掉它。
std::shared_ptr<const UsbCamera> markUsbCameraOpen(const UsbCamera& camera);

}  // namespace acquire_aravis
}  // namespace oi
