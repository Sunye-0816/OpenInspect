// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 权重和训练任务的接口（docs/api/service-api.md 3.21、3.22）的测试，用假的训练程序 fake_child.cpp，
// 不用装 Python，也不下载权重。退出码 = 失败的检查数。
// 1. 起服务调接口：检查数据集、下载权重、训练、转换、提前结束、取消；和检测运行互斥；WebSocket、
//    审计日志；服务退出时正在跑的任务。
// 2. 磁盘不够、训练环境要更新时不能开始。
// 3. 一批图自动标（3.22 的 prelabel）。
// 4. 标注助手（3.24）：开、关、问，开始训练和运行时让路。
#include <httplib.h>

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "run_test_support.h"
#include "station_server.h"
#include "training_service.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::StationBusy;

const std::string kOctet = "application/octet-stream";
const std::string kTraining = "/api/v1/training";

Json say(const Json& message) {
    Json step;
    step["say"] = message;
    return step;
}

Json write(const std::string& file, const std::string& text) {
    return {{"write", file}, {"text", text}};
}

Json result(const Json& value) { return say({{"type", "result"}, {"result", value}}); }

const Json kWait = {{"wait", "stop"}};

Json modelFiles(const std::string& architecture, int size = 384) {
    const Json meta = {{"name", "x"},         {"task", "detect"},    {"architecture", architecture},
                       {"license", "MIT"},    {"input_width", size}, {"input_height", size},
                       {"classes", {"划痕"}}, {"schema_version", 2}};
    return Json::array({write("model.onnx", "onnx"), write("model.json", meta.dump()),
                        write("checkpoint.pth", "pth"),
                        write("train_report.json", "{\"suggested_threshold\": 0.4}"),
                        result(Json::object())});
}

const Json kCheckOk = Json::array({write("coco/annotations.json", "{}"),
                                   result({{"ok", true},
                                           {"summary", {{"images", 3}, {"has_polygons", false}}},
                                           {"problem_count", 0},
                                           {"problems", Json::array()}})});

struct Fixture {
    TempDir dir;
    fs::path data_dir = dir.path / "data";
    fs::path training = data_dir / fs::u8path("训练");
    std::unique_ptr<oi::station::StationServer> server;
    std::unique_ptr<httplib::Client> cli;
    httplib::Headers eng, viewer;

    Fixture() {
        const fs::path station_path = dir.path / "station.json";
        writeStationFile(station_path, {station("top", "cam_a")});
        writeUsersFile(dir.path / "users.json");
        fs::create_directories(data_dir);
        oi::station::StationServerOptions options;
        options.station_file = station_path.u8string();
        options.users_file = (dir.path / "users.json").u8string();
        options.data_dir = data_dir.u8string();
        server = std::make_unique<oi::station::StationServer>(testRegistry(), options);
        CHECK(server->start("127.0.0.1", 0).ok());
        cli = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        eng = bearer(loginToken(*cli, "zhang"));
        viewer = bearer(loginToken(*cli, "wang"));
    }
    void install() {
        fs::create_directories(training / "jobs");
        const Json j = {{"format", "openinspect.training"},
                        {"version", 1},
                        {"dir", training.u8string()},
                        {"python", OI_FAKE_CHILD_PATH},
                        {"source", "china"},
                        {"proxy", "http://10.0.0.1:8080"}};
        writeFile(data_dir / "training.json", j.dump());
    }
    httplib::Result post(const Json& body) {
        return cli->Post(kTraining + "/jobs", eng, body.dump(), "application/json");
    }
    // 按 script 跑一个任务，返回编号。
    std::int64_t start(const Json& body, const Json& script) {
        writeFile(training / "jobs" / "script.json", script.dump());
        const auto res = post(body);
        CHECK(res && res->status == 202);
        if (!res || res->status != 202) {
            std::cerr << (res ? res->body : "no reply") << "\n";
            return 0;
        }
        const Json job = parseBody(res)["job"];
        CHECK(job["state"] == "running" && job["request"]["kind"] == body["kind"]);
        return job["id"].get<std::int64_t>();
    }
    std::string path(std::int64_t id) const { return kTraining + "/jobs/" + std::to_string(id); }
    Json job(std::int64_t id) { return parseBody(cli->Get(path(id)))["job"]; }
    Json waitForEnd(std::int64_t id) {
        CHECK(waitUntil([&] { return job(id)["state"] != "running"; }));
        return job(id);
    }
    Json workerFile(std::int64_t id) const {
        return Json::parse(fileText(training / "jobs" / std::to_string(id) / "worker.json"));
    }
    void refused(const Json& body, int status, const std::string& code, const std::string& reason) {
        checkError(post(body), status, code, reason, body.dump());
    }
};

