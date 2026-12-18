// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

#include <httplib.h>

#include <atomic>
#include <future>

#include "recorder.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {
using namespace station_test;
using namespace oi::station;
std::atomic<bool> gate{false}, entered{false};
std::atomic<int> effects{0};

class Probe final : public oi::IOperator {
    bool effect_;

public:
    explicit Probe(bool effect) : effect_(effect) {}
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = effect_ ? "test.effect" : "test.wait";
        i.license = "Apache-2.0";
        i.version = "1.0.0";
        i.summary = "Controlled replay error";
        i.side_effects = effect_;
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"value", "bool"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        if (effect_) ++effects;
        entered = true;
        waitUntil([] { return !gate.load(); }, 1500);
        return {oi::StatusCode::kInvalidArgument, "probe"};
    }
};
const std::string base = "/api/v1/stations/pattern/flow/", replay = base + "replay",
                  mime = "application/json";
const Json selected = {{"records", {{"ids", {4, 8, 4, 2}}}}};

void testReplay() {
    TempDir dir;
    auto& registry = testRegistry();
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PATTERN_PLUGIN_PATH, registry).ok());
    CHECK(
        registry
            .add(+[]() -> std::unique_ptr<oi::IOperator> { return std::make_unique<Probe>(true); })
            .ok());
    CHECK(
        registry
            .add(+[]() -> std::unique_ptr<oi::IOperator> { return std::make_unique<Probe>(false); })
            .ok());
    auto cfg = Json::parse(
        fileText(fs::u8path(OI_CLI_TEST_DATA_DIR) / "live_test_pattern.json"))["stations"][0];
    cfg["flow"] = station("x", "x")["flow"];
    cfg["save_images"] = {{"when", "ng"}, {"ok_every", 2}, {"dir", "images"}};
    auto setup = [&] {
        writeStationFile(dir.path / "station.json", {cfg, station("side", "cam")});
    };
    writeStationFile(dir.path / "station.json", {cfg});
    writeUsersFile(dir.path / "users.json");
    StationServerOptions opt;
    std::atomic<int> decodes{0};
    opt.on_record_decode = [&] { ++decodes; };
    opt.station_file = (dir.path / "station.json").u8string();
    opt.users_file = (dir.path / "users.json").u8string();
    opt.data_dir = dir.path.u8string();
    opt.write_image = [](const std::string& path, const oi::Image& im) {
        std::string pgm = "P5 160 120 255\n";
        for (int y = 0; y < im.height; ++y)
            pgm.append(reinterpret_cast<const char*>(im.data.get() + y * im.stride), im.width);
        writeFile(fs::u8path(path), pgm);
        return oi::Status::Ok();
    };
    StationServer server(registry, opt);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client c("127.0.0.1", server.port());
    const auto eng = bearer(loginToken(c, "zhang"));
    auto post = [&](const Json& body) { return c.Post(replay, eng, body.dump(), mime); };
    auto start = [&] { return c.Post("/api/v1/run/start", eng, "", mime); };
    auto stop = [&] { return c.Post("/api/v1/run/stop", eng, "", mime); };
    CHECK(start()->status == 200);
    auto busy = post(selected);
    checkError(busy, 409, "FailedPrecondition", "running", "replay");
    if (!busy || busy->status != 409) return;
    CHECK(waitUntil([&] { return cyclesOf(parseBody(c.Get("/api/v1/run")), 0) >= 12; }));
    CHECK(stop()->status == 200);
    setup();
    auto records = [&] { return parseBody(c.Get("/api/v1/records"))["records"]; };
    const auto rows = records();
    const auto audit = readAuditFile(dir.path / "audit.jsonl").size();
    CHECK(c.Post(replay, selected.dump(), mime)->status == 403);
    for (auto s : {"{}", "null", R"({"ids":[]})", R"({"ids":[0]})", R"({"ids":[1],"limit":1})",
                   R"({"limit":1001})", R"({"limit":0})", R"({"outcome":["ng"]})",
                   R"({"from":"yesterday"})"})
        CHECK(post({{"records", Json::parse(s)}})->status == 400);
    CHECK(post({{"records", {{"ids", std::vector<int>(1001, 4)}}}})->status == 400);
    checkError(post({{"records", {{"ids", {999999}}}}}), 404, "NotFound", "record_not_found",
               "missing");
    checkError(c.Post("/api/v1/stations/side/flow/replay", eng, selected.dump(), mime), 400,
               "InvalidArgument", "station_mismatch", "wrong station");
    auto ws = connectEvents(server.port());
    CHECK(ws->connect() && ws->send(R"({"type":"hello","subscribe":{}})"));
    CHECK(nextMessageOfType(*ws, "welcome")["role"] == "viewer");
    std::string url;
    auto begin = [&](const Json& body) {
        auto r = post(body);
        CHECK(r && r->status == 202);
        auto j = parseBody(r).at("replay");
        CHECK(!j.contains("results"));
        url = replay + "/" + j.at("id").dump();
        return j;
    };
    auto done = [&] {
        Json j;
        CHECK(waitUntil([&] {
            j = parseBody(c.Get(url))["replay"];
            return j["state"] != "running";
        }));
        CHECK(j["finished_at"].is_string());
        return j;
    };
    // 记录页正在查看 12。重跑 8、4 不能挤掉它，随后看原图局部应命中缓存。
    CHECK(c.Get("/api/v1/records/12/image")->status == 200);
    CHECK(decodes == 1);
    auto j = begin(selected);
    CHECK(j["id"] == 1 && j["skipped"] == 1 && j["total"] == 2);
    j = done();
    CHECK(j["state"] == "done" && j["done"] == 2 && j["changed"] == 0 && j["errors"] == 0);
    CHECK(j["results"][0]["record"] == 8 && j["results"][1]["record"] == 4);
    CHECK(decodes == 3);
    CHECK(c.Get("/api/v1/records/12/region?x=0&y=0&w=1&h=1")->status == 200);
    CHECK(decodes == 3);
    Json msg;
    do {
        msg = nextMessageOfType(*ws, "replay")["replay"];
    } while (msg["state"] == "running");
    CHECK(msg["state"] == "done" && !msg.contains("results"));
    CHECK(c.Delete(url)->status == 403 && c.Delete(url, eng)->status == 204);
    auto first = url;
    j = begin({{"records", {{"ids", {2}}}}});
    CHECK(j["skipped"] == 1 && j["state"] == "done" && j["total"] == 0);
    CHECK(nextMessageOfType(*ws, "replay")["replay"] == j);
    ws->close();
    checkError(c.Get(first), 404, "NotFound", "replay_not_found", "old replay");
    CHECK(c.Delete(first, eng)->status == 404);
    const auto count = decodes.load();
    begin({{"records", {{"ids", {12}}}}});
    CHECK(done()["done"] == 1 && decodes == count + 1);  // 重跑 12 也不能读缓存。
    auto flow = Json::parse(fileText(fs::u8path(cfg["flow"].get<std::string>())));
    flow["nodes"][0]["params"]["max_count"] = 1000;
    auto time = [&](int id) { return rows.at(rows.size() - id).at("time"); };
    Json body = {
        {"content", flow},
        {"records", {{"from", time(4)}, {"to", time(12)}, {"outcome", {"fail"}}, {"limit", 1}}}};
    begin(body);
    j = done();
    auto result = j.at("results").at(0);
    CHECK(j["total"] == 1 && j["changed"] == 1 && result["record"] == 8);
    CHECK(result["before"] == "fail" && result["after"] == "pass" && result["error"].is_null());
    Json trial = {{"image", {{"record", 4}}}, {"content", flow}};
    CHECK(parseBody(c.Post(base + "try", eng, trial.dump(), mime))["reused"] == true);
    flow["nodes"].push_back(
        {{"id", "probe"}, {"op", "test.effect"}, {"inputs", {{"image", "input.image"}}}});
    body = selected;
    body["content"] = flow;
    begin(body);
    CHECK(done()["errors"] == 0 && effects == 0);
    body["content"]["nodes"][1]["op"] = "test.wait";
    begin(body);
    j = done();
    CHECK(j["errors"] == 2 && j["changed"] == 2 && j["results"][0]["after"] == "error");
    CHECK(j["results"][0]["error"]["code"] == "InvalidArgument");
    trial["content"] = body["content"];
    gate = true;
    entered = false;
    auto attempt = std::async(std::launch::async, [&] {
        httplib::Client other("127.0.0.1", server.port());
        return other.Post(base + "try", eng, trial.dump(), mime);
    });
    CHECK(waitUntil([] { return entered.load(); }));
    checkError(post(selected), 409, "FailedPrecondition", "busy", "try in progress");
    gate = false;
    CHECK(attempt.get()->status == 200);
    auto block = [&] {
        entered = false;
        gate = true;
        begin(body);
        CHECK(waitUntil([] { return entered.load(); }));
    };
    block();
    checkError(post(selected), 409, "FailedPrecondition", "busy", "second replay");
    checkError(c.Post(base + "try", eng, trial.dump(), mime), 409, "FailedPrecondition", "busy",
               "try");
    CHECK(c.Delete(url, eng)->status == 204);
    gate = false;
    j = done();
    CHECK(j["state"] == "cancelled" && j["done"] == 1);
    CHECK(c.Delete(url, eng)->status == 204);
    CHECK(records() == rows && readAuditFile(dir.path / "audit.jsonl").size() == audit);
    std::string path;
    RecordStore::find(dir.path / "records" / "records.db", 4, &path);
    block();
    fs::remove(fs::u8path(path));
    gate = false;
    j = done();
    CHECK(j["done"] == 1 && j["total"] == 1 && j["skipped"] == 2);
    CHECK(begin(selected)["skipped"] == 2);
    done();
    block();
    CHECK(start()->status == 200);
    CHECK(done()["state"] == "cancelled");
    CHECK(stop()->status == 200);
    block();
    server.stop();
    gate = false;
    fs::create_directory(dir.path / "blocked");
    writeFile(dir.path / "blocked" / "records", "x");
    opt.data_dir = (dir.path / "blocked").u8string();
    StationServer bad(registry, opt);
    CHECK(bad.start("127.0.0.1", 0).ok());
    httplib::Client other("127.0.0.1", bad.port());
    checkError(other.Post(replay, bearer(loginToken(other, "zhang")), selected.dump(), mime), 503,
               "Unavailable", "records_unavailable", "storage");
}
}  // namespace
int main() {
    testReplay();
    return g_failures.load() == 0 ? 0 : 1;
}
