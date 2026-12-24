// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "tls_client.h"

#include <httplib.h>

#include <utility>

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
#include <openssl/ssl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

#include "openssl_handles.h"
#endif

namespace oi {
namespace station {

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)

namespace {

struct StoreDeleter {
    void operator()(X509_STORE* p) const { X509_STORE_free(p); }
    void operator()(X509_STORE_CTX* p) const { X509_STORE_CTX_free(p); }
};
using StorePtr = std::unique_ptr<X509_STORE, StoreDeleter>;
using StoreContextPtr = std::unique_ptr<X509_STORE_CTX, StoreDeleter>;

StorePtr makeStore(const std::vector<X509Ptr>& trusted) {
    StorePtr store(X509_STORE_new());
    for (const auto& certificate : trusted) {
        if (store) X509_STORE_add_cert(store.get(), certificate.get());
    }
    return store;
}

// 返回通不过的原因，通过时为空。others 是对方一起发来的中间证书。
std::string chainProblem(X509* leaf, STACK_OF(X509) * others, X509_STORE* trusted) {
    StoreContextPtr ctx(X509_STORE_CTX_new());
    if (!ctx || trusted == nullptr || X509_STORE_CTX_init(ctx.get(), trusted, leaf, others) != 1 ||
        X509_STORE_CTX_set_default(ctx.get(), "ssl_server") != 1) {
        return "cannot check the certificate: " + opensslError();
    }
    // 填的可以是中间机构的证书，不一定是根。
    X509_STORE_CTX_set_flags(ctx.get(), X509_V_FLAG_PARTIAL_CHAIN);
    const bool ok = X509_verify_cert(ctx.get()) == 1;
    const int error = X509_STORE_CTX_get_error(ctx.get());
    ERR_clear_error();
    return ok ? std::string() : X509_verify_cert_error_string(error);
}

#if defined(_WIN32)

// 交给 Windows 查：有些根证书 Windows 用到时才下载，照着系统的证书库抄一份查不全。不查吊销：
// 车间的网络多半连不上发布吊销列表的网站，每次连接都要等到超时。
std::string systemProblem(X509* leaf, STACK_OF(X509) * others) {
    const auto derOf = [](X509* certificate) {
        std::vector<unsigned char> der(
            static_cast<std::size_t>(std::max(0, i2d_X509(certificate, nullptr))));
        unsigned char* at = der.data();
        if (!der.empty()) i2d_X509(certificate, &at);
        return der;
    };
    const std::vector<unsigned char> der = derOf(leaf);
    const std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)> context(
        CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size())),
        &CertFreeCertificateContext);
    if (!context) return "Windows cannot read the certificate";
    const HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    for (int i = 0; store != nullptr && i < sk_X509_num(others); ++i) {
        const std::vector<unsigned char> extra = derOf(sk_X509_value(others, i));
        CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, extra.data(),
                                         static_cast<DWORD>(extra.size()),
                                         CERT_STORE_ADD_USE_EXISTING, nullptr);
    }
    char usage[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[] = {usage};
    CERT_CHAIN_PARA para = {};
    para.cbSize = sizeof(para);
    para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    para.RequestedUsage.Usage.cUsageIdentifier = 1;
    para.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
    PCCERT_CHAIN_CONTEXT chain = nullptr;
    DWORD error = 0;
    if (CertGetCertificateChain(nullptr, context.get(), nullptr, store, &para, 0, nullptr,
                                &chain)) {
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_para = {};
        ssl_para.cbSize = sizeof(ssl_para);
        ssl_para.dwAuthType = AUTHTYPE_SERVER;
        ssl_para.fdwChecks = 0x00001000;  // SECURITY_FLAG_IGNORE_CERT_CN_INVALID：名字另外查
        CERT_CHAIN_POLICY_PARA policy = {};
        policy.cbSize = sizeof(policy);
        policy.pvExtraPolicyPara = &ssl_para;
        CERT_CHAIN_POLICY_STATUS status = {};
        status.cbSize = sizeof(status);
        error = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &status)
                    ? status.dwError
                    : GetLastError();
        // 接不到信任的根的，不管上面怎么说都不算通过。
        const DWORD broken = CERT_TRUST_IS_PARTIAL_CHAIN | CERT_TRUST_IS_UNTRUSTED_ROOT |
                             CERT_TRUST_IS_NOT_SIGNATURE_VALID;
        if (error == 0 && (chain->TrustStatus.dwErrorStatus & broken) != 0)
            error = static_cast<DWORD>(CERT_E_CHAINING);
        CertFreeCertificateChain(chain);
    } else {
        error = GetLastError();
    }
    if (store != nullptr) CertCloseStore(store, 0);
    if (error == 0) return "";
    // 常见的写成和别的系统上一样的话。
    if (error == static_cast<DWORD>(CERT_E_EXPIRED)) return "certificate has expired";
    if (error == static_cast<DWORD>(CERT_E_UNTRUSTEDROOT) ||
        error == static_cast<DWORD>(CERT_E_CHAINING)) {
        return X509_self_signed(leaf, 0) == 1 ? "self-signed certificate"
                                              : "unable to get local issuer certificate";
    }
    char text[64];
    std::snprintf(text, sizeof(text), "Windows does not trust it (error 0x%08lX)",
                  static_cast<unsigned long>(error));
    return text;
}