void testServer() {
    Fixture f;
    httplib::Client& cli = *f.cli;
    const std::string datasets = kTraining + "/datasets";
    const Json check = {{"kind", "check_dataset"}, {"dataset", "a"}};
    const Json train = {{"kind", "train"},  {"model", "零件A"},
                        {"task", "detect"}, {"variant", "nano"},
                        {"dataset", "a"},   {"init", {{"weights", "dinov2-small"}}}};

    // 没装训练环境。
    CHECK(parseBody(cli.Get(kTraining + "/jobs")) ==
          Json({{"jobs", Json::array()}, {"more", false}}));
    checkError(cli.Get(f.path(1)), 404, "NotFound", "job_not_found", "no job");
    checkError(cli.Get(kTraining + "/weights", f.eng), 409, "FailedPrecondition",
               "training_unavailable", "weights");
    f.refused(check, 409, "FailedPrecondition", "training_unavailable");
    f.install();
    CHECK(parseBody(cli.Get(kTraining))["state"] == "ready");

    auto ws = connectEvents(f.server->port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    // 检查数据集：检查时不能动，取消以后还是没检查。
    f.refused(check, 404, "NotFound", "dataset_not_found");
    CHECK(cli.Post(datasets, f.eng, R"({"name": "a", "kind": "labeled"})", "application/json")
              ->status == 200);
    const auto put = [&] { return cli.Put(datasets + "/a/files?path=1.png", f.eng, "x", kOctet); };
    CHECK(put()->status == 204);
    f.refused(train, 409, "FailedPrecondition", "dataset_not_ready");
    std::int64_t id = f.start(check, Json::array({kWait}));
    CHECK(id == 1 && parseBody(cli.Get(datasets + "/a", f.eng))["dataset"]["state"] == "checking" &&
          parseBody(cli.Get(datasets, f.eng))["datasets"][0]["state"] == "checking");
    checkError(put(), 409, "FailedPrecondition", "job_running", "put while checking");
    checkError(cli.Delete(datasets + "/a", f.eng), 409, "FailedPrecondition", "job_running",
               "delete while checking");
    f.refused(check, 409, "FailedPrecondition", "job_running");
    checkError(cli.Delete(f.path(id), f.viewer), 403, "PermissionDenied", "", "viewer cancel");
    checkError(cli.Post(f.path(id) + "/stop", f.eng), 409, "FailedPrecondition", "cannot_stop",
               "stop a check");
    for (int i = 0; i < 2; ++i) CHECK(cli.Delete(f.path(id), f.eng)->status == 204);
    CHECK(f.job(id)["state"] == "cancelled" &&
          parseBody(cli.Get(datasets + "/a", f.eng))["dataset"]["state"] == "unchecked");
    id = f.start(check, kCheckOk);
    Json j = f.waitForEnd(id);
    CHECK(j["state"] == "done" && j["result"] == Json({{"dataset", "a"}}) &&
          !j.contains("history"));
    j = parseBody(cli.Get(datasets + "/a", f.eng))["dataset"];
    CHECK(j["state"] == "ready" && j["summary"]["images"] == 3);
    CHECK(fs::exists(f.training / "datasets" / "a" / "coco" / "annotations.json"));
    CHECK(f.workerFile(id)["dataset"]["kind"] == "labeled");
    // 训练程序没给出结果。
    j = f.waitForEnd(f.start(check, Json::array({result({{"ok", 1}})})));
    CHECK(j["state"] == "failed");
    CHECK(parseBody(cli.Get(datasets + "/a", f.eng))["dataset"]["state"] == "ready");

    // 权重：从文件导入。
    f.refused(train, 409, "FailedPrecondition", "weights_missing");
    Json fetch = {{"kind", "fetch_weights"}, {"weights", "dinov2-small"}, {"upload", "gone"}};
    f.refused(fetch, 404, "NotFound", "upload_not_found");
    const std::string upload =
        parseBody(cli.Post("/api/v1/uploads", f.eng, "weights", kOctet))["upload"]["id"];
    fetch["upload"] = upload;
    id = f.start(
        fetch, Json::array({write("dinov2-small.safetensors", "weights"), result(Json::object())}));
    j = f.waitForEnd(id);
    CHECK(j["state"] == "done" && j["result"] == Json({{"weights", "dinov2-small"}}));
    j = f.workerFile(id);
    CHECK(j["source"] == "china" && j["proxy"] == "http://10.0.0.1:8080" &&
          j["weights"]["algorithm"] == "sha256" && j["upload"].is_string());
    CHECK(fs::is_empty(f.data_dir / "uploads"));
    j = parseBody(cli.Get(kTraining + "/weights", f.eng))["weights"];
    CHECK(j.size() == 19 && j[0]["id"] == "dinov2-small" && j[0]["state"] == "ready" &&
          j[0]["variant"].is_null() && j[1]["id"] == "d-fine-nano-coco" &&
          j[1]["variant"] == "d-fine-nano" && j[1]["tasks"] == Json({"detect"}) &&
          j[1]["size_bytes"] == 15278996 && j[1]["evaluation_only"] == false &&
          j[2]["id"] == "d-fine-small-coco" && j[2]["variant"] == "d-fine-small" &&
          j[2]["size_bytes"] == 41497620 && j[3]["id"] == "dinov2-reg-small" &&
          j[3]["tasks"] == Json({"anomaly"}) && j[6]["state"] == "missing" &&
          j[6]["size_bytes"].is_null() && j[6]["evaluation_only"] == true &&
          j[6]["download_url"].get<std::string>().rfind("https://", 0) == 0 &&
          !j[6].contains("gated"));
    CHECK(j[16]["id"] == "sam2.1-tiny" && j[16]["use"] == "annotate" && !j[16].contains("gated"));
    CHECK(j[18]["id"] == "sam3" && j[18]["gated"] == true &&
          j[18]["license"] == "LicenseRef-Meta-SAM" && j[18]["license_url"].is_string());

    // 训练：任务不合适的数据集、别的模型的起点。
    Json changed = train;
    changed["task"] = "segment";
    changed["variant"] = "seg-nano";
    f.refused(changed, 400, "InvalidArgument", "dataset_mismatch");
    changed = train;
    changed["options"] = {{"val_dataset", "b"}};
    f.refused(changed, 404, "NotFound", "dataset_not_found");
    changed = train;
    changed["init"] = {{"model", "没有"}};
    f.refused(changed, 404, "NotFound", "model_not_found");

    // 训练时不能开始运行，数据集不能动，权重不能删；提前结束以后模型进模型库。
    Json script = Json::array(
        {say({{"type", "progress"}, {"stage", "train"}, {"fraction", 0.5}, {"epoch", 1}}),
         say({{"type", "history"}, {"epoch", 1}, {"loss", 3.5}}), kWait});
    for (const auto& step : modelFiles("rf-detr-nano")) script.push_back(step);
    id = f.start(train, script);
    checkError(cli.Post("/api/v1/run/start", f.eng), 409, "FailedPrecondition", "job_running",
               "run while training");
    checkError(put(), 409, "FailedPrecondition", "job_running", "put while training");
    checkError(cli.Delete(kTraining + "/weights/dinov2-small", f.eng), 409, "FailedPrecondition",
               "job_running", "delete weights while training");
    CHECK(waitUntil([&] { return f.job(id)["history"].size() == 1; }));
    const auto stopped = cli.Post(f.path(id) + "/stop", f.eng);
    CHECK(stopped && stopped->status == 202 && parseBody(stopped)["job"]["stopping"] == true);
    j = f.waitForEnd(id);
    CHECK(j["state"] == "done" && j["result"] == Json({{"model", "零件A"}}) &&
          j["request"]["options"]["epochs"] == 100 && j["request"]["license"] == "Apache-2.0" &&
          j["request"]["source"].is_null());
    j = nextMessageOfType(*ws, "models_changed");
    CHECK(j["model"] == "零件A" && j["change"] == "added" && j["by"] == "zhang");
    j = parseBody(cli.Get("/api/v1/models/%E9%9B%B6%E4%BB%B6A"))["model"];
    CHECK(j["problem"].is_null() && j["can_continue"] == true && j["suggested_threshold"] == 0.4);
    j = f.workerFile(id);
    CHECK(j["name"] == "零件A" && j["dataset"]["name"] == "a" && j["val_dataset"].is_null() &&
          fileText(fs::u8path(j["init"]["weights"].get<std::string>())) == "weights" &&
          j["options"]["batch_size"] == 8 && j["license"] == "Apache-2.0");
    f.refused(train, 409, "AlreadyExists", "model_exists");

    // 接着自己的模型训练：尺寸要一样；许可证照原来的。训练时名字被别人占了，换个名字。
    changed = train;
    changed["model"] = "b";
    changed["init"] = {{"model", "零件A"}};
    changed["variant"] = "small";
    f.refused(changed, 400, "InvalidArgument", "cannot_continue");
    changed["variant"] = "nano";
    script = modelFiles("rf-detr-nano");
    script.insert(script.begin(), kWait);
    script.insert(script.begin(), say({{"type", "history"}, {"epoch", 1}}));
    script.insert(script.begin(), say({{"type", "progress"}, {"stage", "train"}}));
    id = f.start(changed, script);
    fs::create_directories(f.dir.path / "models" / "b");
    CHECK(waitUntil([&] { return cli.Post(f.path(id) + "/stop", f.eng)->status == 202; }));
    j = f.waitForEnd(id);
    CHECK(j["result"] == Json({{"model", "b-2"}}) && j["request"]["license"] == "MIT");
    CHECK(fileText(fs::u8path(f.workerFile(id)["init"]["checkpoint"].get<std::string>())) == "pth");
    // 名字已经是最长的（64 个字），加不下“-2”：截掉末尾的字，不能白训练。
    std::string longest;
    for (int i = 0; i < 64; ++i) longest += "件";
    Json renamed = changed;
    renamed["model"] = longest;
    id = f.start(renamed, script);
    fs::create_directories(f.dir.path / "models" / fs::u8path(longest));
    CHECK(waitUntil([&] { return cli.Post(f.path(id) + "/stop", f.eng)->status == 202; }));
    CHECK(f.waitForEnd(id)["result"] ==
          Json({{"model", longest.substr(0, 62 * std::string("件").size()) + "-2"}}));

    // D-FINE：用自己的 COCO 权重；接着训练按 architecture 认结构（不加 rf-detr-
    // 前缀），不同结构拒绝。
    Json dfine = {{"kind", "train"},  {"model", "dfine-1"},
                  {"task", "detect"}, {"variant", "d-fine-nano"},
                  {"dataset", "a"},   {"init", {{"weights", "d-fine-nano-coco"}}}};
    f.refused(dfine, 409, "FailedPrecondition", "weights_missing");
    writeFile(f.training / "weights" / "d-fine-nano-coco.safetensors", "dfine-coco");
    id = f.start(dfine, modelFiles("d-fine-nano", 640));
    j = f.waitForEnd(id);
    CHECK(j["state"] == "done" && j["result"] == Json({{"model", "dfine-1"}}));
    j = f.workerFile(id);
    CHECK(j["variant"] == "d-fine-nano" &&
          fileText(fs::u8path(j["init"]["weights"].get<std::string>())) == "dfine-coco");
    Json dfine_cont = dfine;
    dfine_cont["model"] = "dfine-2";
    dfine_cont["init"] = {{"model", "零件A"}};
    f.refused(dfine_cont, 400, "InvalidArgument", "cannot_continue");
    dfine_cont["init"] = {{"model", "dfine-1"}};
    dfine_cont["variant"] = "d-fine-small";
    f.refused(dfine_cont, 400, "InvalidArgument", "cannot_continue");
    dfine_cont["variant"] = "nano";
    f.refused(dfine_cont, 400, "InvalidArgument", "cannot_continue");
    dfine_cont["variant"] = "d-fine-nano";
    id = f.start(dfine_cont, modelFiles("d-fine-nano", 640));
    j = f.waitForEnd(id);
    CHECK(j["state"] == "done" && j["result"] == Json({{"model", "dfine-2"}}) &&
          j["request"]["license"] == "MIT");
    CHECK(fileText(fs::u8path(f.workerFile(id)["init"]["checkpoint"].get<std::string>())) == "pth");

    // 缺陷检测：数据集要是良品图的，用哪个编码器看尺寸；不能提前结束。
    Json anomaly = {{"kind", "train"},    {"model", "缺陷"}, {"task", "anomaly"},
                    {"variant", "small"}, {"dataset", "a"},  {"options", {{"max_steps", 10}}}};
    f.refused(anomaly, 400, "InvalidArgument", "dataset_mismatch");
    CHECK(cli.Post(datasets, f.eng, R"({"name": "g", "kind": "good_defect"})", "application/json")
              ->status == 200);
    CHECK(cli.Put(datasets + "/g/files?path=good/1.png", f.eng, "x", kOctet)->status == 204);
    CHECK(f.waitForEnd(f.start({{"kind", "check_dataset"}, {"dataset", "g"}}, kCheckOk))["state"] ==
          "done");
    anomaly["dataset"] = "g";
    Json patchcore = {{"kind", "train"},
                      {"model", "良品比对"},
                      {"task", "anomaly"},
                      {"variant", "patchcore-small"},
                      {"dataset", "g"}};
    f.refused(anomaly, 409, "FailedPrecondition", "weights_missing");
    f.refused(patchcore, 409, "FailedPrecondition", "weights_missing");
    writeFile(f.training / "weights" / "dinov2-reg-small.safetensors", "encoder");
    script = modelFiles("rf-detr-nano");
    script.insert(script.begin(), kWait);
    script.insert(script.begin(), say({{"type", "history"}, {"step", 1}, {"loss", 1.5}}));
    script.insert(script.begin(), say({{"type", "progress"}, {"stage", "train"}}));
    id = f.start(anomaly, script);
    CHECK(waitUntil([&] { return f.job(id)["history"].size() == 1; }));
    checkError(cli.Post(f.path(id) + "/stop", f.eng), 409, "FailedPrecondition", "cannot_stop",
               "stop an anomaly training");
    j = f.workerFile(id);
    CHECK(j["task"] == "anomaly" && j["options"]["max_steps"] == 10 &&
          j["dataset"]["name"] == "g" &&
          fileText(fs::u8path(j["init"]["weights"].get<std::string>())) == "encoder");
    CHECK(cli.Delete(f.path(id), f.eng)->status == 204);

    // 良品比对：共用 dinov2-reg-small，没有步数和验证比例，没有曲线，不能提前结束。
    id = f.start(patchcore, Json::array({say({{"type", "progress"}, {"stage", "train"}}), kWait}));
    CHECK(waitUntil([&] { return f.job(id)["stage"] == "train"; }));
    CHECK(f.job(id)["history"].is_array() && f.job(id)["history"].empty());
    checkError(cli.Post(f.path(id) + "/stop", f.eng), 409, "FailedPrecondition", "cannot_stop",
               "stop a patchcore training");
    j = f.workerFile(id);
    CHECK(j["task"] == "anomaly" && j["variant"] == "patchcore-small" &&
          j["dataset"]["name"] == "g" &&
          j["options"] ==
              Json({{"size", 392}, {"batch_size", 8}, {"seed", 0}, {"device", "auto"}}) &&
          fileText(fs::u8path(j["init"]["weights"].get<std::string>())) == "encoder");
    CHECK(cli.Delete(f.path(id), f.eng)->status == 204);

    // 训练失败：原因和日志。
    changed["model"] = "c";
    id = f.start(changed, Json::array({{{"log", "line 1\nout of memory\n"}},
                                       say({{"type", "error"},
                                            {"code", "Unavailable"},
                                            {"reason", "out_of_memory"},
                                            {"message", "no memory"}}),
                                       {{"exit", 1}}}));
    j = f.waitForEnd(id);
    CHECK(j["state"] == "failed" && j["error"]["reason"] == "out_of_memory");
    CHECK(parseBody(cli.Get(f.path(id) + "/log?tail=1", f.eng)) ==
          Json({{"lines", {"out of memory"}}, {"truncated", true}}));
    checkError(cli.Get(f.path(id) + "/log", f.viewer), 403, "PermissionDenied", "", "viewer log");
    checkError(cli.Get(f.path(id) + "/log?tail=0", f.eng), 400, "InvalidArgument", "", "tail");
    checkError(cli.Get(f.path(99) + "/log", f.eng), 404, "NotFound", "job_not_found", "log");

    // 检测运行时不能训练、转换，能检查数据集。
    CHECK(cli.Post("/api/v1/run/start", f.eng)->status == 200);
    f.refused(changed, 409, "FailedPrecondition", "running");
    CHECK(f.waitForEnd(f.start(check, kCheckOk))["state"] == "done");
    CHECK(cli.Post("/api/v1/run/stop", f.eng)->status == 200);

    // 转换传上来的检查点。
    const std::string checkpoint =
        parseBody(cli.Post("/api/v1/uploads", f.eng, "pth", kOctet))["upload"]["id"];
    id = f.start({{"kind", "convert"},
                  {"model", "d"},
                  {"variant", "nano"},
                  {"upload", checkpoint},
                  {"license", "MIT"},
                  {"source", "旧电脑"}},
                 modelFiles("rf-detr-nano"));
    CHECK(f.waitForEnd(id)["result"] == Json({{"model", "d"}}));
    j = f.workerFile(id);
    CHECK(j["checkpoint"].is_string() && j["accept_evaluation_only"] == false &&
          j["source"] == "旧电脑" && fs::is_empty(f.data_dir / "uploads"));
    // 官方权重没下载。
    f.refused({{"kind", "convert"},
               {"model", "e"},
               {"variant", "nano"},
               {"weights", "rf-detr-nano-coco"},
               {"accept_evaluation_only", true}},
              409, "FailedPrecondition", "weights_missing");

    // 列表。
    j = parseBody(cli.Get(kTraining + "/jobs?limit=2"));
    CHECK(j["jobs"].size() == 2 && j["more"] == true && j["jobs"][0]["id"] == id);
    j = parseBody(cli.Get(kTraining + "/jobs?before=2"));
    CHECK(j["jobs"].size() == 1 && j["more"] == false && j["jobs"][0]["id"] == 1);
    for (const char* query : {"limit=0", "limit=101", "before=x"}) {
        checkError(cli.Get(kTraining + "/jobs?" + query), 400, "InvalidArgument", "", query);
    }
    checkError(cli.Get(kTraining + "/jobs/abc"), 404, "NotFound", "job_not_found", "bad id");

    // 权重能删，删两遍也行。
    for (int i = 0; i < 2; ++i) {
        CHECK(cli.Delete(kTraining + "/weights/dinov2-small", f.eng)->status == 204);
    }
    checkError(cli.Delete(kTraining + "/weights/nope", f.eng), 404, "NotFound", "", "weights");

    // 推送：开始、结束都有，每轮的结果也有（第一次训练以前的在等 models_changed 时读掉了）。
    bool epoch = false, running = false;
    std::set<std::string> ended;
    while (ended.count("done") + ended.count("failed") < 2 || !epoch) {
        j = nextMessageOfType(*ws, "training_job");
        CHECK(!j.is_null());
        if (j.is_null()) break;
        CHECK(!j["job"].contains("history"));
        if (j["job"]["state"] == "running") running = true;
        if (j["job"]["state"] != "running") ended.insert(j["job"]["state"].get<std::string>());
        if (!j["epoch_result"].is_null()) epoch = true;
    }
    CHECK(running);
    ws->close();

    // 服务退出时正在跑的任务。
    id = f.start(check, Json::array({kWait}));
    f.server->stop();
    j = Json::parse(fileText(f.training / "jobs" / std::to_string(id) / "job.json"));
    CHECK(j["state"] == "interrupted");

    std::vector<std::string> audit;
    for (const auto& e : readAuditFile(f.data_dir / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 13, "training.job_") != 0 || e["result"] != "ok") continue;
        if (action == "training.job_start") CHECK(e["detail"]["kind"].is_string());
        audit.push_back(action.substr(13) + " " + e["target"].get<std::string>());
    }
    CHECK(audit.size() > 6 && audit[0] == "start 1" && audit[1] == "cancel 1" &&
          audit[2] == "start 2");
}

