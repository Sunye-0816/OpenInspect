// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑流程（docs/api/service-api.md 3.11）。
// 1. 纯函数：读请求的正文；找出不运行的节点（side_effects 和它们的下游，节点可以写在上游前面）、
//    去掉它们和指向它们的流程输出；返回的 nodes 和 error。
// 2. 起服务调接口：角色；留着的帧、内容不带时跑磁盘上的文件；每个节点的状态、耗时、全部输出端口，
//    出错的节点给出已经写出的；不运行的节点不创建、不 init()；留着的流程（同一个工位、同样的原文
//    才用，reload 重新加载）；加载出错带节点、输入对不上；全部跳过；在样图（3.12）上试跑；帧不在、
//    样图不在、正文不对、流程文件不在、工位文件坏了；不写审计日志。
// 3. 同一时间只跑一个（busy）；开始运行等试跑跑完，并放掉留着的流程；运行中不试跑；服务停下时
//    放掉留着的流程。

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "flow_try.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using Strings = std::set<std::string>;

// ---------------------------------------------------------------------------
// 测试算子
// ---------------------------------------------------------------------------

std::atomic<int> g_live_ops{0};       // 测试算子现在有几个实例
std::atomic<int> g_inspect_inits{0};  // test.inspect 的 init() 调了几次
// test.plc、test.after_plc 创建过几个（注册时各创建一个）。
std::atomic<int> g_plc_created{0};
std::atomic<bool> g_gate_entered{false};
std::atomic<bool> g_gate_open{false};

class CountedOp : public oi::IOperator {
public:
    CountedOp() { g_live_ops.fetch_add(1); }
    ~CountedOp() override { g_live_ops.fetch_sub(1); }
};

oi::OperatorInfo testInfo(const char* name, const char* summary) {
    oi::OperatorInfo i;
    i.name = name;
    i.version = "1.0.0";
    i.license = "Apache-2.0";
    i.summary = summary;
    return i;
}

// test.inspect：写出图的宽度和 ref_path（按流程文件的目录解析过的）。fail 时写出宽度后报错；
// wait 时等测试开门（最多 10 秒）。
class InspectOp final : public CountedOp {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i = testInfo("test.inspect", "Write the image width for flow tries");
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"width", "std::int64_t"}, {"ref", "std::string"}};
        i.params = {{"fail", "Fail after writing width", false},
                    {"wait", "Wait until the test opens the gate", false},
                    {"ref_path", "A path resolved against the flow file", std::string()}};
        return i;
    }
    oi::Status init(const oi::Params& p) override {
        g_inspect_inits.fetch_add(1);
        fail_ = boolParam(p, "fail");
        wait_ = boolParam(p, "wait");
        const auto it = p.find("ref_path");
        if (it != p.end()) ref_ = std::get<std::string>(it->second);
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        const oi::Image* image = ctx.get<oi::Image>(in[0]);
        if (image == nullptr) return {oi::StatusCode::kNotFound, "no image"};
        ctx.set(out[0], std::int64_t{image->width});
        if (wait_) {
            g_gate_entered = true;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!g_gate_open && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (fail_) return {oi::StatusCode::kNotFound, "no edge found"};
        ctx.set(out[1], ref_);
        return oi::Status::Ok();
    }

private:
    static bool boolParam(const oi::Params& p, const char* name) {
        const auto it = p.find(name);
        return it != p.end() && std::get<bool>(it->second);
    }
    bool fail_ = false;
    bool wait_ = false;
    std::string ref_;
};

// test.plc：有副作用（写 PLC）。试跑时不应该被创建。
class PlcOp final : public CountedOp {
public:
    PlcOp() { g_plc_created.fetch_add(1); }
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i = testInfo("test.plc", "Pretend to write results to a PLC");
        i.side_effects = true;
        i.inputs = {{"measurements", "std::vector<Measurement>"}};
        i.outputs = {{"sent", "bool"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], true);
        return oi::Status::Ok();
    }
};

