// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 网页和接口的加密（docs/api/service-api.md 3.29、3.10）的测试：
// 1. 纯函数：设置的读写、证书里能写的名字、转到加密端口的地址、加密连接上的 Origin 头；
// 2. 证书：生成的内容，导入 PEM（带中间证书、带密码、ECDSA）和 .pfx，每种不行的原因；
// 3. 加密的端口：默认不开，开、关、换端口、换证书都不影响 http://，重启以后还在，端口被占用时再试，
//    TLS 1.2 以下连不上；
// 4. 别的电脑只能用加密连接时：网页转走，接口和 WebSocket 拒绝，本机照常；设置文件坏了按这样处理；
// 5. 私钥不出现在接口、日志里，文件只有管理员能读；权限、审计日志、config_changed。
// 不带 OpenSSL 编译时只查第 1 项，和接口写明这个版本不带加密。
#include "private_file.h"
#include "run_test_support.h"

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
#include <openssl/ssl.h>

#include "openssl_handles.h"
#include "tls_test_support.h"
#endif

#include "base64.h"
#include "http_rules.h"
#include "secure_web.h"
#include "station_server.h"
#include "tls_certificate.h"

namespace station_test {
namespace {

using oi::StatusCode;
using oi::station::StationServer;
using oi::station::StationServerOptions;

const char* const kJson = "application/json";

void testRules() {
    using oi::station::httpsUrl;
    CHECK(httpsUrl("192.168.1.20:8640", 8643, "/live?a=1") == "https://192.168.1.20:8643/live?a=1");
    CHECK(httpsUrl("AOI-01", 443, "/") == "https://aoi-01/");
    CHECK(httpsUrl("[fe80::1]:8640", 8643, "/x") == "https://[fe80::1]:8643/x");
    CHECK(httpsUrl("aoi", 8643, "http://evil.example/") == "https://aoi:8643/");
    CHECK(httpsUrl("aoi", 8643, "//evil.example/") == "https://aoi:8643//evil.example/");
    CHECK(httpsUrl("aoi", 8643, "") == "https://aoi:8643/");

    using oi::station::isAllowedOrigin;
    CHECK(isAllowedOrigin("https://aoi:8643", "aoi:8643", true, {}));
    CHECK(isAllowedOrigin("https://aoi", "aoi", true, {}));
    CHECK(isAllowedOrigin("https://aoi", "aoi:443", true, {}));
    CHECK(!isAllowedOrigin("http://aoi:8643", "aoi:8643", true, {}));
    CHECK(!isAllowedOrigin("https://aoi:8640", "aoi:8643", true, {}));
    CHECK(isAllowedOrigin("http://localhost:5173", "aoi:8643", true, {"http://localhost:5173"}));

    using oi::station::isCertificateName;
    for (const char* name : {"AOI-01", "aoi_01.factory.local", "192.168.1.20", "::1", "fe80::1",
                             "*.factory.local", "localhost"}) {
        CHECK(isCertificateName(name));
    }
    for (const char* name : {"", "工控机", "a b", "a,b", "a/b", "http://aoi", "aoi:8643", "[::1]",
                             "*", "a.*.b", "a\nb", ".", "a..b"}) {
        if (isCertificateName(name)) std::cerr << "  (" << name << ")\n";
        CHECK(!isCertificateName(name));
    }
    CHECK(!isCertificateName(std::string(254, 'a')));
}

void testConfig() {
    using oi::station::HttpsConfig;
    using oi::station::parseHttpsConfig;
    HttpsConfig config;
    CHECK(parseHttpsConfig(Json::parse(R"({"enabled":true,"port":443,"http":"redirect"})"), &config)
              .ok());
    CHECK(config.enabled && config.port == 443 && config.https_only);
    HttpsConfig back;
    CHECK(parseHttpsConfig(oi::station::httpsConfigJson(config), &back).ok());
    CHECK(back.enabled && back.port == 443 && back.https_only);
    for (const char* bad :
         {"[]", R"({"port":1,"http":"allow"})", R"({"enabled":1,"port":1,"http":"allow"})",
          R"({"enabled":true,"http":"allow"})", R"({"enabled":true,"port":0,"http":"allow"})",
          R"({"enabled":true,"port":65536,"http":"allow"})",
          R"({"enabled":true,"port":1.5,"http":"allow"})", R"({"enabled":true,"port":1})",
          R"({"enabled":true,"port":18446744073709551615,"http":"allow"})",
          R"({"enabled":true,"port":1,"http":"off"})"}) {
        const oi::Status st = parseHttpsConfig(Json::parse(bad), &config);
        if (st.code() != StatusCode::kInvalidArgument) std::cerr << "  (" << bad << ")\n";
        CHECK(st.code() == StatusCode::kInvalidArgument);
    }
    CHECK(config.port == 443);  // 出错时不变
}

// 有三个账号、有数据目录的服务。remote 为 true 时把所有请求当成别的电脑发来的。
struct Fixture {
    TempDir dir;
    std::atomic<bool> remote{false};
    std::unique_ptr<StationServer> server;
    std::string admin;

