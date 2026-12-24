// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.tensorrt 插件入口。除了 plugin_api.h 规定的两个函数，还导出 oi/tensorrt_control.h
// 里的两个。 工厂函数只构造对象，不加载运行库。
#include <filesystem>
#include <memory>
#include <string>

#include "cuda_driver.h"
#include "oi/platform.h"
#include "oi/plugin_api.h"
#include "tensorrt_backend.h"
#include "trt_runtime.h"

namespace {

using oi::infer_tensorrt::RuntimeHost;

const char kAnchor = 0;

// 程序没给设置时：插件旁边的 tensorrt/ 里有运行库就用。
oi::tensorrt::Settings defaultSettings() {
    const auto plugin = std::filesystem::u8path(oi::modulePath(&kAnchor));
    oi::tensorrt::Settings settings;
    settings.enabled = true;
    settings.runtime_dir = (plugin.parent_path() / "tensorrt").u8string();
    return settings;
}

oi::Status openRuntime(const std::string& dir,
                       std::shared_ptr<oi::infer_tensorrt::IGpuRuntime>* runtime,
                       std::string* reason) {
    return oi::infer_tensorrt::openTrtRuntime(
        dir, oi::infer_tensorrt::CudaDriver::systemLibraries(), runtime, reason);
}

RuntimeHost& host() {
    // 有意不析构：进程退出时显卡驱动可能已经卸载了。
    static auto* const instance = new RuntimeHost(&openRuntime, defaultSettings());
    return *instance;
}

std::unique_ptr<oi::IInferenceBackend> createBackend() {
    return std::make_unique<oi::infer_tensorrt::TensorRtBackend>(host());
}

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    *s = r->addBackend(&createBackend);
}

OI_PLUGIN_EXPORT void oi_infer_tensorrt_configure(const oi::tensorrt::Settings* settings) {
    host().configure(*settings);
}

OI_PLUGIN_EXPORT void oi_infer_tensorrt_probe(oi::tensorrt::Probe* probe) { host().probe(probe); }
