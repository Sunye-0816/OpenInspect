// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练环境的状态和数据集（docs/api/service-api.md 3.19、3.20）的测试。退出码 = 失败的检查数。
// 1. 数据集里的路径规则。
// 2. DatasetStore：新建、放文件、个数上限、检查结果什么时候算数、删除、清理。
// 3. training.json 的各种情况，磁盘快满了。
// 4. 起服务调接口：没装训练环境、新建、放文件、列出、删除；角色、审计日志。
#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "config_files.h"
#include "dataset_store.h"
#include "run_test_support.h"
#include "station_server.h"
#include "training_service.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::DatasetInfo;
using oi::station::datasetJson;
using oi::station::DatasetStore;

const std::string kOctet = "application/octet-stream";

// 在数据目录里写一份装好的训练环境，返回训练目录。
fs::path installTraining(const fs::path& data_dir, const Json& changes = Json::object()) {
    const fs::path dir = data_dir / fs::u8path("训练");
    fs::create_directories(dir / "env");
    writeFile(dir / "env" / "python", "python");
    Json j = {{"format", "openinspect.training"},
              {"version", 1},
              {"dir", dir.u8string()},
              {"python", "env/python"},
              {"packages", "p1"},
              {"source", "official"},
              {"versions", {{"torch", "2.16.0"}}},
              {"devices", Json::array({{{"id", "cuda"}, {"name", "GPU"}}})}};
    j.update(changes);
    writeFile(data_dir / "training.json", j.dump());
    return dir;
}

void testPaths() {
    const auto labeled = [](const std::string& path) {
        return oi::station::isValidDatasetPath("labeled", path);
    };
    const auto good_defect = [](const std::string& path) {
        return oi::station::isValidDatasetPath("good_defect", path);
    };
    for (const char* path : {"a.jpg", "images/0001.JPG", "图片/左 侧/a.b.png", "a/b/c/d.json",
                             "labels/0001.txt", "x.bmp", "x.pgm", "x.ppm", "x.jpeg"}) {
        CHECK(labeled(path));
    }
    for (const char* path :
         {"", "a", "a.exe", "a.jpg.exe", "/a.jpg", "a//b.jpg", "a/", "../a.jpg", "a/../b.jpg",
          "./a.jpg", ".a.jpg", "a\\b.jpg", "C:/a.jpg", "a/b/c/d/e.jpg", "CON.jpg", "a/nul.txt",
          "a.jpg.", "jpg", "\xff.jpg"}) {
        CHECK(!labeled(path));
    }
    CHECK(good_defect("good/1.png") && good_defect("defect/划痕/1.png"));
    CHECK(!good_defect("1.png") && !good_defect("images/1.png") && !good_defect("Good/1.png"));
}

