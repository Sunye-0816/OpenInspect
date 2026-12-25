// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 让 Aravis 能读写 GenTL 相机的参数。相机里有一份描述参数的 XML（曝光在哪个寄存器、范围多少），
// Aravis 会解析它，只要求给一个能读写寄存器的 ArvDevice；这里做一个，把读写转给厂商的驱动。
// 参数的读写用 oi/genicam_features.h，和 acquire.aravis 是同一套。
#pragma once

#include <arv.h>

#include <memory>
#include <string>

#include "oi/genicam_features.h"
#include "oi/status.h"
#include "producer.h"

namespace oi {
namespace acquire_gentl {

using ArvDevicePtr = std::unique_ptr<ArvDevice, genicam::GObjectDeleter>;

// 从相机里读出描述文件，建好 ArvDevice。device 要比它活得久。
Status createArvDevice(const DeviceModule& device, ArvDevicePtr* out);

// 描述文件在哪。
struct XmlLocation {
    enum class Kind { kRegisters, kFile };
    Kind kind = Kind::kRegisters;
    std::uint64_t address = 0;  // kRegisters：在相机寄存器的哪里、多长
    std::uint64_t size = 0;
    std::string path;  // kFile：电脑上的文件，UTF-8
};

// 解析驱动给的地址，例如 "Local:Camera.zip;F0F0000;8A2B?SchemaVersion=1.1.0"、
// "file:///C:/Program%20Files/Vendor/Camera.xml"。不认识的返回 false。
bool parseXmlUrl(const std::string& url, XmlLocation* out);

}  // namespace acquire_gentl
}  // namespace oi
