// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试用插件：依赖同一目录里的 oi_test_plugin_dep
// 动态库。加载器找不到这个依赖时，插件本身就加载不了。 注册时只调用一次依赖库里的函数，不注册算子。
#include "oi/plugin_api.h"

extern "C" int oi_test_plugin_dep_value();

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* /*registry*/, oi::Status* out_status) {
    *out_status =
        oi_test_plugin_dep_value() == 42
            ? oi::Status::Ok()
            : oi::Status(oi::StatusCode::kInternal, "unexpected value from the dependency");
}
