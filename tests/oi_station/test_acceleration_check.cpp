// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡检查（docs/api/service-api.md 3.25）的测试：比较结果的规则，再起服务用假的显卡调接口，每一步
// 出毛病时都要停在那一步、写出原因。退出码 = 失败的检查数。
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "acceleration_check.h"
#include "acceleration_test_support.h"
#include "result_compare.h"

namespace {

using namespace station_test;
using oi::station::compareAnomaly;
using oi::station::compareDetections;
using oi::station::ResultDiff;

const std::string kCheck = kUrl + "/check";

oi::Detection target(double cx, double width, float score, int class_id = 0) {
    oi::Detection d;
    d.box.cx = cx, d.box.cy = 50, d.box.width = width, d.box.height = 20;
    d.confidence = score;
    d.class_id = class_id;
    return d;
}

void testCompareDetections() {
    const std::vector<oi::Detection> a = {target(100, 40, 0.9f), target(300, 40, 0.8f, 1)};
    ResultDiff d = compareDetections(a, a, 0.5);
    CHECK(d.targets == 2 && d.unmatched == 0 && d.max_box_diff_px == 0 && d.withinTolerance(false));
    // 顺序不一样、差一点点的。边差的是中心差加上宽度差的一半。
    d = compareDetections(a, {target(300, 40, 0.8f, 1), target(100.1, 40.4, 0.895f)}, 0.5);
    CHECK(d.unmatched == 0 && std::abs(d.max_box_diff_px - 0.3) < 1e-9 &&
          std::abs(d.max_score_diff - 0.005) < 1e-6 && d.withinTolerance(false));
    d = compareDetections(a, {a[1], target(100.6, 40, 0.9f)}, 0.5);
    CHECK(d.unmatched == 0 && !d.withinTolerance(false));
    // 少一个、多一个、类别不一样、离得太远。
    CHECK(compareDetections(a, {a[0]}, 0.5).unmatched == 1);
    CHECK(compareDetections({a[0]}, a, 0.5).unmatched == 1);
    CHECK(compareDetections({a[0]}, {target(100, 40, 0.9f, 1)}, 0.5).unmatched == 2);
    CHECK(compareDetections({a[0]}, {target(120, 40, 0.9f)}, 0.5).unmatched == 2);
    // 离阈值不到 0.01 的不算。
    d = compareDetections({a[0], target(200, 40, 0.505f)}, {a[0]}, 0.5);
    CHECK(d.targets == 1 && d.withinTolerance(false));
    d = compareDetections({a[0], target(200, 40, 0.513f)}, {a[0], target(200, 40, 0.505f)}, 0.5);
    CHECK(d.targets == 2 && d.withinTolerance(false));
    // 叠在一起的两个目标按分数配对。
    const std::vector<oi::Detection> twins = {target(100, 40, 0.9f), target(100, 40, 0.7f)};
    CHECK(compareDetections(twins, {twins[1], twins[0]}, 0.5).max_score_diff == 0);
    // 显卡算出了 NaN。
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!compareDetections({target(100, 40, nan)}, {a[0]}, 0.5).withinTolerance(false));
    CHECK(!compareDetections({target(nan, 40, 0.9f)}, {a[0]}, 0.5).withinTolerance(false));
    CHECK(compareDetections({}, {}, 0.5).withinTolerance(false));
}

