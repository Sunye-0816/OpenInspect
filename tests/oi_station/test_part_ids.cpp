// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工件编号（docs/api/service-api.md 3.15，任务 029）：按时间对应、只用一次、开始运行时清空，
// HTTP 接口，进 cycle 消息和运行记录，按编号查记录，旧记录库的升级。
#include <sqlite3.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "part_ids.h"
#include "recorder.h"
#include "run_manager.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using namespace oi::station;

void testValid() {
    CHECK(PartIds::isValid("SN20261210-0815"));
    CHECK(PartIds::isValid("工件 1"));
    CHECK(PartIds::isValid(std::string(128, 'x')));
    CHECK(!PartIds::isValid(std::string(129, 'x')));
    CHECK(!PartIds::isValid(""));
    CHECK(!PartIds::isValid("a\nb"));
    CHECK(!PartIds::isValid("a\x7F"));
    CHECK(!PartIds::isValid("\xC2\x85"));  // U+0085
    CHECK(!PartIds::isValid("\xFF"));
}

void testFromText() {
    CHECK(PartIds::fromText("SN-1") == "SN-1");
    CHECK(PartIds::fromText(" \r\n\n  工件 1 \t\r\nSN-2") == "工件 1");
    CHECK(PartIds::fromText("").empty() && PartIds::fromText(" \n\t\n").empty());
    // 第一行不合要求就没有编号，不拿别的行来顶。
    CHECK(PartIds::fromText(std::string(129, 'x') + "\nSN-2").empty());
    CHECK(PartIds::fromText("01\x1D"
                            "21\nSN-2")
              .empty());  // GS1 的分隔符
    CHECK(PartIds::fromText("\xFF").empty());
}

void testTakeByTime() {
    PartIds ids;
    CHECK(ids.next("top").empty());
    CHECK(ids.take("top", 100).empty());

    // 只用一次。
    ids.set("top", "A", 10);
    CHECK(ids.next("top") == "A");
    CHECK(ids.next("side").empty());
    CHECK(ids.take("side", 20).empty());
    CHECK(ids.take("top", 20) == "A");
    CHECK(ids.take("top", 30).empty());

    // 帧到达之前写的，后写的换掉先写的。
    ids.set("top", "B", 40);
    ids.set("top", "C", 50);
    CHECK(ids.take("top", 50) == "C");
    CHECK(ids.next("top").empty());

    // 两帧排着队时，后一件的编号已经写进来了：各拿各的。
    ids.set("top", "D", 60);
    ids.set("top", "E", 80);
    CHECK(ids.next("top") == "E");
    CHECK(ids.take("top", 70) == "D");
    CHECK(ids.take("top", 90) == "E");

    // F 的帧丢了：下一帧拿到的是 G，不是 F。
    ids.set("top", "F", 100);
    ids.set("top", "G", 120);
    CHECK(ids.take("top", 130) == "G");
    CHECK(ids.take("top", 140).empty());

    // 清掉：之前到的帧照样有编号，之后到的没有。
    ids.set("top", "H", 150);
    ids.set("top", "", 170);
    CHECK(ids.next("top").empty());
    CHECK(ids.take("top", 160) == "H");
    CHECK(ids.take("top", 180).empty());

    // 相机不给时间：按现在算。
    ids.set("top", "I");
    CHECK(ids.take("top", 0) == "I");

    // 一直没有帧来时不会越积越多，丢的是最早的。
    for (int i = 0; i < 100; ++i) ids.set("top", std::to_string(i), 1000 + i);
    CHECK(ids.next("top") == "99");
    CHECK(ids.take("top", 1000 + 35).empty());
    CHECK(ids.take("top", 1000 + 36) == "36");
    ids.clear();
    CHECK(ids.next("top").empty());
    CHECK(ids.take("top", 5000).empty());
}

