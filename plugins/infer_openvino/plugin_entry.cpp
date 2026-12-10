// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OpenVINO 推理后端插件入口：只导出 oi_plugin_abi_version 和 oi_register_plugin，
// 工厂函数只构造对象，不触发 OpenVINO 运行库加载。
#include <memory>

#include "oi/plugin_api.h"
#include "openvino_backend.h"

namespace {

std::unique_ptr<oi::IInferenceBackend> createBackend() {
    return std::make_unique<oi::infer_openvino::OpenVinoBackend>();
}

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    *s = r->addBackend(&createBackend);
}
