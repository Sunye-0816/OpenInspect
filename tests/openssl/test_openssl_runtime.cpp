// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OI_WITH_OPENSSL=ON 时，cpp-httplib 和 open62541 都能用上 OpenSSL：用 open62541
// 的插件生成一张自签名证书， 拿它起一个 HTTPS 服务器和一个 OPC UA
// 服务器，在本机各连一次。编译宏、运行库不对，或者 open62541_openssl.c 里的行号
// 对不上时在这里失败。退出码 = 失败的检查数。
#include <httplib.h>
#include <open62541.h>
#include <openssl/crypto.h>

#include <iostream>
#include <string>
#include <thread>

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

constexpr const char* kUri = "urn:openinspect:runtime-test";

struct Certificate {
    UA_ByteString cert = UA_BYTESTRING_NULL;
    UA_ByteString key = UA_BYTESTRING_NULL;

    explicit Certificate(UA_CertificateFormat format) {
        const UA_String subject[] = {UA_STRING_STATIC("CN=OpenInspect runtime test")};
        const UA_String names[] = {UA_STRING_STATIC("IP:127.0.0.1"),
                                   UA_STRING_STATIC("DNS:localhost"),
                                   UA_STRING_STATIC("URI:urn:openinspect:runtime-test")};
        const UA_StatusCode code =
            UA_CreateCertificate(UA_Log_Stdout, subject, 1, names, 3, format, nullptr, &key, &cert);
        CHECK(code == UA_STATUSCODE_GOOD);
    }
    Certificate(const Certificate&) = delete;
    Certificate& operator=(const Certificate&) = delete;
    ~Certificate() {
        UA_ByteString_clear(&cert);
        UA_ByteString_clear(&key);
    }
    static std::string text(const UA_ByteString& s) {
        return std::string(reinterpret_cast<const char*>(s.data), s.length);
    }
};

void testVersion() {
    // 运行时加载的就是编译时的那一份，不是系统里别的版本。
    CHECK(OpenSSL_version_num() == OPENSSL_VERSION_NUMBER);
    std::cout << OpenSSL_version(OPENSSL_VERSION) << "\n";
}

void testHttps() {
    const Certificate pem(UA_CERTIFICATEFORMAT_PEM);
    const std::string cert = Certificate::text(pem.cert);
    const std::string key = Certificate::text(pem.key);
    httplib::SSLServer server(httplib::SSLServer::PemMemory{cert.data(), cert.size(), key.data(),
                                                            key.size(), nullptr, 0, nullptr});
    CHECK(server.is_valid());
    server.Get("/hello", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("ok", "text/plain");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    CHECK(port > 0);
    std::thread thread([&server] { server.listen_after_bind(); });
    server.wait_until_ready();

    httplib::SSLClient trusting("127.0.0.1", port);
    trusting.load_ca_cert_store(cert.data(), cert.size());
    const auto res = trusting.Get("/hello");
    CHECK(res && res->status == 200 && res->body == "ok");
    if (!res) std::cerr << "HTTPS: " << httplib::to_string(res.error()) << "\n";

    // 系统不信任这张证书，默认要连不上。
    httplib::SSLClient strict("127.0.0.1", port);
    CHECK(!strict.Get("/hello"));

    server.stop();
    thread.join();
}

void testOpcUa() {
    const Certificate der(UA_CERTIFICATEFORMAT_DER);
    UA_Server* server = UA_Server_new();
    UA_ServerConfig* config = UA_Server_getConfig(server);
    // 端口 0：由系统分配。
    CHECK(UA_ServerConfig_setDefaultWithSecurityPolicies(config, 0, &der.cert, &der.key, nullptr, 0,
                                                         nullptr, 0, nullptr,
                                                         0) == UA_STATUSCODE_GOOD);
    UA_String_clear(&config->applicationDescription.applicationUri);
    config->applicationDescription.applicationUri = UA_STRING_ALLOC(kUri);
    bool found = false;
    for (std::size_t i = 0; i < config->endpointsSize; ++i) {
        const UA_EndpointDescription& endpoint = config->endpoints[i];
        const UA_String policy =
            UA_STRING_STATIC("http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256");
        found = found || (endpoint.securityMode == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT &&
                          UA_String_equal(&endpoint.securityPolicyUri, &policy));
    }
    CHECK(found);
    CHECK(UA_Server_run_startup(server) == UA_STATUSCODE_GOOD);
    UA_Server_run_shutdown(server);
    UA_Server_delete(server);
}
}  // namespace

int main() {
    testVersion();
    testHttps();
    testOpcUa();
    if (g_failures == 0) std::cout << "openssl runtime: all checks passed\n";
    return g_failures;
}