#else

// 系统里信任的机构都在一个文件里，各家的位置不一样。带的 OpenSSL 是编好的，默认路径不在这台电脑上。
std::string systemProblem(X509* leaf, STACK_OF(X509) * others) {
    std::vector<std::string> paths = {
        "/etc/ssl/certs/ca-certificates.crt",  // Debian、Ubuntu
        "/etc/pki/tls/certs/ca-bundle.crt",    // Red Hat
        "/etc/ssl/ca-bundle.pem",              // SUSE
        "/etc/ssl/cert.pem",                   // macOS
    };
    if (const char* chosen = std::getenv("SSL_CERT_FILE")) paths = {chosen};
    std::vector<X509Ptr> trusted;
    for (std::size_t i = 0; i < paths.size() && trusted.empty(); ++i) {
        std::ifstream in(paths[i], std::ios::binary);
        trusted = readCertificates(std::string(std::istreambuf_iterator<char>(in), {}));
    }
    return chainProblem(leaf, others, makeStore(trusted).get());
}

#endif

bool nameMatches(X509* leaf, const std::string& host) {
    return X509_check_ip_asc(leaf, host.c_str(), 0) == 1 ||
           X509_check_host(leaf, host.data(), host.size(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS,
                           nullptr) == 1;
}

// 对方的证书行不行。返回通不过的原因，通过时为空。
std::string certificateProblem(SSL* ssl, const std::string& host, const std::string& certificate) {
    X509* leaf = SSL_get0_peer_certificate(ssl);
    if (leaf == nullptr) return "no certificate";
    STACK_OF(X509)* others = SSL_get_peer_cert_chain(ssl);
    std::string problem;
    if (certificate.empty()) {
        problem = systemProblem(leaf, others);
    } else {
        const std::vector<X509Ptr> trusted = readCertificates(certificate);
        for (const auto& known : trusted) {
            // 就是管理员认过的那一张：名字、日期不再管，不会因为到期突然停发。
            if (X509_cmp(known.get(), leaf) == 0) return "";
        }
        problem = chainProblem(leaf, others, makeStore(trusted).get());
        if (!problem.empty())
            problem = "not the one in the settings, nor issued by it (" + problem + ")";
    }
    if (problem.empty() && !nameMatches(leaf, host)) problem = "it is not for the host " + host;
    ERR_clear_error();
    return problem;
}

}  // namespace

std::unique_ptr<httplib::ClientImpl> makeTlsClient(const std::string& host, int port,
                                                   const std::string& certificate,
                                                   std::shared_ptr<std::string> problem) {
    initTls();
    auto client = std::make_unique<httplib::SSLClient>(host, port);
    client->enable_system_ca(false);  // 检查都在下面做，不用它再读一遍
    client->set_session_verifier([host, certificate, problem](httplib::tls::session_t session) {
        *problem = certificateProblem(static_cast<SSL*>(session), host, certificate);
        return problem->empty() ? httplib::SSLVerifierResponse::CertificateAccepted
                                : httplib::SSLVerifierResponse::CertificateRejected;
    });
    return client;
}

Status readServerCertificate(const std::string& host, int port, std::chrono::milliseconds timeout,
                             ServerCertificate* out) {
    initTls();
    httplib::SSLClient client(host, port);
    client.enable_system_ca(false);
    client.set_connection_timeout(timeout);
    ServerCertificate found;
    bool read = false;
    client.set_session_verifier([&](httplib::tls::session_t session) {
        SSL* ssl = static_cast<SSL*>(session);
        read = describeCertificate(pemFromX509(SSL_get0_peer_certificate(ssl)), &found.info).ok();
        found.problem = certificateProblem(ssl, host, "");
        return httplib::SSLVerifierResponse::CertificateRejected;  // 看过就断开，请求不发出去
    });
    const httplib::Result result = client.Get("/");
    if (!read) return Status(StatusCode::kUnavailable, httplib::to_string(result.error()));
    *out = std::move(found);
    return Status::Ok();
}

#else

std::unique_ptr<httplib::ClientImpl> makeTlsClient(const std::string&, int, const std::string&,
                                                   std::shared_ptr<std::string>) {
    return nullptr;
}

Status readServerCertificate(const std::string&, int, std::chrono::milliseconds,
                             ServerCertificate*) {
    return Status(StatusCode::kUnavailable, "this build has no encryption");
}

#endif

}  // namespace station
}  // namespace oi
