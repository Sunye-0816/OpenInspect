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

// 写成日志文件行首用的本地时间，精确到毫秒，例如 "2026-12-17 08:00:00.123"。
std::string formatLogTime(std::chrono::system_clock::time_point t);

// 解析 RFC 3339 时间：YYYY-MM-DDTHH:MM:SS，可以带小数秒（精确到毫秒，多余的位舍去），时区写成 Z 或
// ±HH:MM。格式或数值不对时返回 false，*out 不变。
bool parseRfc3339(const std::string& text, std::chrono::system_clock::time_point* out);

// 本地时间写成文件名用的 "YYYYMMDD_HHMMSS"，例如改名后的审计日志 audit-20261210_130500.jsonl。
std::string formatFileStamp(std::chrono::system_clock::time_point t);

}  // namespace station
}  // namespace oi
