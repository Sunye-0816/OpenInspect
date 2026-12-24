// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 深度学习算子选推理后端：算子参数 backend、device 怎么对应到一个后端。
#pragma once

#include <memory>
#include <string>

#include "oi/inference.h"
#include "oi/registry.h"

namespace oi {

// 同 Registry::createBackend(backend)，只有一处不同：backend 是 "auto"、device 却指定了 "cpu" 时，
// 跳过只能用显卡的
// infer.tensorrt。不然打开显卡加速以后，这样的流程会选中它，然后因为设备不对而加载失败。
inline Status selectBackend(const Registry& registry, const std::string& backend,
                            const std::string& device, std::unique_ptr<IInferenceBackend>* out) {
    if (backend == "auto" && device == "cpu") {
        for (const BackendInfo& info : registry.listBackends()) {
            if (info.name == "infer.tensorrt") continue;
            if (registry.createBackend(info.name, out).ok()) return Status::Ok();
        }
    }
    return registry.createBackend(backend, out);
}

}  // namespace oi