// 一个线程写，一个线程取：每个编号最多用一次，取到的先后和写的一样。
void testConcurrent() {
    PartIds ids;
    constexpr int kCount = 20000;
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (int i = 1; i <= kCount; ++i) ids.set("top", std::to_string(i));
        done = true;
    });
    int last = 0;
    bool ordered = true;
    while (true) {
        const bool finished = done;
        const std::string id = ids.take("top", 0);
        if (!id.empty()) {
            const int value = std::stoi(id);
            ordered = ordered && value > last;
            last = value;
        } else if (finished) {
            break;
        }
    }
    writer.join();
    CHECK(ordered);
    CHECK(last == kCount);
}

struct Collector : RunListener {
    std::mutex mutex;
    std::vector<Json> cycles;
    void onRunState(RunState, const std::string&, const oi::Status*,
                    std::chrono::system_clock::time_point) override {}
    void onCamera(const oi::cli::CameraEvent&, const std::string&,
                  std::chrono::system_clock::time_point) override {}
    void onCycle(const oi::cli::CycleResult& r, std::chrono::system_clock::time_point t) override {
        std::lock_guard<std::mutex> lock(mutex);
        cycles.push_back(cycleFields(r, t));
    }
    // 用过的编号 → 用了几次。
    std::map<std::string, int> used(const std::string& station) {
        std::lock_guard<std::mutex> lock(mutex);
        std::map<std::string, int> out;
        for (const auto& c : cycles) {
            if (c["station"] == station && c["part_id"].is_string())
                ++out[c["part_id"].get<std::string>()];
        }
        return out;
    }
    std::size_t count() {
        std::lock_guard<std::mutex> lock(mutex);
        return cycles.size();
    }
};

// 假的读码算子：每件换一段文字，每三件里有一件读完以后报错，还有一件没读到。
class ReadTextOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.read_text";
        i.version = "1.0.0";
        i.license = "Apache-2.0";
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"text", "std::string"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        const int n = next_++;
        const std::string id = " R" + std::to_string(n) + "\nsecond line";
        ctx.set(out[0], n % 3 == 2 ? std::string("\n") : id);
        if (n % 3 == 1) return oi::Status(oi::StatusCode::kInternal, "failed after reading");
        return oi::Status::Ok();
    }

private:
    int next_ = 0;
};

// 流程写了 part_id_from：外面给了的用外面的，没给的用读到的，读到什么就是哪一件的。
void testFromFlow() {
    TempDir dir;
    oi::Registry registry;
    CHECK(registry.addCameraDriver(&makeRunDriver).ok());
    const auto make = []() -> std::unique_ptr<oi::IOperator> {
        return std::make_unique<ReadTextOp>();
    };
    CHECK(registry.add(make).ok());
    // 编号取自的输出不必写进 outputs。
    writeFile(dir.path / "read.json", R"({"format": "openinspect.flow", "version": 1,
        "name": "读码", "inputs": [{"name": "image", "type": "Image"}],
        "nodes": [{"id": "read", "op": "test.read_text", "inputs": {"image": "input.image"}}],
        "outputs": [], "part_id_from": "read.text"})");
    Json top = station("top", "a");
    top["flow"] = (dir.path / "read.json").u8string();
    writeStationFile(dir.path / "station.json", {top});

    Collector collector;
    RunManagerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.listener = &collector;
    RunManager manager(registry, opts);
    bool flag = false;
    CHECK(manager.start("", &flag).ok());
    CHECK(waitUntil([&] { return collector.count() >= 30; }));
    manager.partIds().set("top", "GIVEN");
    CHECK(waitUntil([&] { return collector.used("top").count("GIVEN") != 0; }));
    const std::size_t before = collector.count();
    CHECK(waitUntil([&] { return collector.count() >= before + 10; }));
    CHECK(manager.stop("", &flag).ok());

    std::size_t given = 0;
    for (std::size_t i = 0; i < collector.cycles.size(); ++i) {
        const Json& c = collector.cycles[i];
        CHECK(c["outcome"] == (i % 3 == 1 ? "error" : "none"));
        if (c["part_id"] == "GIVEN") {
            ++given;
        } else {
            CHECK(c["part_id"] == (i % 3 == 2 ? Json(nullptr) : Json("R" + std::to_string(i))));
        }
    }
    CHECK(given == 1);
    RecordFilter filter;
    filter.part_id = "R3";
    const Json page = RecordStore::list(dir.path / "records" / "records.db", filter);
    CHECK(page["records"].size() == 1 && page["records"][0]["seq"] == 4);
}

