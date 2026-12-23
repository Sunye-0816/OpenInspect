// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 开始训练任务的请求（docs/api/service-api.md 3.22）：检查字段的类型、范围，没写的填上默认值。只看请求
// 本身，数据集、权重、模型在不在由 TrainingService 查。
#pragma once

#include <string>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

// kind 是 check_dataset、fetch_weights、convert、train（安装训练环境走 /training/env）。*out
// 是整理好的 请求，也是任务对象里的 request。出错都是 kInvalidArgument，*reason 为 "bad_name"、
// "evaluation_only" 或空。
Status parseJobRequest(const Json& body, Json* out, std::string* reason);

}  // namespace station
}  // namespace oi
