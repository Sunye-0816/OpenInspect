// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库（docs/api/service-api.md 3.18）的测试。退出码 = 失败的检查数。
// 1. ModelLibrary：直接拷进来的模型、有问题的模型、导入（重名、内容不对时文件还在）、删除、清理。
// 2. 起服务调接口：上传 → 导入 → 列出 → 下载 → 被流程用着时不能删 → 删除；角色、审计日志、
//    models_changed。
#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "config_files.h"
#include "model_library.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::station::ModelInfo;
using oi::station::ModelLibrary;

const std::string kOctet = "application/octet-stream";

std::string modelJsonText(const std::string& name, const Json& changes = Json::object()) {
    Json j = {{"name", name},        {"task", "detect"},   {"architecture", "rf-detr-nano"},
              {"license", "MIT"},    {"input_width", 384}, {"input_height", 384},
              {"classes", {"划痕"}}, {"schema_version", 2}};
    j.update(changes);
    return j.dump(2);
}

void writeModel(const fs::path& dir, const std::string& name, const Json& changes = Json::object(),
                const std::string& onnx = "onnx") {
    fs::create_directories(dir);
    writeFile(dir / "model.onnx", onnx);
    writeFile(dir / "model.json", modelJsonText(name, changes));
}

std::vector<std::string> namesOf(const std::vector<ModelInfo>& models) {
    std::vector<std::string> names;
    for (const auto& m : models) names.push_back(m.name);
    std::sort(names.begin(), names.end());
    return names;
}

std::size_t entriesIn(const fs::path& dir) {
    std::error_code ec;
    std::size_t n = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}

void testLibrary() {
    TempDir dir;
    const fs::path root = dir.path / "models";
    ModelLibrary library(root.u8string());
    CHECK(library.list().empty());  // 目录还没建

    // 直接拷进来的。
    writeModel(root / fs::u8path("零件A"), "零件A", {{"source", "自己训练"}}, "12345");
    writeFile(root / fs::u8path("零件A") / "train_report.json", "{\"suggested_threshold\": 0.43}");
    writeFile(root / fs::u8path("零件A") / "checkpoint.pth", "pth");
    writeModel(root / "official", "official",
               {{"source", "rfdetr; development and testing only, do not ship"}});
    writeFile(root / "official" / "checkpoint.pth", "pth");
    writeModel(root / "flagged", "flagged", {{"evaluation_only", true}});
    writeModel(root / "broken", "broken", {{"task", "track"}});
    fs::create_directories(root / "half");
    writeFile(root / "half" / "model.json", modelJsonText("half"));
    fs::create_directories(root / "notes");  // 不是模型
    writeFile(root / "readme.txt", "x");
    writeModel(root / ".import-7", "x");
    CHECK(namesOf(library.list()) ==
          (std::vector<std::string>{"broken", "flagged", "half", "official", "零件A"}));

    ModelInfo m;
    CHECK(library.find("零件A", &m) && m.problem_code.empty() && m.meta["name"] == "零件A");
    CHECK(m.suggested_threshold && *m.suggested_threshold == 0.43 && m.can_continue &&
          !m.evaluation_only);
    CHECK(m.size_bytes == 5 + 3 + fs::file_size(root / fs::u8path("零件A") / "model.json") +
                              fs::file_size(root / fs::u8path("零件A") / "train_report.json"));
    CHECK(m.dir == oi::station::displayPath((root / fs::u8path("零件A")).u8string()));
    const auto age = std::chrono::system_clock::now() - m.time;
    CHECK(age > std::chrono::seconds(-5) && age < std::chrono::minutes(5));
    CHECK(library.find("official", &m) && m.evaluation_only && !m.can_continue &&
          !m.suggested_threshold);
    CHECK(library.find("flagged", &m) && m.evaluation_only);
    CHECK(library.find("broken", &m) && m.problem_code == "bad_model" && m.meta.is_null());
    CHECK(library.find("half", &m) && m.problem_code == "missing_file" && m.meta.is_null());
    for (const char* name : {"notes", "readme.txt", ".import-7", "..", ".", "", "../models"}) {
        CHECK(!library.find(name, &m));
    }

    // 只能下载三种文件。
    std::string path;
    CHECK(library.find("零件A", &m) && ModelLibrary::downloadPath(m, "model.onnx", &path) &&
          fileText(fs::u8path(path)) == "12345");
    CHECK(!ModelLibrary::downloadPath(m, "checkpoint.pth", &path));
    CHECK(!ModelLibrary::downloadPath(m, "../official/model.onnx", &path));
    CHECK(library.find("official", &m) &&
          !ModelLibrary::downloadPath(m, "train_report.json", &path));

    // 导入。内容不对、重名时上传的文件都还在，改好再导入不用重传。
    const fs::path in = dir.path / "in";
    fs::create_directories(in);
    writeFile(in / "1", "onnx");
    writeFile(in / "2", "{}");
    writeFile(in / "3", "[]");
    std::map<std::string, std::string> files = {{"model.onnx", (in / "1").u8string()},
                                                {"model.json", (in / "2").u8string()}};
    std::string reason;
    oi::Status st = library.import("新模型", files, &m, &reason);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && reason == "bad_model");
    writeFile(in / "2", modelJsonText("new"));
    files["train_report.json"] = (in / "3").u8string();
    st = library.import("新模型", files, &m, &reason);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && reason == "bad_model");
    writeFile(in / "3", "{}");
    st = library.import("a/b", files, &m, &reason);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && reason == "bad_name");
    for (const char* taken : {"official", "OFFICIAL", "notes", "readme.txt"}) {
        st = library.import(taken, files, &m, &reason);
        CHECK(st.code() == oi::StatusCode::kAlreadyExists && reason == "model_exists");
    }
    CHECK(entriesIn(in) == 3);
    CHECK(library.import("新模型", files, &m, &reason).ok() && reason.empty());
    CHECK(m.name == "新模型" && m.problem_code.empty() && m.report.is_object());
    CHECK(entriesIn(in) == 0 && entriesIn(root / fs::u8path("新模型")) == 3);
    // 挪到一半出错：已经挪走的挪回去，不留下半个模型。
    writeFile(in / "1", "onnx");
    writeFile(in / "2", modelJsonText("new"));
    files = {{"model.json", (in / "2").u8string()}, {"model.onnx", (in / "gone").u8string()}};
    CHECK(library.import("另一个", files, &m, &reason).code() == oi::StatusCode::kInternal);
    CHECK(fs::exists(in / "2") && !library.find("另一个", &m));

    // 删除；清掉做到一半的。
    bool removed = false;
    CHECK(library.remove("新模型", &removed).ok() && removed && !library.find("新模型", &m));
    CHECK(library.remove("新模型", &removed).ok() && !removed);
    CHECK(library.remove("notes", &removed).ok() && !removed && fs::exists(root / "notes"));
    CHECK(fs::exists(root / ".import-7"));
    library.cleanUp();
    CHECK(!fs::exists(root / ".import-7") && namesOf(library.list()).size() == 5);
}