void testRun() {
    TempDir dir;
    Collector collector;
    RunManagerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.listener = &collector;
    writeStationFile(dir.path / "station.json", {station("top", "a"), station("side", "b")});
    RunManager manager(testRegistry(), opts);
    const auto next = [&](std::size_t i) {
        return manager.toJson()["stations"][i]["next_part_id"];
    };

    // 没运行时写的看得到，开始运行时清掉。
    manager.partIds().set("top", "OLD");
    CHECK(next(0) == "OLD");
    CHECK(next(1).is_null());
    bool flag = false;
    CHECK(manager.start("", &flag).ok());
    CHECK(next(0).is_null());

    std::vector<std::string> top_ids;
    for (int i = 0; i < 20; ++i) {
        const std::string top = "T" + std::to_string(i);
        const std::string side = "S" + std::to_string(i);
        top_ids.push_back(top);
        manager.partIds().set("top", top);
        manager.partIds().set("side", side);
        CHECK(waitUntil([&] {
            return collector.used("top").count(top) != 0 && collector.used("side").count(side) != 0;
        }));
        CHECK(next(0).is_null() && next(1).is_null());
    }
    const std::size_t before = collector.count();
    CHECK(waitUntil([&] { return collector.count() >= before + 10; }));
    CHECK(manager.stop("", &flag).ok());
    const auto used = collector.used("top");
    CHECK(used.size() == 20);
    for (const auto& id : top_ids) CHECK(used.count(id) != 0 && used.at(id) == 1);
    CHECK(collector.used("side").size() == 20);

    // 记录里的编号和 cycle 消息一样，能按编号查。
    const auto db = dir.path / "records" / "records.db";
    RecordFilter filter;
    filter.part_id = "T7";
    const Json page = RecordStore::list(db, filter);
    CHECK(page["records"].size() == 1 && page["more"] == false);
    CHECK(page["records"][0]["station"] == "top" && page["records"][0]["part_id"] == "T7");
    filter.stations = {"side"};
    CHECK(RecordStore::list(db, filter)["records"].empty());
    filter.stations = {"top"};
    filter.outcomes = {"pass"};
    CHECK(RecordStore::list(db, filter)["records"].size() == 1);
    filter.outcomes = {"fail"};
    CHECK(RecordStore::list(db, filter)["records"].empty());
    filter = RecordFilter();
    filter.part_id = "t7";  // 区分大小写
    CHECK(RecordStore::list(db, filter)["records"].empty());
    filter = RecordFilter();
    filter.limit = 1000;
    std::size_t with_id = 0;
    std::size_t without_id = 0;
    const Json all = RecordStore::list(db, filter);
    for (const auto& row : all["records"]) ++(row["part_id"].is_null() ? without_id : with_id);
    CHECK(with_id == 40 && without_id > 0);
}

