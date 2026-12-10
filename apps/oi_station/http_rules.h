// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务对每个请求做的几项字符串检查（docs/api/service-api.md 第 1 节和 3.10），不依赖 HTTP 库，
// 单独放在这里便于测试。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace station {

// Host 头（可以带端口）是否允许：IPv4 地址、方括号里的 IPv6 地址、localhost，以及 extra_names
// 里的主机名。主机名不分大小写，端口不管。用来挡 DNS 重绑定。
bool isAllowedHost(const std::string& host_header, const std::vector<std::string>& extra_names);

// 客户端地址是不是本机：127.0.0.0/8、::1，以及映射到 IPv6 的 ::ffff:127.x.x.x。
bool isLoopbackAddress(const std::string& address);

// Content-Type 是不是 application/json（媒体类型不分大小写，忽略 charset 这类参数）。
bool isJsonContentType(const std::string& content_type);

// 取 Authorization 头里的 Bearer 令牌（RFC 6750）："Bearer"（不分大小写）、空格、令牌。令牌只能有
// 字母、数字和 "-._~+/"，结尾可以有 '='，最长 256 个字符。格式不对返回 false。
bool parseBearerToken(const std::string& header, std::string* token);

// 路径模板是否匹配路径。模板里以 ':' 开头的段匹配一段非空的路径，其余部分要完全相同，
// 例如 "/api/v1/stations/:id/flow" 匹配 "/api/v1/stations/top/flow"。
bool matchPathPattern(const std::string& pattern, const std::string& path);

}  // namespace station
}  // namespace oi
