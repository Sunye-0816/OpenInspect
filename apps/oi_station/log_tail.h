// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 日志文件的最后几行，给界面看：训练任务的（3.22）、Python 算子的（3.32）。
#pragma once

#include <cstddef>
#include <string>

#include "api_json.h"

namespace oi {
namespace station {

// *out 是最后 lines 行，*truncated 表示前面还有；最多往回看 1 MiB。文件还没有时是空的。
void readLogTail(const std::string& utf8_path, std::size_t lines, Json* out, bool* truncated);

}  // namespace station
}  // namespace oi
