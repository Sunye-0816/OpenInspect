// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用 Aravis 读写相机的 GenICam 参数（ICamera 的 setFeature 等），把 Aravis 的错误换成 Status。
// 相机驱动插件（acquire.aravis、acquire.gentl）共用。CMake 目标 oi::genicam_features。
// 下面返回 Status 的函数都不抛异常。
#pragma once

#include <arv.h>

#include <string>

#include "oi/camera.h"
#include "oi/status.h"

namespace oi {
namespace genicam {

// GObject（ArvCamera、ArvStream 等）的 RAII 删除器，配合 std::unique_ptr 用。
struct GObjectDeleter {
    void operator()(gpointer obj) const noexcept {
        if (obj != nullptr) g_object_unref(obj);
    }
};

// 空指针当成空字符串。
std::string safeStr(const char* s);

// 取出错误信息并清掉 *error；没有错误或者错误里没写信息时返回 fallback。
std::string takeGErrorMessage(GError** error, const std::string& fallback);

// 把 Aravis 的错误换成 Status 并清掉 *error。看不出是哪一类的用 default_code。
Status mapAravisError(GError** error, const std::string& context, StatusCode default_code);

// ICamera 同名方法的实现，返回值的约定见 oi/camera.h。acquiring 是现在在不在采集：采集时不让改会
// 影响图像大小、像素格式的参数，不管相机自己锁没锁。
Status setFeature(ArvDevice* device, const std::string& name, const std::string& value,
                  bool acquiring);
Status getFeature(ArvDevice* device, const std::string& name, std::string* value);
Status getFeatureRange(ArvDevice* device, const std::string& name, CameraFeatureRange* out);
Status executeCommand(ArvDevice* device, const std::string& name);

// 采集前后写相机的 TLParamsLocked，让相机自己锁住采集时不能改的参数。相机没有它时什么都不做。
void setTlParamsLocked(ArvDevice* device, bool locked);

}  // namespace genicam
}  // namespace oi
