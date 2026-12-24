// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OPC UA 加密要用的两样（docs/api/service-api.md 3.16），存在数据目录的 opcua/
// 里：服务器自己的证书和 私钥 server.pem，信任的客户端
// clients.json。服务器重启、换设置都不影响它们。 可以从任意线程同时调用。
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"
#include "tls_certificate.h"

namespace oi {
namespace station {

class OpcUaSecurity {
public:
    static constexpr std::size_t kMaxTrusted = 200;
    static constexpr std::size_t kMaxRejected = 20;

    // clock 为空时用系统时钟。
    OpcUaSecurity(std::string data_dir,
                  std::function<std::chrono::system_clock::time_point()> clock);

    // 服务器的证书。还没有、文件坏了，或者里面的应用程序 URI 不是 uri（改了设备名）时先生成一张。
    Status serverCertificate(const std::string& uri, CertificateAndKey* out);
    // 重新生成，URI 不变。还没有证书时返回 kNotFound。正在用的服务器要重启才换上。
    Status renew();
    // GET /api/v1/integration/opcua/certificate 的正文，还没有时为空。
    std::optional<Json> certificateJson() const;

    // 这个客户端能不能连。data 是它发来的证书（DER，后面可以跟着签发它的机构的）。不认识的记到
    // rejected 里。
    bool admit(const unsigned char* data, std::size_t size);

    // GET /api/v1/integration/opcua/clients 的正文。
    Json clientsJson() const;
    std::size_t rejectedCount() const;
    // 信任 rejected 里指纹是 sha256 的，或者 pem 这一张；已经信任的不变。*client 是它在 trusted
    // 里的一项，*sha256_out 是指纹。没有这个指纹返回 kNotFound，看不懂返回 kInvalidArgument，
    // 太多了返回 kFailedPrecondition。
    Status trustRejected(const std::string& sha256, Json* client);
    Status trustCertificate(const std::string& pem, Json* client);
    // 不再信任，没有返回 kNotFound。正连着的不断，要重启服务器。
    Status forget(const std::string& sha256);

private:
    struct Client {
        CertificateInfo certificate;
        std::string time;
    };
    static Json clientJson(const Client& client);
    static std::vector<Client>::iterator find(std::vector<Client>* list, const std::string& sha256);
    std::string now() const;
    void load();
    Status trust(Client client, Json* out);
    Status save(const std::vector<Client>& trusted) const;
    Status generate(const std::string& uri, CertificateAndKey* out);

    const std::string data_dir_;
    const std::function<std::chrono::system_clock::time_point()> clock_;
    mutable std::mutex mutex_;
    CertificateAndKey server_;
    std::optional<CertificateInfo> server_info_;
    std::vector<Client> trusted_;
    std::vector<Client> rejected_;  // 最近来过的在最后
    std::optional<std::chrono::steady_clock::time_point> last_log_;
};

}  // namespace station
}  // namespace oi
