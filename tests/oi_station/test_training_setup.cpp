// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装训练环境（docs/api/service-api.md 3.19）：显卡、代理、训练目录的检查，再起服务从接口装一遍，
// uv 和训练程序用假的。
#include <httplib.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "config_files.h"
#include "run_test_support.h"
#include "station_server.h"
#include "training_setup.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::GpuInfo;
using oi::station::TrainingTools;

const std::string kTraining = "/api/v1/training";

void testGpuLine() {
    GpuInfo gpu;
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce RTX 4070, 591.44, 8.9\r", &gpu));
    CHECK(gpu.name == "NVIDIA GeForce RTX 4070" && gpu.driver == "591.44" && gpu.problem.empty());
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce GTX 1660, 580.88, 7.5", &gpu) &&
          gpu.problem.empty());
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce GTX 1080, 580.88, 6.1", &gpu) &&
          gpu.problem == "not_supported");
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce RTX 3060, 531.14, 8.6", &gpu) &&
          gpu.problem == "driver_too_old");
    CHECK(oi::station::parseGpuLine("Quadro K600, 425.31", &gpu) &&
          gpu.problem == "driver_too_old");
    for (const char* line : {"", "NVIDIA-SMI has failed because it couldn't communicate", "a,b",
                             "Field \"compute_cap\" is not a valid field to query."}) {
        CHECK(!oi::station::parseGpuLine(line, &gpu));
    }
}

void testProxy() {
    std::string host;
    std::uint16_t port = 0;
    CHECK(oi::station::parseProxy("http://10.0.0.1:7890", &host, &port) && host == "10.0.0.1" &&
          port == 7890);
    CHECK(oi::station::parseProxy("http://proxy.factory.cn:80/", &host, &port) &&
          host == "proxy.factory.cn" && port == 80);
    for (const char* proxy :
         {"", "10.0.0.1:7890", "https://10.0.0.1:7890", "http://10.0.0.1", "http://:80",
          "http://a:b@10.0.0.1:80", "http://10.0.0.1:0", "http://10.0.0.1:65536",
          "http://10.0.0.1:80/x", "http://10.0.0.1:80\r\n", "http://代理:80"}) {
        CHECK(!oi::station::parseProxy(proxy, &host, &port));
    }
}

// 写一份包清单，返回训练工具的目录。
fs::path writeTools(const fs::path& root, const std::string& packages) {
    const fs::path dir = root / fs::u8path("训练工具");
    fs::create_directories(dir / "oi_tools");
    const Json manifest = {{"version", packages},
                           {"python", "3.12.16"},
                           {"packages",
                            {{{"name", "numpy"}, {"size", 10}},
                             {{"name", "torch"}, {"device", "cpu"}, {"size", 100}},
                             {{"name", "torch"}, {"device", "cuda"}, {"size", 1000}}}}};
    writeFile(dir / "oi_tools" / "training_packages.json", manifest.dump());
    return dir;
}

void testTools() {
    TempDir dir;
    TrainingTools tools;
    CHECK(oi::station::loadTrainingTools(dir.path.u8string(), &tools).code() ==
          StatusCode::kNotFound);
    const fs::path tools_dir = writeTools(dir.path, "p1");
    CHECK(oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok());
    CHECK(tools.dir == tools_dir.u8string() && tools.uv.empty() && tools.packages == "p1" &&
          tools.python == "3.12.16" && tools.cpu_bytes == 440 && tools.cuda_bytes == 4040);
#if defined(_WIN32)
    writeFile(tools_dir / "uv.exe", "uv");
#else
    writeFile(tools_dir / "uv", "uv");
#endif
    CHECK(oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok() && !tools.uv.empty());
    for (const char* text : {"", "[]", "{}", "{\"version\": 1, \"python\": \"3\"}",
                             "{\"version\": \"1\", \"python\": \"3\", \"packages\": [1]}"}) {
        writeFile(tools_dir / "oi_tools" / "training_packages.json", text);
        CHECK(!oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok());
    }
}

