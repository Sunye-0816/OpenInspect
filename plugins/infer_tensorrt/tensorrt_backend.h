// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 推理后端 infer.tensorrt：在 NVIDIA 显卡上跑模型。这里不碰显卡，碰显卡的部分见 gpu_runtime.h。
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gpu_runtime.h"
#include "oi/inference.h"
#include "oi/tensorrt_control.h"

namespace oi {
namespace infer_tensorrt {

// 进程里只有一份：程序给的设置，和加载好的运行库。线程安全。
class RuntimeHost {
public:
    RuntimeHost(OpenRuntimeFn open, tensorrt::Settings settings)
        : open_(open), settings_(std::move(settings)) {}

    void configure(const tensorrt::Settings& settings);
    tensorrt::Settings settings() const;

    // 不管开没开。加载成功以后一直用同一个；没成功的下次再试，用户可能刚装好运行库。
    Status open(std::shared_ptr<IGpuRuntime>* runtime, std::string* reason);
    void probe(tensorrt::Probe* probe);

    // 编译一个模型要用满几个核，还要写磁盘：几个工位用同一个模型时，一个编译好了别的直接读。
    std::mutex& buildMutex() { return build_mutex_; }

private:
    OpenRuntimeFn open_;
    mutable std::mutex mutex_;
    tensorrt::Settings settings_;
    std::shared_ptr<IGpuRuntime> runtime_;
    std::mutex build_mutex_;
};

class TensorRtBackend final : public IInferenceBackend {
public:
    // host 要活得比后端久。
    explicit TensorRtBackend(RuntimeHost& host) : host_(host) {}

    BackendInfo info() const override;
    bool available() const override;
    Status load(const ModelSpec& spec) override;
    std::vector<TensorDesc> inputs() const override { return input_descs_; }
    std::vector<TensorDesc> outputs() const override { return output_descs_; }
    Status infer(const std::vector<Tensor>& inputs, std::vector<Tensor>* outputs) override;

private:
    Status loadModel(const ModelSpec& spec);

    RuntimeHost& host_;
    std::shared_ptr<IGpuRuntime> runtime_;  // 要比 model_ 晚析构
    std::unique_ptr<IGpuModel> model_;
    std::vector<TensorDesc> input_descs_, output_descs_;
};

}  // namespace infer_tensorrt
}  // namespace oi
