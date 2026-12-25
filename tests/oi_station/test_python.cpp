// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Python
// 算子的接口（docs/api/service-api.md 3.32）：列出、存、删、看日志，运行中换脚本，没装和起不来。
// 用假的 Python（tests/python_host/fake_python.cpp），脚本的内容是要它做什么。退出码 =
// 失败的检查数。
#include <httplib.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "config_files.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::station::contentRevision;

const std::string kApi = "/api/v1/python";
const std::string kOperators = "/api/v1/python/operators/";

std::string quoted(const std::string& revision) { return "\"" + revision + "\""; }

// 图先过脚本 op，再数亮于 100 的像素。
std::string flowText(const std::string& op, int max_count = 10) {
    const Json text = {{"format", "openinspect.flow"},
                       {"version", 1},
                       {"inputs", {{{"name", "image"}, {"type", "Image"}}}},
                       {"nodes",
                        {{{"id", "script"}, {"op", op}, {"inputs", {{"image", "input.image"}}}},
                         {{"id", "count"},
                          {"op", "example.threshold_count"},
                          {"params", {{"threshold", 100}, {"max_count", max_count}}},
                          {"inputs", {{"image", "script.image"}}}}}},
                       {"outputs", {"count.measurements"}}};
    return text.dump(2);
}

// 工位文件、流程、python/ 目录、账号，和装在 home 里的假 Python。
struct Setup {
    TempDir temp;
    fs::path scripts = temp.path / "python";
    fs::path home = temp.path / "installed";
    fs::path flow = temp.path / "flow.json";
    oi::Registry registry;
    oi::station::StationServerOptions options;
    std::unique_ptr<oi::station::StationServer> server;
    std::unique_ptr<httplib::Client> cli;
    httplib::Headers admin;
    httplib::Headers engineer;

    Setup() {
        oi::PluginLoader loader;
        CHECK(loader.load(OI_TEST_PLUGIN_PATH, registry).ok());
        CHECK(registry.addCameraDriver(&makeRunDriver).ok());
        fs::create_directories(scripts);
        fs::create_directories(home / "openinspect");
        writeFile(home / "openinspect" / "worker.py", "");
        writeFile(flow, flowText("example.threshold_count"));
        Json top = station("top", "cam_a");
        top["flow"] = "flow.json";
        writeStationFile(temp.path / "station.json", {top, station("side", "cam_b")});
        writeUsersFile(temp.path / "users.json");
        options.station_file = (temp.path / "station.json").u8string();
        options.users_file = (temp.path / "users.json").u8string();
        options.data_dir = (temp.path / "data").u8string();
        options.python_home = home.u8string();
        options.python_interpreter = OI_FAKE_PYTHON_PATH;
    }
    ~Setup() { server.reset(); }

    void start() {
        server = std::make_unique<oi::station::StationServer>(registry, options);
        const oi::Status st = server->start("127.0.0.1", 0);
        CHECK(st.ok());
        cli = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        cli->set_read_timeout(std::chrono::seconds(30));
        admin = bearer(loginToken(*cli, "li"));
        engineer = bearer(loginToken(*cli, "zhang"));
    }

    // revision 为空时是新建。
    httplib::Result put(const std::string& name, const std::string& source,
                        const std::string& revision = "") {
        httplib::Headers headers = admin;
        headers.emplace(revision.empty() ? "If-None-Match" : "If-Match",
                        revision.empty() ? "*" : quoted(revision));
        return cli->Put(kOperators + name, headers, Json{{"source", source}}.dump(),
                        "application/json");
    }
    Json list() { return parseBody(cli->Get(kApi)); }
    // 列表里的一个，没有时为 null。
    Json listed(const std::string& name) {
        const Json body = list();
        for (const Json& j : body["operators"]) {
            if (j["name"] == name) return j;
        }
        return Json();
    }
    bool registered(const std::string& op) {
        const Json body = parseBody(cli->Get("/api/v1/registry"));
        for (const Json& j : body["operators"]) {
            if (j["name"] == op) return true;
        }
        return false;
    }
};

