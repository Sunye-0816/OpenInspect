// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务接口里的 JSON：错误的写法和错误码（docs/api/service-api.md 第 1 节），
// 注册表（3.2）和相机列表（3.3）。
#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "oi/registry.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 按插入顺序输出字段，和接口文档里的示例一致，人读起来方便。
using Json = nlohmann::ordered_json;

// oi::StatusCode 去掉前缀 k 的名字，例如 "InvalidArgument"。
const char* statusCodeName(StatusCode code);

// 错误码对应的 HTTP 状态码（第 1 节的表）。405、413、415、412、428 这些细分情况由调用方另外给。
int httpStatusFor(StatusCode code);

// {"error": {"code": ..., "reason": ..., "message": ...}}；reason 为空时不写这个字段。
Json errorBody(const std::string& code, const std::string& reason, const std::string& message);

// 加载、运行流程出错时，错误对应的节点 ID（3.5 的 error.node），对应不到节点时为空。
// 核心报节点的错误都以 node "<ID>" 开头，前面可能有 JSON 的位置 "line N, column M: "。
std::string flowErrorNode(const std::string& message);

// 加载、运行流程出错时，错误对应的参数名（3.30 的 error.param），对应不到参数时为空。
// 核心报参数的错误以 [line N, column M: ]node "<ID>" parameter "<名>" 开头。
std::string flowErrorParam(const std::string& message);

// 参数在运行中是不是不能改（3.2 的 needs_stop 和 3.30 共用）：参数本身标了 needs_stop，或者
// 算子有外部副作用（side_effects，例如写 PLC）。
bool paramNeedsStop(const ParamDef& def, const OperatorInfo& op);

// 3.2：算子、推理后端和相机驱动，每个数组按 name 排序。推理后端和相机驱动各创建一个实例，
// 看在本机能不能用（和 oi_cli 列出来的一样）。
Json registryToJson(const Registry& registry);

// 3.3：每个相机驱动新建一个实例，调用 enumerate() 查找相机，可能要几秒。
Json camerasToJson(const Registry& registry);

// 转成紧凑的 JSON 文本。字符串里不合法的 UTF-8 换成 U+FFFD，不抛异常。
std::string dumpJson(const Json& value);

}  // namespace station
}  // namespace oi
