// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_station --check：服务起来以后，像别的客户端一样按 HTTP 请求一次服务信息（3.1），确认工位文件、
// 端口和接口都能用。给测试和装好以后的检查用。
#pragma once

#include <string>

#include "oi/status.h"

namespace oi {
namespace station {

// 自己连自己用的地址：监听所有地址（0.0.0.0、::）时换成本机地址 127.0.0.1、::1，localhost 换成
// 127.0.0.1，别的照原样。
std::string selfCheckAddress(const std::string& listen_address);

// 向 address:port 请求 GET /api/v1/info，连接和读各最多等 5 秒。成功时 *body 是返回的 JSON 原文。
// 连不上、超时返回 kUnavailable；状态码不是 200、返回的不是 oi_station 的服务信息返回 kInternal。
Status requestServiceInfo(const std::string& address, int port, std::string* body);

}  // namespace station
}  // namespace oi
