// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli cameras 与 oi_cli grab 子命令：枚举相机驱动与相机，按参数配置相机并连续抓图存 PNG。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace cli {

// 执行 oi_cli cameras（args 不包含 "cameras" 本身）。返回退出码：0 成功，1 出错。
int runCamerasCommand(const std::vector<std::string>& args);

// 执行 oi_cli grab（args 不包含 "grab" 本身）。返回退出码：0 成功，1 出错。
int runGrabCommand(const std::vector<std::string>& args);

}  // namespace cli
}  // namespace oi
