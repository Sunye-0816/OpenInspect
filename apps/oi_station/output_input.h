// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <map>

#include "api_json.h"

namespace oi::station {
// 键是 节点.端口，空字符串表示没有唯一的相机。节点 ID 自身也查得到，试跑用。
using OutputInputs = std::map<std::string, std::string>;
OutputInputs outputInputs(const Json& flow, const std::vector<OperatorInfo>& operators);
}  // namespace oi::station
