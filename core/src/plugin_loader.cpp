// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/plugin_loader.h"

#include <filesystem>

#include "oi/platform.h"
#include "oi/plugin_api.h"

namespace fs = std::filesystem;

namespace oi {
namespace {

#if defined(_WIN32)
const char* kPluginExt = ".dll";
#elif defined(__APPLE__)
const char* kPluginExt = ".dylib";
#else
const char* kPluginExt = ".so";
#endif

}  // namespace

Status PluginLoader::load(const std::string& path, Registry& registry) {
    // 规则和 oi::loadLibrary 相同：Windows 上插件依赖的 DLL（例如 Aravis、GLib）
    // 先在插件自己的目录里找，加载失败时也不弹系统对话框；
    // macOS、Linux 上是 dlopen(RTLD_NOW | RTLD_LOCAL)。
    void* h = nullptr;
    const Status loaded = loadLibrary(path, &h);
    if (!loaded.ok()) return loaded;

    auto abi = reinterpret_cast<OiPluginAbiVersionFn>(findSymbol(h, OI_PLUGIN_ABI_SYMBOL));
    auto reg = reinterpret_cast<OiRegisterPluginFn>(findSymbol(h, OI_PLUGIN_REGISTER_SYMBOL));
    if (!abi || !reg) return {StatusCode::kInvalidArgument, path + ": not an OpenInspect plugin"};
    if (abi() != OI_PLUGIN_ABI_VERSION) {
        return {StatusCode::kFailedPrecondition, path + ": plugin ABI " + std::to_string(abi()) +
                                                     ", host ABI " +
                                                     std::to_string(OI_PLUGIN_ABI_VERSION)};
    }
    Status st;
    reg(&registry, &st);
    return st;  // 有意不卸载动态库
}

std::vector<Status> PluginLoader::loadDirectory(const std::string& dir, Registry& registry) {
    std::vector<Status> failures;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(fs::u8path(dir), ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != kPluginExt) continue;
        if (entry.path().filename().string().rfind("oi_plugin_", 0) != 0 &&
            entry.path().filename().string().rfind("liboi_plugin_", 0) != 0) {
            continue;
        }
        Status st = load(entry.path().u8string(), registry);
        if (!st.ok()) failures.push_back(st);
    }
    if (ec) failures.push_back({StatusCode::kNotFound, dir + ": " + ec.message()});
    return failures;
}

}  // namespace oi
