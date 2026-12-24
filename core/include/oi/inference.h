// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 推理后端接口（由 infer.tensorrt / infer.openvino / infer.onnxruntime 插件实现）。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。
//
// 用法：
//   - 后端插件在 oi_register_plugin 里调用 Registry::addBackend 注册自己；
//   - 深度学习算子在 init() 里用 IOperator::setHost 拿到的 Registry 调用 createBackend，
//     得到自己独占的后端实例，再 load() 模型；run() 里调用 infer()。
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

// 张量。接口上统一用 FP32，按行主序（最后一维连续）存放，元素个数等于 shape 各维之积。
// 模型的输入是别的类型（例如 int64）时由后端按模型声明的类型转换；整型输出转成 float。
// 后端内部可以用 FP16 / INT8 计算。
struct Tensor {
    std::string name;
    std::vector<std::int64_t> shape;
    std::vector<float> data;
};

// 模型输入、输出的描述。shape 里的 -1 表示动态维度（例如批大小）。
struct TensorDesc {
    std::string name;
    std::vector<std::int64_t> shape;
};

struct ModelSpec {
    std::string onnx_path;  // 导出的模型，UTF-8 路径，opset >= 17
    std::string meta_path;  // model.json：输入尺寸、归一化参数、类别表（后端可以不读）
    std::string precision = "fp32";  // "fp32" | "fp16" | "int8"；后端不支持时 load() 返回错误
    std::string device = "auto";  // "auto" | "cpu" | "cuda:0" | "gpu" 等；不支持时 load() 返回错误
    // 后端专用的选项。键名写成 "<后端短名>.<选项>"，例如 "onnxruntime.intra_op_threads"、
    // "tensorrt.cache_dir"。后端只看自己前缀的键：自己前缀下不认识的键 load() 返回
    // kInvalidArgument，别的前缀的键忽略。这样同一个流程换后端时不用改参数。
    std::map<std::string, std::string> options;
    // 模型的输入除了批大小还有别的不固定的尺寸（例如 OCR 的图像宽度）、而后端只支持固定尺寸
    // （TensorRT）时，用这里给的形状：每个输入一项，顺序和模型文件一致，全是正数。支持不固定尺寸的后端
    // 不看它，照旧按 infer() 时实际的形状推理，所以加载后要看 inputs() 里还有没有 -1。
    std::vector<std::vector<std::int64_t>> static_shapes;
};

// 后端的元数据，Registry::addBackend 用它查重和检查许可证。
struct BackendInfo {
    std::string name;     // 唯一名称，必须以 "infer." 开头，例如 "infer.onnxruntime"
    std::string version;  // 插件的语义化版本号
    std::string license;  // 插件及其链接、加载的全部组件的 SPDX 许可证表达式
    std::string summary;
    // createBackend("auto") 时的优先级，越大越先选。
    // 约定：tensorrt 300，openvino 200，onnxruntime 100。
    int priority = 0;
};

// 一个推理会话。实例不是线程安全的：和算子一样，每个流水线线程用自己的实例。
// 实例由后端插件创建；宿主不卸载插件，所以实例可以活到进程结束。
// 所有方法都不抛异常，错误一律返回 Status。
class IInferenceBackend {
public:
    virtual ~IInferenceBackend() = default;

    virtual BackendInfo info() const = 0;

    // 本机是否具备所需的硬件和运行时（例如 TensorRT 需要 NVIDIA 显卡和驱动）。
    // 不加载模型，应当很快返回。
    virtual bool available() const = 0;

    // 加载模型并做好推理准备，可能很慢（例如 TensorRT 第一次构建引擎）。
    // 每个实例只调用一次，再次调用返回 kFailedPrecondition。
    virtual Status load(const ModelSpec& spec) = 0;

    // 模型的输入、输出，顺序与模型文件一致。load() 成功之后才有内容。
    virtual std::vector<TensorDesc> inputs() const = 0;
    virtual std::vector<TensorDesc> outputs() const = 0;

    // 跑一次推理。inputs 的个数和顺序与 inputs() 一致；name 可以留空，不空时必须和 inputs()
    // 里的相同。动态维度按实际 shape 推理，其余维度必须相同。*outputs 会被调整成 outputs() 的
    // 个数，按顺序写入名字、形状和数据；调用方每次传同一个 vector，容量够时不再分配内存。
    virtual Status infer(const std::vector<Tensor>& inputs, std::vector<Tensor>* outputs) = 0;
};

using BackendFactory = std::unique_ptr<IInferenceBackend> (*)();

}  // namespace oi
