// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// gpu_runtime.h 的真正实现：TensorRT for RTX。编译要用 NVIDIA 开发包里的头文件，运行库是用户装的。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "gpu_runtime.h"

namespace oi {
namespace infer_tensorrt {

// 加载 dir 里的运行库，和 drivers 里第一个存在的显卡驱动（CudaDriver::systemLibraries）。
Status openTrtRuntime(const std::string& dir, const std::vector<std::string>& drivers,
                      std::shared_ptr<IGpuRuntime>* runtime, std::string* reason);

}  // namespace infer_tensorrt
}  // namespace oi
