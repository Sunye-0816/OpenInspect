// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <map>

#include "api_json.h"

namespace oi::station {
// 键是 节点.端口，空字符串表示没有唯一的相机。节点 ID 自身也查得到，试跑用。
using OutputInputs = std::map<std::string, std::string>;
OutputInputs outputInputs(const Json& flow, const std::vector<OperatorInfo>& operators);
// 一个输出是哪台相机的，接口里的写法：没有唯一的相机时为 null。
Json outputInput(const OutputInputs& sources, const std::string& key);
}  // namespace oi::station
