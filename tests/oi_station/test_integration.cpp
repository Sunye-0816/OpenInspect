// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接设置（docs/api/service-api.md 3.16，任务 031）：读、存 integration.json
// 的接口，口令只进不出， 文件的权限，运行中换 MES 的设置一件不丢。OPC UA 那边的在 test_opcua.cpp。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "fake_mes.h"
#include "file_write.h"
#include "integration_config.h"
#include "run_test_support.h"
#include "station_log.h"
#include "station_server.h"

#if defined(_WIN32)
#include <windows.h>
// 要在 windows.h 后面。
#include <aclapi.h>
#include <sddl.h>
#endif

namespace {

using namespace station_test;
using namespace oi::station;

constexpr const char* kPath = "/api/v1/integration/config";

Json baseConfig(const std::string& url = "http://192.168.1.50:8080/api") {
    Json j = Json::parse(R"({"format": "openinspect.integration", "version": 1,
        "device": "AOI-01", "mes": {"url": "", "headers": {"Authorization": "Bearer h-secret",
        "X-Line": "l-secret"}, "timeout_ms": 3000}})");
    j["mes"]["url"] = url;
    return j;
}

void testParts() {
    IntegrationConfig a;
    IntegrationConfig b;
    Json j = baseConfig();
    j["opcua"] = {{"port", 4841}};
    CHECK(parseIntegrationConfig(j.dump(), &a).ok() && a.mes && a.opcua);
    // 写不写默认值是同一份设置。
    j["mes"]["enabled"] = true;
    j["opcua"]["listen"] = "127.0.0.1";
    CHECK(parseIntegrationConfig(j.dump(), &b).ok());
    CHECK(a.mes == b.mes && a.opcua == b.opcua);
    j["mes"]["success"] = {{"pointer", "/code"}, {"equals", 0}};
    j["opcua"]["max_measurements"] = 33;
    CHECK(parseIntegrationConfig(j.dump(), &b).ok());
    CHECK(a.mes != b.mes && a.opcua != b.opcua);
    // 关掉的当成没写，但是照样检查。
    j["mes"]["enabled"] = false;
    j["opcua"]["enabled"] = false;
    CHECK(parseIntegrationConfig(j.dump(), &b).ok() && !b.mes && !b.opcua);
    j["mes"]["url"] = "mes";
    CHECK(parseIntegrationConfig(j.dump(), &b).message().find("mes.url") != std::string::npos);
    j = baseConfig();
    j["mes"]["enabled"] = 0;
    CHECK(parseIntegrationConfig(j.dump(), &b).message() == "'mes.enabled' must be true or false");

    Json content = baseConfig();
    hideHeaderValues(&content);
    CHECK(content["mes"]["headers"] == Json({{"Authorization", nullptr}, {"X-Line", nullptr}}));
    content["mes"]["headers"]["X-Line"] = "4";
    CHECK(fillHeaderValues(baseConfig(), &content).ok());
    CHECK(content["mes"]["headers"] ==
          Json({{"Authorization", "Bearer h-secret"}, {"X-Line", "4"}}));
    for (const char* saved :
         {"null", "{}", R"({"mes": 1})", R"({"mes": {"headers": {"A": "x"}}})"}) {
        content["mes"]["headers"] = {{"a", nullptr}};
        const oi::Status st = fillHeaderValues(parseText(saved), &content);
        CHECK(st.message() == "'mes.headers.a' has no saved value; give one");
    }
    for (const char* text : {"{}", R"({"mes": 1})", R"({"mes": {"headers": 1}})"}) {
        content = parseText(text);
        hideHeaderValues(&content);
        CHECK(fillHeaderValues(Json(), &content).ok() && content == parseText(text));
    }
}