void testDiskSpace() {
    TempDir dir;
    const Json env = {{"format", "openinspect.training"},
                      {"version", 1},
                      {"dir", (dir.path / "training").u8string()},
                      {"python", OI_FAKE_CHILD_PATH},
                      {"packages", "p2"}};
    writeFile(dir.path / "training.json", env.dump());
    std::uint64_t free = 0;
    oi::station::ModelLibrary models((dir.path / "models").u8string());
    oi::station::TrainingServiceOptions options;
    options.data_dir = dir.path.u8string();
    options.tools.packages = "p1";
    options.free_bytes = [&](const std::string&) { return free; };
    options.models = &models;
    Json job;
    std::string reason;
    const Json fetch = {{"kind", "fetch_weights"}, {"weights", "dinov2-small"}};
    {
        // 软件升级以后包清单变了，要先更新训练环境。
        oi::station::TrainingService service(options);
        CHECK(!service.startJob(fetch, "", StationBusy::kNo, &job, &reason).ok() &&
              reason == "training_unavailable");
    }
    options.tools.packages = "p2";
    oi::station::TrainingService service(options);
    free = (std::uint64_t{512} << 20) + 88249959;
    CHECK(service.startJob(fetch, "", StationBusy::kNo, &job, &reason).code() ==
              StatusCode::kFailedPrecondition &&
          reason == "disk_full");
    ++free;
    CHECK(service.startJob(fetch, "", StationBusy::kNo, &job, &reason).ok() &&
          !service.blocksRun());
}

