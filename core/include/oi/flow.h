// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程：用 JSON 描述的算子有向无环图。加载时一次性校验并初始化全部算子，运行时按拓扑序逐个执行。
// 本文件是契约文件（见 AGENTS.md 第 3 节）；JSON 格式见 docs/ARCHITECTURE.md 的“流程 JSON”一节。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "oi/context.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/status.h"

namespace oi {

// 一次运行里单个节点的执行记录。
struct NodeRunRecord {
    std::string node_id;
    std::string op;           // 算子名，例如 "locate.shape_match"
    double elapsed_ms = 0.0;  // 该节点 run() 的耗时（毫秒）
    Status status;            // 该节点的结果
};

// 一次运行的执行记录。
struct FlowRunReport {
    // 按执行顺序；出错时只包含出错的节点和它之前的节点。
    std::vector<NodeRunRecord> nodes;
    // 整个流程的耗时（毫秒）。
    double total_ms = 0.0;
};

// 一条加载好的流程。和算子一样不是线程安全的：多条流水线各自加载一份。
class Flow {
public:
    // 解析并校验 JSON 文本，为每个节点创建算子并调用一次 init()。
    // base_dir 用于解析名字以 "_path" 结尾的字符串参数里的相对路径，为空时按当前工作目录。
    // 失败时 *out 保持不变，返回的 Status 写明出错位置（JSON 的行号列号，或节点 ID）。
    //
    // previous 不为空时在它的基础上加载，运行中改参数用：ID、算子和写出的参数都没变的节点直接共用
    // previous 里的算子实例，不新建、不再 init()；别的节点照常新建，ID 和算子没变的把原来的实例交给
    // 新实例（HostServices::previous）。
    // - 加载期间 previous 可以正在别的线程里 run()，加载不改它，失败时它照旧能用。
    // - 加载成功以后两条流程共用实例，同一时间只能跑其中一条：调用方在两次 run() 之间换成新的，
    //   以后不再跑 previous。析构 previous 不影响新的。
    static Status fromJson(const std::string& json_text, const Registry& registry,
                           std::unique_ptr<Flow>* out, const std::string& base_dir = {},
                           const Flow* previous = nullptr);
    // 按 UTF-8 路径读取流程文件，再同 fromJson；相对路径参数按流程文件所在目录解析。
    static Status fromFile(const std::string& utf8_path, const Registry& registry,
                           std::unique_ptr<Flow>* out);

    ~Flow();
    Flow(const Flow&) = delete;
    Flow& operator=(const Flow&) = delete;

    const std::string& name() const;
    // 流程输入。运行前把每个输入放进 Context，键名为 "input.<名称>"。
    const std::vector<PortDef>& inputs() const;
    // 流程输出的键（"<节点ID>.<端口名>"）。JSON 里没写 outputs 时为全部节点的全部输出端口。
    const std::vector<std::string>& outputs() const;
    // 工件编号取自哪个输出（"<节点ID>.<端口名>"，类型是 std::string），没写时为空。
    // 流程自己不用它，给连续运行的程序用，见 docs/ARCHITECTURE.md 的“流程 JSON”。
    const std::string& partIdFrom() const;
    // 节点 ID，按执行顺序排列。
    const std::vector<std::string>& executionOrder() const;

    // 按执行顺序运行全部节点。先检查流程输入是否齐全、类型是否正确；某个节点返回错误，
    // 或者没有按声明的类型写出全部输出端口时，立即停止并返回带节点 ID 的错误。
    // report 不为空时写入每个节点的耗时和结果。
    Status run(Context& ctx, FlowRunReport* report = nullptr);

private:
    struct Impl;
    explicit Flow(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Value 当前所存类型的名字，写法与 PortDef::type 相同，例如 "Image"、"std::vector<Pose2D>"；
// 空值返回 "std::monostate"。
const char* valueTypeName(const Value& value);

}  // namespace oi