// 只有系统、管理员和文件的所有者能读写。
bool isPrivate(const fs::path& path) {
#if defined(_WIN32)
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                              nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    wchar_t* text = nullptr;
    const bool ok =
        ConvertSecurityDescriptorToStringSecurityDescriptorW(
            descriptor, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text, nullptr) != 0;
    const std::wstring dacl = ok ? text : L"";
    LocalFree(text);
    LocalFree(descriptor);
    // P 是不继承目录的权限。
    return dacl.find(L"D:P") == 0 && std::count(dacl.begin(), dacl.end(), L'(') == 3 &&
           dacl.find(L";;;SY)") != std::wstring::npos &&
           dacl.find(L";;;BA)") != std::wstring::npos && dacl.find(L";;;OW)") != std::wstring::npos;
#else
    return (fs::status(path).permissions() & fs::perms::mask) ==
           (fs::perms::owner_read | fs::perms::owner_write);
#endif
}

void testPrivateFile() {
    TempDir dir;
    const fs::path path = dir.path / fs::u8path("设置.json");
    CHECK(replaceFileDurably(path.u8string(), "a").ok());
    CHECK(!isPrivate(path));
    // 换掉以后是新文件的权限，不是旧文件的。
    CHECK(replaceFileDurably(path.u8string(), "b", FileAccess::kPrivate).ok());
    CHECK(isPrivate(path) && fileText(path) == "b");
    CHECK(!createPrivateFile(path.u8string()).ok() && fileText(path) == "b");
}

struct Service {
    TempDir dir;
    std::unique_ptr<StationServer> server;
    std::unique_ptr<httplib::Client> http;
    httplib::Headers admin;
    std::string seen;  // 收到过的全部正文

    Service() {
        writeUsersFile(dir.path / "users.json");
        writeStationFile(dir.path / "station.json", {station("top", "a")});
    }
    void start() {
        StationServerOptions o;
        o.station_file = (dir.path / "station.json").u8string();
        o.data_dir = dir.path.u8string();
        o.users_file = (dir.path / "users.json").u8string();
        server = std::make_unique<StationServer>(testRegistry(), o);
        CHECK(server->start("127.0.0.1", 0).ok());
        http = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        admin = bearer(loginToken(*http, "li"));
    }
    fs::path file() const { return dir.path / "integration.json"; }
    Json get(const std::string& path = kPath) {
        const auto res = http->Get(path, admin);
        CHECK(res && res->status == 200);
        if (res) seen += res->body;
        return parseBody(res);
    }
    httplib::Result put(const Json& content, const std::string& header, const std::string& value) {
        httplib::Headers headers = admin;
        if (!header.empty()) headers.emplace(header, value);
        auto res = http->Put(kPath, headers, Json{{"content", content}}.dump(), "application/json");
        if (res) seen += res->body;
        return res;
    }
    // 按现在的版本换，要成功。
    void replace(const Json& content) {
        const Json revision = get()["revision"];
        const auto res = revision.is_null()
                             ? put(content, "If-None-Match", "*")
                             : put(content, "If-Match", "\"" + revision.get<std::string>() + "\"");
        CHECK(res && res->status == 200);
        if (res && res->status != 200) std::cerr << "  " << res->body << "\n";
    }
};

