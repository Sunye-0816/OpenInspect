// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 连别人的 https://（MES）时怎么检查对方的证书（docs/api/service-api.md 3.16 的 mes.certificate）。
// 不带 OpenSSL 编译时 makeTlsClient() 返回空指针，readServerCertificate() 返回 kUnavailable。
#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "oi/status.h"
#include "tls_certificate.h"

namespace httplib {
class ClientImpl;
}

namespace oi {
namespace station {

// 连 host:port 的客户端，握手以后先检查证书，通不过就断开，什么都不发。certificate 是 PEM，
// 只认它（就是对方那一张，或者签发对方证书的机构）；为空时按这台电脑系统里信任的机构检查。
// 每次握手时把通不过的原因写进 *problem，通过时清空；在用客户端发请求的那个线程里写。
std::unique_ptr<httplib::ClientImpl> makeTlsClient(const std::string& host, int port,
                                                   const std::string& certificate,
                                                   std::shared_ptr<std::string> problem);

struct ServerCertificate {
    CertificateInfo info;
    std::string problem;  // 按系统里信任的机构查，通不过的原因；能通过时为空
};

// 和 host:port 握手，看它的证书，不发数据。连不上或者不是 TLS 时返回 kUnavailable。连接和握手各最多
// 等 timeout。
Status readServerCertificate(const std::string& host, int port, std::chrono::milliseconds timeout,
                             ServerCertificate* out);

}  // namespace station
}  // namespace oi
