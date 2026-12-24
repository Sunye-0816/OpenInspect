// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试加密连接时签证书、私钥用的小工具（test_https.cpp、test_mes.cpp、test_opcua_encryption.cpp）。
// 只在带 OpenSSL 编译时能包含。
#pragma once

#include <openssl/evp.h>
#include <openssl/pkcs12.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <memory>
#include <string>
#include <utility>

#include "openssl_handles.h"
#include "run_test_support.h"

namespace station_test {

using oi::station::KeyPtr;
using oi::station::X509Ptr;

inline std::string bioText(BIO* bio) {
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio, &data);
    return std::string(data, static_cast<std::size_t>(size));
}

inline std::string certificatePem(X509* certificate) {
    oi::station::BioPtr bio(BIO_new(BIO_s_mem()));
    CHECK(PEM_write_bio_X509(bio.get(), certificate) == 1);
    return bioText(bio.get());
}

// password 不为空时用它加密。
inline std::string keyPem(EVP_PKEY* key, const std::string& password = "") {
    oi::station::BioPtr bio(BIO_new(BIO_s_mem()));
    CHECK(PEM_write_bio_PKCS8PrivateKey(bio.get(), key,
                                        password.empty() ? nullptr : EVP_aes_256_cbc(),
                                        password.empty() ? nullptr : password.c_str(),
                                        static_cast<int>(password.size()), nullptr, nullptr) == 1);
    return bioText(bio.get());
}

struct Issued {
    X509Ptr certificate;
    KeyPtr key;
};

// 签一张证书。issuer 为空时自签名。days 是从现在起多少天到期，names 是写在上面的主机名和地址。
inline Issued issue(const std::string& name, KeyPtr key, const Issued* issuer, bool ca,
                    int days = 30, const char* usage = nullptr,
                    const char* names = "DNS:localhost,IP:127.0.0.1") {
    static long serial = 1000;
    Issued out;
    out.key = std::move(key);
    out.certificate.reset(X509_new());
    X509* x = out.certificate.get();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), ++serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -40L * 86400);
    X509_gmtime_adj(X509_getm_notAfter(x), days * 86400L);
    X509_set_pubkey(x, out.key.get());
    X509_NAME* subject = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
                               reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0);
    X509* parent = issuer != nullptr ? issuer->certificate.get() : x;
    X509_set_issuer_name(x, X509_get_subject_name(parent));
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, parent, x, nullptr, nullptr, 0);
    const auto add = [&](int nid, const char* value) {
        X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
        CHECK(e != nullptr && X509_add_ext(x, e, -1) == 1);
        X509_EXTENSION_free(e);
    };
    add(NID_basic_constraints, ca ? "critical,CA:TRUE" : "CA:FALSE");
    if (usage != nullptr) add(NID_ext_key_usage, usage);
    if (!ca) add(NID_subject_alt_name, names);
    CHECK(X509_sign(x, issuer != nullptr ? issuer->key.get() : out.key.get(), EVP_sha256()) > 0);
    return out;
}

inline KeyPtr rsaKey(unsigned bits = 2048) { return KeyPtr(EVP_RSA_gen(bits)); }
inline KeyPtr ecKey() { return KeyPtr(EVP_EC_gen("P-256")); }

inline std::string pkcs12(const Issued& leaf, X509* extra, const std::string& password) {
    STACK_OF(X509)* chain = sk_X509_new_null();
    if (extra != nullptr) sk_X509_push(chain, extra);
    PKCS12* p12 = PKCS12_create(password.c_str(), "server", leaf.key.get(), leaf.certificate.get(),
                                extra != nullptr ? chain : nullptr, 0, 0, 0, 0, 0);
    sk_X509_free(chain);
    CHECK(p12 != nullptr);
    oi::station::BioPtr bio(BIO_new(BIO_s_mem()));
    CHECK(i2d_PKCS12_bio(bio.get(), p12) == 1);
    PKCS12_free(p12);
    return bioText(bio.get());
}

// 用这张证书的 https 服务器。chain 是一起发给客户端的中间证书。
inline std::unique_ptr<httplib::Server> tlsServer(const Issued& leaf, X509* chain = nullptr) {
    return std::make_unique<httplib::SSLServer>([&](httplib::tls::ctx_t ctx) {
        auto* c = static_cast<SSL_CTX*>(ctx);
        if (chain != nullptr) SSL_CTX_add1_chain_cert(c, chain);
        return SSL_CTX_use_certificate(c, leaf.certificate.get()) == 1 &&
               SSL_CTX_use_PrivateKey(c, leaf.key.get()) == 1;
    });
}

}  // namespace station_test
