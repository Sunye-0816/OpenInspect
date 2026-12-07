// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 推理后端接口（由 TensorRT / OpenVINO / ONNX Runtime 插件实现）。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

struct Tensor {
    std::string name;
    std::vector<std::int64_t> shape;
    std::vector<float> data;  // 接口上统一用 FP32，后端内部可用 FP16/INT8 计算
};

struct ModelSpec {
    std::string onnx_path;  // 导出的模型，opset >= 17
    std::string meta_path;  // model.json：输入尺寸、归一化参数、类别表
    std::string precision;  // "fp32" | "fp16" | "int8"
    std::string device;     // "auto" | "cpu" | "cuda:0" | "gpu" 等
};

class IInferenceBackend {
public:
    virtual ~IInferenceBackend() = default;
    virtual std::string name() const = 0;  // "tensorrt" | "openvino" | "onnxruntime"
    virtual bool available() const = 0;    // 本机是否具备所需的硬件和运行时
    virtual Status load(const ModelSpec& spec) = 0;
    virtual Status infer(const std::vector<Tensor>& inputs, std::vector<Tensor>& outputs) = 0;
};

}  // namespace oi
