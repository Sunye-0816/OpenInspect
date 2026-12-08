// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 算子接口。本文件是契约文件（见 AGENTS.md 第 3 节）。
#pragma once

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "oi/context.h"
#include "oi/status.h"

namespace oi {

using ParamValue = std::variant<bool, std::int64_t, double, std::string>;
using Params = std::map<std::string, ParamValue>;

struct ParamDef {
    std::string name;
    std::string description;
    ParamValue default_value;
    double min = 0.0;  // 仅用于数值参数；min == max 表示不限范围
    double max = 0.0;
};

struct PortDef {
    std::string name;
    // Value 中的一种类型，写成 C++ 类型名并去掉 oi::。
    // 流程按字符串完全相等比较两端的类型，可用的写法有：
    // "bool"、"std::int64_t"、"double"、"std::string"、"Image"、"Region"、"Pose2D"、
    // "std::vector<Pose2D>"、"std::vector<Detection>"、"std::vector<Measurement>"、
    // "AnomalyResult"、"std::vector<Line2D>"、"std::vector<Circle2D>"。
    std::string type;
};

struct OperatorInfo {
    std::string name;     // 唯一名称，例如 "locate.shape_match"
    std::string version;  // 插件的语义化版本号
    std::string license;  // 插件及其链接、加载的全部组件的 SPDX 许可证，如 "Apache-2.0"
    std::string summary;
    std::vector<PortDef> inputs;
    std::vector<PortDef> outputs;
    std::vector<ParamDef> params;
};

class Registry;

// 宿主在调用 init() 之前交给算子的服务。里面的指针只保证在接下来的 init() 返回之前有效：
// 算子可以在 setHost() 里记下，在 init() 里使用，init() 之后不要再用。
struct HostServices {
    const Registry* registry = nullptr;  // 用来创建推理后端，见 Registry::createBackend
};

// 一个处理步骤。实例不是线程安全的，每个流水线线程持有自己的实例。
class IOperator {
public:
    virtual ~IOperator() = default;
    virtual OperatorInfo info() const = 0;
    // 宿主（例如 oi::Flow）在 init() 之前调用一次。默认什么都不做，需要推理后端的算子才重写它。
    // 直接 create() 再 init() 的调用方（例如单元测试）可以不调用，这时算子拿不到注册表。
    virtual void setHost(const HostServices& /*host*/) {}
    // 加载模型、建立模板。在 run() 之前调用一次。
    virtual Status init(const Params& params) = 0;
    // 从 ctx 中按 input_keys 读取输入，按 output_keys 写出输出（顺序与 info() 的端口一致）。
    virtual Status run(Context& ctx, const std::vector<std::string>& input_keys,
                       const std::vector<std::string>& output_keys) = 0;
};

using OperatorFactory = std::unique_ptr<IOperator> (*)();

}  // namespace oi
