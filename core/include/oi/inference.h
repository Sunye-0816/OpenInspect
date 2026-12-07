// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Inference backend interface (TensorRT / OpenVINO / ONNX Runtime plugins implement it).
// This file is a CONTRACT (see AGENTS.md section 3).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

struct Tensor {
    std::string name;
    std::vector<std::int64_t> shape;
    std::vector<float> data;  // FP32 on the API boundary; backends may run FP16/INT8 internally
};

struct ModelSpec {
    std::string onnx_path;  // exported model, opset >= 17
    std::string meta_path;  // model.json: input size, normalization, class table
    std::string precision;  // "fp32" | "fp16" | "int8"
    std::string device;     // "auto" | "cpu" | "cuda:0" | "gpu" ...
};

class IInferenceBackend {
public:
    virtual ~IInferenceBackend() = default;
    virtual std::string name() const = 0;  // "tensorrt" | "openvino" | "onnxruntime"
    virtual bool available() const = 0;    // hardware / runtime present on this machine
    virtual Status load(const ModelSpec& spec) = 0;
    virtual Status infer(const std::vector<Tensor>& inputs, std::vector<Tensor>& outputs) = 0;
};

}  // namespace oi