void testTrainingDir() {
    TempDir dir;
    CHECK(!oi::station::checkTrainingDir("训练").ok());
    writeFile(dir.path / "file", "x");
    CHECK(!oi::station::checkTrainingDir((dir.path / "file").u8string()).ok());
    CHECK(!oi::station::checkTrainingDir(dir.path.u8string()).ok());  // 不是空的
    const fs::path good = dir.path / fs::u8path("训练");
#if defined(_WIN32)
    // 要直接放在盘的根目录下，不能是网络上的。
    CHECK(!oi::station::checkTrainingDir(good.u8string()).ok());
    CHECK(!oi::station::checkTrainingDir("C:\\").ok());
    CHECK(!oi::station::checkTrainingDir("\\\\server\\share\\training").ok());
    CHECK(oi::station::checkTrainingDir("C:\\OpenInspect-不在的目录").ok());
#else
    CHECK(oi::station::checkTrainingDir(good.u8string()).ok());
    fs::create_directories(good);
    CHECK(oi::station::checkTrainingDir(good.u8string()).ok());
#endif
    // 已经有的空目录重新建，自己能往里写。
    CHECK(oi::station::createProtectedDir(good.u8string()).ok() && fs::is_directory(good));
    writeFile(good / "a", "x");
    CHECK(fileText(good / "a") == "x");
    CHECK(!oi::station::createProtectedDir(good.u8string()).ok());
}

struct Fixture {
    TempDir dir;
    fs::path data_dir = dir.path / "data";
    fs::path training = data_dir / "training";
    std::vector<GpuInfo> gpus;
    oi::Status sites;
    std::function<void()> while_checking;  // 正在连下载的网站时做的事
    std::unique_ptr<oi::station::StationServer> server;
    std::unique_ptr<httplib::Client> cli;
    httplib::Headers admin, engineer;

    Fixture() {
        writeStationFile(dir.path / "station.json", {station("top", "cam_a")});
        writeUsersFile(dir.path / "users.json");
        fs::create_directories(data_dir);
    }
    void start(const std::string& packages, bool with_uv = true) {
        cli.reset();
        server.reset();
        oi::station::StationServerOptions options;
        options.station_file = (dir.path / "station.json").u8string();
        options.users_file = (dir.path / "users.json").u8string();
        options.data_dir = data_dir.u8string();
        CHECK(oi::station::loadTrainingTools(writeTools(dir.path, packages).u8string(),
                                             &options.training_tools)
                  .ok());
        if (with_uv) options.training_tools.uv = OI_FAKE_CHILD_PATH;
        options.find_gpus = [this](const std::string&) { return gpus; };
        options.check_sites = [this](const std::string&, const std::string&) {
            if (while_checking) while_checking();
            return sites;
        };
        server = std::make_unique<oi::station::StationServer>(testRegistry(), options);
        CHECK(server->start("127.0.0.1", 0).ok());
        cli = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        admin = bearer(loginToken(*cli, "li"));
        engineer = bearer(loginToken(*cli, "zhang"));
    }
    Json state() { return parseBody(cli->Get(kTraining)); }
    httplib::Result post(const Json& body) {
        return cli->Post(kTraining + "/env", admin, body.dump(), "application/json");
    }
    // 照 script 装一次，返回做完的任务。
    Json install(const Json& body, const Json& script) {
        writeFile(training / "jobs" / "script.json", script.dump());
        const auto res = post(body);
        CHECK(res && res->status == 202);
        if (!res || res->status != 202) return Json::object();
        const std::string path =
            kTraining + "/jobs/" + std::to_string(parseBody(res)["job"]["id"].get<int>());
        const auto job = [&] { return parseBody(cli->Get(path))["job"]; };
        CHECK(waitUntil([&] { return job()["state"] != "running"; }));
        return job();
    }
};

Json installed(const std::string& python) {
    const Json result = {{"python", python},
                         {"packages", "p1"},
                         {"versions", {{"torch", "2.16.0"}}},
                         {"devices", Json::array()},
                         {"gpu_error", "no driver"}};
    Json step;
    step["say"] = {{"type", "result"}, {"result", result}};
    return Json::array({step});
}

