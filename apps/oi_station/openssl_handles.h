// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OpenSSL 对象的智能指针，和把 PEM 读成对象的函数。只在 OI_WITH_OPENSSL=ON 时能包含，只给用到
// OpenSSL 的几个 .cpp 用。
#pragma once

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <memory>
#include <string>
#include <vector>

#include "tls_certificate.h"

namespace oi {
namespace station {

struct OpenSslDeleter {
    void operator()(BIO* p) const { BIO_free_all(p); }
    void operator()(X509* p) const { X509_free(p); }
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
    void operator()(EVP_PKEY_CTX* p) const { EVP_PKEY_CTX_free(p); }
    void operator()(ASN1_TIME* p) const { ASN1_TIME_free(p); }
    void operator()(GENERAL_NAMES* p) const { GENERAL_NAMES_free(p); }
};
using BioPtr = std::unique_ptr<BIO, OpenSslDeleter>;
using X509Ptr = std::unique_ptr<X509, OpenSslDeleter>;
using KeyPtr = std::unique_ptr<EVP_PKEY, OpenSslDeleter>;

// 只读 text，text 要活得比返回的久。
BioPtr memoryBio(const std::string& text);

// PEM 文本里的全部证书，按顺序。有一张看不懂就返回空。
std::vector<X509Ptr> readCertificates(const std::string& pem);

// 证书（DER）的 PEM 文本；看不懂时返回空字符串。
std::string pemFromDer(const unsigned char* data, std::size_t size);
std::string derFromPem(const std::string& pem);

// 最近一个 OpenSSL 错误的说明，然后清掉错误队列。
std::string opensslError();

// 自己的证书、私钥和中间证书，握手时给对方看。
struct LoadedCertificate {
    X509Ptr certificate;
    KeyPtr key;
    std::vector<X509Ptr> chain;
};
// 读 CertificateAndKey 那样的两段 PEM（私钥没有密码），看不懂或者不是一对时返回 false。
bool loadCertificate(const CertificateAndKey& pem, LoadedCertificate* out);

}  // namespace station
}  // namespace oi