// test.after_plc：用 test.plc 的输出，试跑时跟着跳过。
class AfterPlcOp final : public CountedOp {
public:
    AfterPlcOp() { g_plc_created.fetch_add(1); }
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i = testInfo("test.after_plc", "Use what the PLC operator wrote");
        i.inputs = {{"sent", "bool"}};
        i.outputs = {{"ok", "bool"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], true);
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::IOperator> makeInspect() { return std::make_unique<InspectOp>(); }
std::unique_ptr<oi::IOperator> makePlc() { return std::make_unique<PlcOp>(); }
std::unique_ptr<oi::IOperator> makeAfterPlc() { return std::make_unique<AfterPlcOp>(); }

oi::Registry& tryRegistry() {
    static const bool added = [] {
        oi::Registry& r = testRegistry();
        CHECK(r.add(&makeInspect).ok());
        CHECK(r.add(&makePlc).ok());
        CHECK(r.add(&makeAfterPlc).ok());
        return true;
    }();
    (void)added;
    return testRegistry();
}

// ---------------------------------------------------------------------------
// 纯函数
// ---------------------------------------------------------------------------

void testParseTryRequest() {
    oi::station::TryRequest r;
    CHECK(oi::station::parseTryRequest(R"({"image": {"frame": 5}})", &r).ok());
    CHECK(!r.has_content && r.use_frame && r.frame == 5 && !r.reload);

    CHECK(oi::station::parseTryRequest(
              R"({"content": null, "image": {"sample": 3}, "reload": true, "note": 1})", &r)
              .ok());
    CHECK(!r.has_content && !r.use_frame && r.sample == 3 && r.reload);

    CHECK(oi::station::parseTryRequest(
              R"({"content": {"format": "openinspect.flow"}, "image": {"frame": 0}})", &r)
              .ok());
    CHECK(r.has_content && r.content["format"] == "openinspect.flow" && r.frame == 0);

    CHECK(oi::station::parseTryRequest(R"({"image":{"record":1}})", &r).ok());
    for (const char* bad :
         {R"({"image":{"record":1,"frame":1}})", R"({"image":{"record":1,"sample":1}})",
          R"({"image":{"record":0}})", R"({"image":{"record":9223372036854775808}})",
          R"({"image":{"record":"1"}})", "", "[]", "nope", R"({"image": 1})", R"({"image": {}})",
          R"({"image": {"frame": 1, "sample": 2}})", R"({"image": {"frame": -1}})",
          R"({"image": {"frame": 1.5}})", R"({"image": {"frame": "1"}})",
          R"({"image": {"sample": 0}})", R"({"content": [], "image": {"frame": 1}})",
          R"({"content": "x", "image": {"frame": 1}})",
          R"({"image": {"frame": 1}, "reload": "yes"})"}) {
        const oi::Status st = oi::station::parseTryRequest(bad, &r);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        if (st.ok()) std::cerr << "  (accepted: " << bad << ")\n";
    }
}

oi::OperatorInfo indexInfo(const char* name, bool side_effects, std::vector<oi::PortDef> outputs) {
    oi::OperatorInfo i;
    i.name = name;
    i.side_effects = side_effects;
    i.outputs = std::move(outputs);
    return i;
}

oi::station::OperatorIndex testIndex() {
    oi::station::OperatorIndex ops;
    ops["a.source"] = indexInfo("a.source", false, {{"value", "std::int64_t"}});
    ops["a.use"] = indexInfo("a.use", false, {{"value", "std::int64_t"}, {"note", "std::string"}});
    ops["io.plc"] = indexInfo("io.plc", true, {{"done", "bool"}});
    return ops;
}

Json node(const std::string& id, const std::string& op, const std::string& source) {
    Json n;
    n["id"] = id;
    n["op"] = op;
    if (!source.empty()) n["inputs"]["x"] = source;
    return n;
}

void testSkippedNodes() {
    const oi::station::OperatorIndex ops = testIndex();
    // m 写在它的上游 plc 前面，mm 用 m 的输出：都跟着跳过。other 只用 src，照常跑。
    Json flow;
    flow["format"] = "openinspect.flow";
    flow["version"] = 1;
    flow["nodes"] = Json::array({node("m", "a.use", "plc.done"), node("plc", "io.plc", "src.value"),
                                 node("src", "a.source", ""), node("other", "a.use", "src.value"),
                                 node("mm", "a.use", "m.value")});
    flow["outputs"] = Json::array({"src.value", "plc.done", "m.value", "other.value"});
    flow["ui"]["zoom"] = 1.5;
    const Strings skipped = oi::station::skippedNodes(flow, ops);
    CHECK(skipped == (Strings{"m", "mm", "plc"}));

    const Json kept = oi::station::withoutNodes(flow, skipped);
    CHECK(kept["nodes"].size() == 2);
    CHECK(kept["nodes"][0]["id"] == "src" && kept["nodes"][1]["id"] == "other");
    CHECK(kept["outputs"] == Json::array({"src.value", "other.value"}));
    // 别的键原样留着，顺序也不变。
    CHECK(kept["ui"]["zoom"] == 1.5);
    std::vector<std::string> keys;
    for (const auto& item : kept.items()) keys.push_back(item.key());
    CHECK(keys == (std::vector<std::string>{"format", "version", "nodes", "outputs", "ui"}));

    // 没有有副作用的节点、节点 ID 重复、不是流程的样子：什么都不去掉。
    Json plain = flow;
    plain["nodes"] =
        Json::array({node("src", "a.source", ""), node("other", "a.use", "src.value")});
    CHECK(oi::station::skippedNodes(plain, ops).empty());
    Json dup = flow;
    dup["nodes"].push_back(node("src", "a.use", ""));
    CHECK(oi::station::skippedNodes(dup, ops).empty());
    CHECK(oi::station::skippedNodes(Json(), ops).empty());
    CHECK(oi::station::skippedNodes(Json::array(), ops).empty());
    Json not_array = flow;
    not_array["nodes"] = "plc";
    CHECK(oi::station::skippedNodes(not_array, ops).empty());
    CHECK(oi::station::withoutNodes(not_array, {"plc"}) == not_array);
    // id 或 op 不是字符串的节点不管（留给加载时报错）；不认识的算子照常留着；
    // 没有点的来源键不算用到。
    Json odd = flow;
    odd["nodes"] = Json::array(
        {node("plc", "io.plc", ""), node("x", "io.nope", "plc.done"), node("y", "a.use", "plc")});
    odd["nodes"].push_back(Json{{"id", 3}, {"op", "a.use"}, {"inputs", {{"x", "plc.done"}}}});
    odd["nodes"].push_back(Json{{"id", "z"}, {"inputs", {{"x", "plc.done"}}}});
    CHECK(oi::station::skippedNodes(odd, ops) == (Strings{"plc", "x"}));
    const Json odd_kept = oi::station::withoutNodes(odd, {"plc", "x"});
    CHECK(odd_kept["nodes"].size() == 3);
    CHECK(odd_kept["outputs"] == Json::array({"src.value", "m.value", "other.value"}));
}

void testTryNodesJson() {
    const oi::station::OperatorIndex ops = testIndex();
    Json flow;
    flow["nodes"] = Json::array({node("plc", "io.plc", "src.value"), node("src", "a.source", ""),
                                 node("other", "a.use", "src.value"), node("last", "a.use", "")});
    oi::FlowRunReport report;
    report.nodes.push_back({"src", "a.source", 1.5, oi::Status::Ok()});
    report.nodes.push_back(
        {"other", "a.use", 2.25, oi::Status(oi::StatusCode::kNotFound, "no edge found")});
    report.total_ms = 4.0;
    oi::Context ctx;
    ctx.set("src.value", std::int64_t{7});
    ctx.set("other.note", std::string("写了一半"));
    ctx.set("input.image", std::int64_t{1});

    const Json nodes = oi::station::tryNodesJson(flow, {"plc"}, report, ctx, ops);
    CHECK(nodes.size() == 4);
    CHECK(nodes[0]["id"] == "plc" && nodes[0]["op"] == "io.plc" && nodes[0]["state"] == "skipped");
    CHECK(nodes[0]["elapsed_ms"].is_null() && nodes[0]["error"].is_null());
    CHECK(nodes[0]["outputs"] == Json::object());
    CHECK(nodes[1]["state"] == "ok" && nodes[1]["elapsed_ms"] == 1.5 &&
          nodes[1]["error"].is_null());
    CHECK(nodes[1]["outputs"]["value"]["type"] == "std::int64_t");
    CHECK(nodes[1]["outputs"]["value"]["value"] == 7);
    CHECK(nodes[2]["state"] == "error" && nodes[2]["elapsed_ms"] == 2.25);
    CHECK(nodes[2]["error"]["code"] == "NotFound" &&
          nodes[2]["error"]["message"] == "no edge found");
    // 出错的节点只给出写出的端口。
    CHECK(nodes[2]["outputs"].size() == 1 && nodes[2]["outputs"]["note"]["value"] == "写了一半");
    CHECK(nodes[3]["state"] == "not_run" && nodes[3]["elapsed_ms"].is_null());
    CHECK(nodes[3]["outputs"] == Json::object());
    std::vector<std::string> keys;
    for (const auto& item : nodes[1].items()) keys.push_back(item.key());
    CHECK(keys ==
          (std::vector<std::string>{"id", "op", "state", "elapsed_ms", "error", "outputs"}));

    const Json error = oi::station::tryErrorJson(
        oi::Status(oi::StatusCode::kNotFound, "node \"other\" (a.use): no edge found"), report);
    CHECK(error["code"] == "NotFound" && error["node"] == "other");
    CHECK(error["message"] == "node \"other\" (a.use): no edge found");
    CHECK(oi::station::tryErrorJson(oi::Status::Ok(), report).is_null());
    // 跑之前检查输入不通过：没有执行记录，不写 node。
    const Json input_error = oi::station::tryErrorJson(
        oi::Status(oi::StatusCode::kNotFound, "flow input \"input.image\" is missing"),
        oi::FlowRunReport{});
    CHECK(input_error["code"] == "NotFound" && !input_error.contains("node"));
    CHECK(oi::station::tryNodesJson(Json(), {}, report, ctx, ops) == Json::array());
}

// ---------------------------------------------------------------------------
// 起服务
// ---------------------------------------------------------------------------

std::string tryPath(const std::string& station) {
    return "/api/v1/stations/" + station + "/flow/try";
}

std::string frameBody(std::uint64_t seq, bool reload = false) {
    Json body;
    body["image"]["frame"] = seq;
    if (reload) body["reload"] = true;
    return body.dump();
}

std::string contentBody(const Json& content, std::uint64_t seq, bool reload = false) {
    Json body;
    body["content"] = content;
    body["image"]["frame"] = seq;
    if (reload) body["reload"] = true;
    return body.dump();
}

Json flowNode(const std::string& id, const std::string& op, const Json& params,
              const Json& inputs) {
    Json n;
    n["id"] = id;
    n["op"] = op;
    if (!params.is_null()) n["params"] = params;
    n["inputs"] = inputs;
    return n;
}

Json flowContent(const std::vector<Json>& nodes, const Json& outputs = Json()) {
    Json j;
    j["format"] = "openinspect.flow";
    j["version"] = 1;
    j["inputs"] = Json::array({{{"name", "image"}, {"type", "Image"}}});
    j["nodes"] = nodes;
    if (!outputs.is_null()) j["outputs"] = outputs;
    return j;
}

Json countNode(int threshold = 100) {
    return flowNode("count", "example.threshold_count",
                    {{"threshold", threshold}, {"max_count", 10}}, {{"image", "input.image"}});
}

Json inspectNode(const std::string& id, const Json& params = Json()) {
    return flowNode(id, "test.inspect", params, {{"image", "input.image"}});
}

// 正在运行的最新一帧。
std::uint64_t newestFrame(httplib::Client& cli, const std::string& station) {
    const Json j = parseBody(cli.Get("/api/v1/stations/" + station + "/frames"));
    if (!j.is_object() || !j["frames"].is_array() || j["frames"].empty()) return 0;
    return j["frames"][0]["seq"].get<std::uint64_t>();
}

Json stateOf(const Json& body, const std::string& id) {
    for (const auto& n : body["nodes"]) {
        if (n["id"] == id) return n;
    }
    return Json();
}

std::vector<std::string> idsOf(const Json& body) {
    std::vector<std::string> ids;
    for (const auto& n : body["nodes"]) ids.push_back(n["id"].get<std::string>());
    return ids;
}

void testTryServer() {
    TempDir dir;
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    fs::copy_file(sample, dir.path / "flows" / "top.json");
    fs::copy_file(sample, dir.path / "flows" / "side.json");
    Json top = station("top", "cam_a");
    top["flow"] = "flows/top.json";
    Json side = station("side", "cam_b");
    side["flow"] = "flows/side.json";
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {top, side});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::Registry& registry = tryRegistry();
    const int plc_created = g_plc_created.load();  // 注册时创建的
    {
        oi::station::StationServer server(registry, options);
        CHECK(server.start("127.0.0.1", 0).ok());
        const int port = server.port();
        httplib::Client cli("127.0.0.1", port);
        const std::string zhang = loginToken(cli, "zhang");
        const std::string wang = loginToken(cli, "wang");
        CHECK(!zhang.empty() && !wang.empty());
        const httplib::Headers eng = bearer(zhang);
        const std::string json_type = "application/json";

        // 角色：engineer 才能试跑。
        checkError(cli.Post(tryPath("top"), frameBody(1), json_type), 403, "PermissionDenied", "",
                   "local viewer");
        checkError(cli.Post(tryPath("top"), bearer(wang), frameBody(1), json_type), 403,
                   "PermissionDenied", "", "viewer");
        // 还没运行过：没有留着的帧。工位不在工位文件里。
        checkError(cli.Post(tryPath("top"), eng, frameBody(1), json_type), 404, "NotFound",
                   "frame_gone", "never ran");
        checkError(cli.Post(tryPath("nope"), eng, frameBody(1), json_type), 404, "NotFound",
                   "station_not_found", "unknown station");

        // 跑几帧再停下。运行中不能试跑。
        g_bright_pixels = 3;
        auto res = cli.Post("/api/v1/run/start", eng, "", json_type);
        CHECK(res && res->status == 200);
        CHECK(waitUntil([&] {
            const Json run = parseBody(cli.Get("/api/v1/run"));
            return cyclesOf(run, 0) >= 3 && cyclesOf(run, 1) >= 3;
        }));
        checkError(cli.Post(tryPath("top"), eng, frameBody(1), json_type), 409,
                   "FailedPrecondition", "running", "while running");
        res = cli.Post("/api/v1/run/stop", eng, "", json_type);
        CHECK(res && res->status == 200);
        const std::uint64_t seq = newestFrame(cli, "top");
        const std::uint64_t side_seq = newestFrame(cli, "side");
        CHECK(seq > 0 && side_seq > 0);
        const std::size_t audit_lines = readAuditFile(data_dir / "audit.jsonl").size();

        // 不带 content：跑磁盘上的流程文件（示例流程数亮于 100 的像素）。
        res = cli.Post(tryPath("top"), eng, frameBody(seq), json_type);
        CHECK(res && res->status == 200);
        Json j = parseBody(res);
        CHECK(j["image"] == Json({{"frame", seq},
                                  {"width", kFrameWidth},
                                  {"height", kFrameHeight},
                                  {"channels", 1},
                                  {"depth", "u8"}}));
        CHECK(j["reused"] == false && j["load_ms"].is_number() && j["total_ms"].is_number());
        CHECK(j["error"].is_null());
        std::vector<std::string> keys;
        for (const auto& item : j.items()) keys.push_back(item.key());
        CHECK(keys == (std::vector<std::string>{"image", "reused", "load_ms", "total_ms", "error",
                                                "nodes"}));
        CHECK(j["nodes"].size() == 1);
        Json count = stateOf(j, "count");
        CHECK(count["op"] == "example.threshold_count" && count["state"] == "ok");
        CHECK(count["elapsed_ms"].is_number() && count["error"].is_null());
        const Json& measurements = count["outputs"]["measurements"];
        CHECK(measurements["type"] == "std::vector<Measurement>");
        CHECK(measurements["value"][0]["name"] == "bright_pixels");
        CHECK(measurements["value"][0]["value"] == 3.0);
        // 同一个工位、同样的原文：用留着的流程。reload 时重新加载。
        j = parseBody(cli.Post(tryPath("top"), eng, frameBody(seq), json_type));
        CHECK(j["reused"] == true && j["load_ms"] == 0.0 && stateOf(j, "count")["state"] == "ok");
        j = parseBody(cli.Post(tryPath("top"), eng, frameBody(seq, true), json_type));
        CHECK(j["reused"] == false);

        // 带 content：有副作用的节点和它的下游不创建、不运行；别的节点照常，给出全部输出端口。
        // ref_path 是相对路径，按流程文件（flows/top.json）的目录解析。
        const Json with_plc = flowContent(
            {countNode(),
             flowNode("plc", "test.plc", Json(), {{"measurements", "count.measurements"}}),
             flowNode("after", "test.after_plc", Json(), {{"sent", "plc.sent"}}),
             inspectNode("inspect", {{"ref_path", "ref.png"}})},
            Json::array({"count.measurements", "plc.sent", "after.ok", "inspect.width"}));
        const int inits_before = g_inspect_inits.load();
        res = cli.Post(tryPath("top"), eng, contentBody(with_plc, seq), json_type);
        CHECK(res && res->status == 200);
        j = parseBody(res);
        CHECK(j["reused"] == false && j["error"].is_null());
        CHECK(idsOf(j) == (std::vector<std::string>{"count", "plc", "after", "inspect"}));
        CHECK(stateOf(j, "count")["state"] == "ok");
        CHECK(stateOf(j, "plc")["state"] == "skipped" && stateOf(j, "after")["state"] == "skipped");
        CHECK(stateOf(j, "plc")["outputs"] == Json::object());
        Json inspect = stateOf(j, "inspect");
        CHECK(inspect["state"] == "ok");
        CHECK(inspect["outputs"]["width"] ==
              Json({{"type", "std::int64_t"}, {"value", kFrameWidth}}));
        const std::string ref = inspect["outputs"]["ref"]["value"].get<std::string>();
        CHECK(fs::u8path(ref).is_absolute() && fs::u8path(ref).filename() == "ref.png" &&
              fs::u8path(ref).parent_path().filename() == "flows");
        CHECK(g_plc_created.load() == plc_created);
        CHECK(g_inspect_inits.load() == inits_before + 1);
        // 同样的内容再试：留着的流程，不再 init()。换个工位就重新加载。
        j = parseBody(cli.Post(tryPath("top"), eng, contentBody(with_plc, seq), json_type));
        CHECK(j["reused"] == true && g_inspect_inits.load() == inits_before + 1);
        j = parseBody(cli.Post(tryPath("side"), eng, contentBody(with_plc, side_seq), json_type));
        CHECK(j["reused"] == false && j["image"]["frame"] == side_seq);
        CHECK(g_inspect_inits.load() == inits_before + 2);
        j = parseBody(cli.Post(tryPath("side"), eng, contentBody(with_plc, side_seq), json_type));
        CHECK(j["reused"] == true);

        // 节点出错：照样 200，error 带节点；出错的节点给出已经写出的输出，后面的没跑。
        const Json failing = flowContent(
            {countNode(), inspectNode("inspect", {{"fail", true}}), inspectNode("late")});
        res = cli.Post(tryPath("top"), eng, contentBody(failing, seq), json_type);
        CHECK(res && res->status == 200);
        j = parseBody(res);
        CHECK(j["error"]["code"] == "NotFound" && j["error"]["node"] == "inspect");
        CHECK(j["error"]["message"] == "node \"inspect\" (test.inspect): no edge found");
        CHECK(stateOf(j, "count")["state"] == "ok");
        inspect = stateOf(j, "inspect");
        CHECK(inspect["state"] == "error" && inspect["elapsed_ms"].is_number());
        CHECK(inspect["error"] == Json({{"code", "NotFound"}, {"message", "no edge found"}}));
        CHECK(inspect["outputs"].size() == 1 &&
              inspect["outputs"]["width"]["value"] == kFrameWidth);
        CHECK(stateOf(j, "late")["state"] == "not_run" &&
              stateOf(j, "late")["elapsed_ms"].is_null());

        // 全部跳过：什么都不跑，不加载。
        const Json only_plc = flowContent(
            {flowNode("plc", "test.plc", Json(), {{"measurements", "count.measurements"}})});
        res = cli.Post(tryPath("top"), eng, contentBody(only_plc, seq), json_type);
        CHECK(res && res->status == 200);
        j = parseBody(res);
        CHECK(j["reused"] == false && j["load_ms"] == 0.0 && j["total_ms"] == 0.0);
        CHECK(j["error"].is_null() && j["image"]["frame"] == seq);
        CHECK(stateOf(j, "plc")["state"] == "skipped" && g_plc_created.load() == plc_created);

        // 加载不通过：错误码同 PUT，带节点；输入对不上：inputs_mismatch，不带节点。
        res = cli.Post(tryPath("top"), eng, contentBody(flowContent({countNode(300)}), seq),
                       json_type);
        checkError(res, 400, "InvalidArgument", "", "bad parameter");
        CHECK(parseBody(res)["error"]["node"] == "count");
        Json unknown_op = flowContent({countNode(), inspectNode("ghost")});
        unknown_op["nodes"][1]["op"] = "test.ghost";
        res = cli.Post(tryPath("top"), eng, contentBody(unknown_op, seq), json_type);
        checkError(res, 404, "NotFound", "", "unknown operator");
        CHECK(parseBody(res)["error"]["node"] == "ghost");
        Json renamed = flowContent({countNode()});
        renamed["inputs"][0]["name"] = "img";
        renamed["nodes"][0]["inputs"]["image"] = "input.img";
        res = cli.Post(tryPath("top"), eng, contentBody(renamed, seq), json_type);
        checkError(res, 400, "InvalidArgument", "inputs_mismatch", "inputs mismatch");
        CHECK(!parseBody(res)["error"].contains("node"));

        // 正文不对、样图不在、帧不在了。
        checkError(cli.Post(tryPath("top"), eng, "{}", json_type), 400, "InvalidArgument", "",
                   "no image");
        checkError(cli.Post(tryPath("top"), eng, R"({"image": {"sample": 1}})", json_type), 404,
                   "NotFound", "sample_not_found", "sample");
        checkError(cli.Post(tryPath("top"), eng, frameBody(seq + 1000), json_type), 404, "NotFound",
                   "frame_gone", "frame gone");

        // 样图（3.12）：传一张 40 × 30、有 5 个亮点的 PGM，在上面跑磁盘上的流程。
        std::string pixels(static_cast<std::size_t>(kFrameWidth * kFrameHeight), '\x10');
        for (std::size_t i = 0; i < 5; ++i) pixels[i * 7] = '\xc8';
        res =
            cli.Post("/api/v1/samples", eng, "P5 40 30 255\n" + pixels, "application/octet-stream");
        const Json uploaded = parseBody(res);
        CHECK(res && res->status == 200 && uploaded.contains("sample"));
        const std::uint64_t sample_id =
            uploaded.contains("sample") ? uploaded["sample"].value("id", std::uint64_t{0}) : 0;
        res = cli.Post(tryPath("top"), eng,
                       R"({"image": {"sample": )" + std::to_string(sample_id) + "}}", json_type);
        CHECK(res && res->status == 200);
        j = parseBody(res);
        CHECK(j["image"] == Json({{"sample", sample_id},
                                  {"width", kFrameWidth},
                                  {"height", kFrameHeight},
                                  {"channels", 1},
                                  {"depth", "u8"}}));
        CHECK(j["error"].is_null() &&
              stateOf(j, "count")["outputs"]["measurements"]["value"][0]["value"] == 5.0);

        // 试跑不改文件，不写审计日志。
        CHECK(readAuditFile(data_dir / "audit.jsonl").size() == audit_lines);

        // 同一时间只跑一个；开始运行等试跑跑完，并放掉留着的流程。
        g_gate_entered = false;
        g_gate_open = false;
        const Json gated = flowContent({countNode(), inspectNode("gate", {{"wait", true}})});
        httplib::Result gated_res;
        std::thread trying([&] {
            httplib::Client c("127.0.0.1", port);
            gated_res = c.Post(tryPath("top"), eng, contentBody(gated, seq), json_type);
        });
        CHECK(waitUntil([] { return g_gate_entered.load(); }));
        checkError(cli.Post(tryPath("top"), eng, frameBody(seq), json_type), 409,
                   "FailedPrecondition", "busy", "busy");
        std::atomic<bool> start_done{false};
        httplib::Result start_res;
        std::thread starting([&] {
            httplib::Client c("127.0.0.1", port);
            c.set_read_timeout(std::chrono::seconds(30));
            start_res = c.Post("/api/v1/run/start", eng, "", json_type);
            start_done = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(!start_done.load());
        CHECK(parseBody(cli.Get("/api/v1/run"))["state"] == "stopped");
        CHECK(g_live_ops.load() > 0);  // 试跑的流程还在
        g_gate_open = true;
        trying.join();
        CHECK(gated_res && gated_res->status == 200);
        CHECK(parseBody(gated_res)["error"].is_null());
        CHECK(stateOf(parseBody(gated_res), "gate")["state"] == "ok");
        starting.join();
        CHECK(start_res && start_res->status == 200);
        CHECK(g_live_ops.load() == 0);  // 开始运行时放掉了留着的流程
        checkError(cli.Post(tryPath("top"), eng, frameBody(seq), json_type), 409,
                   "FailedPrecondition", "running", "running again");
        // 等这次运行留下一帧再停：开始运行时帧从头留，工位线程还没取到图就停下的话一帧都没有，
        // 下面就没有帧可用（机器忙时会这样）。
        CHECK(waitUntil([&] { return newestFrame(cli, "top") > 0; }));
        res = cli.Post("/api/v1/run/stop", eng, "", json_type);
        CHECK(res && res->status == 200);

        // 流程文件不在：不带 content 返回 file_not_found；带 content 照样试，
        // 相对路径按那个路径的目录解析。
        const std::uint64_t last = newestFrame(cli, "top");
        CHECK(last > 0);
        top["flow"] = "flows/新流程/missing.json";
        writeStationFile(station_path, {top, side});
        checkError(cli.Post(tryPath("top"), eng, frameBody(last), json_type), 404, "NotFound",
                   "file_not_found", "missing flow file");
        res = cli.Post(tryPath("top"), eng, contentBody(with_plc, last), json_type);
        CHECK(res && res->status == 200);
        j = parseBody(res);
        CHECK(j["reused"] == false && stateOf(j, "inspect")["state"] == "ok");
        const fs::path ref2 =
            fs::u8path(stateOf(j, "inspect")["outputs"]["ref"]["value"].get<std::string>());
        CHECK(ref2.parent_path().filename().u8string() == "新流程");
        CHECK(!fs::exists(dir.path / "flows" / fs::u8path("新流程")));  // 试跑不建目录
        // 工位文件坏了。
        writeFile(station_path, "{");
        checkError(cli.Post(tryPath("top"), eng, frameBody(last), json_type), 409,
                   "FailedPrecondition", "station_file_invalid", "bad station file");
        CHECK(g_live_ops.load() > 0);  // 上面带 content 的试跑留着流程
    }
    // 服务停下时放掉留着的流程。
    CHECK(g_live_ops.load() == 0);
    CHECK(g_plc_created.load() == plc_created);
}

}  // namespace

int main() {
    testParseTryRequest();
    testSkippedNodes();
    testTryNodesJson();
    testTryServer();
    if (g_failures.load() == 0) std::cout << "all oi_station try tests passed\n";
    return g_failures.load();
}
