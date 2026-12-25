// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 推给 MES（docs/io-mes-http.md，任务 029）：配置文件的检查，消息的内容，用假的 MES 试断线补发、
// 重启后接着发、各种应答、记录库换掉，口令不出现在日志和接口里，对接状态的接口。
#include <sqlite3.h>

#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "fake_mes.h"
#include "integration_config.h"
#include "mes_sender.h"
#include "output_json.h"
#include "recorder.h"
#include "run_test_support.h"
#include "station_log.h"
#include "station_server.h"
#include "tls_certificate.h"

namespace {

using namespace station_test;
using namespace oi::station;
using std::chrono::milliseconds;
using std::chrono::system_clock;

// 合法的配置，测试再改其中一处。
Json baseConfig() {
    return Json::parse(R"({"format": "openinspect.integration", "version": 1, "device": "AOI-01",
        "mes": {"url": "http://192.168.1.50:8080/api/inspection?token=q-secret&line=3",
                "headers": {"Authorization": "Bearer h-secret", "X-Line": "3"},
                "timeout_ms": 3000, "success": {"pointer": "/code", "equals": 0}}})");
}

void testConfig() {
    IntegrationConfig config;
    CHECK(parseIntegrationConfig(baseConfig().dump(), &config).ok());
    CHECK(config.device == "AOI-01" && config.mes);
    if (!config.mes) return;
    CHECK(config.mes->host == "192.168.1.50" && config.mes->port == 8080);
    CHECK(config.mes->target == "/api/inspection?token=q-secret&line=3");
    CHECK(config.mes->display_url == "http://192.168.1.50:8080/api/inspection");
    CHECK(config.mes->headers.size() == 2 && config.mes->timeout == milliseconds(3000));
    CHECK(config.mes->success && config.mes->success->pointer == "/code");

    const auto url = [&](const std::string& text) {
        Json j = baseConfig();
        j["mes"] = {{"url", text}};
        return parseIntegrationConfig(j.dump(), &config);
    };
    CHECK(url("http://mes").ok());
    CHECK(config.mes->host == "mes" && config.mes->port == 80 && config.mes->target == "/");
    CHECK(config.mes->timeout == milliseconds(5000) && !config.mes->success);
    CHECK(url("http://[fe80::1]:81?x=1").ok());
    CHECK(config.mes->host == "fe80::1" && config.mes->port == 81 && config.mes->target == "/?x=1");
    for (const char* bad :
         {"", "mes", "https://", "ftp://mes/", "http://", "http://:80/", "http://mes:0/",
          "http://mes:65536/", "http://mes:/", "http://mes:8x/", "http://a b/", "http://mes/检测",
          "http://mes/#a", "http://[::1", "http://[::1]x/", "http://m$s/"}) {
        CHECK(url(bad).code() == oi::StatusCode::kInvalidArgument);
    }

    // 加密的设置：不带加密的版本里写了就是错的，不能悄悄不加密（带加密的在 test_encryption.cpp）。
    CHECK(url("https://mes/").ok() == tlsSupported());
    for (const char* text : {R"({"mes": {"url": "http://mes", "certificate": null}})",
                             R"({"opcua": {"security": "none", "trust_any_client": false}})"}) {
        Json j = baseConfig();
        j.update(Json::parse(text));
        CHECK(parseIntegrationConfig(j.dump(), &config).ok());
    }
    for (const char* security : {"optional", "required"}) {
        Json j = baseConfig();
        j["opcua"] = {{"security", security}};
        CHECK(parseIntegrationConfig(j.dump(), &config).ok() == tlsSupported());
    }

    // OPC UA 可以单独开，每一项都有默认值。
    Json opcua = baseConfig();
    opcua.erase("mes");
    opcua["opcua"] = Json::object();
    CHECK(parseIntegrationConfig(opcua.dump(), &config).ok() && config.opcua && !config.mes);
    if (!config.opcua) return;
    CHECK(config.opcua->listen == "127.0.0.1" && config.opcua->port == 4840);
    CHECK(config.opcua->anonymous == OpcUaConfig::Anonymous::kRead);
    CHECK(config.opcua->max_measurements == 32);
    CHECK(config.opcua->security == OpcUaConfig::Security::kNone);
    CHECK(!config.opcua->trust_any_client);
    opcua["opcua"] = {
        {"listen", "0.0.0.0"}, {"port", 48010}, {"anonymous", "write"}, {"max_measurements", 1000}};
    CHECK(parseIntegrationConfig(opcua.dump(), &config).ok() && config.opcua);
    CHECK(config.opcua->listen == "0.0.0.0" && config.opcua->port == 48010);
    CHECK(config.opcua->anonymous == OpcUaConfig::Anonymous::kWrite);
    CHECK(config.opcua->max_measurements == 1000);

    // 每一处写错都报得出来，而且错误信息里没有口令。
    const auto bad = [&](const char* pointer, const Json& value, const std::string& expected) {
        Json j = baseConfig();
        Json* at = &j;
        std::istringstream path(pointer + 1);
        for (std::string key; std::getline(path, key, '/');) at = &(*at)[key];
        *at = value;
        const oi::Status st = parseIntegrationConfig(j.dump(), &config);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find("secret") == std::string::npos);
        if (st.message().find(expected) == std::string::npos) {
            CHECK(false);
            std::cerr << "  " << pointer << ": " << st.message() << "\n";
        }
    };
    bad("/format", "openinspect.station", "format");
    bad("/version", 2, "version");
    bad("/device", "", "device");
    bad("/device", 5, "device");
    bad("/mess", 1, "unknown key 'mess'");
    bad("/mes", 1, "mes");
    bad("/mes/tokn", 1, "unknown key 'mes.tokn'");
    bad("/mes/url", 1, "mes.url");
    bad("/mes/url", "http://zhang:secret@mes/", "mes.headers");
    bad("/mes/headers", 1, "mes.headers");
    bad("/mes/headers/X", 1, "mes.headers.X");
    bad("/mes/headers/X", "a\r\nY: b", "mes.headers.X");
    bad("/mes/headers/Host", "a", "mes.headers.Host");
    bad("/mes/headers/Bearer h-secret", "a", "valid header name");
    bad("/mes/timeout_ms", 99, "timeout_ms");
    bad("/mes/timeout_ms", 60001, "timeout_ms");
    bad("/mes/timeout_ms", 1.5, "timeout_ms");
    bad("/mes/success", 1, "mes.success");
    bad("/mes/success/pointer", "code", "JSON pointer");
    bad("/mes/success/equals", Json::array(), "equals");
    bad("/mes/success/x", 1, "mes.success.x");
    bad("/opcua", 1, "opcua");
    bad("/opcua/lisen", "0.0.0.0", "unknown key 'opcua.lisen'");
    bad("/opcua/listen", "", "opcua.listen");
    bad("/opcua/listen", "opc.tcp://0.0.0.0", "opcua.listen");
    bad("/opcua/port", 0, "opcua.port");
    bad("/opcua/port", 65536, "opcua.port");
    bad("/opcua/port", "4840", "opcua.port");
    bad("/opcua/anonymous", true, "opcua.anonymous");
    bad("/opcua/anonymous", "all", "opcua.anonymous");
    bad("/opcua/max_measurements", 0, "max_measurements");
    bad("/opcua/max_measurements", 1001, "max_measurements");
    bad("/opcua/security", true, "opcua.security");
    bad("/opcua/security", "sign", "opcua.security");
    bad("/opcua/trust_any_client", 1, "trust_any_client");
    bad("/mes/certificate", "h-secret", "mes.certificate");
    bad("/mes/certificate", 1, "mes.certificate");
    const oi::Status st = parseIntegrationConfig("{\n  \"device\": h-secret}", &config);
    CHECK(st.message() == "line 2, column 13: not valid JSON");
}

