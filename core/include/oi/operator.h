// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 算子接口。本文件是契约文件（见 AGENTS.md 第 3 节）。
#pragma once

#include <functional>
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

// 字符串参数的一个可选值，见 ParamDef::choices。
struct ParamChoice {
    std::string value;    // 写进流程文件的值
    std::string label{};  // 界面上显示的名字（中文），空时显示 value
};

struct ParamDef {
    std::string name;
    std::string description;
    ParamValue default_value;
    double min = 0.0;  // 仅用于数值参数；min == max 表示不限范围
    double max = 0.0;
    // 下面几项给界面生成参数面板用，都可以不写。它们都带默认值，
    // 只写前五项的花括号写法照样编译。
    std::string label{};  // 界面上显示的名字（中文），空时显示 name
    // 单位，原样显示在输入框后面，例如 "px"、"mm"、"°"、"ms"。
    // 没有单位，或者单位随别的参数变时不写。
    std::string unit{};
    // 字符串参数只能取其中一个值（界面上是下拉框），为空表示不限。不为空时，
    // Registry::add 检查默认值在里面、值不重复，流程加载时检查参数的值在里面。
    std::vector<ParamChoice> choices{};
    bool advanced = false;  // 不常改的参数，参数面板里默认收起
    // 运行中不能改，要先停止运行。给改了就要重新加载模型的参数（模型文件、推理后端、设备、精度等）用：
    // 运行中加载又慢又占显存，会拖慢正在做的检测。有 side_effects 的算子不用写，它的参数都不能在
    // 运行中改。
    bool needs_stop = false;
};

struct PortDef {
    std::string name;
    // Value 中的一种类型，写成 C++ 类型名并去掉 oi::。
    // 流程按字符串完全相等比较两端的类型，可用的写法有：
    // "bool"、"std::int64_t"、"double"、"std::string"、"Image"、"Region"、"Pose2D"、
    // "std::vector<Pose2D>"、"std::vector<Detection>"、"std::vector<Measurement>"、
    // "AnomalyResult"、"std::vector<Line2D>"、"std::vector<Circle2D>"。
    std::string type;
    std::string label{};  // 界面上显示的名字（中文），空时显示 name
};

struct OperatorInfo {
    std::string name;     // 唯一名称，例如 "locate.shape_match"
    std::string version;  // 插件的语义化版本号
    std::string license;  // 插件及其链接、加载的全部组件的 SPDX 许可证，如 "Apache-2.0"
    std::string summary;
    std::vector<PortDef> inputs;
    std::vector<PortDef> outputs;
    std::vector<ParamDef> params;
    std::string label{};  // 界面上显示的名字（中文），例如 "卡尺测量"；空时显示 name
    // 运行时会影响外部（写 PLC、发网络消息、写文件）。界面上试跑流程时不运行这样的节点。
    bool side_effects = false;
};

class Registry;
class IOperator;

// 宿主在调用 init() 之前交给算子的服务。里面的指针只保证在接下来的 init() 返回之前有效：
// 算子可以在 setHost() 里记下，在 init() 里使用，init() 之后不要再用。
struct HostServices {
    const Registry* registry = nullptr;  // 用来创建推理后端，见 Registry::createBackend
    // 只改参数时（Flow::fromJson 的 previous），同一个节点原来的实例，算子名一定相同；平时为空。
    // 加载起来慢的算子用它：模型没换就和它共用（例如用 shared_ptr 存推理后端），不重新加载。
    // init() 期间它可能正在别的线程里 run()，所以只能读它在自己的 init()
    // 以后不再变的成员，不能调它的 run()，也不能调共用的推理后端的 infer()。新实例的 run()
    // 开始以后，它不会再 run()。
    const IOperator* previous = nullptr;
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

// 造一个新的算子实例。可以带自己的数据（例如 Python 算子记着是哪个脚本），会在几个线程里同时调用。
// 插件里照旧写一个普通函数就行：r->add(&create)。
using OperatorFactory = std::function<std::unique_ptr<IOperator>()>;

}  // namespace oi