void testApi() {
    Service s;
    const fs::path log = s.dir.path / "station.log";
    CHECK(openStationLogFile(log.u8string()).ok());
    s.start();
    for (const char* user : {"wang", "zhang"}) {
        const auto who = bearer(loginToken(*s.http, user));
        checkError(s.http->Get(kPath, who), 403, "PermissionDenied", "", user);
        checkError(s.http->Put(kPath, who, "{}", "application/json"), 403, "PermissionDenied", "",
                   user);
    }

    // 还没有文件。
    const auto empty = s.http->Get(kPath, s.admin);
    CHECK(empty && !empty->has_header("ETag"));
    Json state = s.get();
    CHECK(state["revision"].is_null() && state["content"].is_null() && state["problem"].is_null());
    CHECK(fs::path(fs::u8path(state["path"].get<std::string>())).filename() == "integration.json");
    Json config = baseConfig();
    config["mes"]["enabled"] = false;
    checkError(s.put(config, "", ""), 428, "FailedPrecondition", "revision_required", "no header");
    checkError(s.put(config, "If-Match", "\"0\""), 404, "NotFound", "file_not_found", "no file");
    Json unsaved = config;
    unsaved["mes"]["headers"]["Authorization"] = nullptr;
    checkError(s.put(unsaved, "If-None-Match", "*"), 400, "InvalidArgument", "header_value_missing",
               "nothing saved");
    CHECK(!fs::exists(s.file()));

    // 新建：口令读不回来。
    const auto created = s.put(config, "If-None-Match", "*");
    CHECK(created && created->status == 200 && parseBody(created)["backup"].is_null());
    state = s.get();
    CHECK(created->get_header_value("ETag") == "\"" + state["revision"].get<std::string>() + "\"");
    CHECK(state["revision"] == parseBody(created)["revision"]);
    Json hidden = config;
    hidden["mes"]["headers"] = {{"Authorization", nullptr}, {"X-Line", nullptr}};
    CHECK(state["content"] == hidden && isPrivate(s.file()));
    checkError(s.put(config, "If-None-Match", "*"), 412, "FailedPrecondition", "file_exists",
               "created twice");
    const std::string old = "\"" + state["revision"].get<std::string>() + "\"";

    // 读回来的改一处再存：没改的口令沿用。
    hidden["device"] = "AOI-02";
    hidden["mes"]["headers"].erase("X-Line");
    const auto changed = s.put(hidden, "If-Match", old);
    CHECK(changed && changed->status == 200);
    const Json saved = parseText(fileText(s.file()));
    CHECK(saved["device"] == "AOI-02");
    CHECK(saved["mes"]["headers"] == Json({{"Authorization", "Bearer h-secret"}}));
    const fs::path backup =
        s.dir.path / fs::u8path(parseBody(changed)["backup"].get<std::string>());
    CHECK(parseText(fileText(backup)) == config && isPrivate(backup));

    // 不通过的不动文件。
    const std::string before = fileText(s.file());
    checkError(s.put(hidden, "If-Match", old), 412, "FailedPrecondition", "revision_mismatch",
               "changed since");
    const std::string now = "\"" + s.get()["revision"].get<std::string>() + "\"";
    Json bad = hidden;
    bad["mes"]["url"] = "https://user:p-secret@mes/";
    checkError(s.put(bad, "If-Match", now), 400, "InvalidArgument", "", "https");
    bad = hidden;
    bad["mes"]["headers"]["authorization"] = nullptr;
    checkError(s.put(bad, "If-Match", now), 400, "InvalidArgument", "header_value_missing",
               "another header");
    CHECK(fileText(s.file()) == before);
    CHECK(s.get("/api/v1/integration")["mes"].is_null());

    // 手写错了：说原因，不给原文；存一份新的就好了。
    writeFile(s.file(), R"({"format": "openinspect.integration", "tokn": "h-secret"})");
    state = s.get();
    CHECK(state["content"].is_null() && state["revision"].is_string());
    CHECK(state["problem"]["code"] == "InvalidArgument");
    CHECK(state["problem"]["message"] == "unknown key 'tokn'");
    s.replace(config);
    CHECK(s.get()["problem"].is_null());

    s.server->stop();
    closeStationLogFile();
    s.seen += fileText(log) + fileText(s.dir.path / "audit.jsonl");
    CHECK(s.seen.find("secret") == std::string::npos);
    int ok = 0;
    int failed = 0;
    for (const auto& entry : readAuditFile(s.dir.path / "audit.jsonl")) {
        if (entry["action"] != "integration.replace") continue;
        CHECK(entry["user"] == "li" && entry["target"] == state["path"]);
        ++(entry["result"] == "ok" ? ok : failed);
    }
    CHECK(ok == 3 && failed == 7);
}