void testInstall() {
    Fixture f;
    fs::create_directories(f.training / "jobs");
    f.start("p1", false);
    CHECK(f.state()["state"] == "unavailable");
    checkError(f.post(Json::object()), 409, "FailedPrecondition", "training_unavailable", "no uv");

    f.start("p1");
    CHECK(f.state()["state"] == "not_installed" &&
          f.state()["dir"] == oi::station::displayPath(f.training.u8string()));
    const std::string datasets = kTraining + "/datasets";
    checkError(f.cli->Get(datasets, f.engineer), 409, "FailedPrecondition", "training_unavailable",
               "not installed yet");
    // 只检查：没有显卡、连不上网也照样有结果，什么都不改。
    f.sites = oi::Status(StatusCode::kUnavailable, "cannot reach files.pythonhosted.org");
    f.gpus = {{"NVIDIA GeForce GTX 1080", "580.88", "not_supported"}};
    const Json only_check = {{"check_only", true}, {"source", "china"}};
    auto res = f.post(only_check);
    CHECK(res && res->status == 200);
    Json check = parseBody(res)["check"];
    CHECK(check["network"] == "failed" && check["network_error"].is_string() &&
          check["device"] == "cpu" && check["needed_bytes"] == 440 &&
          check["free_bytes"].get<std::uint64_t>() > 0 && check["gpus"][0]["usable"] == false &&
          check["gpus"][0]["problem"] == "not_supported");
    f.sites = oi::Status::Ok();
    f.gpus.push_back({"NVIDIA GeForce RTX 4070", "591.44", ""});
    check = parseBody(f.post(only_check))["check"];
    CHECK(check["network"] == "ok" && check["network_error"].is_null() &&
          check["device"] == "cuda" && check["needed_bytes"] == 4040 &&
          check["gpus"][1]["usable"] == true && check["gpus"][1]["problem"].is_null());
    CHECK(!fs::exists(f.data_dir / "training.json"));

    checkError(f.cli->Post(kTraining + "/env", f.engineer, "{}", "application/json"), 403,
               "PermissionDenied", "", "engineer");
    for (const Json& body :
         {Json::array(), Json{{"x", 1}}, Json{{"source", "x"}}, Json{{"proxy", "10.0.0.1:80"}},
          Json{{"dir", 1}}, Json{{"check_only", 1}}}) {
        checkError(f.post(body), 400, "InvalidArgument", "", body.dump());
    }
    checkError(f.post({{"dir", "training"}}), 400, "InvalidArgument", "bad_dir", "relative");
    checkError(f.post({{"dir", f.dir.path.u8string()}, {"check_only", true}}), 400,
               "InvalidArgument", "bad_dir", "not empty");

    // 装不成：记住训练目录，还是没装的样子，可以再装。
    const Json request = {{"source", "china"}, {"proxy", "http://10.0.0.1:8080"}};
    Json step;
    step["say"] = {{"type", "error"},
                   {"code", "Unavailable"},
                   {"reason", "download_failed"},
                   {"message", "cannot download torch"}};
    Json job = f.install(request, Json::array({step, {{"exit", 1}}}));
    CHECK(job["state"] == "failed" && job["error"]["reason"] == "download_failed" &&
          job["kind"] == "install");
    CHECK(f.state()["state"] == "not_installed" && f.state()["source"] == "china");
    CHECK(f.cli->Get(datasets, f.engineer)->status == 200);

    // uv 下载不了 Python：训练程序没起来，一句话都没有。
    job =
        f.install(request, Json::array({{{"log", "error: failed to download\n"}}, {{"exit", 2}}}));
    CHECK(job["state"] == "failed" && job["error"]["reason"] == "download_failed" &&
          job["error"]["message"] == "cannot download Python 3.12.16, see the log");

    job = f.install(request, installed(OI_FAKE_CHILD_PATH));
    CHECK(job["state"] == "done" && job["result"]["gpu_error"] == "no driver" &&
          job["result"]["versions"]["torch"] == "2.16.0" && !job["result"].contains("python"));
    CHECK(!job["request"].contains("check_only") && job["request"]["source"] == "china");
    const Json worker = Json::parse(
        fileText(f.training / "jobs" / std::to_string(job["id"].get<int>()) / "worker.json"));
    CHECK(worker["kind"] == "install" && worker["device"] == "cuda" &&
          worker["source"] == "china" && worker["proxy"] == "http://10.0.0.1:8080" &&
          worker["dir"] == oi::station::displayPath(f.training.u8string()) &&
          worker["uv"] == OI_FAKE_CHILD_PATH &&
          fs::u8path(worker["weights"]["target"].get<std::string>()).parent_path().filename() ==
              "weights" &&
          worker["weights"]["digest"].is_string());
    Json state = f.state();
    CHECK(state["state"] == "ready" && state["gpu_error"] == "no driver" &&
          state["devices"].empty() && state["versions"]["torch"] == "2.16.0");
    // 装好以后换不了地方。
    checkError(f.post({{"dir", (f.dir.path / "new").u8string()}}), 400, "InvalidArgument",
               "bad_dir", "installed");

    // 软件升级，包清单变了。
    f.start("p2");
    CHECK(f.state()["state"] == "outdated");
    f.start("p1");

    // 任务在跑时不能装、不能删，工程师不能取消。
    Json wait;
    wait["wait"] = "stop";
    writeFile(f.training / "jobs" / "script.json", Json::array({wait}).dump());
    res = f.post(request);
    CHECK(res && res->status == 202);
    const std::string path =
        kTraining + "/jobs/" + std::to_string(parseBody(res)["job"]["id"].get<int>());
    checkError(f.post(request), 409, "FailedPrecondition", "job_running", "installing");
    CHECK(f.post(only_check)->status == 200);
    checkError(f.cli->Delete(kTraining + "/env", f.admin), 409, "FailedPrecondition", "job_running",
               "installing");
    checkError(f.cli->Post("/api/v1/run/start", f.engineer, "", "application/json"), 409,
               "FailedPrecondition", "job_running", "installing");
    checkError(f.cli->Delete(path, f.engineer), 403, "PermissionDenied", "", "engineer");
    CHECK(f.cli->Delete(path, f.admin)->status == 204);

    // 删掉环境，数据集留着。
    f.install(request, installed(OI_FAKE_CHILD_PATH));
    CHECK(f.cli
              ->Post(datasets, f.engineer, "{\"name\": \"a\", \"kind\": \"labeled\"}",
                     "application/json")
              ->status == 200);
    fs::create_directories(f.training / "env" / "Lib");
    fs::create_directories(f.training / "python");
    CHECK(f.cli->Delete(kTraining + "/env", f.engineer)->status == 403);
    CHECK(f.cli->Delete(kTraining + "/env", f.admin)->status == 204);
    CHECK(!fs::exists(f.training / "env") && !fs::exists(f.training / "python"));
    CHECK(f.state()["state"] == "not_installed" && f.state()["versions"].empty());
    CHECK(parseBody(f.cli->Get(datasets, f.engineer))["datasets"].size() == 1);

    // 只检查时要等网站，等的时候照样能传图片。
    int put = 0;
    f.while_checking = [&] {
        httplib::Client other("127.0.0.1", f.server->port());
        other.set_read_timeout(std::chrono::seconds(3));
        const auto reply = other.Put(datasets + "/a/files?path=1.png", f.engineer, "x",
                                     "application/octet-stream");
        put = reply ? reply->status : 0;
    };
    CHECK(f.post(only_check)->status == 200 && put == 204);
    f.while_checking = nullptr;

    std::vector<std::string> audit;
    for (const auto& e : readAuditFile(f.data_dir / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 13, "training.env_") == 0) {
            audit.push_back(action.substr(13) + " " + e["result"].get<std::string>());
        }
    }
    CHECK(!audit.empty() && audit.back() == "delete ok");
}

}  // namespace

int main() {
    testGpuLine();
    testProxy();
    testTools();
    testTrainingDir();
    testInstall();
    if (g_failures.load() == 0) std::cout << "all training setup tests passed\n";
    return g_failures.load();
}