void testAssistant() {
    Fixture f;
    httplib::Client& cli = *f.cli;
    const std::string url = kTraining + "/assistant";
    const auto post = [&](const std::string& path, const Json& body) {
        return cli.Post(path, f.eng, body.dump(), "application/json");
    };
    const auto assistant = [&] { return parseBody(cli.Get(url, f.eng))["assistant"]; };
    const auto open = [&] {
        const auto res = post(url, {{"model", "sam2.1-tiny"}});
        CHECK(res && res->status == 202 && parseBody(res)["assistant"]["state"] != "off");
        CHECK(waitUntil([&] { return assistant()["state"] == "ready"; }));
    };
    const Json tiny = {{"model", "sam2.1-tiny"}};
    Json click = {{"dataset", "a"},
                  {"image", "图/1.png"},
                  {"region", {0, 0, 64, 64}},
                  {"points", Json::array({{5, 6, 1}})}};

    checkError(post(url, tiny), 409, "FailedPrecondition", "training_unavailable", "no training");
    f.install();
    checkError(cli.Get(url, f.viewer), 403, "PermissionDenied", "", "viewer");
    CHECK(assistant()["state"] == "off" && assistant()["error"].is_null());
    checkError(post(url, tiny), 409, "FailedPrecondition", "weights_missing", "no weights");
    for (const Json& body : {Json(), Json{{"model", "dinov2-small"}}, Json{{"model", 1}}}) {
        checkError(post(url, body), 400, "InvalidArgument", "", body.dump());
    }

    CHECK(post(kTraining + "/datasets", {{"name", "a"}, {"kind", "labeled"}})->status == 200);
    const std::string files = kTraining + "/datasets/a/files?path=";
    for (const char* name : {"%E5%9B%BE/1.png", "bad.png"}) {
        CHECK(cli.Put(files + name, f.eng, "x", kOctet)->status == 204);
    }
    checkError(post(url + "/segment", click), 409, "FailedPrecondition", "assistant_off",
               "not opened");
    fs::create_directories(f.training / "weights");
    writeFile(f.training / "weights" / "sam2.1-tiny.safetensors", "weights");
    open();
    CHECK(assistant()["model"] == "sam2.1-tiny" && assistant()["started_by"] == "zhang");
    const Json job = Json::parse(fileText(f.training / "assistant" / "annotator.json"));
    CHECK(job["model"] == "sam2.1-tiny" && job["device"] == "auto");

    // 点一下：图换成磁盘上的路径，别的照原样交给它。
    auto res = post(url + "/segment", click);
    CHECK(res && res->status == 200);
    Json asked = parseBody(res)["request"];
    CHECK(asked["method"] == "segment" && asked["points"] == click["points"] &&
          asked["region"] == click["region"] && asked["box"].is_null() &&
          !asked.contains("dataset"));
    CHECK(fileText(fs::u8path(asked["image"].get<std::string>())) == "x");
    CHECK(post(url + "/prepare", {{"dataset", "a"}, {"image", "bad.txt"}})->status == 400);
    res = post(url + "/prepare", {{"dataset", "a"}, {"image", "图/1.png"}});
    CHECK(res && res->status == 204 && res->body.empty());
    const auto refused = [&](const char* field, const Json& value, int status,
                             const std::string& code, const std::string& reason) {
        Json body = click;
        body[field] = value;
        checkError(post(url + "/segment", body), status, code, reason, body.dump());
    };
    refused("points", Json::array(), 400, "InvalidArgument", "");
    refused("dataset", "b", 404, "NotFound", "dataset_not_found");
    refused("image", "2.png", 404, "NotFound", "file_not_found");
    refused("image", "../1.png", 400, "InvalidArgument", "bad_path");
    refused("image", "bad.png", 400, "InvalidArgument", "bad_image");
    checkError(post(url + "/find", {{"dataset", "a"}, {"image", "bad.png"}, {"text", "hole"}}), 400,
               "InvalidArgument", "not_supported", "find with SAM 2.1");

    // 检查数据集不用让路，转换、训练、开始运行要；在跑的时候开不了。
    f.waitForEnd(f.start({{"kind", "check_dataset"}, {"dataset", "a"}}, kCheckOk));
    CHECK(assistant()["state"] == "ready");
    writeFile(f.training / "weights" / "rf-detr-nano.pth", "weights");
    const std::int64_t id = f.start({{"kind", "convert"},
                                     {"model", "m"},
                                     {"variant", "nano"},
                                     {"weights", "rf-detr-nano-coco"},
                                     {"accept_evaluation_only", true}},
                                    Json::array({kWait}));
    CHECK(assistant()["state"] == "off" && assistant()["error"].is_null());
    checkError(post(url, tiny), 409, "FailedPrecondition", "job_running", "while converting");
    CHECK(cli.Delete(f.path(id), f.eng)->status == 204);
    open();
    CHECK(cli.Post("/api/v1/run/start", f.eng)->status == 200);
    CHECK(assistant()["state"] == "off");
    checkError(post(url, tiny), 409, "FailedPrecondition", "running", "while running");
    CHECK(cli.Post("/api/v1/run/stop", f.eng)->status == 200);

    // 删掉它正用着的权重；关掉。
    open();
    CHECK(cli.Delete(kTraining + "/weights/sam2.1-tiny", f.eng)->status == 204);
    CHECK(assistant()["state"] == "off");
    writeFile(f.training / "weights" / "sam2.1-tiny.safetensors", "weights");
    open();
    for (int i = 0; i < 2; ++i) CHECK(cli.Delete(url, f.eng)->status == 204);
    CHECK(assistant()["state"] == "off");

    // 起不来的原因看得到。
    writeFile(f.training / "weights" / "sam2.1-tiny.safetensors", "");
    CHECK(post(url, tiny)->status == 202);
    CHECK(waitUntil([&] { return assistant()["state"] == "off"; }));
    CHECK(assistant()["error"]["message"] == "bad weights");
}

