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

// types.h、operator.h、inference.h、registry.h、calibration.h 或 net.h 有不兼容的改动时加一。
// 3：IOperator 加了 setHost()，推理后端接口改版并可以注册到 Registry。
#define OI_PLUGIN_ABI_VERSION 3

// 插件内的写法：
//   OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }
//   OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
//       *s = r->add(&create);  // 推理后端插件用 r->addBackend(&createBackend)
//   }
using OiPluginAbiVersionFn = int (*)();
using OiRegisterPluginFn = void (*)(oi::Registry* registry, oi::Status* out_status);

#define OI_PLUGIN_ABI_SYMBOL "oi_plugin_abi_version"
#define OI_PLUGIN_REGISTER_SYMBOL "oi_register_plugin"
