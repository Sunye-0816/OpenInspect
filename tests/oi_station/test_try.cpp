// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑流程（docs/api/service-api.md 3.11）里不碰服务状态的纯函数：
// 1. 读请求的正文：content、image 的 frame 和 sample、reload，各种不对的写法。
// 2. 找出不运行的节点（side_effects 和它们的下游，节点可以写在上游前面），去掉它们和指向它们的
//    流程输出，别的键和顺序不变；节点 ID 重复、不像流程时什么都不去掉。
// 3. 返回的 nodes（按文件里的顺序，ok、error、not_run、skipped，跑了的给出写出的输出端口）
//    和 error。

#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "api_json.h"
#include "flow_try.h"
#include "run_test_support.h"

namespace {

using namespace station_test;
using Strings = std::set<std::string>;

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

    for (const char* bad :
         {"", "[]", "nope", R"({"image": 1})", R"({"image": {}})",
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

}  // namespace

int main() {
    testParseTryRequest();
    testSkippedNodes();
    testTryNodesJson();
    if (g_failures.load() == 0) std::cout << "all oi_station try tests passed\n";
    return g_failures.load();
}
