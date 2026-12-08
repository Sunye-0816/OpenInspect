// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli bench 子命令：在一批图片上重复运行流程，统计各输出字段的离散程度与节点耗时。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace cli {

// 执行 oi_cli bench 子命令（args 不包含 "bench" 本身）。返回退出码：0 成功，1 出错。
int runBenchCommand(const std::vector<std::string>& args);

}  // namespace cli
}  // namespace oi
