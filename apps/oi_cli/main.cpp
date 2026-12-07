// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli：加载插件并列出它们提供的算子。
//   oi_cli [插件目录]     （默认为当前工作目录下的 plugins）
#include <iostream>

#include "oi/plugin_loader.h"

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "plugins";
    oi::Registry registry;
    oi::PluginLoader loader;
    int rc = 0;
    for (const auto& st : loader.loadDirectory(dir, registry)) {
        std::cerr << "[plugin error] " << st.message() << "\n";
        rc = 1;
    }
    for (const auto& info : registry.list()) {
        std::cout << info.name << "  " << info.version << "  [" << info.license << "]  "
                  << info.summary << "\n";
    }
    return rc;
}
