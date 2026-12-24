// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.tensorrt
// 里真正碰显卡的那一层。插件其余的代码（参数检查、数据转换、存编译结果、出错重试）只用
// 这里的接口，测试时换成假的，没有 NVIDIA 显卡也能测。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "oi/status.h"
#include "oi/tensorrt_control.h"

namespace oi {
namespace infer_tensorrt {

enum class ElementType { kFloat32, kInt64, kInt32, kInt8, kUInt8, kBool };

struct TensorInfo {
    std::string name;
    std::vector<std::int64_t> shape;  // 都是固定的尺寸，没有 -1
    ElementType type = ElementType::kFloat32;
};

// 加载到显卡上的一个模型，有自己的执行环境和输入输出缓冲区。不是线程安全的。
class IGpuModel {
public:
    virtual ~IGpuModel() = default;

    // 顺序与模型文件一致。
    virtual const std::vector<TensorInfo>& inputs() const = 0;
    virtual const std::vector<TensorInfo>& outputs() const = 0;

    // 内存里的缓冲区，大小正好放下这个张量。先写好全部输入，再 run()，再读输出。
    virtual void* inputBuffer(std::size_t index) = 0;
    virtual const void* outputBuffer(std::size_t index) const = 0;

    // 把输入拷到显卡、推理、把输出拷回来，做完才返回。
    virtual Status run() = 0;

    // 推理时临时编译出来的显卡程序，存下来给
    // IGpuRuntime::load，下次就不用再编。没有新的可存时为空。
    virtual Status takeKernels(std::string* kernels) = 0;
};

// 加载好的 TensorRT 运行库。线程安全。
class IGpuRuntime {
public:
    virtual ~IGpuRuntime() = default;

    virtual std::string version() const = 0;        // 运行库的版本，如 "1.8.2.18"
    virtual std::string driverVersion() const = 0;  // 显卡驱动支持的 CUDA 版本
    virtual const std::vector<tensorrt::Device>& devices() const = 0;

    // 把 ONNX 模型编译成引擎，不需要显卡。不固定的尺寸照 shapes（ModelSpec::static_shapes）
    // 填，没给的话批大小是 1，别的报错。turing 为 false 时，RTX 30 系列以后的显卡通用；为 true
    // 时只给 GTX 16、RTX 20 系列用，矩阵乘法改用 16 位浮点。
    virtual Status compile(const std::string& onnx,
                           const std::vector<std::vector<std::int64_t>>& shapes, bool turing,
                           std::string* engine) = 0;

    // 把引擎加载到显卡上。kernels 是以前 takeKernels 得到的，没有就给空字符串。
    virtual Status load(const std::string& engine, const std::string& kernels, int device,
                        std::unique_ptr<IGpuModel>* model) = 0;
};

// 加载 dir 里的运行库，找到显卡。失败时 *reason 是 tensorrt_control.h 里的一个原因。
using OpenRuntimeFn = Status (*)(const std::string& dir, std::shared_ptr<IGpuRuntime>* runtime,
                                 std::string* reason);

}  // namespace infer_tensorrt
}  // namespace oi