void testLoadedAtStart() {
    Setup s;
    writeFile(s.scripts / "good.py", "x");
    writeFile(s.scripts / "bad.py", "bad script");
    writeFile(s.scripts / "Not-A-Name.py", "x");
    writeFile(s.scripts / "._good.py", "x");
    writeFile(s.scripts / "notes.txt", "x");
    writeFile(s.flow, flowText("python.good"));
    s.start();

    const Json body = s.list();
    CHECK(body["state"] == "ready" && body["error"].is_null());
    CHECK(body["versions"] == Json({{"python", "3.12.0"}, {"numpy", "2.0"}, {"opencv", nullptr}}));
    CHECK(body["dir"] == oi::station::displayPath(s.scripts.u8string()));
    CHECK(body["packages"] == Json::array());
    CHECK(body["operators"].size() == 3);
    const Json good = s.listed("good");
    CHECK(good["op"] == "python.good" && good["label"] == "假的" && good["problem"].is_null());
    CHECK(good["revision"] == contentRevision("x") && good["size_bytes"] == 1);
    CHECK(good["time"].is_string());
    CHECK(good["used_by"] == Json({"top"}) && good["running_old"] == Json::array());
    const Json bad = s.listed("bad");
    CHECK(bad["label"] == "" && bad["used_by"] == Json::array());
    CHECK(bad["problem"] == Json({{"code", "bad_script"}, {"message", "Oops"}, {"line", 3}}));
    CHECK(s.listed("Not-A-Name")["problem"]["code"] == "bad_script");
    CHECK(s.listed("Not-A-Name")["problem"]["line"].is_null());
    CHECK(s.registered("python.good") && !s.registered("python.bad"));

    // 在外面改的、拷进来的，要重启或者再存一次才用上。
    writeFile(s.scripts / "good.py", "changed");
    writeFile(s.scripts / "copied.py", "x");
    CHECK(s.listed("good")["problem"]["code"] == "not_loaded");
    CHECK(s.listed("good")["label"] == "假的");
    CHECK(s.listed("copied")["problem"]["code"] == "not_loaded");
    CHECK(!s.registered("python.copied"));
    CHECK(s.put("copied", "x", contentRevision("x"))->status == 200);
    CHECK(s.listed("copied")["problem"].is_null() && s.registered("python.copied"));

    auto res = s.cli->Get(kOperators + "good", s.engineer);
    CHECK(res && res->status == 200);
    CHECK(res->get_header_value("ETag") == quoted(contentRevision("changed")));
    CHECK(parseBody(res)["source"] == "changed" && parseBody(res)["operator"]["name"] == "good");
    checkError(s.cli->Get(kOperators + "good"), 403, "PermissionDenied", "", "viewer reads");
    checkError(s.cli->Get(kOperators + "nothing", s.engineer), 404, "NotFound",
               "operator_not_found", "unknown");
    checkError(s.cli->Get(kOperators + "..%2Fflow", s.engineer), 404, "NotFound", "", "path");
    writeFile(s.scripts / "latin.py", "# \xe9");
    CHECK(parseBody(s.cli->Get(kOperators + "latin", s.engineer))["source"].is_null());
}

