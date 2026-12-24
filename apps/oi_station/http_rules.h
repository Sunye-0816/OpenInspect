// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务对每个请求做的几项字符串检查（docs/api/service-api.md 第 1 节、3.9 和 3.10），不依赖
// HTTP 库，单独放在这里便于测试。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace station {

// Host 头（可以带端口）是否允许：IPv4 地址、方括号里的 IPv6 地址、localhost，以及 extra_names
// 里的主机名。主机名不分大小写，端口不管。用来挡 DNS 重绑定。
bool isAllowedHost(const std::string& host_header, const std::vector<std::string>& extra_names);

// WebSocket 握手的 Origin 头是否允许（3.10）：主机和端口和 Host 头相同（同源；Origin 没写端口时
// http 按 80、https 按 443，Host 头没写端口时按这个连接加不加密（secure）算），或者和 extra_origins
// 里的某一项相同（完整写法 "http://主机:端口"，不分大小写，结尾的 '/'
// 不算）。用来挡别的网站的页面连本机的服务。
bool isAllowedOrigin(const std::string& origin, const std::string& host_header, bool secure,
                     const std::vector<std::string>& extra_origins);

// 转到加密的端口时的完整地址：主机用 Host 头里的，去掉原来的端口。target
// 是请求行里的路径和查询参数。
std::string httpsUrl(const std::string& host_header, int port, const std::string& target);

// 客户端地址是不是本机：127.0.0.0/8、::1，以及映射到 IPv6 的 ::ffff:127.x.x.x。
bool isLoopbackAddress(const std::string& address);

// Content-Type 的媒体类型是不是 media_type（不分大小写，忽略 charset 这类参数和两边的空白）。
bool isMediaType(const std::string& content_type, const std::string& media_type);

// Content-Type 是不是 application/json。
bool isJsonContentType(const std::string& content_type);

// 取 Authorization 头里的 Bearer 令牌（RFC 6750）："Bearer"（不分大小写）、空格、令牌。令牌只能有
// 字母、数字和 "-._~+/"，结尾可以有 '='，最长 256 个字符。格式不对返回 false。
bool parseBearerToken(const std::string& header, std::string* token);

// 路径模板是否匹配路径。模板里以 ':' 开头的段匹配一段非空的路径，其余部分要完全相同，
// 例如 "/api/v1/stations/:id/flow" 匹配 "/api/v1/stations/top/flow"。
bool matchPathPattern(const std::string& pattern, const std::string& path);

// 路径是不是接口的：/api 和 /api/ 下面的路径。别的路径是界面的静态文件（第 1 节、3.9）。
bool isApiPath(const std::string& path);

// 拆开以后的界面静态文件的请求路径（3.9）。
struct UiPath {
    // 界面目录下的各段，不含空段；"/" 没有段。
    std::vector<std::string> segments;
    // 最后一段有扩展名（以 '/' 结尾的路径没有）。
    bool has_extension = false;
};

// 拆开界面静态文件的请求路径（已解码，以 '/' 开头）。可能指到界面目录以外、或者在 Windows 上会
// 指到别的文件和设备的路径返回 false：不是合法的 UTF-8、空段（"//"）、以 '.' 开头的段（包括 "."
// 和 ".."，也不给隐藏文件）、段尾的 '.' 和空格（Windows 会去掉它们）、'\\'、':'、控制字符，以及
// CON、NUL、COM1 这类设备名（不管扩展名和大小写）。
bool parseUiPath(const std::string& path, UiPath* out);

// 界面静态文件按扩展名（不分大小写）的 Content-Type，文本类型带 charset=utf-8；不认识的扩展名
// 给 application/octet-stream。
std::string uiContentType(const std::string& file_name);

}  // namespace station
}  // namespace oi
