// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 命令行管账号时从标准输入读密码。和平台有关的代码只在这一处。
#pragma once

#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

// 标准输入是不是终端（控制台）。是终端时密码要输两遍确认。
bool stdinIsTerminal();

// 从标准输入读一行密码（去掉行尾的 \r\n），结果是 UTF-8。是终端时先往标准错误输出写 prompt，
// 输入时不回显；Windows 控制台按宽字符读，中文密码也是 UTF-8。读到文件末尾返回 kInvalidArgument。
Status readPasswordLine(const std::string& prompt, std::string* out);

}  // namespace station
}  // namespace oi