void testSaveAndDelete() {
    Setup s;
    fs::remove(s.scripts);  // 第一次存的时候才建
    s.start();
    auto ws = connectEvents(s.server->port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    // 新建。
    httplib::Headers headers = s.engineer;
    headers.emplace("If-None-Match", "*");
    checkError(s.cli->Put(kOperators + "spots", headers, "{\"source\": \"\"}", "application/json"),
               403, "PermissionDenied", "", "engineer saves");
    checkError(s.cli->Put(kOperators + "spots", s.admin, "{\"source\": \"\"}", "application/json"),
               428, "FailedPrecondition", "revision_required", "no condition");
    checkError(s.put("Spots", "x"), 400, "InvalidArgument", "bad_name", "upper case");
    checkError(s.put("class", "x"), 400, "InvalidArgument", "bad_name", "keyword");
    checkError(s.put("spots", "x", "0"), 404, "NotFound", "operator_not_found", "replace nothing");
    checkError(s.put("spots", std::string(1024 * 1024 + 1, 'x')), 400, "InvalidArgument", "",
               "too long");
    auto res = s.put("spots", "bad script");
    checkError(res, 400, "InvalidArgument", "bad_script", "bad script");
    CHECK(parseBody(res)["error"]["line"] == 3 && parseBody(res)["error"]["traceback"] == "T");
    CHECK(parseBody(res)["error"]["message"] == "Oops");
    res = s.put("spots", "crash on import");
    checkError(res, 400, "InvalidArgument", "bad_script", "crash");
    CHECK(parseBody(res)["error"]["line"].is_null());
    checkError(s.put("spots", "gpl"), 400, "InvalidArgument", "bad_script", "license");
    CHECK(!fs::exists(s.scripts / "spots.py") && !s.registered("python.spots"));

    res = s.put("spots", "one");
    CHECK(res && res->status == 200);
    Json body = parseBody(res);
    CHECK(body["operator"] == s.listed("spots") && body["operator"]["problem"].is_null());
    CHECK(body["backup"].is_null() && body["interface_changed"] == false);
    CHECK(res->get_header_value("ETag") == quoted(contentRevision("one")));
    CHECK(fileText(s.scripts / "spots.py") == "one" && s.registered("python.spots"));
    Json event = nextMessageOfType(*ws, "python_changed");
    CHECK(event["operator"] == "spots" && event["change"] == "saved" && event["by"] == "li");
    checkError(s.put("spots", "x"), 412, "FailedPrecondition", "file_exists", "create again");

    // 换掉：别人改过、有错时文件和登记都不变。
    checkError(s.put("spots", "two", "0123"), 412, "FailedPrecondition", "revision_mismatch",
               "old revision");
    checkError(s.put("spots", "bad script", contentRevision("one")), 400, "InvalidArgument",
               "bad_script", "replace with a bad script");
    CHECK(fileText(s.scripts / "spots.py") == "one" && s.registered("python.spots"));
    body = parseBody(s.put("spots", "two", contentRevision("one")));
    CHECK(body["interface_changed"] == false);
    const std::string backup = body["backup"].get<std::string>();
    CHECK(backup.find("_python_spots.py") != std::string::npos);
    CHECK(fileText(s.temp.path / "data" / fs::u8path(backup)) == "one");
    body = parseBody(s.put("spots", "output other", contentRevision("two")));
    CHECK(body["interface_changed"] == true);
    // 原来的有错，没法比。
    writeFile(s.scripts / "spots.py", "outside");
    body = parseBody(s.put("spots", "output other", contentRevision("outside")));
    CHECK(body["interface_changed"] == false && body["operator"]["problem"].is_null());

    // 日志：检查一下，然后删除。
    checkError(s.cli->Get(kOperators + "spots/log?tail=0", s.engineer), 400, "InvalidArgument", "",
               "tail");
    checkError(s.cli->Get(kOperators + "none/log", s.engineer), 404, "NotFound",
               "operator_not_found", "log of nothing");
    CHECK(parseBody(s.cli->Get(kOperators + "spots/log", s.engineer)) ==
          Json({{"lines", Json::array()}, {"truncated", false}}));
    writeFile(s.scripts / ".log" / "spots.txt", "a\nb\r\nc\n");
    CHECK(parseBody(s.cli->Get(kOperators + "spots/log?tail=2", s.engineer)) ==
          Json({{"lines", {"b", "c"}}, {"truncated", true}}));

    writeFile(s.flow, flowText("python.spots"));
    checkError(s.cli->Delete(kOperators + "spots", s.engineer), 403, "PermissionDenied", "",
               "engineer deletes");
    res = s.cli->Delete(kOperators + "spots", s.admin);
    checkError(res, 409, "FailedPrecondition", "operator_in_use", "in use");
    CHECK(parseBody(res)["used_by"] == Json({"top"}));
    writeFile(s.flow, flowText("example.threshold_count"));
    res = s.cli->Delete(kOperators + "spots", s.admin);
    CHECK(res && res->status == 204);
    CHECK(!fs::exists(s.scripts / "spots.py") && !s.registered("python.spots"));
    CHECK(s.list()["operators"].empty());
    do {
        event = nextMessageOfType(*ws, "python_changed");
    } while (event.is_object() && event["change"] == "saved");
    CHECK(event["operator"] == "spots" && event["change"] == "deleted");
    res = s.cli->Delete(kOperators + "spots", s.admin);
    CHECK(res && res->status == 204);

    int saved = 0;
    int refused = 0;
    Json deleted;
    for (const Json& entry : readAuditFile(s.temp.path / "data" / "audit.jsonl")) {
        if (entry["action"] == "python.save") {
            CHECK(entry["user"] == "li" && !entry.dump().empty());
            ++(entry["result"] == "ok" ? saved : refused);
            if (entry["detail"].value("reason", "") == "bad_script") {
                CHECK(entry["detail"]["message"].is_string() &&
                      !entry["detail"].contains("traceback"));
            }
        }
        if (entry["action"] == "python.delete" && entry["result"] == "ok") deleted = entry;
    }
    CHECK(saved == 4 && refused == 11);
    CHECK(deleted["target"] == "spots" && deleted["detail"]["backup"].is_string() &&
          deleted["detail"]["old_revision"] == contentRevision("output other"));
}

// 运行中换脚本：接着用原来的，停止再开始才用新的；试跑马上用新的。
void testChangeWhileRunning() {
    Setup s;
    writeFile(s.scripts / "shift.py", "plus one");
    writeFile(s.flow, flowText("python.shift"));
    s.start();
    const auto start = [&] {
        const auto res = s.cli->Post("/api/v1/run/start", s.engineer, "", "application/json");
        CHECK(res && res->status == 200);
        if (res && res->status != 200) std::cerr << res->body << "\n";
    };
    const auto stop = [&] {
        CHECK(s.cli->Post("/api/v1/run/stop", s.engineer, "", "application/json")->status == 200);
    };
    const auto total = [&](const char* key) {
        const Json run = parseBody(s.cli->Get("/api/v1/run"));
        return run["stations"][0]["total"][key].get<std::uint64_t>();
    };
    const auto runsFor = [&](const char* key) {
        const std::uint64_t before = total(key);
        return waitUntil([&] { return total(key) >= before + 5; });
    };
    start();
    CHECK(runsFor("pass_count"));

    // 换脚本、连端口都换了：正在跑的不受影响。
    Json body = parseBody(s.put("shift", "plus 50, output other", contentRevision("plus one")));
    CHECK(body["interface_changed"] == true);
    CHECK(body["operator"]["running_old"] == Json({"top"}));
    CHECK(s.listed("shift")["running_old"] == Json({"top"}));
    CHECK(runsFor("pass_count") && total("fail_count") == 0);

    // 改别的节点的参数照样行，脚本还是原来那份，端口也按原来的。改它自己的不行。
    const std::string flow_url = "/api/v1/stations/top/flow";
    CHECK(s.cli->Post(flow_url + "/lock", s.engineer, "", "application/json")->status == 200);
    const auto change = [&](const std::string& node, const std::string& param, int value) {
        httplib::Headers headers = s.engineer;
        headers.emplace("If-Match", quoted(contentRevision(fileText(s.flow))));
        const Json changes = {{{"node", node}, {"param", param}, {"value", value}}};
        return s.cli->Put(flow_url + "/params", headers, Json{{"changes", changes}}.dump(),
                          "application/json");
    };
    auto res = change("count", "max_count", 11);
    CHECK(res && res->status == 200);
    if (res && res->status != 200) std::cerr << res->body << "\n";
    CHECK(parseBody(res)["applied"].size() == 1);
    CHECK(runsFor("pass_count") && total("fail_count") == 0 && total("error_count") == 0);
    res = change("script", "timeout_ms", 1000);
    checkError(res, 409, "FailedPrecondition", "operator_changed", "changed script");
    CHECK(parseBody(res)["error"]["node"] == "script");
    // 换回原来的内容，就又能改了。
    CHECK(s.put("shift", "plus one", contentRevision("plus 50, output other"))->status == 200);
    CHECK(s.listed("shift")["running_old"] == Json::array());
    CHECK(change("script", "timeout_ms", 1000)->status == 200);
    CHECK(runsFor("pass_count"));

    CHECK(s.put("shift", "plus 50", contentRevision("plus one"))->status == 200);
    CHECK(s.listed("shift")["running_old"] == Json({"top"}));
    stop();
    CHECK(s.listed("shift")["running_old"] == Json::array());
    start();
    CHECK(runsFor("fail_count") && total("pass_count") == 0);
    stop();

    // 试跑：流程没变时留着上次加载好的用，脚本换过以后重新加载。
    const Json frames = parseBody(s.cli->Get("/api/v1/stations/top/frames"));
    CHECK(frames["frames"].is_array() && !frames["frames"].empty());
    if (frames["frames"].empty()) return;
    const Json body_try = {{"image", {{"frame", frames["frames"][0]["seq"]}}}};
    const auto tryIt = [&](bool* reused, double* bright) {
        const auto r = s.cli->Post("/api/v1/stations/top/flow/try", s.engineer, body_try.dump(),
                                   "application/json");
        CHECK(r && r->status == 200);
        const Json j = parseBody(r);
        *reused = j["reused"].is_boolean() && j["reused"].get<bool>();
        *bright = -1;
        for (const Json& node : j["nodes"]) {
            if (node["id"] == "count" && node["state"] == "ok") {
                *bright = node["outputs"]["measurements"]["value"][0]["value"].get<double>();
            }
        }
    };
    bool reused = true;
    double before = 0;
    double after = 0;
    tryIt(&reused, &before);
    CHECK(!reused && before > 11);
    tryIt(&reused, &after);
    CHECK(reused && after == before);
    CHECK(s.put("shift", "plus one", contentRevision("plus 50"))->status == 200);
    tryIt(&reused, &after);
    CHECK(!reused && after == 0);
}

void testNotInstalled() {
    Setup s;
    writeFile(s.scripts / "good.py", "x");
    s.options.python_home = (s.temp.path / "nowhere").u8string();
    s.start();
    const Json body = s.list();
    CHECK(body["state"] == "unavailable" && body["error"].is_null());
    CHECK(body["versions"] == Json::object());
    CHECK(body["operators"].size() == 1 && body["operators"][0]["problem"].is_null() &&
          body["operators"][0]["label"] == "");
    CHECK(!s.registered("python.good"));
    checkError(s.put("more", "x"), 409, "FailedPrecondition", "python_unavailable", "save");
    CHECK(s.cli->Delete(kOperators + "good", s.admin)->status == 204);
}

void testBroken() {
    Setup s;
    writeFile(s.scripts / "good.py", "x");
    fs::create_directories(s.temp.path / "wrong_protocol" / "openinspect");
    writeFile(s.temp.path / "wrong_protocol" / "openinspect" / "worker.py", "");
    s.options.python_home = (s.temp.path / "wrong_protocol").u8string();
    s.start();
    const Json body = s.list();
    CHECK(body["state"] == "broken" && body["error"]["code"] == "Unavailable");
    CHECK(body["error"]["message"].get<std::string>().find("protocol") != std::string::npos);
    checkError(s.put("more", "x"), 409, "FailedPrecondition", "python_unavailable", "save");
}

// 脚本卡在最外层：不挡着服务启动，也不挡着退出。
void testHangingScript() {
    Setup s;
    writeFile(s.scripts / "stuck.py", "hang on import");
    const auto begin = std::chrono::steady_clock::now();
    s.start();
    CHECK(s.cli->Get("/api/v1/info")->status == 200);
    s.server->stop();
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(20));

    // 正在存的时候退出。
    fs::remove(s.scripts / "stuck.py");
    s.start();
    std::thread saving([&] {
        const auto res = s.put("stuck", "hang on import");
        CHECK(!res || res->status == 409 || res->status == 400);
    });
    const fs::path work = s.scripts / ".work" / "_read";
    CHECK(waitUntil([&] { return fs::exists(work); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    s.server->stop();
    saving.join();
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(40));
    CHECK(!fs::exists(s.scripts / "stuck.py"));
}

}  // namespace

int main() {
    RUN_TEST(testLoadedAtStart);
    RUN_TEST(testSaveAndDelete);
    RUN_TEST(testChangeWhileRunning);
    RUN_TEST(testNotInstalled);
    RUN_TEST(testBroken);
    RUN_TEST(testHangingScript);
    if (g_failures == 0) std::cout << "all Python operator API tests passed\n";
    return g_failures;
}
