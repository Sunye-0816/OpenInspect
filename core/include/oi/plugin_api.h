// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 插件入口。每个插件动态库都导出且只导出下面两个 C 符号。
// 插件必须和宿主程序使用相同的编译器、相同版本的 OpenInspect 编译。
#pragma once

#include "oi/registry.h"

#if defined(_WIN32)
#define OI_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define OI_PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// types.h、operator.h、inference.h、camera.h、registry.h、calibration.h、net.h 或 status.h
// 有不兼容的改动时加一。
// 3：IOperator 加了 setHost()，推理后端接口改版并可以注册到 Registry。
// 4：加了相机接口 camera.h，相机驱动可以注册到 Registry；StatusCode 加了 kDeadlineExceeded。
// 5：OperatorInfo、PortDef、ParamDef 加了给界面用的 label 等成员（流程编辑器，任务 024）。
// 6：Detection 加了 mask_x、mask_y 和 contours，mask 改为只截取目标所在的那一块（分割，任务 027）。
// 7：Detection 加了 text（读码、OCR，任务 036）。
// 8：ModelSpec 加了 static_shapes（文字识别的模型输入宽度不固定，任务 037）。
// 9：CameraDeviceInfo 加了 problem（USB3 相机，任务 038）。
// 10：ParamDef 加了 needs_stop，HostServices 加了 previous（运行中改参数，任务 041）。
// 11：ICamera 加了 getFeatureRange（在界面里调曝光，任务 042）。
// 12：OperatorFactory 改成 std::function，Registry 加了 replace、remove（Python 算子，任务 045）。
#define OI_PLUGIN_ABI_VERSION 12

// 插件内的写法：
//   OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }
//   OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
//       *s = r->add(&create);  // 推理后端插件用 r->addBackend，相机驱动插件用 r->addCameraDriver
//   }
using OiPluginAbiVersionFn = int (*)();
using OiRegisterPluginFn = void (*)(oi::Registry* registry, oi::Status* out_status);

#define OI_PLUGIN_ABI_SYMBOL "oi_plugin_abi_version"
#define OI_PLUGIN_REGISTER_SYMBOL "oi_register_plugin"