// 一边检测一边开、换地址、关、再开：编号连着，不乱序。只有换的时候正在发的那一条可能重复。
void testSwitchWhileRunning() {
    Service s;
    writeFile(s.file(), "{");  // 启动时是坏的，存了新的就能用
    s.start();
    CHECK(s.get("/api/v1/integration")["config_error"].is_string());
    CHECK(s.http->Post("/api/v1/run/start", s.admin)->status == 200);
    CHECK(waitUntil([&] { return cyclesOf(s.get("/api/v1/run"), 0) > 20; }));

    FakeMes first;
    FakeMes second;
    const auto url = [](const FakeMes& mes) {
        return "http://127.0.0.1:" + std::to_string(mes.port()) + "/api";
    };
    s.replace(baseConfig(url(first)));
    CHECK(s.get("/api/v1/integration")["config_error"].is_null());
    CHECK(waitUntil([&] { return first.count() >= 50; }));
    s.replace(baseConfig(url(second)));
    CHECK(s.get("/api/v1/integration")["mes"]["url"] == url(second));
    CHECK(waitUntil([&] { return second.count() >= 50; }));

    Json off = s.get()["content"];
    off["mes"]["enabled"] = false;
    s.replace(off);
    CHECK(s.get("/api/v1/integration")["mes"].is_null());
    const std::size_t paused = second.count();
    const std::uint64_t cycles = cyclesOf(s.get("/api/v1/run"), 0);
    CHECK(waitUntil([&] { return cyclesOf(s.get("/api/v1/run"), 0) > cycles + 20; }));
    CHECK(second.count() == paused);
    Json on = s.get()["content"];
    on["mes"]["enabled"] = true;
    s.replace(on);
    CHECK(second.last().get_header_value("Authorization") == "Bearer h-secret");

    CHECK(s.http->Post("/api/v1/run/stop", s.admin)->status == 200);
    CHECK(waitUntil([&] {
        const Json mes = s.get("/api/v1/integration")["mes"];
        return mes["state"] == "idle" && mes["pending"] == 0;
    }));
    const auto newest = s.get("/api/v1/records?limit=1")["records"][0]["id"].get<std::int64_t>();
    Ids ids = first.ids();
    const Ids rest = second.ids();
    ids.insert(ids.end(), rest.begin(), rest.end());
    CHECK(std::is_sorted(ids.begin(), ids.end()));
    const std::size_t received = ids.size();
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    CHECK(!ids.empty() && ids == range(ids.front(), newest));
    CHECK(received <= ids.size() + 2);  // 换了两次
}

