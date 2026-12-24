// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接的加密（docs/api/service-api.md 3.16，任务 039），只在带 OpenSSL 编译时有：
// 1. MES 的 https：填了证书时只认它或者它签发的，没填时按系统里信任的机构；证书不对时什么都不发，
//    换对了接着发，一件不丢；看对方证书的接口；
// 2. OPC UA：三种设置各能怎么连，没信任过的客户端连不上，信任、不再信任马上生效，密码不走明文，
//    改设备名、重新生成时换证书，重启以后信任名单还在。
// 用 ThreadSanitizer 跑时报的都是 open62541 自己的，见 test_opcua.cpp。
#include <httplib.h>  // 要在 open62541.h 前面：它定义 NOMINMAX
#include <open62541.h>

#include <cstdlib>
#include <string>
#include <vector>

#include "fake_mes.h"
#include "mes_client.h"
#include "oi/net.h"
#include "opcua_security.h"
#include "private_file.h"
#include "run_test_support.h"
#include "station_server.h"
#include "tls_client.h"
#include "tls_test_support.h"

namespace station_test {
namespace {

using namespace oi::station;
using oi::StatusCode;
using std::chrono::milliseconds;

const char* const kJson = "application/json";
const char* const kConfigPath = "/api/v1/integration/config";

int freePort() {
    oi::TcpListener listener;
    CHECK(listener.listen("127.0.0.1", 0).ok());
    return listener.port();
}

// 开着的服务，用管理员的账号调接口。
struct Service {
    TempDir dir;
    std::unique_ptr<StationServer> server;
    std::unique_ptr<httplib::Client> http;
    httplib::Headers admin;

