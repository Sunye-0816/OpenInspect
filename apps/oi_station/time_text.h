// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务接口里的时间写法（docs/api/service-api.md 第 1 节）。
#pragma once

#include <chrono>
#include <string>

namespace oi {
namespace station {

// 写成带时区偏移的 RFC 3339 本地时间，精确到毫秒，例如 "2026-12-10T13:05:00.123+08:00"。
// UTC 时区写成 "+00:00"。
std::string formatLocalTime(std::chrono::system_clock::time_point t);

}  // namespace station
}  // namespace oi