void testHttp() {
    TempDir dir;
    StationServerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.users_file = (dir.path / "users.json").u8string();
    writeUsersFile(dir.path / "users.json");
    writeStationFile(dir.path / "station.json", {station("top", "missing")});
    StationServer server(testRegistry(), opts);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const auto eng = bearer(loginToken(cli, "zhang"));
    const auto viewer = bearer(loginToken(cli, "wang"));
    const auto put = [&](const std::string& id, const std::string& body,
                         const httplib::Headers& who) {
        return cli.Put("/api/v1/stations/" + id + "/part", who, body, "application/json");
    };
    const auto next = [&] {
        return parseBody(cli.Get("/api/v1/run", viewer))["stations"][0]["next_part_id"];
    };

    checkError(put("top", R"({"part_id":"A"})", {}), 403, "PermissionDenied", "", "no token");
    checkError(put("top", R"({"part_id":"A"})", viewer), 403, "PermissionDenied", "", "viewer");
    checkError(put("nope", R"({"part_id":"A"})", eng), 404, "NotFound", "station_not_found",
               "unknown station");
    for (const auto& body : {std::string("{"), std::string("[]"), std::string("{}"),
                             std::string(R"({"part_id":5})"), std::string(R"({"part_id":"a\nb"})"),
                             R"({"part_id":")" + std::string(129, 'x') + "\"}"}) {
        checkError(put("top", body, eng), 400, "InvalidArgument", "", body);
    }
    CHECK(next().is_null());

    auto res = put("top", R"({"part_id":"工件-1"})", eng);
    CHECK(res && res->status == 200);
    CHECK(parseBody(res) == Json({{"station", "top"}, {"part_id", "工件-1"}}));
    CHECK(next() == "工件-1");
    res = put("top", R"({"part_id":"工件-2"})", eng);
    CHECK(next() == "工件-2");
    for (const char* clear : {R"({"part_id":null})", R"({"part_id":""})"}) {
        CHECK(put("top", R"({"part_id":"X"})", eng)->status == 200 && next() == "X");
        res = put("top", clear, eng);
        CHECK(res && res->status == 200 && parseBody(res)["part_id"].is_null());
        CHECK(next().is_null());
    }

    // 相机没连上时编号留着，不会被取走。
    CHECK(cli.Post("/api/v1/run/start", eng)->status == 200);
    CHECK(put("top", R"({"part_id":"WAIT"})", eng)->status == 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(next() == "WAIT");
    CHECK(cli.Post("/api/v1/run/stop", eng)->status == 200);

    checkError(cli.Get("/api/v1/records?part_id=", viewer), 400, "InvalidArgument", "", "empty");
    checkError(cli.Get("/api/v1/records?part_id=a&part_id=b", viewer), 400, "InvalidArgument", "",
               "twice");
    res = cli.Get("/api/v1/records?part_id=" + httplib::encode_uri_component("工件-1"), viewer);
    CHECK(res && res->status == 200 && parseBody(res)["records"].empty());
    // 写编号不进审计日志。
    for (const auto& entry : readAuditFile(dir.path / "audit.jsonl"))
        CHECK(entry["action"] != "station.part");
    server.stop();
}

// 029 以前的记录库：没有 part_id 列。打开时自动加上，旧记录读出来是 null，新记录照常写。
void testUpgrade() {
    TempDir dir;
    fs::create_directories(dir.path / "records");
    const auto path = dir.path / "records" / "records.db";
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.u8string().c_str(), &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db, R"(
        CREATE TABLE records(
            id INTEGER PRIMARY KEY AUTOINCREMENT,time_ms INTEGER,station TEXT,seq INTEGER,
            outcome TEXT,summary TEXT,outputs TEXT,image TEXT,path TEXT,bytes INTEGER DEFAULT 0);
        INSERT INTO records(time_ms,station,seq,outcome,summary,outputs)
            VALUES(1,'top',1,'pass','{"station":"top","outcome":"pass"}','{}');
        PRAGMA user_version=1;)",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
    for (int round = 0; round < 2; ++round) {
        RecordStore store;
        store.ensureOpen(dir.path.u8string());
        CHECK(store.available());
        oi::StationFile config;
        config.records.keep_days = 0;
        config.stations.resize(1);
        config.stations[0].id = "top";
        Recorder recorder(store, config, {}, {});
        oi::cli::CycleResult r;
        r.station_id = "top";
        r.seq = 2;
        r.part_id = "NEW" + std::to_string(round);
        recorder.enqueue(0, r, std::chrono::system_clock::now());
    }
    RecordFilter filter;
    const Json rows = RecordStore::list(path, filter)["records"];
    CHECK(rows.size() == 3);
    if (rows.size() != 3) return;
    CHECK(rows[0]["part_id"] == "NEW1" && rows[1]["part_id"] == "NEW0");
    CHECK(rows[2].contains("part_id") && rows[2]["part_id"].is_null());
    CHECK(RecordStore::find(path, 1)["part_id"].is_null());
    filter.part_id = "NEW0";
    CHECK(RecordStore::list(path, filter)["records"].size() == 1);
}

}  // namespace

int main() {
    testValid();
    testFromText();
    testTakeByTime();
    testConcurrent();
    testFromFlow();
    testRun();
    testHttp();
    testUpgrade();
    if (g_failures.load() == 0) std::cout << "all part id tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