void testStore() {
    TempDir dir;
    const fs::path root = dir.path / "datasets";
    DatasetStore store(root.u8string());
    CHECK(store.list().empty());  // 目录还没建

    DatasetInfo info;
    std::string reason;
    CHECK(store.create("零件A", "labeled", &info, &reason).ok());
    CHECK(info.name == "零件A" && info.kind == "labeled" && info.state == "unchecked" &&
          info.file_count == 0 && info.size_bytes == 0 && info.check.is_null());
    const auto age = std::chrono::system_clock::now() - info.time;
    CHECK(age > std::chrono::seconds(-5) && age < std::chrono::minutes(5));
    CHECK(store.create("a/b", "labeled", &info, &reason).code() == StatusCode::kInvalidArgument &&
          reason == "bad_name");
    CHECK(store.create("b", "other", &info, &reason).code() == StatusCode::kInvalidArgument &&
          reason.empty());
    CHECK(store.create("Part", "good_defect", &info, &reason).ok());
    CHECK(store.create("part", "labeled", &info, &reason).code() == StatusCode::kAlreadyExists &&
          reason == "dataset_exists");

    // 放文件：同一个路径的换掉；目录和文件不能互相顶掉。
    const auto put = [&](const std::string& name, const std::string& path,
                         const std::string& bytes) {
        return store.putFile(name, path, bytes, &reason);
    };
    CHECK(put("零件A", "images/划痕 1.png", "12345").ok());
    CHECK(put("零件A", "images/划痕 1.png", "123").ok());
    CHECK(put("零件A", "labels/划痕 1.txt", "0 1 1 1 1").ok());
    CHECK(fileText(root / fs::u8path("零件A/files/images/划痕 1.png")) == "123");
    CHECK(store.find("零件A", &info) && info.file_count == 2 && info.size_bytes == 12);
    CHECK(put("没有", "a.png", "1").code() == StatusCode::kNotFound &&
          reason == "dataset_not_found");
    CHECK(put("..", "a.png", "1").code() == StatusCode::kNotFound);
    CHECK(put("零件A", "../a.png", "1").code() == StatusCode::kInvalidArgument &&
          reason == "bad_path");
    CHECK(put("Part", "images/a.png", "1").code() == StatusCode::kInvalidArgument);
    CHECK(put("零件A", "a.png/b.png", "1").ok());
    CHECK(put("零件A", "a.png", "1").code() == StatusCode::kInvalidArgument &&
          reason == "bad_path");
    CHECK(put("零件A", "a.png/b.png/c.png", "1").code() == StatusCode::kInvalidArgument &&
          reason == "bad_path");

    // 检查的结果：文件变了就不算数，直接拷进去的也算变。
    CHECK(store.find("零件A", &info));
    const Json result = {{"summary", {{"images", 2}}},
                         {"problem_count", 1},
                         {"problems", Json::array({{{"code", "bad_box"}}})}};
    CHECK(store.saveCheck("零件A", info.fingerprint, true, result).ok());
    CHECK(store.find("零件A", &info) && info.state == "ready");
    Json j = datasetJson(info, true);
    CHECK(j["summary"]["images"] == 2 && j["problem_count"] == 1 && j["problems"].size() == 1);
    CHECK(!datasetJson(info, false).contains("problems"));
    CHECK(store.saveCheck("零件A", info.fingerprint, false, result).ok());
    CHECK(store.find("零件A", &info) && info.state == "invalid");
    writeFile(root / fs::u8path("零件A/files/images/2.png"), "1");
    CHECK(store.find("零件A", &info) && info.state == "unchecked");
    j = datasetJson(info, true);
    CHECK(j["summary"].is_null() && j["problem_count"] == 0 && j["problems"].empty());
    // 检查的时候文件变了：结果存下来也不算数。
    const std::string before = info.fingerprint;
    CHECK(put("零件A", "images/3.png", "1").ok());
    CHECK(store.saveCheck("零件A", before, true, result).ok());
    CHECK(store.find("零件A", &info) && info.state == "unchecked");
    CHECK(store.saveCheck("没有", before, true, result).code() == StatusCode::kNotFound);

    // 在资源管理器里改名、换成一样大的旧文件：个数、总大小、最新的时间都没变，也要重新检查。
    const auto recheck = [&] {
        CHECK(store.find("零件A", &info));
        CHECK(store.saveCheck("零件A", info.fingerprint, true, result).ok());
        CHECK(store.find("零件A", &info) && info.state == "ready");
    };
    const fs::path images = root / fs::u8path("零件A/files/images");
    recheck();
    fs::rename(images / "2.png", images / "02.png");
    CHECK(store.find("零件A", &info) && info.state == "unchecked");
    recheck();
    writeFile(images / "02.png", "2");
    fs::last_write_time(images / "02.png",
                        fs::last_write_time(images / "3.png") - std::chrono::hours(1));
    CHECK(store.find("零件A", &info) && info.state == "unchecked");

    // 几个线程一起放。
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            std::string why;
            for (int i = 0; i < 25; ++i) {
                const std::string path =
                    "good/" + std::to_string(t) + "-" + std::to_string(i) + ".png";
                CHECK(store.putFile("Part", path, "x", &why).ok());
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(store.find("Part", &info) && info.file_count == 100);

    // 最近有改动的在前；坏的、放了一半的不列出来。
    writeFile(root / "readme.txt", "x");
    fs::create_directories(root / "empty");
    fs::create_directories(root / ".tmp-7" / "files");
    writeFile(root / ".tmp-7" / "dataset.json", "{\"kind\": \"labeled\"}");
    writeFile(root / "Part" / ".tmp-file-9", "half");
    fs::last_write_time(root / fs::u8path("零件A/files/images/3.png"),
                        fs::file_time_type::clock::now() + std::chrono::hours(1));
    std::vector<DatasetInfo> all = store.list();
    CHECK(all.size() == 2 && all[0].name == "零件A" && all[1].name == "Part");
    store.cleanUp();
    CHECK(!fs::exists(root / ".tmp-7") && !fs::exists(root / "Part" / ".tmp-file-9") &&
          fs::exists(root / "empty") && store.list().size() == 2);

    // 名字写错大小写不会删错。
    bool removed = true;
    CHECK(store.remove("PART", &removed).ok() && !removed);
    CHECK(store.remove("..", &removed).ok() && !removed);
    CHECK(store.remove("Part", &removed).ok() && removed && !fs::exists(root / "Part"));
    CHECK(store.remove("Part", &removed).ok() && !removed);
}

void testFileLimit() {
    TempDir dir;
    DatasetStore store(dir.path.u8string(), 3);
    DatasetInfo info;
    std::string reason;
    CHECK(store.create("a", "labeled", &info, &reason).ok());
    const fs::path files = dir.path / "a" / "files";
    writeFile(files / "1.txt", "");  // 直接拷进去的也算
    writeFile(files / "2.txt", "");
    CHECK(store.putFile("a", "last.txt", "1", &reason).ok());
    CHECK(store.putFile("a", "more.txt", "1", &reason).code() == StatusCode::kFailedPrecondition &&
          reason == "too_many_files");
    CHECK(store.putFile("a", "last.txt", "22", &reason).ok());  // 换掉已有的不算多
    CHECK(store.find("a", &info) && info.file_count == 3);
    CHECK(!fs::exists(files / "more.txt"));
    // 删掉重建以后从头数。
    bool removed = false;
    CHECK(store.remove("a", &removed).ok() && removed);
    CHECK(store.create("a", "labeled", &info, &reason).ok());
    CHECK(store.putFile("a", "more.txt", "1", &reason).ok());
}

void testEnvironment() {
    TempDir dir;
    const std::string data_dir = dir.path.u8string();
    const auto read = [&] {
        oi::station::TrainingTools tools;
        tools.packages = "p1";
        return oi::station::readTrainingEnvironment(data_dir, tools);
    };
    CHECK(oi::station::readTrainingEnvironment("", {}).state == "unavailable");
    auto env = read();
    CHECK(env.state == "unavailable" && env.error.ok() &&
          env.dir == oi::station::displayPath((dir.path / "training").u8string()));

    const fs::path training = installTraining(dir.path);
    env = read();
    CHECK(env.state == "ready" && env.error.ok() && env.source == "official" &&
          env.versions["torch"] == "2.16.0" && env.devices.size() == 1 &&
          env.dir == oi::station::displayPath(training.u8string()) &&
          fs::equivalent(fs::u8path(env.python), training / "env" / "python"));
    installTraining(dir.path, {{"packages", "p0"}});
    CHECK(read().state == "outdated");
    installTraining(dir.path, {{"python", ""}});  // 删掉了环境，或者没装完
    env = read();
    CHECK(env.state == "unavailable" && env.error.ok() && env.has_dir && env.python.empty());
    installTraining(dir.path, {{"python", "env/没有"}});
    env = read();
    CHECK(env.state == "broken" && env.error.code() == StatusCode::kNotFound);
    for (const Json& change : {Json{{"format", "x"}}, Json{{"version", 2}}, Json{{"version", "1"}},
                               Json{{"dir", "训练"}}, Json{{"dir", 1}}}) {
        installTraining(dir.path, change);
        env = read();
        CHECK(env.state == "broken" && env.error.code() == StatusCode::kInvalidArgument);
    }
    for (const char* text : {"", "[]", "{"}) {
        writeFile(dir.path / "training.json", text);
        CHECK(read().state == "broken");
    }

    // 磁盘快满了。
    installTraining(dir.path);
    oi::station::TrainingServiceOptions options;
    options.data_dir = data_dir;
    options.tools.packages = "p1";
    options.keep_free_bytes = 100;
    options.free_bytes = [](const std::string&) { return std::uint64_t{104}; };
    oi::station::TrainingService service(options);
    CHECK(service.environmentJson()["free_bytes"] == 104);
    Json out;
    std::string reason;
    CHECK(service.createDataset("a", "labeled", &out, &reason).ok());
    CHECK(service.putDatasetFile("a", "1.png", "1234", &reason).ok());
    CHECK(service.putDatasetFile("a", "2.png", "12345", &reason).code() ==
              StatusCode::kFailedPrecondition &&
          reason == "disk_full");
}

void testServer() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    fs::create_directories(data_dir);
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const httplib::Headers eng = bearer(loginToken(cli, "zhang"));
    const httplib::Headers viewer = bearer(loginToken(cli, "wang"));
    const std::string datasets = "/api/v1/training/datasets";
    const std::string part_a = datasets + "/%E9%9B%B6%E4%BB%B6A";
    const auto post = [&](const httplib::Headers& who, const Json& body) {
        return cli.Post(datasets, who, body.dump(), "application/json");
    };
    const auto put = [&](const httplib::Headers& who, const std::string& path,
                         const std::string& bytes) {
        return cli.Put(part_a + "/files?path=" + path, who, bytes, kOctet);
    };

    // 工控机：没装训练环境。
    Json j = parseBody(cli.Get("/api/v1/training"));
    CHECK(j["state"] == "unavailable" && j["error"].is_null() && j["free_bytes"] > 0 &&
          j["versions"] == Json::object() && j["devices"] == Json::array() &&
          j["source"].is_null() && j["dir"].is_string());
    checkError(cli.Get(datasets, eng), 409, "FailedPrecondition", "training_unavailable", "list");
    checkError(post(eng, {{"name", "零件A"}, {"kind", "labeled"}}), 409, "FailedPrecondition",
               "training_unavailable", "create");
    checkError(put(eng, "a.png", "1"), 409, "FailedPrecondition", "training_unavailable", "put");
    checkError(cli.Delete(part_a, eng), 409, "FailedPrecondition", "training_unavailable",
               "delete");

    // 装好以后不用重启服务。
    const fs::path training = installTraining(data_dir);
    j = parseBody(cli.Get("/api/v1/training"));
    CHECK(j["state"] == "ready" && j["devices"][0]["id"] == "cuda" && j["source"] == "official");
    checkError(cli.Get(datasets, viewer), 403, "PermissionDenied", "", "viewer list");
    CHECK(parseBody(cli.Get(datasets, eng)) == Json({{"datasets", Json::array()}}));
    checkError(post(eng, {{"name", "零件A"}}), 400, "InvalidArgument", "", "no kind");
    checkError(post(eng, {{"name", ".."}, {"kind", "labeled"}}), 400, "InvalidArgument", "bad_name",
               "bad name");
    auto res = post(eng, {{"name", "零件A"}, {"kind", "labeled"}});
    CHECK(res && res->status == 200);
    j = parseBody(res)["dataset"];
    CHECK(j["name"] == "零件A" && j["kind"] == "labeled" && j["state"] == "unchecked" &&
          j["size_bytes"] == 0 && j["time"].is_string() && j["summary"].is_null() &&
          j["problem_count"] == 0 && j["problems"] == Json::array());
    checkError(post(eng, {{"name", "零件A"}, {"kind", "labeled"}}), 409, "AlreadyExists",
               "dataset_exists", "exists");

    res = put(eng, "images/%E5%9B%BE%201.png", "12345");
    CHECK(res && res->status == 204);
    CHECK(fileText(training / fs::u8path("datasets/零件A/files/images/图 1.png")) == "12345");
    checkError(put(viewer, "a.png", "1"), 403, "PermissionDenied", "", "viewer put");
    checkError(put(eng, "..%2F..%2Fa.png", "1"), 400, "InvalidArgument", "bad_path", "escape");
    checkError(cli.Put(part_a + "/files", eng, "1", kOctet), 400, "InvalidArgument", "bad_path",
               "no path");
    checkError(cli.Put(datasets + "/nope/files?path=a.png", eng, "1", kOctet), 404, "NotFound",
               "dataset_not_found", "no dataset");
    j = parseBody(cli.Get(datasets, eng));
    CHECK(j["datasets"].size() == 1 && j["datasets"][0]["size_bytes"] == 5 &&
          !j["datasets"][0].contains("problems"));
    j = parseBody(cli.Get(part_a, eng));
    CHECK(j["dataset"]["size_bytes"] == 5 && j["dataset"].contains("problems"));
    checkError(cli.Get(datasets + "/nope", eng), 404, "NotFound", "dataset_not_found", "get");

    for (int i = 0; i < 2; ++i) {
        res = cli.Delete(part_a, eng);
        CHECK(res && res->status == 204);
    }
    CHECK(!fs::exists(training / fs::u8path("datasets/零件A")));

    std::vector<std::string> audit;
    for (const auto& e : readAuditFile(data_dir / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 9, "training.") == 0) {
            audit.push_back(action.substr(9) + " " + e["target"].get<std::string>() + " " +
                            e["result"].get<std::string>());
        }
    }
    CHECK(audit ==
          (std::vector<std::string>{
              "dataset_create 零件A FailedPrecondition", "dataset_delete 零件A FailedPrecondition",
              "dataset_create .. InvalidArgument", "dataset_create 零件A ok",
              "dataset_create 零件A AlreadyExists", "dataset_delete 零件A ok"}));
    server.stop();
}

}  // namespace

int main() {
    testPaths();
    testStore();
    testFileLimit();
    testEnvironment();
    testServer();
    if (g_failures.load() == 0) std::cout << "all oi_station dataset tests passed\n";
    return g_failures.load();
}
