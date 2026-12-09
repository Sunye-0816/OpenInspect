// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 子命令：按工位文件连续取图、运行流程、按需异步存图、定时统计与 Ctrl+C 优雅停止。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace cli {

// 执行 "oi_cli live ..." 子命令（args 不含子命令名 "live"）。
// 退出码：0 表示正常停止（Ctrl+C / --cycles / --duration），1 表示启动失败或参数错误。
int runLiveCommand(const std::vector<std::string>& args);

}  // namespace cli
}  // namespace oi