// 测试消息：不用先存，开着关着都能发，不动正在发的结果。
void testMesTest() {
    const std::string path = "/api/v1/integration/mes/test";
    Service s;
    s.start();
    const auto post = [&](const Json& body, const httplib::Headers& who) {
        httplib::Client http("127.0.0.1", s.server->port());
        auto res = http.Post(path, who, body.dump(), "application/json");
        if (res) CHECK(res->body.find("secret") == std::string::npos);
        return res;
    };
    const auto send = [&](const Json& content) {
        const auto res = post({{"content", content}}, s.admin);
        CHECK(res && res->status == 200);
        const Json j = parseBody(res);
        CHECK(j.size() == 3 && j["elapsed_ms"].is_number_unsigned());
        return j;
    };
    for (const char* user : {"wang", "zhang"}) {
        const auto who = bearer(loginToken(*s.http, user));
        checkError(post(Json::object(), who), 403, "PermissionDenied", "", user);
    }

    std::atomic<bool> release{false};  // 要比 mes 活得久
    FakeMes mes;
    Json config =
        baseConfig("http://127.0.0.1:" + std::to_string(mes.port()) + "/api?key=q-secret");
    config["mes"]["enabled"] = false;
    Json none = config;
    none.erase("mes");
    Json null_mes = config;
    null_mes["mes"] = nullptr;
    Json bad_url = config;
    bad_url["mes"]["url"] = "mes";
    for (const Json& body : {Json::object(), Json{{"content", 1}}, Json{{"content", none}},
                             Json{{"content", null_mes}}, Json{{"content", bad_url}}})
        checkError(post(body, s.admin), 400, "InvalidArgument", "", body.dump());
    Json unsaved = config;
    unsaved["mes"]["headers"]["X-Line"] = nullptr;
    checkError(post({{"content", unsaved}}, s.admin), 400, "InvalidArgument",
               "header_value_missing", "nothing saved");
    CHECK(mes.count() == 0);

    // 还没存过。
    Json result = send(config);
    CHECK(result["outcome"] == "accepted" && result["message"].is_null());
    CHECK(mes.count() == 1 && s.get()["revision"].is_null());
    const Json message = mes.messages().at(0);
    CHECK(message["device"] == "AOI-01" && message["record"] == 0 && message["seq"] == 0);
    CHECK(message["station"] == "test" && message["part_id"] == "TEST");
    CHECK(message["outcome"] == "none" && message["error"].is_null());
    CHECK(message["time"].is_string() && message["measurements"] == Json::array());

    // 存过的口令不用再填。
    s.replace(config);
    Json shown = s.get()["content"];
    shown["device"] = "AOI-02";
    CHECK(send(shown)["outcome"] == "accepted" && mes.messages().at(1)["device"] == "AOI-02");
    CHECK(mes.last().get_header_value("Authorization") == "Bearer h-secret");

    mes.setReply(status(422, "unknown device for Bearer h-secret"));
    result = send(shown);
    CHECK(result["outcome"] == "rejected");
    CHECK(result["message"].get<std::string>().find("HTTP 422: unknown device") == 0);
    mes.setReply(status(500));
    CHECK(send(shown)["outcome"] == "failed");
    Json refused = shown;
    refused["mes"]["url"] = "http://127.0.0.1:1/api";
    result = send(refused);
    CHECK(result["outcome"] == "failed" && result["message"].is_string());

    // MES 不应答：到 timeout_ms 就返回；还在等的时候不能再发一条。
    mes.setReply(
        [&](const Json&, httplib::Response&) { waitUntil([&] { return release.load(); }); });
    shown["mes"]["timeout_ms"] = 1000;
    std::thread waiting([&] { result = send(shown); });
    const std::size_t before = mes.count();
    CHECK(waitUntil([&] { return mes.count() > before; }));
    checkError(post({{"content", shown}}, s.admin), 409, "FailedPrecondition", "test_running",
               "two at once");
    waiting.join();
    CHECK(result["outcome"] == "failed" && result["elapsed_ms"].get<int>() >= 900);
    CHECK(s.get("/api/v1/integration")["mes"].is_null());

    // 服务退出时不等它。
    shown["mes"]["timeout_ms"] = 60000;
    const std::size_t sent = mes.count();
    std::thread unfinished([&] { (void)post({{"content", shown}}, s.admin); });
    CHECK(waitUntil([&] { return mes.count() > sent; }));
    const auto begin = std::chrono::steady_clock::now();
    s.server->stop();
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(20));
    unfinished.join();
    release = true;

    std::vector<std::string> outcomes;
    const std::string text = fileText(s.dir.path / "audit.jsonl");
    CHECK(text.find("secret") == std::string::npos);
    for (const auto& entry : readAuditFile(s.dir.path / "audit.jsonl")) {
        if (entry["action"] != "integration.test") continue;
        CHECK(entry["user"] == "li" && entry["result"] == "ok");
        CHECK(entry["target"].get<std::string>().find('?') == std::string::npos);
        outcomes.push_back(entry["detail"]["outcome"].get<std::string>());
    }
    CHECK(outcomes == std::vector<std::string>({"accepted", "accepted", "rejected", "failed",
                                                "failed", "failed", "failed"}));
}

}  // namespace

int main() {
    RUN_TEST(testParts);
    RUN_TEST(testPrivateFile);
    RUN_TEST(testApi);
    RUN_TEST(testSwitchWhileRunning);
    RUN_TEST(testMesTest);
    if (g_failures.load() == 0) std::cout << "all integration tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
