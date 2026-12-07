// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <vector>

#include "oi/registry.h"

namespace oi {

// 加载插件动态库（.dll / .dylib / .so）并调用其入口函数。
// 动态库加载后在进程生命周期内不再卸载。
class PluginLoader {
public:
    Status load(const std::string& path, Registry& registry);
    // 加载目录中的全部插件；每个加载失败的文件对应返回一个 Status。
    std::vector<Status> loadDirectory(const std::string& dir, Registry& registry);
};

}  // namespace oi
