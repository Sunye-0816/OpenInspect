// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试用的普通动态库（不是插件）。测试插件 oi_plugin_test_dep 链接它，两个文件放在同一个目录里，
// 用来检查 PluginLoader 能找到放在插件旁边的依赖库（例如相机驱动插件旁边的 Aravis、GLib）。
#include "oi/plugin_api.h"

OI_PLUGIN_EXPORT int oi_test_plugin_dep_value() { return 42; }