    Fixture() {
        writeStationFile(dir.path / "station.json", {station("S1", "a")});
        writeUsersFile(dir.path / "users.json");
        fs::create_directories(dir.path / "ui");
        writeFile(dir.path / "ui" / "index.html", "<!doctype html><title>OpenInspect</title>");
    }
    fs::path data() const { return dir.path / "data"; }
    void start() {
        fs::create_directories(data());
        StationServerOptions options;
        options.station_file = (dir.path / "station.json").u8string();
        options.users_file = (dir.path / "users.json").u8string();
        options.data_dir = data().u8string();
        options.ui_dir = (dir.path / "ui").u8string();
        options.is_local = [this](const std::string&) { return !remote; };
        server = std::make_unique<StationServer>(testRegistry(), options);
        CHECK(server->start("127.0.0.1", 0).ok());
        httplib::Client cli = http();
        remote = false;
        admin = loginToken(cli, "li");
        CHECK(!admin.empty());
    }
    httplib::Client http() const {
        httplib::Client cli("127.0.0.1", server->port());
        cli.set_read_timeout(std::chrono::seconds(20));
        return cli;
    }
    Json state() const {
        httplib::Client cli = http();
        return parseBody(cli.Get("/api/v1/https", bearer(admin)));
    }
};

#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT)

void testNotSupported() {
    CHECK(!oi::station::tlsSupported());
    Fixture f;
    f.start();
    httplib::Client cli = f.http();
    const Json state = f.state();
    CHECK(state["supported"] == false && state["enabled"] == false && state["running"] == false);
    CHECK(state["certificate"].is_null() && state["error"].is_null());
    checkError(cli.Put("/api/v1/https", bearer(f.admin),
                       R"({"enabled":true,"port":8643,"http":"allow"})", kJson),
               409, "FailedPrecondition", "not_supported", "PUT");
    checkError(cli.Post("/api/v1/https/certificate", bearer(f.admin), R"({"generate":{}})", kJson),
               409, "FailedPrecondition", "not_supported", "POST");
    CHECK(!fs::exists(f.data() / "https.json") && !fs::exists(f.data() / "https"));
    f.server->stop();

    // 原来带加密的版本换成不带的：不悄悄退回明文，本机照常。
    writeFile(f.data() / "https.json", R"({"format":"openinspect.https","version":1,)"
                                       R"("enabled":true,"port":8643,"http":"redirect"})");
    f.start();
    CHECK(f.state()["error"].is_string());
    f.remote = true;
    httplib::Client other = f.http();
    checkError(other.Get("/api/v1/info"), 403, "PermissionDenied", "https_required", "remote");
    f.server->stop();
}

#else

using oi::station::CertificateAndKey;
using oi::station::CertificateInfo;
using oi::station::CertificateRequest;
using Clock = std::chrono::system_clock;

// ---------------------------------------------------------------------------
// 证书
// ---------------------------------------------------------------------------

void testGenerate() {
    CertificateRequest request;
    request.common_name = "AOI-01";
    request.names = {"AOI-01", "192.168.1.20", "::1"};
    request.now = Clock::now();
    CertificateAndKey pem;
    CHECK(oi::station::generateCertificate(request, &pem).ok());
    CertificateInfo info;
    CHECK(oi::station::describeCertificate(pem.certificate, &info).ok());
    CHECK(info.subject == "CN=AOI-01, O=OpenInspect" && info.issuer == info.subject &&
          info.self_signed);
    CHECK(info.names == request.names);
    CHECK(info.uri.empty());
    CHECK(info.sha256.size() == 64 &&
          info.sha256.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(info.pem == pem.certificate);
    CHECK(info.not_before < request.now &&
          info.not_after > request.now + std::chrono::hours(87000));
    oi::station::LoadedCertificate loaded;
    CHECK(oi::station::loadCertificate(pem, &loaded));
    CHECK(loaded.key && EVP_PKEY_get_bits(loaded.key.get()) == 3072);
    // 两次生成的不一样。
    CertificateAndKey again;
    CHECK(oi::station::generateCertificate(request, &again).ok());
    CHECK(again.certificate != pem.certificate && again.private_key != pem.private_key);
    const Json j = oi::station::certificateJson(info);
    CHECK(j.dump().find("PRIVATE") == std::string::npos && !j.contains("source"));

    CHECK(oi::station::describeCertificate("nonsense", &info).code() ==
          StatusCode::kInvalidArgument);
    CHECK(oi::station::describeCertificate("", &info).code() == StatusCode::kInvalidArgument);
}

void testImport() {
    using oi::station::importPemCertificate;
    using oi::station::importPkcs12;
    const auto now = Clock::now();
    const Issued root = issue("测试根证书", rsaKey(), nullptr, true);
    const Issued middle = issue("middle", ecKey(), &root, true);
    const Issued leaf = issue("server", rsaKey(), &middle, false, 30, "serverAuth");
    const Issued ec = issue("ec server", ecKey(), nullptr, false);
    const Issued expired = issue("old", rsaKey(), nullptr, false, -1);
    const Issued client = issue("client", rsaKey(), nullptr, false, 30, "clientAuth");
    const Issued weak = issue("weak", rsaKey(1024), nullptr, false);
    const std::string leaf_pem = certificatePem(leaf.certificate.get());
    const std::string middle_pem = certificatePem(middle.certificate.get());

    CertificateAndKey out;
    std::string reason;
    // 带中间证书，私钥没有密码。
    CHECK(
        importPemCertificate(leaf_pem + middle_pem, keyPem(leaf.key.get()), "", now, &out, &reason)
            .ok());
    oi::station::LoadedCertificate loaded;
    CHECK(oi::station::loadCertificate(out, &loaded) && loaded.chain.size() == 1);
    CertificateInfo info;
    CHECK(oi::station::describeCertificate(out.certificate, &info).ok());
    CHECK(info.subject == "CN=server" && info.issuer == "CN=middle" && !info.self_signed);
    CHECK(info.names == (std::vector<std::string>{"localhost", "127.0.0.1"}));
    // 私钥有密码：存下来的没有密码。
    const std::string locked = keyPem(leaf.key.get(), "密码 1");
    CHECK(importPemCertificate(leaf_pem, locked, "密码 1", now, &out, &reason).ok());
    CHECK(out.private_key.find("ENCRYPTED") == std::string::npos &&
          oi::station::loadCertificate(out, &loaded));
    CHECK(importPemCertificate(certificatePem(ec.certificate.get()), keyPem(ec.key.get()), "", now,
                               &out, &reason)
              .ok());
    // .pfx，带中间证书；密码为空的也有。
    CHECK(
        importPkcs12(pkcs12(leaf, middle.certificate.get(), "secret"), "secret", now, &out, &reason)
            .ok());
    CHECK(oi::station::loadCertificate(out, &loaded) && loaded.chain.size() == 1);
    CHECK(importPkcs12(pkcs12(ec, nullptr, ""), "", now, &out, &reason).ok());
    const std::string before = out.certificate;

    const auto refused = [&](const oi::Status& st, const std::string& want, const char* what) {
        if (st.ok() || reason != want)
            std::cerr << "  (" << what << ": " << st.message() << ", " << reason << ")\n";
        CHECK(st.code() == StatusCode::kInvalidArgument && reason == want);
        CHECK(out.certificate == before);
        reason.clear();
    };
    const std::string leaf_key = keyPem(leaf.key.get());
    refused(importPemCertificate("x", leaf_key, "", now, &out, &reason), "bad_certificate",
            "no certificate");
    refused(importPemCertificate(leaf_pem, "x", "", now, &out, &reason), "bad_certificate",
            "no key");
    refused(importPemCertificate(leaf_pem, locked, "", now, &out, &reason), "bad_password",
            "password needed");
    refused(importPemCertificate(leaf_pem, locked, "wrong", now, &out, &reason), "bad_password",
            "wrong password");
    refused(importPemCertificate(leaf_pem, keyPem(ec.key.get()), "", now, &out, &reason),
            "key_mismatch", "another key");
    refused(importPemCertificate(certificatePem(expired.certificate.get()),
                                 keyPem(expired.key.get()), "", now, &out, &reason),
            "certificate_expired", "expired");
    refused(importPemCertificate(leaf_pem, leaf_key, "", now - std::chrono::hours(24 * 60), &out,
                                 &reason),
            "certificate_expired", "not valid yet");
    refused(importPemCertificate(certificatePem(client.certificate.get()), keyPem(client.key.get()),
                                 "", now, &out, &reason),
            "bad_certificate", "for clients only");
    refused(importPemCertificate(certificatePem(weak.certificate.get()), keyPem(weak.key.get()), "",
                                 now, &out, &reason),
            "bad_certificate", "1024 bits");
    refused(importPkcs12("x", "", now, &out, &reason), "bad_certificate", "not a .pfx");
    refused(importPkcs12(pkcs12(leaf, nullptr, "secret"), "wrong", now, &out, &reason),
            "bad_password", ".pfx, wrong password");
    refused(importPkcs12(pkcs12(expired, nullptr, "s"), "s", now, &out, &reason),
            "certificate_expired", ".pfx, expired");
}

// ---------------------------------------------------------------------------
// 加密的端口
// ---------------------------------------------------------------------------

// 现在没人用的端口。
int freePort() {
    httplib::Server server;
    const int port = server.bind_to_any_port("127.0.0.1");
    server.stop();
    return port;
}

std::string settings(bool enabled, int port, const char* http = "allow") {
    Json j;
    j["enabled"] = enabled;
    j["port"] = port;
    j["http"] = http;
    return j.dump();
}

// 只信任 ca 这一张证书的客户端，照常核对名字。
std::unique_ptr<httplib::SSLClient> tls(int port, const std::string& ca) {
    auto cli = std::make_unique<httplib::SSLClient>("127.0.0.1", port);
    cli->load_ca_cert_store(ca.data(), ca.size());
    cli->enable_server_certificate_verification(true);
    cli->set_read_timeout(std::chrono::seconds(20));
    return cli;
}

// 用指定的协议版本握手，成不成。
bool handshake(int port, int version) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    // 老的协议在默认的安全等级里客户端自己就不肯用，测不出服务器收不收。
    SSL_CTX_set_cipher_list(ctx, "ALL:@SECLEVEL=0");
    SSL_CTX_set_min_proto_version(ctx, version);
    SSL_CTX_set_max_proto_version(ctx, version);
    BIO* bio = BIO_new_ssl_connect(ctx);
    BIO_set_conn_hostname(bio, ("127.0.0.1:" + std::to_string(port)).c_str());
    const bool ok = BIO_do_connect(bio) == 1 && BIO_do_handshake(bio) == 1;
    BIO_free_all(bio);
    SSL_CTX_free(ctx);
    ERR_clear_error();
    return ok;
}

void testSwitch() {
    Fixture f;
    f.start();
    httplib::Client cli = f.http();
    // 默认什么都没有，也不写文件。
    Json state = f.state();
    CHECK(state["supported"] == true && state["enabled"] == false && state["running"] == false);
    CHECK(state["port"] == 8643 && state["http"] == "allow" && state["listen"] == "127.0.0.1");
    CHECK(state["certificate"].is_null() && state["error"].is_null());
    CHECK(state["suggested_names"].is_array());
    CHECK(!fs::exists(f.data() / "https.json") && !fs::exists(f.data() / "https"));

    auto events = connectEvents(f.server->port());
    CHECK(events->connect());
    CHECK(events->send(R"({"type": "hello"})"));
    CHECK(nextMessageOfType(*events, "welcome").is_object());

    // 打开：自己生成证书，两个端口都能用。
    const int port = freePort();
    httplib::Result res = cli.Put("/api/v1/https", bearer(f.admin), settings(true, port), kJson);
    CHECK(res && res->status == 200);
    state = parseBody(res);
    CHECK(state["running"] == true && state["error"].is_null() && state["port"] == port);
    const Json certificate = state["certificate"];
    CHECK(certificate["source"] == "generated" && certificate["self_signed"] == true);
    const std::string ca = certificate["pem"].get<std::string>();
    auto secure = tls(port, ca);
    res = secure->Get("/api/v1/info");
    CHECK(res && res->status == 200);
    res = secure->Get("/");
    CHECK(res && res->status == 200 && res->body.find("OpenInspect") != std::string::npos);
    CHECK(res && res->get_header_value("Content-Type").find("text/html") == 0);
    CHECK(cli.Get("/api/v1/info")->status == 200);
    // 令牌两边通用，上传、正文上限、Host 检查也一样。
    CHECK(secure->Get("/api/v1/https", bearer(f.admin))->status == 200);
    checkError(secure->Get("/api/v1/nothing"), 404, "NotFound", "", "unknown over https");
    checkError(secure->Get("/api/v1/info", httplib::Headers{{"Host", "evil.example"}}), 403,
               "PermissionDenied", "host_not_allowed", "host over https");
    // 不信任这张证书的客户端连不上。
    httplib::SSLClient distrust("127.0.0.1", port);
    CHECK(!distrust.Get("/api/v1/info"));

    Json changed = nextMessageOfType(*events, "config_changed");
    CHECK(changed["what"] == "https" && changed["revision"].is_null() && changed["by"] == "li");
    CHECK(changed["stations"] == Json::array());

    // 加密的 WebSocket。
    httplib::ws::WebSocketClient wss("wss://127.0.0.1:" + std::to_string(port) + "/api/v1/events",
                                     {{"Origin", "https://127.0.0.1:" + std::to_string(port)}});
    wss.load_ca_cert_store(ca.data(), ca.size());
    wss.set_read_timeout(std::chrono::milliseconds(100));
    CHECK(wss.connect());
    CHECK(wss.send(R"({"type": "hello"})"));
    CHECK(nextMessageOfType(wss, "welcome").is_object());
    httplib::ws::WebSocketClient cross("wss://127.0.0.1:" + std::to_string(port) + "/api/v1/events",
                                       {{"Origin", "http://127.0.0.1:" + std::to_string(port)}});
    cross.load_ca_cert_store(ca.data(), ca.size());
    CHECK(cross.connect().status() == 403);

    // TLS 1.2 和 1.3，更老的不行。
    CHECK(handshake(port, TLS1_2_VERSION) && handshake(port, TLS1_3_VERSION));
    CHECK(!handshake(port, TLS1_1_VERSION) && !handshake(port, TLS1_VERSION));

    // 换证书：连着的不断，新的连接用新的。
    res = cli.Post("/api/v1/https/certificate", bearer(f.admin),
                   R"({"generate":{"names":["AOI-02","aoi-02","10.0.0.2"]}})", kJson);
    CHECK(res && res->status == 200);
    const Json renewed = parseBody(res)["certificate"];
    CHECK(renewed["names"] ==
          Json::parse(R"(["AOI-02","10.0.0.2","localhost","127.0.0.1","::1"])"));
    CHECK(renewed["sha256"] != certificate["sha256"]);
    CHECK(wss.is_open());
    CHECK(nextMessageOfType(wss, "config_changed")["what"] == "https");
    CHECK(!tls(port, ca)->Get("/api/v1/info"));
    const std::string renewed_ca = renewed["pem"].get<std::string>();
    CHECK(tls(port, renewed_ca)->Get("/api/v1/info"));

    // 从加密的端口上换端口：这个请求照样有应答，旧端口随后断开。
    const int other = freePort();
    secure = tls(port, renewed_ca);
    secure->set_keep_alive(true);
    res = secure->Put("/api/v1/https", bearer(f.admin), settings(true, other), kJson);
    CHECK(res && res->status == 200 && parseBody(res)["port"] == other);
    CHECK(tls(other, renewed_ca)->Get("/api/v1/info"));
    CHECK(waitUntil([&] { return !tls(port, renewed_ca)->Get("/api/v1/info"); }));
    std::string message;
    while (wss.is_open() &&
           readUntil(wss, &message, std::chrono::steady_clock::now() + std::chrono::seconds(10)) !=
               httplib::ws::Fail) {
    }
    CHECK(!wss.is_open() && wss.close_status() == httplib::ws::CloseStatus::GoingAway);

    // 重启：设置和证书都还在。
    f.server->stop();
    CHECK(!tls(other, renewed_ca)->Get("/api/v1/info"));
    f.start();
    state = f.state();
    CHECK(state["running"] == true && state["port"] == other);
    CHECK(state["certificate"]["sha256"] == renewed["sha256"] &&
          state["certificate"]["source"] == "generated");
    CHECK(tls(other, renewed_ca)->Get("/api/v1/info"));

    // 从加密的端口上关掉自己。
    res = tls(other, renewed_ca)
              ->Put("/api/v1/https", bearer(f.admin), settings(false, other), kJson);
    CHECK(res && res->status == 200 && parseBody(res)["running"] == false);
    CHECK(waitUntil([&] { return !tls(other, renewed_ca)->Get("/api/v1/info"); }));
    CHECK(f.http().Get("/api/v1/info")->status == 200);
    // 再打开：还是原来的证书。
    httplib::Client again = f.http();
    res = again.Put("/api/v1/https", bearer(f.admin), settings(true, other), kJson);
    CHECK(res && parseBody(res)["running"] == true &&
          parseBody(res)["certificate"]["sha256"] == renewed["sha256"]);
    f.server->stop();
}

void testCertificateRequests() {
    Fixture f;
    f.start();
    httplib::Client cli = f.http();
    const Issued root = issue("root", rsaKey(), nullptr, true);
    const Issued middle = issue("middle", rsaKey(), &root, true);
    const Issued leaf = issue("server", rsaKey(), &middle, false);
    const auto post = [&](const Json& body) {
        return cli.Post("/api/v1/https/certificate", bearer(f.admin), body.dump(), kJson);
    };
    const std::string leaf_pem = certificatePem(leaf.certificate.get());
    const std::string pfx = pkcs12(leaf, middle.certificate.get(), "secret");
    std::string base64 =
        oi::station::encodeBase64(reinterpret_cast<const std::uint8_t*>(pfx.data()), pfx.size(),
                                  oi::station::Base64Alphabet::kStandard);
    while (base64.size() % 4 != 0) base64 += '=';  // 浏览器补齐
    Json import;
    import["import"]["pkcs12"] = base64;
    import["import"]["password"] = "secret";
    httplib::Result res = post(import);
    CHECK(res && res->status == 200);
    CHECK(parseBody(res)["certificate"]["source"] == "imported");
    CHECK(parseBody(res)["enabled"] == false && parseBody(res)["running"] == false);

    // 握手时带上中间证书：客户端只有根证书也认。
    const int port = freePort();
    CHECK(cli.Put("/api/v1/https", bearer(f.admin), settings(true, port), kJson)->status == 200);
    CHECK(tls(port, certificatePem(root.certificate.get()))->Get("/api/v1/info"));

    // 换成不带中间证书的：原来的中间证书不再给出来。
    Json pem;
    pem["import"]["certificate"] = leaf_pem;
    pem["import"]["private_key"] = keyPem(leaf.key.get(), "pw");
    pem["import"]["password"] = "pw";
    CHECK(post(pem)->status == 200);
    CHECK(!tls(port, certificatePem(root.certificate.get()))->Get("/api/v1/info"));

    // 不行的不改原来的。
    const Json before = f.state()["certificate"];
    pem["import"]["password"] = "wrong";
    checkError(post(pem), 400, "InvalidArgument", "bad_password", "wrong password");
    import["import"]["pkcs12"] = "****";
    checkError(post(import), 400, "InvalidArgument", "bad_certificate", "not Base64");
    for (const char* names : {"[]", "[\"a b\"]", "[1]", "\"a\"", "null"}) {
        Json body;
        body["generate"]["names"] = Json::parse(names);
        checkError(post(body), 400, "InvalidArgument", "bad_names", names);
    }
    Json many;
    many["generate"]["names"] = std::vector<std::string>(51, "a");
    checkError(post(many), 400, "InvalidArgument", "bad_names", "51 names");
    for (const char* body : {"{}", "[]", "1", R"({"generate":{},"import":{}})", R"({"generate":1})",
                             R"({"import":[]})", R"({"import":{"certificate":1}})"}) {
        checkError(post(Json::parse(body)), 400, "InvalidArgument", "", body);
    }
    CHECK(f.state()["certificate"] == before);

    // 默认的名字。
    res = post(Json::parse(R"({"generate":{}})"));
    CHECK(res && res->status == 200 && parseBody(res)["certificate"]["source"] == "generated");

    // 设置不对。
    for (const std::string& body : {settings(true, 0), settings(true, f.server->port()),
                                    std::string(R"({"enabled":true})")}) {
        checkError(cli.Put("/api/v1/https", bearer(f.admin), body, kJson), 400, "InvalidArgument",
                   "", body);
    }
    // 只有管理员能改，登录了才能看。
    f.remote = true;
    const std::string engineer = loginToken(cli, "zhang");
    const std::string viewer = loginToken(cli, "wang");
    CHECK(cli.Get("/api/v1/https", bearer(viewer))->status == 200);
    checkError(cli.Get("/api/v1/https"), 401, "Unauthenticated", "login_required", "no token");
    checkError(cli.Put("/api/v1/https", bearer(engineer), settings(false, port), kJson), 403,
               "PermissionDenied", "", "engineer");
    checkError(cli.Post("/api/v1/https/certificate", bearer(engineer), "{\"generate\":{}}", kJson),
               403, "PermissionDenied", "", "engineer");
    f.server->stop();

    // 私钥、密码不在审计日志里，文件只有管理员能读。
    const std::string audit = fileText(f.data() / "audit.jsonl");
    CHECK(audit.find("PRIVATE") == std::string::npos && audit.find("secret") == std::string::npos);
    CHECK(isPrivate(f.data() / "https" / "server.pem") && isPrivate(f.data() / "https.json"));
    int replaced = 0;
    int certificates = 0;
    for (const Json& entry : readAuditFile(f.data() / "audit.jsonl")) {
        if (entry["action"] == "https.replace" && entry["result"] == "ok") {
            ++replaced;
            CHECK(entry["user"] == "li" && entry["detail"]["enabled"] == true &&
                  entry["detail"]["port"] == port && entry["detail"]["http"] == "allow");
        }
        if (entry["action"] == "https.certificate" && entry["result"] == "ok") {
            ++certificates;
            CHECK(entry["target"].get<std::string>().size() == 64);
            CHECK(entry["detail"]["names"].is_array() && entry["detail"]["source"].is_string());
        }
    }
    CHECK(replaced == 1 && certificates == 3);
}

void testHttpsOnly() {
    Fixture f;
    f.start();
    const int port = freePort();
    httplib::Client cli = f.http();
    httplib::Result res =
        cli.Put("/api/v1/https", bearer(f.admin), settings(true, port, "redirect"), kJson);
    CHECK(res && res->status == 200);
    const std::string ca = parseBody(res)["certificate"]["pem"].get<std::string>();
    // 本机的 http:// 照常。
    CHECK(cli.Get("/")->status == 200 && cli.Get("/api/v1/info")->status == 200);

    f.remote = true;
    const std::string base = "https://127.0.0.1:" + std::to_string(port);
    const auto checkRemote = [&] {
        httplib::Client other = f.http();
        httplib::Result page = other.Get("/flow?station=S1&x=1");
        CHECK(page && page->status == 307 &&
              page->get_header_value("Location") == base + "/flow?station=S1&x=1");
        CHECK(page && page->get_header_value("Cache-Control") == "no-store");
        checkError(other.Get("/api/v1/info"), 403, "PermissionDenied", "https_required", "GET");
        checkError(other.Get("/api/v1/https", bearer(f.admin)), 403, "PermissionDenied",
                   "https_required", "GET with a token");
        checkError(other.Post("/api/v1/auth/login", "{}", kJson), 403, "PermissionDenied",
                   "https_required", "login");
        checkError(other.Post("/", "{}", kJson), 403, "PermissionDenied", "https_required",
                   "POST /");
        auto ws = connectEvents(f.server->port());
        CHECK(ws->connect().status() == 403);
    };
    checkRemote();
    auto secure = tls(port, ca);
    CHECK(secure->Get("/")->status == 200);
    CHECK(secure->Get("/api/v1/https", bearer(f.admin))->status == 200);

    // 重启以后一样。设置文件坏了，不退回明文；本机还能进来改好。
    f.server->stop();
    f.start();
    f.remote = true;
    checkRemote();
    f.server->stop();
    writeFile(f.data() / "https.json", "{broken");
    f.start();
    Json state = f.state();
    CHECK(state["running"] == false && state["error"].is_string());
    f.remote = true;
    checkError(f.http().Get("/api/v1/info"), 403, "PermissionDenied", "https_required", "broken");
    f.remote = false;
    httplib::Client local = f.http();
    res = local.Put("/api/v1/https", bearer(f.admin), settings(true, port), kJson);
    CHECK(res && res->status == 200 && parseBody(res)["running"] == true &&
          parseBody(res)["error"].is_null());
    f.remote = true;
    CHECK(f.http().Get("/api/v1/info")->status != 403);
    f.server->stop();

    // 证书文件坏了：写明原因，不自己换一张；导入或者重新生成就好。
    writeFile(f.data() / "https" / "server.pem", "garbage");
    f.start();
    state = f.state();
    CHECK(state["running"] == false && state["error"].is_string() &&
          state["certificate"].is_null());
    httplib::Client fix = f.http();
    res = fix.Post("/api/v1/https/certificate", bearer(f.admin), R"({"generate":{}})", kJson);
    CHECK(res && res->status == 200 && parseBody(res)["running"] == true);
    f.server->stop();
}

// 端口被占用时说明原因，空出来以后自己起来。
void testPortInUse() {
    TempDir dir;
    httplib::Server busy;
    // 和服务一样独占端口。cpp-httplib 默认的选项在 macOS、Linux 上允许两个程序同时监听。
    const auto exclusive = [](socket_t sock) {
#if defined(_WIN32)
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    };
    busy.set_socket_options(exclusive);
    const int port = busy.bind_to_any_port("127.0.0.1");

    oi::station::SecureWebOptions options;
    options.data_dir = dir.path.u8string();
    options.retry = std::chrono::milliseconds(50);
    options.configure = [exclusive](httplib::Server& server) {
        server.set_socket_options(exclusive);
        server.Get("/", [](const httplib::Request&, httplib::Response& res) {
            res.set_content("ok", "text/plain");
        });
    };
    oi::station::SecureWeb web(options);
    web.start("127.0.0.1", 1);
    CHECK(web.toJson()["running"] == false && web.toJson()["error"].is_null());
    oi::station::HttpsConfig config;
    config.enabled = true;
    config.port = port;
    CHECK(web.apply(config).ok());
    Json state = web.toJson();
    CHECK(state["enabled"] == true && state["running"] == false && state["error"].is_string());
    busy.stop();
    CHECK(waitUntil([&] { return web.toJson()["running"] == true; }));
    CHECK(web.toJson()["error"].is_null());
    const std::string ca = web.certificate()->pem;
    CHECK(tls(port, ca)->Get("/"));

    // 很多次开关，中间有请求：不卡住，不漏请求。
    std::atomic<bool> stop{false};
    std::atomic<int> served{0};
    std::thread client([&] {
        while (!stop) {
            if (tls(port, ca)->Get("/")) ++served;
        }
    });
    for (int i = 0; i < 20; ++i) {
        config.enabled = i % 2 != 0;
        CHECK(web.apply(config).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(waitUntil([&] { return web.toJson()["running"] == true; }));
    const int before = served;
    CHECK(waitUntil([&] { return served > before; }));
    stop = true;
    client.join();
    web.stop();
    web.stop();
    CHECK(!tls(port, ca)->Get("/"));
}

#endif

}  // namespace
}  // namespace station_test

int main() {
    using namespace station_test;
    RUN_TEST(testRules);
    RUN_TEST(testConfig);
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
    oi::station::initTls();
    RUN_TEST(testGenerate);
    RUN_TEST(testImport);
    RUN_TEST(testSwitch);
    RUN_TEST(testCertificateRequests);
    RUN_TEST(testHttpsOnly);
    RUN_TEST(testPortInUse);
#else
    RUN_TEST(testNotSupported);
#endif
    if (g_failures.load() == 0) std::cout << "all tests passed\n";
    return g_failures.load();
}