// 上传一个文件，返回编号；失败时返回空。
std::string uploadId(httplib::Client& cli, const httplib::Headers& who, const std::string& bytes) {
    const Json j = parseBody(cli.Post("/api/v1/uploads", who, bytes, kOctet));
    return j.is_object() && j.contains("upload") ? j["upload"].value("id", "") : "";
}

void testServer() {
    TempDir dir;
    // 工位 top 的流程用相对路径指着模型 零件A，side 的流程用绝对路径指着 other。
    const fs::path flows = dir.path / "flows";
    fs::create_directories(flows);
    const auto flowText = [](const std::string& model_path) {
        Json node = {{"id", "detect"}, {"op", "detect.rf_detr"}, {"params", Json::object()}};
        node["params"]["model_path"] = model_path;
        node["params"]["threshold"] = 0.5;
        return Json({{"format", "openinspect.flow"}, {"nodes", Json::array({node})}}).dump();
    };
    writeFile(flows / "top.json", flowText("../models/零件A/model.onnx"));
    writeFile(flows / "side.json",
              flowText((dir.path / "models" / "other" / "model.onnx").u8string()));
    Json top = station("top", "cam_a"), side = station("side", "cam_b"),
         bad = station("bad", "cam_c");
    top["flow"] = "flows/top.json";
    side["flow"] = "flows/side.json";
    bad["flow"] = "flows/没有.json";
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {top, side, bad});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const httplib::Headers eng = bearer(loginToken(cli, "zhang"));
    const httplib::Headers viewer = bearer(loginToken(cli, "wang"));
    const std::string models = "/api/v1/models", uploads = "/api/v1/uploads";
    const std::string part_a = models + "/%E9%9B%B6%E4%BB%B6A";

    auto ws = connectEvents(server.port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    // 导入。
    const std::string onnx(100000, 'x');
    const std::string onnx_id = uploadId(cli, eng, onnx);
    const std::string meta_id = uploadId(cli, eng, modelJsonText("零件A"));
    const std::string report_id = uploadId(cli, eng, "{\"suggested_threshold\": 0.3}");
    CHECK(!onnx_id.empty() && !meta_id.empty() && !report_id.empty());
    const auto post = [&](const httplib::Headers& who, const Json& body) {
        return cli.Post(models, who, body.dump(), "application/json");
    };
    const Json good = {
        {"name", "零件A"},
        {"files",
         {{"model.onnx", onnx_id}, {"model.json", meta_id}, {"train_report.json", report_id}}}};
    checkError(post(viewer, good), 403, "PermissionDenied", "", "viewer import");
    checkError(post(eng, {{"name", "a"}}), 400, "InvalidArgument", "", "no files");
    checkError(post(eng, {{"name", "a"}, {"files", {{"model.onnx", onnx_id}}}}), 400,
               "InvalidArgument", "", "no model.json");
    checkError(post(eng, {{"name", "a"}, {"files", {{"model.onnx", onnx_id}, {"x.pth", "1"}}}}),
               400, "InvalidArgument", "", "other file");
    checkError(
        post(eng, {{"name", "a"}, {"files", {{"model.onnx", onnx_id}, {"model.json", onnx_id}}}}),
        400, "InvalidArgument", "", "same upload twice");
    checkError(
        post(eng, {{"name", "a"}, {"files", {{"model.onnx", onnx_id}, {"model.json", "gone"}}}}),
        404, "NotFound", "upload_not_found", "no upload");
    Json renamed = good;
    renamed["name"] = "../x";
    checkError(post(eng, renamed), 400, "InvalidArgument", "bad_name", "bad model name");
    CHECK(entriesIn(data_dir / "uploads") == 3);
    auto res = post(eng, good);
    CHECK(res && res->status == 200);
    const Json model = parseBody(res)["model"];
    CHECK(model["name"] == "零件A" && model["problem"].is_null() &&
          model["evaluation_only"] == false && model["suggested_threshold"] == 0.3 &&
          model["can_continue"] == false && model["meta"]["name"] == "零件A" &&
          model["used_by"] == Json({"top"}) && !model.contains("report"));
    CHECK(model["path"] ==
          oi::station::displayPath(
              (dir.path / "models" / fs::u8path("零件A") / "model.onnx").u8string()));
    CHECK(entriesIn(data_dir / "uploads") == 0);
    Json j = nextMessageOfType(*ws, "models_changed");
    CHECK(j["model"] == "零件A" && j["change"] == "added" && j["by"] == "zhang" &&
          j["time"].is_string());

    // 列出、详情，本机不登录也能看；下载要工程师。
    writeModel(dir.path / "models" / "other", "other");
    j = parseBody(cli.Get(models));
    CHECK(j["models"].size() == 2);
    for (const auto& item : j["models"]) {
        if (item["name"] == "零件A") CHECK(item == model);
        if (item["name"] == "other") CHECK(item["used_by"] == Json({"side"}));
    }
    j = parseBody(cli.Get(part_a));
    CHECK(j["model"]["report"] == Json({{"suggested_threshold", 0.3}}));
    checkError(cli.Get(models + "/nope"), 404, "NotFound", "model_not_found", "no model");
    checkError(cli.Get(models + "/a%3Ab"), 400, "InvalidArgument", "bad_name", "bad name");
    checkError(cli.Get(part_a + "/files/model.onnx", viewer), 403, "PermissionDenied", "",
               "viewer download");
    res = cli.Get(part_a + "/files/model.onnx", eng);
    CHECK(res && res->status == 200 && res->get_header_value("Content-Type") == kOctet &&
          res->body == onnx);
    checkError(cli.Get(part_a + "/files/checkpoint.pth", eng), 404, "NotFound", "file_not_found",
               "other file");

    // 流程在用，不能删；流程换掉以后能删。
    checkError(cli.Delete(part_a, viewer), 403, "PermissionDenied", "", "viewer delete");
    res = cli.Delete(part_a, eng);
    checkError(res, 409, "FailedPrecondition", "model_in_use", "in use");
    CHECK(parseBody(res)["used_by"] == Json({"top"}));
    writeFile(flows / "top.json", flowText("../models/other/model.onnx"));
    j = parseBody(cli.Get(models + "/other"));
    CHECK(j["model"]["used_by"] == Json({"top", "side"}));
    for (int i = 0; i < 2; ++i) {
        res = cli.Delete(part_a, eng);
        CHECK(res && res->status == 204);
    }
    checkError(cli.Delete(models + "/a%3Ab", eng), 400, "InvalidArgument", "bad_name",
               "delete bad name");
    j = nextMessageOfType(*ws, "models_changed");
    CHECK(j["model"] == "零件A" && j["change"] == "deleted");
    CHECK(!fs::exists(dir.path / "models" / fs::u8path("零件A")));

    // 审计日志：失败的也记。
    std::vector<std::string> audit;
    for (const auto& e : readAuditFile(data_dir / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 6, "model.") == 0) {
            audit.push_back(action + " " + e["target"].get<std::string>() + " " +
                            e["result"].get<std::string>());
        }
    }
    CHECK(audit == (std::vector<std::string>{
                       "model.import a NotFound", "model.import ../x InvalidArgument",
                       "model.import 零件A ok", "model.delete 零件A FailedPrecondition",
                       "model.delete 零件A ok"}));
    ws->close();
    server.stop();
}

}  // namespace

int main() {
    testLibrary();
    testServer();
    if (g_failures.load() == 0) std::cout << "all oi_station model tests passed\n";
    return g_failures.load();
}