oi::cli::CycleResult cycle(std::uint64_t seq, const std::string& part_id) {
    oi::cli::CycleResult r;
    r.station_id = "top";
    r.seq = seq;
    r.part_id = part_id;
    r.outcome = oi::cli::CycleOutcome::kPass;
    oi::Measurement width;
    width.name = "宽度";
    width.value = 12.5;
    width.unit = "mm";
    width.lower = 12.0;
    width.upper = std::numeric_limits<double>::infinity();
    width.verdict = oi::Verdict::kPass;
    r.outputs.emplace_back("gauge.measurements", oi::Value(std::vector<oi::Measurement>{width}));
    r.outputs.emplace_back("gauge.count", oi::Value(std::int64_t{3}));
    r.outputs.emplace_back("read.text", oi::Value(std::string("SN-1\n批号 2")));
    r.outputs.emplace_back("rule.measurements", oi::Value(std::vector<oi::Measurement>{width}));
    return r;
}

// 几台相机的一件：两台的测量名一样，gap 要用两台的图，说不清是哪台的。
oi::cli::CycleResult multiCycle(std::uint64_t seq, const std::string& part_id) {
    oi::cli::CycleResult r = cycle(seq, part_id);
    r.outputs.emplace_back("gap.measurements", r.outputs[0].second);
    r.output_inputs = std::make_shared<const std::map<std::string, std::string>>(
        std::map<std::string, std::string>{{"gauge.measurements", "top"},
                                           {"rule.measurements", "side"},
                                           {"read.text", "side"},
                                           {"gap.measurements", ""}});
    return r;
}