void testCompareAnomaly() {
    const auto result = [](float score, float value, int width = 4) {
        oi::AnomalyResult r;
        r.score = score;
        r.heatmap = oi::Image::allocate(width, 3, 1, oi::PixelDepth::kF32);
        for (int i = 0; i < width * 3; ++i) {
            const float v = i == 5 ? value : 0.25f;
            std::memcpy(r.heatmap.data.get() + (i / width) * r.heatmap.stride +
                            static_cast<std::size_t>(i % width) * sizeof(v),
                        &v, sizeof(v));
        }
        return r;
    };
    const ResultDiff d = compareAnomaly(result(0.4f, 0.5f), result(0.4005f, 0.495f));
    CHECK(d.withinTolerance(true) && std::abs(d.max_map_diff - 0.005) < 1e-6);
    CHECK(!compareAnomaly(result(0.4f, 0.5f), result(0.402f, 0.5f)).withinTolerance(true));
    CHECK(!compareAnomaly(result(0.4f, 0.5f), result(0.4f, 0.52f)).withinTolerance(true));
    CHECK(!compareAnomaly(result(0.4f, NAN), result(0.4f, 0.5f)).withinTolerance(true));
    CHECK(!compareAnomaly(result(0.4f, 0.5f), result(0.4f, 0.5f, 5)).withinTolerance(true));
    CHECK(!compareAnomaly(result(0.4f, 0.5f), {0.4f, {}}).withinTolerance(true));
}

struct CheckFixture : Fixture {
    CheckFixture() {
        options.acceleration.probe = [this](oi::tensorrt::Probe* p) { *p = probe; };
        probe.runtime_version = "1.8.2.18";
        addModel("零件A", "detect", "rf-detr-nano");
        addModel("表面", "anomaly", "dinomaly-small");
    }
    void addModel(const std::string& name, const std::string& task,
                  const std::string& architecture) const {
        const fs::path model = dir.path / "models" / fs::u8path(name);
        fs::create_directories(model);
        const Json meta = {
            {"name", name},          {"task", task},       {"architecture", architecture},
            {"license", "MIT"},      {"input_width", 384}, {"input_height", 384},
            {"classes", {"a", "b"}}, {"schema_version", 2}};
        writeFile(model / "model.json", meta.dump());
        writeFile(model / "model.onnx", "onnx");
    }
    httplib::Result post(const Json& body) { return cli->Post(kCheck, eng, body.dump(), kJson); }
    void refused(const Json& body, int status, const std::string& code, const std::string& reason) {
        checkError(post(body), status, code, reason, body.dump());
    }
    Json latest() { return parseBody(cli->Get(kCheck))["check"]; }
    // 做一次检查，等它做完。
    Json check(const Json& body) {
        const auto res = post(body);
        CHECK(res && res->status == 202 && parseBody(res)["check"]["state"] == "running");
        CHECK(waitUntil([this] { return latest()["state"] != "running"; }));
        return latest();
    }
    void installRuntime() { CHECK(install(upload(kWheel))->status == 200); }

    oi::tensorrt::Probe probe;
};

std::string states(const Json& check) {
    std::string text;
    for (const Json& s : check["steps"]) text += s["state"].get<std::string>().substr(0, 2) + " ";
    return text;
}

void testRequests() {
    {
        CheckFixture f;
        f.options.acceleration = {};
        f.start();
        f.refused(Json::object(), 409, "FailedPrecondition", "acceleration_unavailable");
    }
    CheckFixture f;
    f.start();
    CHECK(f.latest().is_null());
    CHECK(f.cli->Post(kCheck, "{}", kJson)->status == 403);
    for (const Json& body :
         {Json(1), Json{{"runs", 9}}, Json{{"runs", 1001}}, Json{{"runs", 10.5}},
          Json{{"minutes", 0}}, Json{{"minutes", 121}}, Json{{"runs", 10}, {"minutes", 1}},
          Json{{"model", 1}}, Json{{"images", 1}}, Json{{"images", {{"samples", 1}}}},
          Json{{"images", {{"records", {"a"}}}}}}) {
        f.refused(body, 400, "InvalidArgument", "");
    }
    Json many = Json::array();
    for (int i = 1; i <= 51; ++i) many.push_back(i);
    f.refused({{"images", {{"samples", many}}}}, 400, "InvalidArgument", "");
    f.refused({{"model", "没有"}}, 404, "NotFound", "model_not_found");
    f.refused({{"images", {{"samples", {7}}}}}, 404, "NotFound", "sample_not_found");
    f.refused({{"images", {{"records", {7}}}}}, 404, "NotFound", "record_not_found");
    CHECK(f.latest().is_null());
}

