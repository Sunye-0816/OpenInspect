// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/plugin_loader.h"

#include <filesystem>

#include "oi/plugin_api.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace oi {
namespace {

#if defined(_WIN32)
using LibHandle = HMODULE;
LibHandle openLib(const fs::path& p) { return LoadLibraryW(p.wstring().c_str()); }
void* findSym(LibHandle h, const char* s) { return reinterpret_cast<void*>(GetProcAddress(h, s)); }
std::string lastError() { return "LoadLibrary error " + std::to_string(GetLastError()); }
const char* kPluginExt = ".dll";
#else
using LibHandle = void*;
LibHandle openLib(const fs::path& p) { return dlopen(p.string().c_str(), RTLD_NOW | RTLD_LOCAL); }
void* findSym(LibHandle h, const char* s) { return dlsym(h, s); }
std::string lastError() {
    const char* e = dlerror();
    return e ? e : "unknown dlopen error";
}
#if defined(__APPLE__)
const char* kPluginExt = ".dylib";
#else
const char* kPluginExt = ".so";
#endif
#endif

}  // namespace

Status PluginLoader::load(const std::string& path, Registry& registry) {
    LibHandle h = openLib(fs::u8path(path));
    if (!h) return {StatusCode::kNotFound, path + ": " + lastError()};

    auto abi = reinterpret_cast<OiPluginAbiVersionFn>(findSym(h, OI_PLUGIN_ABI_SYMBOL));
    auto reg = reinterpret_cast<OiRegisterPluginFn>(findSym(h, OI_PLUGIN_REGISTER_SYMBOL));
    if (!abi || !reg) return {StatusCode::kInvalidArgument, path + ": not an OpenInspect plugin"};
    if (abi() != OI_PLUGIN_ABI_VERSION) {
        return {StatusCode::kFailedPrecondition, path + ": plugin ABI " + std::to_string(abi()) +
                                                     ", host ABI " +
                                                     std::to_string(OI_PLUGIN_ABI_VERSION)};
    }
    Status st;
    reg(&registry, &st);
    return st;  // library intentionally never unloaded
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