    Service() {
        writeUsersFile(dir.path / "users.json");
        writeStationFile(dir.path / "station.json", {station("top", "a")});
        start();
    }
    void start() {
        StationServerOptions o;
        o.station_file = (dir.path / "station.json").u8string();
        o.data_dir = dir.path.u8string();
        o.users_file = (dir.path / "users.json").u8string();
        server = std::make_unique<StationServer>(testRegistry(), o);
        CHECK(server->start("127.0.0.1", 0).ok());
        http = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        http->set_read_timeout(std::chrono::seconds(20));
        admin = bearer(loginToken(*http, "li"));
    }
    Json get(const std::string& path) { return parseBody(http->Get(path, admin)); }
    httplib::Result post(const std::string& path, const Json& body) {
        return http->Post(path, admin, body.dump(), kJson);
    }
    // 存设置，要成功。
    void save(const Json& content) {
        httplib::Headers headers = admin;
        const Json revision = get(kConfigPath)["revision"];
        if (revision.is_null())
            headers.emplace("If-None-Match", "*");
        else
            headers.emplace("If-Match", "\"" + revision.get<std::string>() + "\"");
        const auto res = http->Put(kConfigPath, headers, Json{{"content", content}}.dump(), kJson);
        CHECK(res && res->status == 200);
        if (res && res->status != 200) std::cerr << "  " << res->body << "\n";
    }
};

// ---------------------------------------------------------------------------
// MES
// ---------------------------------------------------------------------------

MesConfig mesConfig(int port, const std::string& certificate,
                    const std::string& host = "127.0.0.1") {
    MesConfig config;
    config.tls = true;
    config.host = host;
    config.port = port;
    config.target = "/api";
    config.certificate = certificate;
    return config;
}

void testMesConfig() {
    MesConfig mes;
    CHECK(parseMesUrl("https://mes.local/api?x=1", &mes).ok());
    CHECK(mes.tls && mes.port == 443 && mes.host == "mes.local" && mes.target == "/api?x=1");
    CHECK(mes.display_url == "https://mes.local/api");
    CHECK(parseMesUrl("https://[::1]:8443", &mes).ok() && mes.host == "::1" && mes.port == 8443);
    CHECK(parseMesUrl("http://mes.local", &mes).ok() && !mes.tls && mes.port == 80);
    CHECK(!parseMesUrl("HTTPS//mes", &mes).ok());

    const std::string pem = certificatePem(issue("mes", ecKey(), nullptr, false).certificate.get());
    Json j = {{"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}};
    j["mes"] = {{"url", "https://mes"}, {"certificate", pem}};
    IntegrationConfig a;
    IntegrationConfig b;
    CHECK(parseIntegrationConfig(j.dump(), &a).ok() && a.mes->certificate == pem);
    j["mes"]["certificate"] = nullptr;
    CHECK(parseIntegrationConfig(j.dump(), &b).ok() && b.mes->certificate.empty());
    CHECK(a.mes != b.mes);
    // http 时不看证书，换了也不算改了设置。
    j["mes"]["url"] = "http://mes";
    CHECK(parseIntegrationConfig(j.dump(), &a).ok());
    j["mes"]["certificate"] = pem;
    CHECK(parseIntegrationConfig(j.dump(), &b).ok() && a.mes == b.mes);
}

void testMesClient() {
    const Issued root = issue("root", rsaKey(), nullptr, true);
    const Issued middle = issue("middle", ecKey(), &root, true);
    const Issued leaf = issue("mes", rsaKey(), &middle, false);  // localhost、127.0.0.1
    const Issued other = issue("other", ecKey(), nullptr, true);
    const Issued self = issue("self", ecKey(), nullptr, false);
    const Issued expired = issue("expired", ecKey(), nullptr, false, -1);
    const auto pem = [](const Issued& i) { return certificatePem(i.certificate.get()); };

    const auto send = [](const MesConfig& config, std::string* problem) {
        problem->clear();
        return MesClient(config).post(mesTestMessage("AOI-01", "now"), problem);
    };
    const auto accepted = [&](const MesConfig& config) {
        std::string problem;
        const bool ok = send(config, &problem) == MesClient::Reply::kAccepted;
        if (!ok) std::cerr << "  (" << problem << ")\n";
        return ok;
    };
    const auto refused = [&](const MesConfig& config, const std::string& why) {
        std::string problem;
        const bool ok = send(config, &problem) == MesClient::Reply::kFailed &&
                        problem.find("is not trusted") != std::string::npos &&
                        problem.find(why) != std::string::npos;
        if (!ok) std::cerr << "  (" << problem << ")\n";
        return ok;
    };
    {
        FakeMes mes(0, tlsServer(leaf, middle.certificate.get()));
        CHECK(accepted(mesConfig(mes.port(), pem(root))));
        CHECK(accepted(mesConfig(mes.port(), pem(middle))));  // 中间机构的也行
        CHECK(accepted(mesConfig(mes.port(), pem(leaf))));
        CHECK(accepted(mesConfig(mes.port(), pem(other) + pem(root))));  // 几张里有一张对
        CHECK(accepted(mesConfig(mes.port(), pem(root), "localhost")));
        CHECK(mes.count() == 5);
        CHECK(refused(mesConfig(mes.port(), pem(other)), "not the one in the settings"));
        CHECK(refused(mesConfig(mes.port(), ""), "issuer certificate"));  // 系统里没有这家机构
        CHECK(mes.count() == 5);  // 证书不对时什么都没发
    }
    {
        // 同名、同一家机构签的，但是不是给这台主机的。
        Issued elsewhere = issue("elsewhere", ecKey(), &root, false, 30, nullptr, "DNS:mes.local");
        FakeMes mes(0, tlsServer(elsewhere));
        CHECK(refused(mesConfig(mes.port(), pem(root)), "not for the host 127.0.0.1"));
        CHECK(accepted(mesConfig(mes.port(), pem(elsewhere))));  // 就是认过的这一张，不看名字
        CHECK(mes.count() == 1);
    }
    {
        FakeMes mes(0, tlsServer(expired));
        CHECK(refused(mesConfig(mes.port(), pem(self)), "not the one in the settings"));
        CHECK(accepted(mesConfig(mes.port(), pem(expired))));
    }
#if !defined(_WIN32)
    // 系统里信任的机构。Windows 上要改电脑的证书库，不测。
    TempDir dir;
    writeFile(dir.path / "ca.pem", pem(other) + pem(root));
    setenv("SSL_CERT_FILE", (dir.path / "ca.pem").c_str(), 1);
    {
        FakeMes mes(0, tlsServer(leaf, middle.certificate.get()));
        CHECK(accepted(mesConfig(mes.port(), "")));
        ServerCertificate found;
        CHECK(readServerCertificate("127.0.0.1", mes.port(), milliseconds(3000), &found).ok());
        CHECK(found.problem.empty() && found.info.subject == "CN=mes");
        FakeMes wrong(0, tlsServer(self));
        CHECK(refused(mesConfig(wrong.port(), ""), "self-signed certificate"));
    }
    unsetenv("SSL_CERT_FILE");
#endif
    {
        // 对面不是 TLS。
        FakeMes plain;
        std::string problem;
        MesConfig config = mesConfig(plain.port(), pem(self));
        config.timeout = milliseconds(500);  // 对面在等一行 HTTP，不会先断开
        CHECK(send(config, &problem) == MesClient::Reply::kFailed);
        CHECK(problem.find("no reply") == 0);
        CHECK(plain.count() == 0);
    }
}

void testMesApi() {
    Service s;
    const Issued self = issue("mes", rsaKey(), nullptr, false);
    const Issued next = issue("mes", rsaKey(), nullptr, false);
    const std::string pem = certificatePem(self.certificate.get());
    auto mes = std::make_unique<FakeMes>(0, tlsServer(self));
    const int port = mes->port();
    const std::string url = "https://127.0.0.1:" + std::to_string(port) + "/api";

    // 看对方的证书：只握手，不发数据。
    auto res = s.post("/api/v1/integration/mes/certificate", {{"url", url}});
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j["trusted_by_system"] == false && j["problem"] == "self-signed certificate");
    CHECK(j["certificate"]["pem"] == pem && j["certificate"]["subject"] == "CN=mes");
    CHECK(mes->count() == 0);
    for (const Json& body : {Json(1), Json::object(), Json{{"url", 1}}, Json{{"url", "http://mes"}},
                             Json{{"url", "https://a b"}}}) {
        checkError(s.post("/api/v1/integration/mes/certificate", body), 400, "InvalidArgument", "",
                   body.dump());
    }
    const std::string closed = "https://127.0.0.1:" + std::to_string(freePort());
    checkError(s.post("/api/v1/integration/mes/certificate", {{"url", closed}}), 503, "Unavailable",
               "mes_unreachable", "nobody listens");
    {
        FakeMes plain;
        const std::string http = "https://127.0.0.1:" + std::to_string(plain.port());
        checkError(s.post("/api/v1/integration/mes/certificate", {{"url", http}}), 503,
                   "Unavailable", "mes_unreachable", "not TLS");
    }

    // 测试消息：没填证书时写明原因，填了就行。
    Json config = {{"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}};
    config["mes"] = {{"url", url}, {"headers", {{"X-Key", "h-secret"}}}};
    res = s.post("/api/v1/integration/mes/test", {{"content", config}});
    j = parseBody(res);
    CHECK(j["outcome"] == "failed" && mes->count() == 0);
    CHECK(j["message"].is_string() &&
          j["message"].get<std::string>().find("self-signed certificate") != std::string::npos);
    config["mes"]["certificate"] = pem;
    j = parseBody(s.post("/api/v1/integration/mes/test", {{"content", config}}));
    CHECK(j["outcome"] == "accepted" && mes->count() == 1);

    // 真的结果。MES 换了证书：停下等，换对了从停的地方接着发。
    s.save(config);
    CHECK(s.get(kConfigPath)["content"]["mes"]["certificate"] == pem);
    CHECK(s.http->Post("/api/v1/run/start", s.admin)->status == 200);
    const auto state = [&] { return s.get("/api/v1/integration")["mes"]; };
    CHECK(waitUntil([&] { return state()["sent"] > 10; }));
    CHECK(state()["url"] == url);
    mes.reset();
    mes = std::make_unique<FakeMes>(port, tlsServer(next));
    CHECK(waitUntil([&] {
        const Json now = state();
        return now["state"] == "retrying" && now["last_error"].is_object() &&
               now["last_error"]["message"].get<std::string>().find("not trusted") !=
                   std::string::npos;
    }));
    CHECK(mes->count() == 0);
    CHECK(s.http->Post("/api/v1/run/stop", s.admin)->status == 200);
    config["mes"]["certificate"] = certificatePem(next.certificate.get());
    s.save(config);
    CHECK(waitUntil([&] { return state()["state"] == "idle" && mes->count() > 0; }));
    const Ids ids = mes->ids();
    CHECK(ids == range(ids.front(), ids.back()));
}

// ---------------------------------------------------------------------------
// OPC UA
// ---------------------------------------------------------------------------

const char* const kPolicies[] = {"http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256",
                                 "http://opcfoundation.org/UA/SecurityPolicy#Aes128_Sha256_RsaOaep",
                                 "http://opcfoundation.org/UA/SecurityPolicy#Aes256_Sha256_RsaPss"};

CertificateAndKey clientCertificate(const std::string& name) {
    CertificateRequest request;
    request.common_name = name;
    request.uri = "urn:test:" + name;
    request.for_opcua = true;
    request.now = std::chrono::system_clock::now();
    CertificateAndKey pem;
    CHECK(generateCertificate(request, &pem).ok());
    return pem;
}

std::string sha256Of(const CertificateAndKey& pem) {
    CertificateInfo info;
    CHECK(describeCertificate(pem.certificate, &info).ok());
    return info.sha256;
}

UA_ByteString bytes(const std::string& s) {
    UA_ByteString out;
    out.length = s.size();
    out.data = reinterpret_cast<UA_Byte*>(const_cast<char*>(s.data()));
    return out;
}

// 连一次，读设备名。空的 policy 是不加密。
class Plc {
public:
    explicit Plc(const CertificateAndKey* certificate = nullptr, const char* policy = kPolicies[0],
                 UA_MessageSecurityMode mode = UA_MESSAGESECURITYMODE_SIGNANDENCRYPT) {
        client_ = UA_Client_new();
        UA_ClientConfig* config = UA_Client_getConfig(client_);
        config->logging->log = [](void*, UA_LogLevel, UA_LogCategory, const char*, va_list) {};
        config->timeout = 5000;
        if (certificate == nullptr) {
            // 不加密的客户端也会加密密码：库里没有证书时用不了那几种策略，所以只在下面有证书时能登录。
            return;
        }
        const std::string der = derFromPem(certificate->certificate);
        CHECK(UA_ClientConfig_setDefaultEncryption(config, bytes(der),
                                                   bytes(certificate->private_key), nullptr, 0,
                                                   nullptr, 0) == UA_STATUSCODE_GOOD);
        // 服务器的证书收什么都行，记下来看。
        UA_CertificateVerification_AcceptAll(&config->certificateVerification);
        config->securityMode = mode;
        UA_String_clear(&config->securityPolicyUri);
        if (policy != nullptr) config->securityPolicyUri = UA_STRING_ALLOC(policy);
        if (policy == nullptr) config->securityMode = UA_MESSAGESECURITYMODE_NONE;
        UA_String_clear(&config->clientDescription.applicationUri);
        CertificateInfo info;
        CHECK(describeCertificate(certificate->certificate, &info).ok());
        config->clientDescription.applicationUri = UA_STRING_ALLOC(info.uri.c_str());
    }
    ~Plc() { UA_Client_delete(client_); }
    Plc(const Plc&) = delete;
    Plc& operator=(const Plc&) = delete;

    // 不问有哪些连法，直接按不加密的来。
    void forceUnencrypted(int port) {
        UA_EndpointDescription& endpoint = UA_Client_getConfig(client_)->endpoint;
        endpoint.endpointUrl = UA_STRING_ALLOC(url(port).c_str());
        endpoint.securityMode = UA_MESSAGESECURITYMODE_NONE;
        endpoint.securityPolicyUri =
            UA_STRING_ALLOC("http://opcfoundation.org/UA/SecurityPolicy#None");
    }
    std::string connect(int port) {
        return UA_StatusCode_name(UA_Client_connect(client_, url(port).c_str()));
    }
    std::string login(int port, const std::string& user) {
        return UA_StatusCode_name(UA_Client_connectUsername(
            client_, url(port).c_str(), user.c_str(), (user + "-password").c_str()));
    }
    // 读得到服务器的状态就是还连着。
    bool alive() {
        UA_Variant value;
        UA_Variant_init(&value);
        const bool ok = UA_Client_readValueAttribute(
                            client_, UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_STATE),
                            &value) == UA_STATUSCODE_GOOD;
        UA_Variant_clear(&value);
        return ok;
    }
    UA_Client* raw() { return client_; }

private:
    static std::string url(int port) { return "opc.tcp://127.0.0.1:" + std::to_string(port); }
    UA_Client* client_ = nullptr;
};

struct Endpoint {
    std::string policy;  // # 后面那一段
    int mode = 0;
    std::string certificate_sha256;
};

// 不加密地问有哪些连法。
std::vector<Endpoint> endpoints(int port) {
    Plc plc;
    plc.forceUnencrypted(port);  // 不然库的客户端找不到它能用的连法就断开了
    std::vector<Endpoint> out;
    std::size_t size = 0;
    UA_EndpointDescription* list = nullptr;
    const std::string url = "opc.tcp://127.0.0.1:" + std::to_string(port);
    if (UA_Client_getEndpoints(plc.raw(), url.c_str(), &size, &list) != UA_STATUSCODE_GOOD)
        return out;
    for (std::size_t i = 0; i < size; ++i) {
        Endpoint e;
        const UA_String& uri = list[i].securityPolicyUri;
        e.policy.assign(reinterpret_cast<const char*>(uri.data), uri.length);
        e.policy = e.policy.substr(e.policy.find('#') + 1);
        e.mode = static_cast<int>(list[i].securityMode);
        const UA_ByteString& der = list[i].serverCertificate;
        CertificateInfo info;
        if (describeCertificate(pemFromDer(der.data, der.length), &info).ok())
            e.certificate_sha256 = info.sha256;
        out.push_back(std::move(e));
    }
    UA_Array_delete(list, size, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
    return out;
}

Json opcuaConfig(int port, const char* security, const char* device = "AOI 一号") {
    Json j = {{"format", "openinspect.integration"}, {"version", 1}, {"device", device}};
    j["opcua"] = {{"port", port}, {"security", security}};
    return j;
}

const char* const kClients = "/api/v1/integration/opcua/clients";
const char* const kCertificate = "/api/v1/integration/opcua/certificate";

void testOpcUa() {
    Service s;
    const int port = freePort();
    const CertificateAndKey plc = clientCertificate("plc");
    const CertificateAndKey scada = clientCertificate("scada");
    const auto state = [&] { return s.get("/api/v1/integration")["opcua"]; };
    const auto up = [&] { return waitUntil([&] { return !endpoints(port).empty(); }); };

    // 不加密（默认）：和以前一样，不生成证书。
    s.save(opcuaConfig(port, "none"));
    CHECK(up());
    CHECK(endpoints(port).size() == 1 && endpoints(port)[0].policy == "None");
    CHECK(state()["security"] == "none" && state()["rejected_clients"] == 0);
    CHECK(!fs::exists(s.dir.path / "opcua"));
    checkError(s.http->Get(kCertificate, s.admin), 404, "NotFound", "no_certificate", "none yet");
    checkError(s.post(kCertificate, nullptr), 404, "NotFound", "no_certificate", "none yet");
    CHECK(s.get(kClients) == Json::parse(R"({"trusted": [], "rejected": []})"));

    // 加密不加密都能连。
    s.save(opcuaConfig(port, "optional"));
    CHECK(waitUntil([&] { return endpoints(port).size() == 7; }));
    CHECK(state()["security"] == "optional" && state()["error"].is_null());
    const Json certificate = s.get(kCertificate);
    CHECK(certificate["application_uri"] == "urn:openinspect:AOI%20%E4%B8%80%E5%8F%B7");
    CHECK(certificate["self_signed"] == true && certificate["names"].is_array());
    CHECK(certificate.dump().find("PRIVATE") == std::string::npos);
    for (const Endpoint& e : endpoints(port)) {
        if (e.policy != "None") CHECK(e.certificate_sha256 == certificate["sha256"]);
    }
    CHECK(isPrivate(s.dir.path / "opcua" / "server.pem"));
    CHECK(Plc().connect(port) == "Good");
    // 没信任过的：连不上，记下来等管理员看。
    CHECK(Plc(&plc).connect(port) != "Good" && Plc(&scada).connect(port) != "Good");
    CHECK(Plc(&plc).connect(port) != "Good");
    CHECK(state()["rejected_clients"] == 2);
    Json clients = s.get(kClients);
    CHECK(clients["trusted"].empty() && clients["rejected"].size() == 2);
    CHECK(clients["rejected"][0]["certificate"]["sha256"] == sha256Of(plc));  // 最近来的在前面
    CHECK(clients["rejected"][0]["application_uri"] == "urn:test:plc");
    CHECK(clients["rejected"][0]["time"].is_string());

    // 信任一个，马上能连，正连着的不断。
    Plc open;
    CHECK(open.connect(port) == "Good");
    auto res = s.post(kClients, {{"sha256", sha256Of(plc)}});
    CHECK(res && res->status == 200 && parseBody(res)["application_uri"] == "urn:test:plc");
    for (const char* policy : kPolicies) {
        for (const auto mode : {UA_MESSAGESECURITYMODE_SIGN, UA_MESSAGESECURITYMODE_SIGNANDENCRYPT})
            CHECK(Plc(&plc, policy, mode).connect(port) == "Good");
    }
    CHECK(open.alive());
    CHECK(Plc(&scada).connect(port) != "Good");
    // 先导进来的也行；再信任一遍不会多一个。
    CHECK(s.post(kClients, {{"certificate", scada.certificate}})->status == 200);
    CHECK(s.post(kClients, {{"certificate", scada.certificate}})->status == 200);
    CHECK(Plc(&scada).connect(port) == "Good");
    clients = s.get(kClients);
    CHECK(clients["trusted"].size() == 2 && clients["rejected"].empty());
    checkError(s.post(kClients, {{"sha256", sha256Of(plc)}}), 404, "NotFound", "client_not_found",
               "not refused");
    checkError(s.post(kClients, {{"certificate", "x"}}), 400, "InvalidArgument", "bad_certificate",
               "not a certificate");
    for (const Json& body : {Json(), Json::object(), Json{{"sha256", 1}},
                             Json{{"sha256", "a"}, {"certificate", "b"}}}) {
        checkError(s.post(kClients, body), 400, "InvalidArgument", "", body.dump());
    }

    // 用别人的证书、自己的私钥：信任名单挡不住，签名挡得住。
    CertificateAndKey stolen;
    stolen.certificate = plc.certificate;
    stolen.private_key = clientCertificate("thief").private_key;
    CHECK(Plc(&stolen).connect(port) != "Good");

    // 登录：加密的能，不加密的客户端把密码加密了发也能。
    CHECK(Plc(&plc).login(port, "zhang") == "Good");
    CHECK(Plc(&plc, nullptr).login(port, "zhang") == "Good");

    // 只收加密的：不加密的只能问有哪些连法。
    s.save(opcuaConfig(port, "required"));
    CHECK(waitUntil([&] { return endpoints(port).size() == 6; }));
    for (const Endpoint& e : endpoints(port)) CHECK(e.policy != "None" && e.mode != 1);
    CHECK(Plc().connect(port) != "Good");
    Plc forced;
    forced.forceUnencrypted(port);
    CHECK(forced.connect(port) == "BadSecurityPolicyRejected");
    CHECK(!open.alive());
    Plc connected(&plc);
    CHECK(connected.connect(port) == "Good" && connected.alive());
    CHECK(s.get(kCertificate)["sha256"] == certificate["sha256"]);

    // 不再信任：马上断开，再也连不上。
    CHECK(s.http->Delete(std::string(kClients) + "/" + sha256Of(plc), s.admin)->status == 204);
    CHECK(!connected.alive());
    CHECK(up());
    CHECK(Plc(&plc).connect(port) != "Good" && Plc(&scada).connect(port) == "Good");
    checkError(s.http->Delete(std::string(kClients) + "/" + sha256Of(plc), s.admin), 404,
               "NotFound", "client_not_found", "twice");

    // 重启服务：证书和信任名单都在，想连没连上的不留。
    s.server->stop();
    s.start();
    CHECK(up());
    CHECK(s.get(kCertificate)["sha256"] == certificate["sha256"]);
    clients = s.get(kClients);
    CHECK(clients["trusted"].size() == 1 && clients["rejected"].empty());
    CHECK(clients["trusted"][0]["certificate"]["sha256"] == sha256Of(scada));
    CHECK(Plc(&scada).connect(port) == "Good");

    // 重新生成证书；改了设备名也会换。
    res = s.post(kCertificate, nullptr);
    CHECK(res && res->status == 200);
    const Json renewed = parseBody(res);
    CHECK(renewed["sha256"] != certificate["sha256"] &&
          renewed["application_uri"] == certificate["application_uri"]);
    CHECK(up());
    CHECK(endpoints(port)[0].certificate_sha256 == renewed["sha256"]);
    s.save(opcuaConfig(port, "required", "AOI-02"));
    CHECK(waitUntil(
        [&] { return s.get(kCertificate)["application_uri"] == "urn:openinspect:AOI-02"; }));
    CHECK(up());
    CHECK(Plc(&scada).connect(port) == "Good");

    // 什么证书都收。
    Json any = opcuaConfig(port, "required", "AOI-02");
    any["opcua"]["trust_any_client"] = true;
    s.save(any);
    CHECK(up());
    CHECK(Plc(&plc).connect(port) == "Good" && Plc().connect(port) != "Good");
    CHECK(s.get(kClients)["rejected"].empty());
    s.server->stop();

    std::vector<std::string> actions;
    for (const Json& entry : readAuditFile(s.dir.path / "audit.jsonl")) {
        const std::string action = entry["action"].get<std::string>();
        if (action.find("integration.opcua") != 0) continue;
        actions.push_back(action);
        CHECK(entry["user"] == "li" && entry["target"].get<std::string>().size() == 64);
    }
    CHECK(actions ==
          (std::vector<std::string>{"integration.opcua_trust", "integration.opcua_trust",
                                    "integration.opcua_trust", "integration.opcua_untrust",
                                    "integration.opcua_certificate"}));
}

void testSecurityFiles() {
    TempDir dir;
    const auto admit = [](OpcUaSecurity& security, const CertificateAndKey& pem) {
        const std::string der = derFromPem(pem.certificate);
        return security.admit(reinterpret_cast<const unsigned char*>(der.data()), der.size());
    };
    const Issued any = issue("x", ecKey(), nullptr, false);
    CertificateAndKey first;
    {
        OpcUaSecurity security(dir.path.u8string(), nullptr);
        CHECK(security.renew().code() == StatusCode::kNotFound);
        CHECK(!security.certificateJson());
        CHECK(security.serverCertificate("urn:a", &first).ok());
        CertificateAndKey same;
        CHECK(security.serverCertificate("urn:a", &same).ok());
        CHECK(sha256Of(same) == sha256Of(first));
        CHECK(!security.admit(nullptr, 0) && security.rejectedCount() == 0);
        const unsigned char junk[] = {0x30, 0x82, 0xFF, 0xFF, 1};
        CHECK(!security.admit(junk, sizeof(junk)) && security.rejectedCount() == 0);
        // 只记最近 20 个。
        std::vector<CertificateAndKey> many;
        for (int i = 0; i < 22; ++i) {
            CertificateAndKey pem;
            pem.certificate = certificatePem(
                issue("c" + std::to_string(i), ecKey(), nullptr, false).certificate.get());
            CHECK(!admit(security, pem));
            many.push_back(pem);
        }
        const Json rejected = security.clientsJson()["rejected"];
        CHECK(rejected.size() == 20 && rejected[0]["certificate"]["subject"] == "CN=c21" &&
              rejected[19]["certificate"]["subject"] == "CN=c2");
        Json client;
        CHECK(security.trustRejected(sha256Of(many[0]), &client).code() == StatusCode::kNotFound);
        CHECK(security.trustRejected(sha256Of(many[5]), &client).ok());
        CHECK(admit(security, many[5]) && security.rejectedCount() == 19);
        // DER 后面跟着机构的证书也认。
        const std::string chain =
            derFromPem(many[5].certificate) + derFromPem(certificatePem(any.certificate.get()));
        CHECK(security.admit(reinterpret_cast<const unsigned char*>(chain.data()), chain.size()));
        // 最多信任 200 个。
        for (int i = 0; i < 199; ++i) {
            CHECK(security
                      .trustCertificate(
                          certificatePem(issue("t", ecKey(), nullptr, false).certificate.get()),
                          &client)
                      .ok());
        }
        CHECK(security.trustCertificate(many[6].certificate, &client).code() ==
              StatusCode::kFailedPrecondition);
        CHECK(security.clientsJson()["trusted"].size() == 200);
        CHECK(security.forget(sha256Of(many[5])).ok() && !admit(security, many[5]));
        CHECK(isPrivate(dir.path / "opcua" / "clients.json"));
    }
    {
        OpcUaSecurity again(dir.path.u8string(), nullptr);
        CHECK(again.clientsJson()["trusted"].size() == 199);
        CertificateAndKey same;
        CHECK(again.serverCertificate("urn:a", &same).ok() && sha256Of(same) == sha256Of(first));
        CHECK(again.serverCertificate("urn:b", &same).ok() && sha256Of(same) != sha256Of(first));
    }
    // 文件坏了：谁都不信任，证书重新生成。
    writeFile(dir.path / "opcua" / "clients.json", "{broken");
    writeFile(dir.path / "opcua" / "server.pem", "broken");
    OpcUaSecurity broken(dir.path.u8string(), nullptr);
    CHECK(broken.clientsJson()["trusted"].empty() && !broken.certificateJson());
    CertificateAndKey fresh;
    CHECK(broken.serverCertificate("urn:b", &fresh).ok() && sha256Of(fresh) != sha256Of(first));
}

}  // namespace
}  // namespace station_test

int main() {
    using namespace station_test;
    oi::station::initTls();
    RUN_TEST(testMesConfig);
    RUN_TEST(testMesClient);
    RUN_TEST(testMesApi);
    RUN_TEST(testSecurityFiles);
    RUN_TEST(testOpcUa);
    if (g_failures.load() == 0) std::cout << "all encryption tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
