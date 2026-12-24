// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 开始训练任务、装训练环境、问标注助手的请求（docs/api/service-api.md 3.22、3.19、3.24）：检查字段的类型、范围，没写的填上默认值。只看请求
// 本身，数据集、权重、模型在不在由 TrainingService 查。
#pragma once

#include <string>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

// kind 是 check_dataset、fetch_weights、convert、train、prelabel（安装训练环境走 /training/env）。
// *out 是整理好的请求，也是任务对象里的 request。出错都是 kInvalidArgument，*reason 为
// "bad_name"、"evaluation_only"、"gated"、"license_not_accepted" 或空。
Status parseJobRequest(const Json& body, Json* out, std::string* reason);

// 装训练环境的请求（3.19）：*out 里有 check_only、dir、source、proxy。没写 dir 时用 default_dir。
// 目录能不能用由 TrainingService 查。
Status parseSetupRequest(const Json& body, const std::string& default_dir, Json* out,
                         std::string* reason);

// 问标注助手的请求（3.24），method 是 "segment"、"find" 或 "prepare"。*out 里有
// method、dataset、image 和给助手的参数，没写的填上默认值。
Status parseAssistantRequest(const std::string& method, const Json& body, Json* out);

}  // namespace station
}  // namespace oi