// 数据目录和里面的记录库，可以随时写进几条记录。
struct Records {
    TempDir dir;
    std::unique_ptr<RecordStore> store = std::make_unique<RecordStore>();
    MesSender* sender = nullptr;
    std::uint64_t seq = 0;

    Records() { store->ensureOpen(dir.path.u8string()); }
    fs::path file() const { return dir.path / "records" / "records.db"; }

    void add(int count, system_clock::time_point time = system_clock::now(),
             decltype(&cycle) make = &cycle) {
        oi::StationFile config;
        config.records.keep_days = 0;
        config.stations.resize(1);
        config.stations[0].id = "top";
        RecordOptions options;
        options.after_write = [this] {
            if (sender != nullptr) sender->wake();
        };
        Recorder recorder(*store, config, options, {});
        for (int i = 0; i < count; ++i) {
            ++seq;
            recorder.enqueue(0, make(seq, "SN" + std::to_string(seq)), time);
        }
    }

    // 几句一起生效：发送线程看不到只改了一半的库。
    void sql(const std::string& text) const {
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(file().u8string().c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 3000);
        const std::string all = "BEGIN IMMEDIATE;" + text + "COMMIT;";
        CHECK(sqlite3_exec(db, all.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
};

MesSenderOptions senderOptions(const Records& records, int port) {
    MesSenderOptions o;
    o.config.host = "127.0.0.1";
    o.config.port = port;
    o.config.target = "/api";
    o.config.display_url = "http://127.0.0.1/api";
    o.device = "AOI-01";
    o.database = records.file().u8string();
    o.first_retry = milliseconds(20);
    o.max_retry = milliseconds(100);
    return o;
}

// 发送线程开着的一段。
struct Sending {
    Records& records;
    MesSender sender;
    Sending(Records& r, MesSenderOptions o) : records(r), sender(std::move(o)) {
        records.sender = &sender;
        sender.start();
    }
    ~Sending() {
        sender.stop();
        records.sender = nullptr;
    }
    bool reaches(const char* key, const Json& value) {
        return waitUntil([&] { return sender.toJson()[key] == value; });
    }
};

void testMessage() {
    Records records;
    FakeMes mes;
    // 打开以前的不发。
    records.add(3, system_clock::now() - std::chrono::hours(1));
    MesSenderOptions options = senderOptions(records, mes.port());
    options.config.headers = {{"Authorization", "Bearer abc"}, {"content-type", "text/json"}};
    options.config.target = "/api?line=%E4%B8%80&x=a+b";
    // 还没看过库里有没有要发的，不能说全发完了。
    CHECK(MesSender(options).toJson()["state"] == "sending");
    Sending sending(records, options);
    CHECK(sending.reaches("state", "idle"));
    records.add(1);
    CHECK(sending.reaches("sent", 1));
    CHECK(mes.ids() == Ids{4});
    const Json message = mes.messages()[0];
    CHECK(message["time"].is_string());
    Json expected = Json::parse(R"({"device": "AOI-01", "record": 4, "time": null,
        "station": "top", "part_id": "SN4", "seq": 4, "outcome": "pass", "error": null,
        "measurements": [
          {"name": "宽度", "value": 12.5, "unit": "mm", "lower": 12.0, "upper": null, "verdict": "pass"},
          {"name": "宽度", "value": 12.5, "unit": "mm", "lower": 12.0, "upper": null, "verdict": "pass"}],
        "texts": [{"name": "read.text", "value": "SN-1\n批号 2"}]})");
    expected["time"] = message["time"];
    CHECK(message == expected);
    const httplib::Request request = mes.last();
    CHECK(request.get_header_value("Authorization") == "Bearer abc");
    CHECK(request.get_header_value_count("Content-Type") == 1);
    CHECK(request.get_header_value("Content-Type") == "text/json");
    CHECK(request.get_param_value("line") == "一" && request.get_param_value("x") == "a b");
    const Json state = sending.sender.toJson();
    CHECK(state["pending"] == 0 && state["rejected"] == 0 && state["last_error"].is_null());
    CHECK(state["last_sent_at"].is_string());
}

// 几台相机的工位：每项测量写明是哪台相机的，同名的分得开。
void testCameras() {
    Records records;
    FakeMes mes;
    Sending sending(records, senderOptions(records, mes.port()));
    CHECK(sending.reaches("state", "idle"));
    records.add(1, system_clock::now(), &multiCycle);
    CHECK(sending.reaches("sent", 1));
    const Json message = mes.messages()[0];
    const Json expected = Json::parse(R"([
        {"name": "宽度", "value": 12.5, "unit": "mm", "lower": 12.0, "upper": null, "verdict": "pass", "camera": "top"},
        {"name": "宽度", "value": 12.5, "unit": "mm", "lower": 12.0, "upper": null, "verdict": "pass", "camera": "side"},
        {"name": "宽度", "value": 12.5, "unit": "mm", "lower": 12.0, "upper": null, "verdict": "pass", "camera": null}])");
    CHECK(message["measurements"] == expected);
    // 文字的名字带着节点 ID，本来就分得开。
    CHECK(message["texts"] == Json::parse(R"([{"name": "read.text", "value": "SN-1\n批号 2"}])"));
}

// 别的连接占着写锁，比等锁的 3 秒还久：放开以后接着写，不丢记录，也不当成库坏了。
void testLockedDatabase() {
    Records records;
    sqlite3* other = nullptr;
    CHECK(sqlite3_open(records.file().u8string().c_str(), &other) == SQLITE_OK);
    CHECK(sqlite3_exec(other, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
    oi::StationFile config;
    config.records.keep_days = 0;
    config.stations.resize(1);
    config.stations[0].id = "top";
    Recorder recorder(*records.store, config, {}, {});
    recorder.enqueue(0, cycle(1, "SN1"), system_clock::now());
    std::this_thread::sleep_for(milliseconds(3500));
    CHECK(records.store->available() && recorder.counts(false)[0].dropped == 0);
    CHECK(sqlite3_exec(other, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(other);
    CHECK(waitUntil([&] { return recorder.counts(false)[0].saved == 1; }));
    CHECK(records.store->available() && RecordStore::lastId(records.file()) == 1);
}

// MES 停了再开、连不上、回 503：都从断的地方接着发，一条不少，顺序不乱。
void testOutage() {
    Records records;
    auto mes = std::make_unique<FakeMes>();
    const int port = mes->port();
    Sending sending(records, senderOptions(records, port));
    records.add(5);
    CHECK(sending.reaches("sent", 5));

    mes->setReply(status(503, "down"));
    records.add(20);
    CHECK(sending.reaches("state", "retrying"));
    CHECK(waitUntil([&] { return mes->count() >= 8; }));
    Json state = sending.sender.toJson();
    CHECK(state["sent"] == 5 && state["pending"] == 20 && state["rejected"] == 0);
    CHECK(state["last_error"]["message"] == "HTTP 503: down" && state["last_error"]["record"] == 6);
    // 一直重发的是同一条，不会先发后面的。
    for (const std::int64_t id : mes->ids()) CHECK(id <= 6);

    mes.reset();
    records.add(5);
    CHECK(waitUntil([&] {
        const Json error = sending.sender.toJson()["last_error"];
        return error["message"].get<std::string>().find("no reply") == 0;
    }));
    CHECK(sending.sender.toJson()["state"] == "retrying");

    mes = std::make_unique<FakeMes>(port);
    CHECK(sending.reaches("sent", 30));
    CHECK(mes->ids() == range(6, 30));
    state = sending.sender.toJson();
    CHECK(state["pending"] == 0 && state["last_error"]["record"] == 6);
    CHECK(sending.reaches("state", "idle"));
}

// 停下、再启动：接着上次的发，不重复，停着的时候写进来的也发。
void testRestart() {
    Records records;
    FakeMes mes;
    {
        Sending sending(records, senderOptions(records, mes.port()));
        records.add(10);
        CHECK(sending.reaches("sent", 10));
    }
    records.add(5);
    {
        Sending sending(records, senderOptions(records, mes.port()));
        CHECK(sending.reaches("sent", 5));
    }
    CHECK(mes.ids() == range(1, 15));

    // MES 收下了、应答没回来就停了：下次重发这一条。停的时候不用等应答超时。
    std::atomic<bool> hold{true};
    mes.setReply([&](const Json&, httplib::Response&) {
        while (hold) std::this_thread::sleep_for(milliseconds(5));
    });
    const auto begin = std::chrono::steady_clock::now();
    {
        Sending sending(records, senderOptions(records, mes.port()));
        records.add(1);
        CHECK(waitUntil([&] { return mes.count() == 16; }));
    }
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(4));
    hold = false;
    mes.setReply({});
    Sending sending(records, senderOptions(records, mes.port()));
    CHECK(sending.reaches("sent", 1));
    Ids expected = range(1, 16);
    expected.push_back(16);
    CHECK(mes.ids() == expected);
}

void testReplies() {
    Records records;
    FakeMes mes;
    // 拒收的跳过去，不挡后面的。
    mes.setReply([](const Json& message, httplib::Response& res) {
        const int codes[] = {400, 409, 413, 422, 200, 204};
        const auto i = static_cast<std::size_t>(message["record"].get<int>() - 1);
        if (i < 6) res.status = codes[i];
    });
    {
        Sending sending(records, senderOptions(records, mes.port()));
        records.add(7);
        CHECK(sending.reaches("sent", 3));
        const Json state = sending.sender.toJson();
        CHECK(state["rejected"] == 4 && state["last_error"]["record"] == 4);
        CHECK(state["last_error"]["message"] == "skipped: HTTP 422");
        CHECK(mes.ids() == range(1, 7));
    }
    // 这些都要重发：换成能收下的应答以后才往后走。
    for (const int code : {302, 401, 403, 404, 408, 429, 500}) {
        const std::size_t before = mes.count();
        mes.setReply(status(code));
        Sending sending(records, senderOptions(records, mes.port()));
        records.add(1);
        CHECK(waitUntil([&] { return mes.count() >= before + 2; }));
        CHECK(sending.sender.toJson()["sent"] == 0 && sending.sender.toJson()["pending"] == 1);
        mes.setReply({});
        CHECK(sending.reaches("sent", 1));
        CHECK(sending.sender.toJson()["rejected"] == 0);
    }
    // 看正文：对得上才算收下，对不上是拒收，没有这个值（不是 MES 回的）要重发。
    MesSenderOptions options = senderOptions(records, mes.port());
    options.config.success = MesConfig::Success{"/result/code", 0};
    Sending sending(records, options);
    mes.setReply(status(200, R"({"result": {"code": 0}})"));
    records.add(1);
    CHECK(sending.reaches("sent", 1));
    mes.setReply(status(200, R"({"result": {"code": 17, "msg": "编号不存在"}})"));
    records.add(1);
    CHECK(sending.reaches("rejected", 1));
    CHECK(sending.sender.toJson()["last_error"]["message"] ==
          "skipped: HTTP 200, /result/code is not 0: "
          R"({"result": {"code": 17, "msg": "编号不存在"}})");
    for (const char* body : {"<html>login</html>", "", "{}", R"({"result": 0})"}) {
        const std::size_t before = mes.count();
        const Json sent = sending.sender.toJson()["sent"];
        mes.setReply(status(200, body));
        records.add(1);
        CHECK(waitUntil([&] { return mes.count() >= before + 2; }));
        CHECK(sending.sender.toJson()["state"] == "retrying");
        mes.setReply(status(200, R"({"result": {"code": 0}})"));
        CHECK(sending.reaches("sent", sent.get<int>() + 1));
    }
    CHECK(sending.sender.toJson()["rejected"] == 1);
}

// 正文里的值在数组里。
void testReplyInArray() {
    Records records;
    FakeMes mes;
    MesSenderOptions options = senderOptions(records, mes.port());
    options.config.success = MesConfig::Success{"/results/1/ok", true};
    Sending sending(records, options);
    mes.setReply(status(200, R"({"results": [{"ok": false}]})"));
    records.add(1);
    CHECK(waitUntil([&] { return mes.count() >= 2; }));
    mes.setReply(status(200, R"({"results": [{"ok": false}, {"ok": true}]})"));
    CHECK(sending.reaches("sent", 1));
    CHECK(sending.sender.toJson()["rejected"] == 0);
}

// 保留天数删掉的、坏了的记录都不挡后面的；库换成新的以后从新库的第一条开始。
void testDatabase() {
    Records records;
    FakeMes mes;
    Sending sending(records, senderOptions(records, mes.port()));
    records.add(2);
    CHECK(sending.reaches("sent", 2));
    mes.setReply(status(503));
    records.add(6);
    CHECK(waitUntil([&] { return mes.count() >= 3; }));
    records.sql(
        "DELETE FROM records WHERE id<=5; UPDATE records SET outputs='{' WHERE id=6;"
        "UPDATE records SET summary='null' WHERE id=7;");
    // 改库以前读出来的那条可能还在路上，等它回来、轮到第 8 条了再放行。
    CHECK(waitUntil([&] { return mes.ids().back() == 8; }));
    mes.setReply({});
    CHECK(sending.reaches("sent", 3));
    CHECK(mes.ids().back() == 8);
    CHECK(sending.sender.toJson()["rejected"] == 2 && sending.sender.toJson()["pending"] == 0);
    CHECK(sending.reaches("state", "idle"));

    // 库没了：说不可用，不崩；有了新库自己恢复。
    records.store = std::make_unique<RecordStore>();
    fs::remove_all(records.file().parent_path());
    sending.sender.wake();
    CHECK(sending.reaches("state", "unavailable"));
    CHECK(sending.sender.toJson()["last_error"]["record"].is_null());
    records.store->ensureOpen(records.dir.path.u8string());
    records.add(2);
    CHECK(sending.reaches("sent", 5));
    const Ids ids = mes.ids();
    CHECK(ids.size() >= 2 && ids[ids.size() - 2] == 1 && ids.back() == 2);
}

// 装着的时候，每次查完一句记录表就马上写进来一件：正好卡在两句查询中间。
struct WriteAfterQuery {
    static inline const Records* records = nullptr;

    explicit WriteAfterQuery(const Records& r) {
        records = &r;
        CHECK(sqlite3_auto_extension(reinterpret_cast<void (*)()>(onOpen)) == SQLITE_OK);
    }
    ~WriteAfterQuery() {
        sqlite3_reset_auto_extension();
        records = nullptr;
    }

    static int onOpen(sqlite3* db, const char**, const struct sqlite3_api_routines*) {
        return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, onDone, nullptr);
    }
    static int onDone(unsigned, void*, void* statement, void*) {
        const std::string sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (records == nullptr || sql.find("FROM records") == std::string::npos) return 0;
        // 写的这一句自己不算。
        const Records* target = std::exchange(records, nullptr);
        const auto now = std::chrono::duration_cast<milliseconds>(
            (system_clock::now() + std::chrono::hours(1)).time_since_epoch());
        target->sql("INSERT INTO records(time_ms) VALUES(" + std::to_string(now.count()) + ");");
        records = target;
        return 0;
    }
};

// 第一次打开时从哪一条开始：正好在找位置时写进来的那一件也不能漏。
void testFirstPosition() {
    Records records;
    records.add(3, system_clock::now() - std::chrono::hours(1));
    const auto now = system_clock::now();
    CHECK(RecordCursor(records.file(), "old", now).position() == 3);
    {
        const WriteAfterQuery writing(records);
        CHECK(RecordCursor(records.file(), "busy", now).position() == 3);
    }
    const std::int64_t last = RecordCursor(records.file(), "busy", now).lastId();
    CHECK(last > 3);  // 真的写进来了
    // 记录清空过，编号接着原来的往下排：前面的不算没发。
    records.sql("DELETE FROM records;");
    CHECK(RecordCursor(records.file(), "cleared", now).position() == last);
}

StationServerOptions serverOptions(const TempDir& dir) {
    StationServerOptions o;
    o.station_file = (dir.path / "station.json").u8string();
    o.data_dir = dir.path.u8string();
    o.users_file = (dir.path / "users.json").u8string();
    return o;
}

// 起服务：没有配置、配置写错、配置好了从头跑到尾；日志和接口里都没有口令。
void testServer() {
    TempDir dir;
    writeUsersFile(dir.path / "users.json");
    writeStationFile(dir.path / "station.json", {station("top", "a"), station("side", "b")});
    const fs::path log = dir.path / "station.log";
    CHECK(openStationLogFile(log.u8string()).ok());
    const auto serve =
        [&](const std::function<void(httplib::Client&, const httplib::Headers&)>& f) {
            StationServer server(testRegistry(), serverOptions(dir));
            CHECK(server.start("127.0.0.1", 0).ok());
            httplib::Client cli("127.0.0.1", server.port());
            f(cli, bearer(loginToken(cli, "zhang")));
            server.stop();
        };
    const auto integration = [](httplib::Client& cli, const httplib::Headers& who) {
        const auto res = cli.Get("/api/v1/integration", who);
        CHECK(res && res->status == 200);
        return parseBody(res);
    };
    serve([&](httplib::Client& cli, const httplib::Headers& who) {
        CHECK(integration(cli, who) == Json({{"config_error", nullptr},
                                             {"opcua", nullptr},
                                             {"mes", nullptr},
                                             {"plc", nullptr}}));
    });

    Json config = baseConfig();
    config["mes"]["headers"]["X-Bad"] = 5;
    writeFile(dir.path / "integration.json", config.dump());
    serve([&](httplib::Client& cli, const httplib::Headers& who) {
        const Json state = integration(cli, who);
        CHECK(state["mes"].is_null());
        CHECK(state["config_error"] == "integration.json: 'mes.headers.X-Bad' must be a string");
        // 检测照常运行。
        CHECK(cli.Post("/api/v1/run/start", who)->status == 200);
        CHECK(waitUntil([&] { return cyclesOf(parseBody(cli.Get("/api/v1/run", who)), 0) > 0; }));
        CHECK(cli.Post("/api/v1/run/stop", who)->status == 200);
    });

    FakeMes mes;
    // 应答里把口令原样带回来。
    mes.setReply([](const Json& message, httplib::Response& res) {
        if (message["seq"] == 1)
            res.set_content(R"({"code": 7, "echo": "h-secret q-secret"})", "application/json");
        else
            res.set_content(R"({"code": 0})", "application/json");
    });
    config = baseConfig();
    config["mes"]["url"] = "http://127.0.0.1:" + std::to_string(mes.port()) + "/api?token=q-secret";
    writeFile(dir.path / "integration.json", config.dump());
    std::string seen;
    serve([&](httplib::Client& cli, const httplib::Headers& who) {
        CHECK(cli.Post("/api/v1/run/start", who)->status == 200);
        CHECK(waitUntil([&] { return mes.count() >= 100; }));
        CHECK(cli.Post("/api/v1/run/stop", who)->status == 200);
        Json state;
        CHECK(waitUntil([&] {
            state = integration(cli, who);
            seen += state.dump();
            return state["mes"]["state"] == "idle" && state["mes"]["pending"] == 0;
        }));
        const Json records = parseBody(cli.Get("/api/v1/records?limit=1", who));
        const auto newest = records["records"][0]["id"].get<std::int64_t>();
        CHECK(mes.ids().back() == newest);
        CHECK(state["mes"]["rejected"] == 2);  // 两个工位的第 1 件
        CHECK(state["mes"]["sent"] == static_cast<std::int64_t>(mes.count()) - 2);
        CHECK(state["mes"]["url"] == "http://127.0.0.1:" + std::to_string(mes.port()) + "/api");
        CHECK(state["mes"]["last_error"]["message"].get<std::string>().find("*** ***") !=
              std::string::npos);
    });
    const Ids ids = mes.ids();
    CHECK(!ids.empty() && ids == range(ids.front(), ids.back()));
    CHECK(mes.last().get_header_value("Authorization") == "Bearer h-secret");
    closeStationLogFile();
    seen += fileText(log);
    CHECK(seen.find("[mes]") != std::string::npos &&
          seen.find("[integration]") != std::string::npos);
    CHECK(seen.find("secret") == std::string::npos);
}

}  // namespace

int main() {
    RUN_TEST(testConfig);
    RUN_TEST(testMessage);
    RUN_TEST(testCameras);
    RUN_TEST(testLockedDatabase);
    RUN_TEST(testOutage);
    RUN_TEST(testRestart);
    RUN_TEST(testReplies);
    RUN_TEST(testReplyInArray);
    RUN_TEST(testDatabase);
    RUN_TEST(testFirstPosition);
    RUN_TEST(testServer);
    if (g_failures.load() == 0) std::cout << "all MES tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