void testPassed() {
    CheckFixture f;
    f.start();
    f.installRuntime();
    auto ws = connectEvents(f.server->port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    // 只看显卡能不能用：通过了也不能打开。
    Json c = f.check(Json::object());
    CHECK(c["id"] == 1 && c["state"] == "passed" && states(c) == "ok ok ok sk sk sk ");
    CHECK(c["load"].is_null() && c["compare"].is_null() && c["speed"].is_null());
    CHECK(c["environment"]["gpu"] == kRtx4060.name && c["environment"]["driver"] == "591.44" &&
          c["environment"]["runtime"] == "1.8.2.18" && c["environment"]["os"].is_string());
    CHECK(f.get()["check_needed"] == true && !g_settings.enabled);
    const Json message = nextMessageOfType(*ws, "acceleration_check");
    CHECK(message["check"]["id"] == 1 && message["check"]["state"] == "running");

    // 选了模型和图。
    const Json sample = parseBody(
        f.cli->Post("/api/v1/samples", f.eng, "P5 2 2 255\nabcd", "application/octet-stream"));
    const Json body = {
        {"model", "零件A"}, {"images", {{"samples", {sample["sample"]["id"]}}}}, {"runs", 20}};
    c = f.check(body);
    CHECK(c["id"] == 2 && c["state"] == "passed" && states(c) == "ok ok ok ok ok ok ");
    CHECK(c["request"]["model"] == "零件A" && c["request"]["runs"] == 20 &&
          c["started_by"] == "zhang" && c["finished_at"].is_string() &&
          c["progress"] == Json({{"fraction", 1.0}, {"remaining_sec", 0}}));
    CHECK(c["load"]["compile_ms"].is_number() && c["load"]["cached_ms"].is_number());
    CHECK(c["compare"]["reference"] == "infer.cpu" && c["compare"]["images"] == 1 &&
          c["compare"]["generated"] == false && c["compare"]["targets"] == 2 &&
          c["compare"]["unmatched"] == 0 && c["compare"]["max_map_diff"].is_null());
    CHECK(c["speed"]["runs"] == 20 && c["speed"]["gpu_ms"]["p95"].is_number() &&
          c["speed"]["cpu_ms"]["max"].is_number());
    CHECK(g_faults.infers == 21);

    // 可以打开了；编译好的模型留下来用，检查自己的目录删掉。
    CHECK(f.get()["check_needed"] == false && f.get()["state"] == "off" && !g_settings.enabled);
    CHECK(fileText(f.data_dir / "cache" / "tensorrt" / "model.engine") == "compiled" &&
          !fs::exists(f.data_dir / "cache" / "tensorrt-check"));
    CHECK(parseBody(f.enable(true))["state"] == "on");
    CHECK(g_settings.cache_dir == (f.data_dir / "cache" / "tensorrt").u8string());

    // 缺陷检测的模型，用服务自己生成的图。
    c = f.check({{"model", "表面"}, {"runs", 10}});
    CHECK(c["state"] == "passed" && c["compare"]["generated"] == true &&
          c["compare"]["images"] == 3 && c["compare"]["targets"].is_null() &&
          c["compare"]["max_map_diff"] == 0.0);
    CHECK(g_settings.enabled);  // 检查以前是开着的

    f.start();
    CHECK(f.latest() == c);
    CHECK(f.audit("acceleration.check") ==
          std::vector<std::string>({" ok", "零件A ok", "表面 ok"}));
}

// 每种毛病停在哪一步、写什么原因。
void testFailures() {
    CheckFixture f;
    f.start();
    const Json body = {{"model", "零件A"}, {"runs", 10}};
    const auto fails = [&f](const Json& request, const std::string& expected,
                            const std::string& reason) {
        const Json c = f.check(request);
        const bool ok = c["state"] == "failed" && states(c) == expected;
        CHECK(ok);
        std::string got;
        for (const Json& s : c["steps"]) {
            if (s["state"] == "failed") got = s["error"].value("reason", "");
        }
        CHECK(got == reason);
        if (!ok || got != reason) std::cerr << "  " << reason << ": " << c.dump() << "\n";
        CHECK(!g_settings.enabled);
    };
    fails(body, "ok fa sk sk sk sk ", "runtime_missing");
    f.installRuntime();
    g_gpus.clear();
    fails(body, "fa sk sk sk sk sk ", "no_gpu");
    g_gpus = {{"RTX 2060", "591.44", "", 7.5}};
    fails(body, "fa sk sk sk sk sk ", "not_supported");
    g_gpus = {{"RTX 4060", "560.00", "", 8.9}};
    fails(body, "fa sk sk sk sk sk ", "driver_too_old");
    g_gpus = {kRtx4060};
    f.probe.reason = "gpu_not_accessible";
    fails(body, "ok fa sk sk sk sk ", "gpu_not_accessible");
    f.probe.reason.clear();
    g_faults.compute = 1;
    fails(body, "ok ok fa sk sk sk ", "gpu_failed");
    g_faults.compute = 0;
    g_faults.load = "cannot compile";
    fails(body, "ok ok ok fa sk sk ", "model_not_supported");
    g_faults.load = "out of GPU memory: 1 GB needed";
    fails(body, "ok ok ok fa sk sk ", "out_of_memory");
    g_faults.load.clear();
    g_faults.box = 0.6f;
    fails(body, "ok ok ok ok fa sk ", "mismatch");
    CHECK(f.latest()["compare"]["max_box_diff_px"].get<double>() > 0.59);
    g_faults.box = 0;
    g_faults.score = -0.02f;
    fails({{"model", "表面"}, {"runs", 10}}, "ok ok ok ok fa sk ", "mismatch");
    // 跑着跑着才出毛病：前三次是比较。
    g_faults.infers = 0;
    g_faults.infer_after = 5;
    fails(body, "ok ok ok ok ok fa ", "mismatch");
    g_faults.score = 0;
    g_faults.infers = 0;
    g_faults.infer = "device lost";
    fails(body, "ok ok ok ok ok fa ", "gpu_failed");
    CHECK(f.get()["check_needed"] == true);

    // 文件坏了：检查时全部核对。
    writeFile(f.data_dir / "acceleration" / "1.8.2.18" / "b.dll", "bbc");
    CHECK(f.get()["state"] == "off");
    fails(body, "ok fa sk sk sk sk ", "runtime_broken");
    CHECK(f.get()["state"] == "broken");
}

void testBusyAndCancel() {
    CheckFixture f;
    f.start();
    f.installRuntime();
    CHECK(f.cli->Delete(kCheck, f.eng)->status == 204);  // 没有在跑
    CHECK(f.cli->Post("/api/v1/run/start", f.eng)->status == 200);
    f.refused(Json::object(), 409, "FailedPrecondition", "running");
    CHECK(f.cli->Post("/api/v1/run/stop", f.eng)->status == 200);

    CHECK(f.post({{"model", "零件A"}, {"minutes", 1}})->status == 202);
    CHECK(waitUntil([] { return g_faults.infers > 10; }));
    f.refused(Json::object(), 409, "FailedPrecondition", "busy");
    checkError(f.cli->Post("/api/v1/run/start", f.eng), 409, "FailedPrecondition", "check_running",
               "run while checking");
    checkError(f.enable(false), 409, "FailedPrecondition", "busy", "switch while checking");
    checkError(f.cli->Post("/api/v1/stations/top/flow/try", f.eng, "{}", kJson), 409,
               "FailedPrecondition", "busy", "try while checking");
    CHECK(f.cli->Delete(kCheck)->status == 403);
    CHECK(f.cli->Delete(kCheck, f.eng)->status == 204);
    Json c = f.latest();
    CHECK(c["state"] == "cancelled" && states(c) == "ok ok ok ok ok sk " && c["speed"].is_null());
    CHECK(!g_settings.enabled && !fs::exists(f.data_dir / "cache" / "tensorrt-check"));
    CHECK(f.cli->Post("/api/v1/run/start", f.eng)->status == 200);
    CHECK(f.cli->Post("/api/v1/run/stop", f.eng)->status == 200);

    // 服务停下时取消；检查到一半服务崩了的，启动后算失败，写明停在哪一步。
    CHECK(f.post({{"model", "零件A"}, {"minutes", 1}})->status == 202);
    f.start();
    CHECK(f.latest()["id"] == 2 && f.latest()["state"] == "cancelled");
    c = f.latest();
    c["state"] = "running";
    c["steps"][3] = {{"id", "load"}, {"state", "running"}, {"error", nullptr}};
    c["steps"][4]["state"] = c["steps"][5]["state"] = "pending";
    f.server.reset();
    writeFile(f.data_dir / "acceleration_check.json", c.dump());
    f.start();
    c = f.latest();
    CHECK(c["state"] == "failed" && c["steps"][3]["error"]["reason"] == "gpu_failed" &&
          c["steps"][5]["state"] == "skipped");
    for (const char* damaged : {"[]", R"({"id": 1, "state": "running", "steps": [1]})"}) {
        f.server.reset();
        writeFile(f.data_dir / "acceleration_check.json", damaged);
        f.start();
        CHECK(f.latest().is_null());
    }
}

// 训练和标注助手也用显卡：开始检查时标注助手让路，检查在跑时开不了它们。
void testTraining() {
    CheckFixture f;
    const fs::path training = f.data_dir / "training";
    fs::create_directories(training / "jobs");
    fs::create_directories(training / "weights");
    const Json env = {{"format", "openinspect.training"},
                      {"version", 1},
                      {"dir", training.u8string()},
                      {"python", OI_FAKE_CHILD_PATH}};
    writeFile(f.data_dir / "training.json", env.dump());
    writeFile(training / "weights" / "sam2.1-tiny.safetensors", "weights");
    writeFile(training / "weights" / "rf-detr-nano.pth", "weights");
    writeFile(training / "jobs" / "script.json", R"([{"wait": "stop"}])");
    f.start();
    f.installRuntime();
    const std::string assistant = "/api/v1/training/assistant";
    const std::string jobs = "/api/v1/training/jobs";
    const auto post = [&](const std::string& url, const Json& body) {
        return f.cli->Post(url, f.eng, body.dump(), kJson);
    };
    const auto state = [&] {
        return parseBody(f.cli->Get(assistant, f.eng))["assistant"]["state"];
    };
    const Json tiny = {{"model", "sam2.1-tiny"}};
    const Json convert = {{"kind", "convert"},
                          {"model", "m"},
                          {"variant", "nano"},
                          {"weights", "rf-detr-nano-coco"},
                          {"accept_evaluation_only", true}};
    CHECK(post(assistant, tiny)->status == 202);
    CHECK(waitUntil([&] { return state() == "ready"; }));

    CHECK(f.post({{"model", "零件A"}, {"minutes", 1}})->status == 202);
    CHECK(state() == "off");
    checkError(post(assistant, tiny), 409, "FailedPrecondition", "check_running", "assistant");
    checkError(post(jobs, convert), 409, "FailedPrecondition", "check_running", "convert");
    CHECK(f.cli->Delete(kCheck, f.eng)->status == 204);

    const auto res = post(jobs, convert);
    CHECK(res && res->status == 202);
    f.refused(Json::object(), 409, "FailedPrecondition", "job_running");
    const std::string job = jobs + "/" + parseBody(res)["job"]["id"].dump();
    CHECK(f.cli->Delete(job, f.eng)->status == 204);
}

}  // namespace

int main() {
    RUN_TEST(testCompareDetections);
    RUN_TEST(testCompareAnomaly);
    RUN_TEST(testRequests);
    RUN_TEST(testPassed);
    RUN_TEST(testFailures);
    RUN_TEST(testBusyAndCancel);
    RUN_TEST(testTraining);
    if (g_failures.load() == 0) std::cout << "acceleration check tests passed\n";
    return g_failures.load();
}