void testPrelabel() {
    Fixture f;
    f.install();
    httplib::Client& cli = *f.cli;
    const std::string dataset = kTraining + "/datasets/a";
    Json job = {{"kind", "prelabel"}, {"dataset", "a"}, {"threshold", 0.4}};
    job["prompts"] = std::vector<Json>{{{"class_id", 1}, {"text", "screw hole"}}};
    f.refused(job, 404, "NotFound", "dataset_not_found");
    CHECK(cli.Post(kTraining + "/datasets", f.eng, R"({"name": "a", "kind": "labeled"})",
                   "application/json")
              ->status == 200);
    f.refused(job, 400, "InvalidArgument", "");  // 还没有这个类别
    httplib::Headers headers = f.eng;
    const Json now = parseBody(cli.Get(dataset + "/images", f.eng));
    headers.emplace("If-Match", "\"" + now["revision"].get<std::string>() + "\"");
    CHECK(cli.Put(dataset + "/classes", headers, R"({"classes": [{"id": null, "name": "孔"}]})",
                  "application/json")
              ->status == 200);
    f.refused(job, 409, "FailedPrecondition", "weights_missing");
    fs::create_directories(f.training / "weights");
    writeFile(f.training / "weights" / "sam3.safetensors", "weights");
    f.refused(job, 409, "FailedPrecondition", "nothing_to_label");
    CHECK(cli.Put(dataset + "/files?path=1.png", f.eng, "x", kOctet)->status == 204);

    // 跑的时候不能开始检测、不能放文件，能接着标。
    const Json found = {{"path", "1.png"},
                        {"width", 100},
                        {"height", 80},
                        {"objects",
                         {{{"class_id", 1},
                           {"box", {10, 10, 20, 20}},
                           {"polygons", Json::array()},
                           {"score", 0.8}}}}};
    Json text;
    text["images"] = std::vector<Json>{found};
    const std::int64_t id = f.start(job, Json::array({kWait}));
    CHECK(f.workerFile(id)["images"] == Json({"1.png"}) &&
          f.workerFile(id)["prompts"] == job["prompts"] && f.workerFile(id)["threshold"] == 0.4);
    checkError(cli.Post("/api/v1/run/start", f.eng), 409, "FailedPrecondition", "job_running",
               "run while labeling");
    checkError(cli.Put(dataset + "/files?path=2.png", f.eng, "x", kOctet), 409,
               "FailedPrecondition", "job_running", "put while labeling");
    CHECK(cli.Get(dataset + "/labels?path=1.png", f.eng)->status == 200);
    CHECK(cli.Delete(f.path(id), f.eng)->status == 204);
    const Json done =
        f.waitForEnd(f.start(job, Json::array({write("suggestions.json", text.dump()),
                                               result({{"images", 1}, {"objects", 1}})})));
    CHECK(done["state"] == "done" &&
          done["result"] == Json({{"dataset", "a"}, {"images", 1}, {"objects", 1}}));
    const Json labels = parseBody(cli.Get(dataset + "/labels?path=1.png", f.eng));
    CHECK(labels["state"] == "suggested" && labels["objects"][0]["score"] == 0.8);
}

}  // namespace

int main() {
    testServer();
    testDiskSpace();
    testPrelabel();
    testAssistant();
    if (g_failures.load() == 0) std::cout << "all training API tests passed\n";
    return g_failures.load();
}
