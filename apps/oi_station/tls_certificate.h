// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 加密连接用的证书和私钥（docs/api/service-api.md 3.29）：生成自签名的，检查和整理导入的，读出给人看的内容。
// 用 OpenSSL，只在 OI_WITH_OPENSSL=ON 时有；没有时 tlsSupported() 为 false，别的函数都返回
// kUnavailable。 证书和私钥在函数之间都用 PEM 文本传，OpenSSL 的类型不露出去。
#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 这个版本带不带加密。
bool tlsSupported();

// 用 OpenSSL 以前调用，可以重复调用：不读这台电脑上的 openssl.cnf，别的程序装的设置影响不到这里。
void initTls();

struct CertificateInfo {
    std::string subject;  // "CN=AOI-01, O=..."，UTF-8
    std::string issuer;
    bool self_signed = false;
    std::vector<std::string> names;  // 主机名和 IP 地址（SAN 里的 DNS、IP）
    std::string uri;  // SAN 里的第一个 URI，没有时为空。OPC UA 的应用程序 URI
    std::chrono::system_clock::time_point not_before;
    std::chrono::system_clock::time_point not_after;
    std::string sha256;  // 整张证书的指纹，64 个小写十六进制字符
    std::string pem;     // 这一张证书
};

// 证书和私钥，都是 PEM。
struct CertificateAndKey {
    std::string certificate;  // 第一张是自己的，后面可以跟中间证书
    std::string private_key;  // PKCS #8，没有密码
};

// 读 PEM 文本里的第一张证书。看不懂时返回 kInvalidArgument。
Status describeCertificate(const std::string& pem, CertificateInfo* out);

// 第一张证书在 PEM 和 DER（OPC UA 用的二进制写法）之间互换。看不懂时返回空字符串。DER
// 后面可以跟着别的。
std::string pemFromDer(const unsigned char* data, std::size_t size);
std::string derFromPem(const std::string& pem);

// 3.29 的 certificate 对象，不带 source。
Json certificateJson(const CertificateInfo& info);

struct CertificateRequest {
    std::string common_name;         // 太长时截到 64 个字符
    std::vector<std::string> names;  // 主机名、IP 地址，先用 isCertificateName 检查过
    std::string uri;                 // 不为空时写进 SAN（OPC UA）
    bool for_opcua = false;          // OPC UA 要的用途比网页的多
    std::chrono::system_clock::time_point now;
};

// 能不能写进证书：IP 地址，或者英文字母、数字、'-'、'_'、'.' 组成的主机名（可以以 "*." 开头），最长
// 253 个字符。
bool isCertificateName(const std::string& name);

// 生成一对 RSA 密钥和自签名的证书：3072 位（OPC UA 的 2048 位，老 PLC 也认），从昨天起有效 10 年。
Status generateCertificate(const CertificateRequest& request, CertificateAndKey* out);

// 检查和整理导入的证书、私钥。password 为空表示没有密码。不行时返回 kInvalidArgument，*reason
// 是 3.29 里的 bad_certificate、bad_password、key_mismatch 或 certificate_expired。
Status importPemCertificate(const std::string& certificate, const std::string& private_key,
                            const std::string& password, std::chrono::system_clock::time_point now,
                            CertificateAndKey* out, std::string* reason);
// 同上，.pfx、.p12 文件的内容。
Status importPkcs12(const std::string& bytes, const std::string& password,
                    std::chrono::system_clock::time_point now, CertificateAndKey* out,
                    std::string* reason);

// 这台电脑的名字和 IPv4 地址，生成证书时默认写上。去掉回环地址和自动分配的
// 169.254.x.x；电脑名有中文时不能写进 证书，也去掉。不用 OpenSSL。
std::vector<std::string> localHostNames();

}  // namespace station
}  // namespace oi
