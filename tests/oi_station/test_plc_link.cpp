// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从 PLC 收拍照信号（apps/oi_station/plc_link.h，任务 034）：
// 1. integration.json 的 plc 一段：默认值、关掉、每种写错；
// 2. 用模拟 PLC
// 和假的工位测寄存器和时序：两种写触发号的办法、每种结果、“做完的触发号”最后写、刚连上
//    时已有的号不拍、断线重连、PLC 清掉寄存器、PLC 中途换号、几个工位、PLC 报错和不应答；
// 3. 真的服务、测试相机、模拟 PLC 连着跑：每个触发号都有答复，结果和图一一对应。默认 300
// 件，环境变量
//    OI_PLC_TRIGGERS 可以多跑。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "integration_config.h"
#include "plc_link.h"
#include "plugins/mock_plc.h"
#include "run_test_support.h"
#include "station_server.h"

#ifndef OI_TEST_PATTERN_PLUGIN_PATH
#error "OI_TEST_PATTERN_PLUGIN_PATH must be defined by CMake"
#endif

namespace {

using namespace station_test;
using namespace oi::station;
using mock_plc::MockPlc;
using oi::cli::TriggerEventKind;
using oi::cli::TriggerMiss;
using oi::cli::TriggerReply;
using std::chrono::milliseconds;

constexpr std::uint16_t kCommand = 100;
constexpr std::uint16_t kStatus = 200;

Json plcJson(int port, const std::vector<std::string>& stations) {
    return {{"host", "127.0.0.1"},       {"port", port},         {"command_address", kCommand},
            {"status_address", kStatus}, {"stations", stations}, {"poll_ms", 5}};
}

Json integrationJson(const Json& plc) {
    return {
        {"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}, {"plc", plc}};
}

void testConfig() {
    const auto parse = [](const Json& plc, IntegrationConfig* out) {
        return parseIntegrationConfig(integrationJson(plc).dump(), out);
    };
    IntegrationConfig config;
    Json plc = {{"host", "plc-1.local"},
                {"command_address", 0},
                {"status_address", 1},
                {"stations", {"top"}}};
    CHECK(parse(plc, &config).ok());
    CHECK(config.plc && config.plc->host == "plc-1.local" && config.plc->port == 502);
    CHECK(config.plc->unit_id == 1 && config.plc->poll == milliseconds(20));
    CHECK(config.plc->timeout == milliseconds(1000));
    CHECK(config.plc->stations == std::vector<std::string>{"top"});
    const PlcConfig same = *config.plc;
    plc["poll_ms"] = 50;
    CHECK(parse(plc, &config).ok() && *config.plc != same);
    plc["enabled"] = false;
    CHECK(parse(plc, &config).ok() && !config.plc);
    plc.erase("enabled");

    // 30 个工位正好放得下；两块挨着不算重叠。
    Json stations = Json::array();
    for (int i = 0; i < 30; ++i) stations.push_back("s" + std::to_string(i));
    Json full = plc;
    full["stations"] = stations;
    full["command_address"] = 65536 - 30;
    full["status_address"] = 65536 - 30 - 121;
    CHECK(parse(full, &config).ok());

    const auto bad = [&](const char* key, const Json& value, const std::string& mentions) {
        Json j = plc;
        if (value.is_discarded())
            j.erase(key);
        else
            j[key] = value;
        const oi::Status st = parse(j, &config);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find(mentions) != std::string::npos);
        if (st.message().find(mentions) == std::string::npos) std::cerr << st.message() << "\n";
    };
    const Json missing(Json::value_t::discarded);
    for (const Json& v : {missing, Json(""), Json(5), Json("a b"), Json("http://plc")})
        bad("host", v, "plc.host");
    for (const Json& v : {Json(0), Json(65536), Json("502"), Json(1.5)}) bad("port", v, "plc.port");
    for (const Json& v : {Json(-1), Json(256)}) bad("unit_id", v, "plc.unit_id");
    for (const Json& v : {missing, Json(-1), Json(65536), Json("0")}) {
        bad("command_address", v, "plc.command_address");
        bad("status_address", v, "plc.status_address");
    }
    for (const Json& v : {Json(4), Json(1001)}) bad("poll_ms", v, "plc.poll_ms");
    for (const Json& v : {Json(99), Json(10001)}) bad("timeout_ms", v, "plc.timeout_ms");
    stations.push_back("s30");
    for (const Json& v : {missing, Json("top"), Json::array(), Json({"top", "top"}), Json({"1a"}),
                          Json({"a b"}), Json({5}), stations})
        bad("stations", v, "plc.stations");
    bad("status_address", 65532, "plc.status_address");
    bad("status_address", 0, "overlap");
    bad("command_address", 5, "overlap");
    bad("speed", 1, "plc.speed");
}

// 模拟 PLC、收信号的线程，工位是假的：给信号的结果由测试定。
struct Rig {
    explicit Rig(std::vector<std::string> stations = {"top"}, bool auto_start = true)
        : ids(std::move(stations)) {
        CHECK(plc.start());
        if (auto_start) start();
    }
    ~Rig() {
        if (link) link->stop();
        plc.stop();
    }
    void start(int timeout_ms = 1000) {
        IntegrationConfig config;
        Json j = plcJson(plc.port(), ids);
        j["timeout_ms"] = timeout_ms;
        CHECK(parseIntegrationConfig(integrationJson(j).dump(), &config).ok());
        PlcLinkOptions o;
        o.config = *config.plc;
        o.trigger = [this](const std::string& station, std::uint64_t* id) {
            std::lock_guard<std::mutex> lock(mutex);
            signals.push_back(station);
            if (reply == TriggerReply::kAccepted) *id = ++last_id;
            return reply;
        };
        link = std::make_unique<PlcLink>(std::move(o));
        Json run = {{"state", "running"}, {"stations", Json::array()}};
        for (const auto& id : ids) run["stations"].push_back({{"id", id}, {"trigger_ready", true}});
        link->start(run);
        CHECK(waitUntil([this] { return link->toJson()["connected"] == true; }));
    }
    // PLC 一侧。
    void command(std::uint16_t number, std::size_t i = 0) { plc.setReg(kCommand + i, number); }
    std::uint16_t ready(std::size_t i = 0) { return plc.reg(kStatus + 1 + 4 * i); }
    std::uint16_t captured(std::size_t i = 0) { return plc.reg(kStatus + 2 + 4 * i); }
    std::uint16_t result(std::size_t i = 0) { return plc.reg(kStatus + 3 + 4 * i); }
    std::uint16_t done(std::size_t i = 0) { return plc.reg(kStatus + 4 + 4 * i); }
    bool waitDone(std::uint16_t number, std::size_t i = 0) {
        return waitUntil([&] { return done(i) == number; });
    }
    std::size_t signalCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return signals.size();
    }
    bool waitSignals(std::size_t n) {
        return waitUntil([&] { return signalCount() >= n; });
    }
    void setReply(TriggerReply r) {
        std::lock_guard<std::mutex> lock(mutex);
        reply = r;
    }
    // 工位一侧。
    void event(TriggerEventKind kind, std::uint64_t id = 0,
               TriggerMiss miss = TriggerMiss::kNotReady, const std::string& station = "top") {
        oi::cli::TriggerEvent e;
        e.station_id = station;
        e.kind = kind;
        e.trigger_id = id;
        e.miss = miss;
        link->onTrigger(e, {});
    }
    void cycle(std::uint64_t id, oi::cli::CycleOutcome outcome,
               const std::string& station = "top") {
        oi::cli::CycleResult r;
        r.station_id = station;
        r.trigger_id = id;
        r.outcome = outcome;
        link->onCycle(r, {});
    }

    std::vector<std::string> ids;
    MockPlc plc;
    std::mutex mutex;
    std::vector<std::string> signals;
    std::uint64_t last_id = 0;
    TriggerReply reply = TriggerReply::kAccepted;
    std::unique_ptr<PlcLink> link;
};

void testResults() {
    Rig rig;
    CHECK(waitUntil([&] { return rig.ready() == 1; }));
    CHECK(rig.link->toJson()["stations"][0]["number"] == 0);
    CHECK(rig.link->toJson()["stations"][0]["time"].is_null());

    // 每件加 1。
    rig.command(5);
    CHECK(rig.waitSignals(1));
    rig.event(TriggerEventKind::kNotReady);
    CHECK(waitUntil([&] { return rig.ready() == 0; }));
    CHECK(rig.captured() == 0 && rig.done() == 0);
    rig.event(TriggerEventKind::kCaptured, 1);
    CHECK(waitUntil([&] { return rig.captured() == 5; }));
    CHECK(rig.done() == 0);
    rig.cycle(1, oi::cli::CycleOutcome::kPass);
    rig.event(TriggerEventKind::kReady);
    CHECK(rig.waitDone(5));
    CHECK(rig.result() == 1);
    CHECK(waitUntil([&] { return rig.ready() == 1; }));
    Json state = rig.link->toJson();
    CHECK(state["address"] == "127.0.0.1:" + std::to_string(rig.plc.port()));
    CHECK(state["error"].is_null());
    CHECK(state["stations"][0]["station"] == "top" && state["stations"][0]["number"] == 5);
    CHECK(state["stations"][0]["captured"] == 5 && state["stations"][0]["done"] == 5);
    CHECK(state["stations"][0]["result"] == 1 && state["stations"][0]["time"].is_string());

    std::uint16_t number = 5;
    std::uint64_t id = 1;
    const auto next = [&] {
        rig.command(++number);
        CHECK(rig.waitSignals(number - 4u));
        ++id;
    };
    next();
    rig.event(TriggerEventKind::kMissed, 0, TriggerMiss::kNoImage);
    rig.cycle(id, oi::cli::CycleOutcome::kFail);
    CHECK(rig.waitDone(number) && rig.result() == 2);
    next();
    rig.cycle(id, oi::cli::CycleOutcome::kError);
    CHECK(rig.waitDone(number) && rig.result() == 3);
    next();
    rig.event(TriggerEventKind::kMissed, id, TriggerMiss::kNoImage);
    CHECK(rig.waitDone(number) && rig.result() == 6);
    next();
    rig.event(TriggerEventKind::kMissed, id, TriggerMiss::kNotReady);
    CHECK(rig.waitDone(number) && rig.result() == 4);
    next();
    rig.cycle(id, oi::cli::CycleOutcome::kNone);
    CHECK(rig.waitDone(number) && rig.result() == 0);
    // 当场被拒绝的。
    const std::pair<TriggerReply, int> refused[] = {{TriggerReply::kBusy, 5},
                                                    {TriggerReply::kNotReady, 4},
                                                    {TriggerReply::kNotRunning, 4},
                                                    {TriggerReply::kNotCommand, 4},
                                                    {TriggerReply::kNoStation, 4}};
    for (const auto& r : refused) {
        rig.setReply(r.first);
        next();
        CHECK(rig.waitDone(number) && rig.result() == r.second);
        CHECK(rig.captured() == 5);
    }

    // 结果先写，“做完的触发号”最后单独写。
    const auto requests = rig.plc.requests();
    for (std::size_t i = 1; i < requests.size(); ++i) {
        if (requests[i].function == mock_plc::kFc06) CHECK(requests[i].address == kStatus + 4);
    }

    // 停止运行、关掉：告诉 PLC 不能触发了。
    rig.link->onRunState(RunState::kStopping, "", nullptr, {});
    CHECK(waitUntil([&] { return rig.ready() == 0; }));
    rig.link->onRunState(RunState::kRunning, "", nullptr, {});
    CHECK(waitUntil([&] { return rig.ready() == 1; }));
    rig.link->stop();
    CHECK(rig.ready() == 0);
}

// 写 1，做完变成 1，写回 0，跟着变回 0。
void testHandshake() {
    Rig rig;
    for (std::uint64_t id = 1; id <= 20; ++id) {
        rig.command(1);
        CHECK(rig.waitSignals(id));
        rig.event(TriggerEventKind::kCaptured, id);
        rig.cycle(id, id % 2 == 0 ? oi::cli::CycleOutcome::kFail : oi::cli::CycleOutcome::kPass);
        CHECK(rig.waitDone(1));
        CHECK(rig.captured() == 1 && rig.result() == (id % 2 == 0 ? 2 : 1));
        rig.command(0);
        CHECK(rig.waitDone(0));
        CHECK(rig.captured() == 0 && rig.result() == 0);
    }
    CHECK(rig.signalCount() == 20);
    // 心跳一直在走。
    const std::uint16_t beat = rig.plc.reg(kStatus);
    CHECK(waitUntil([&] { return rig.plc.reg(kStatus) != beat; }));
}

// 刚连上时 PLC 里已经有的触发号不拍。
void testExistingNumbers() {
    Rig rig({"top", "side", "back"}, false);
    rig.command(7, 0);  // 没人答复过
    rig.command(8, 1);  // 服务重启以前已经做完
    rig.plc.setReg(kStatus, 41);
    rig.plc.setReg(kStatus + 6, 8);
    rig.plc.setReg(kStatus + 7, 2);
    rig.plc.setReg(kStatus + 8, 8);
    rig.plc.setReg(kStatus + 12, 3);  // 第三个工位：号已经清了，状态还是旧的
    rig.start();
    CHECK(rig.waitDone(7, 0));
    CHECK(rig.captured(0) == 0 && rig.result(0) == 4);
    CHECK(rig.done(1) == 8 && rig.captured(1) == 8 && rig.result(1) == 2);
    CHECK(rig.waitDone(0, 2));
    CHECK(waitUntil([&] { return rig.plc.reg(kStatus) >= 42; }));  // 心跳接着数
    CHECK(rig.ready(0) == 1 && rig.ready(1) == 1 && rig.ready(2) == 1);
    CHECK(rig.signalCount() == 0);
    // 之后换的号照常拍，各拍各的。
    rig.command(9, 1);
    rig.command(1, 2);
    CHECK(rig.waitSignals(2));
    CHECK(rig.signals == std::vector<std::string>({"side", "back"}));
    rig.cycle(2, oi::cli::CycleOutcome::kFail, "back");
    rig.cycle(1, oi::cli::CycleOutcome::kPass, "side");
    CHECK(rig.waitDone(9, 1) && rig.waitDone(1, 2));
    CHECK(rig.result(1) == 1 && rig.result(2) == 2 && rig.result(0) == 4);
}

// PLC 没等结果就换了号：旧的那件做完了也不写，免得被当成新号的结果。
void testAbandoned() {
    Rig rig;
    rig.command(1);
    CHECK(rig.waitSignals(1));
    rig.cycle(1, oi::cli::CycleOutcome::kPass);
    CHECK(rig.waitDone(1));
    rig.command(2);
    CHECK(rig.waitSignals(2));
    // 新号正好是上次做完的号：先清掉上次的。
    rig.command(1);
    CHECK(rig.waitSignals(3));
    CHECK(rig.waitDone(0));
    CHECK(rig.captured() == 0 && rig.result() == 0);
    rig.event(TriggerEventKind::kCaptured, 2);
    rig.cycle(2, oi::cli::CycleOutcome::kFail);
    // 界面给的信号也不写。
    rig.cycle(77, oi::cli::CycleOutcome::kFail);
    std::this_thread::sleep_for(milliseconds(100));
    CHECK(rig.done() == 0 && rig.captured() == 0 && rig.result() == 0);
    rig.cycle(3, oi::cli::CycleOutcome::kPass);
    CHECK(rig.waitDone(1) && rig.result() == 1);
    // 写回 0 以后才做完的也不写。
    rig.command(3);
    CHECK(rig.waitSignals(4));
    rig.command(0);
    CHECK(rig.waitDone(0));
    rig.cycle(4, oi::cli::CycleOutcome::kPass);
    std::this_thread::sleep_for(milliseconds(100));
    CHECK(rig.done() == 0 && rig.result() == 0);
}

void testReconnect() {
    Rig rig;
    const auto drop = [&](std::uint16_t next_number, bool change) {
        const int before = rig.plc.connections();
        rig.plc.injectFault(MockPlc::Fault::kCloseWithoutReply);
        CHECK(waitUntil([&] { return rig.link->toJson()["connected"] == false; }));
        CHECK(rig.link->toJson()["error"].is_string());
        if (change) rig.command(next_number);
        return before;
    };
    // 断线时做完的，连上以后补写。
    rig.command(1);
    CHECK(rig.waitSignals(1));
    int before = drop(0, false);
    rig.event(TriggerEventKind::kCaptured, 1);
    rig.cycle(1, oi::cli::CycleOutcome::kFail);
    CHECK(rig.waitDone(1));
    CHECK(rig.result() == 2 && rig.captured() == 1);
    CHECK(rig.plc.connections() > before);
    // 断线时来的新号不拍，答复没拍。
    before = drop(2, true);
    CHECK(rig.waitDone(2));
    CHECK(rig.result() == 4 && rig.captured() == 0);
    CHECK(rig.signalCount() == 1);
    // 连上以后照常。
    CHECK(waitUntil([&] { return rig.link->toJson()["error"].is_null(); }));
    rig.command(3);
    CHECK(rig.waitSignals(2));
    rig.cycle(2, oi::cli::CycleOutcome::kPass);
    CHECK(rig.waitDone(3) && rig.result() == 1);
    // PLC 清掉了寄存器（触发号留着）：心跳时整块重写。
    for (std::uint16_t i = 0; i < 5; ++i) rig.plc.setReg(kStatus + i, 0);
    CHECK(rig.waitDone(3) && rig.result() == 1 && rig.ready() == 1);

    // 地址不对时 PLC 返回异常：写明原因。
    rig.plc.injectFault(MockPlc::Fault::kException, mock_plc::kFc03);
    CHECK(waitUntil([&] { return rig.link->toJson()["connected"] == false; }));
    CHECK(rig.link->toJson()["error"].get<std::string>().find("illegal data address") !=
          std::string::npos);
    CHECK(waitUntil([&] { return rig.link->toJson()["connected"] == true; }));
}

// PLC 收下请求不应答：工位线程不等，关掉时最多等到超时。
void testStuckPlc() {
    Rig rig({"top"}, false);
    rig.start(10000);
    const auto seen = rig.plc.requests().size();
    rig.plc.injectFault(MockPlc::Fault::kNoReply);
    CHECK(waitUntil([&] { return rig.plc.requests().size() > seen; }));
    const auto begin = std::chrono::steady_clock::now();
    for (std::uint64_t i = 1; i <= 1000; ++i) {
        rig.event(TriggerEventKind::kCaptured, i);
        rig.cycle(i, oi::cli::CycleOutcome::kPass);
    }
    CHECK(rig.link->toJson()["connected"].is_boolean());
    CHECK(std::chrono::steady_clock::now() - begin < milliseconds(1000));

    // PLC 没开：马上能关。
    MockPlc closed;
    CHECK(closed.start());
    const int port = closed.port();
    closed.stop();
    IntegrationConfig config;
    CHECK(parseIntegrationConfig(integrationJson(plcJson(port, {"top"})).dump(), &config).ok());
    PlcLinkOptions o;
    o.config = *config.plc;
    PlcLink link(std::move(o));
    link.start({{"state", "stopped"}, {"stations", Json::array()}});
    CHECK(waitUntil([&] { return link.toJson()["error"].is_string(); }));
    CHECK(link.toJson()["stations"][0]["number"].is_null());
    link.stop();
}

// PLC 的程序：不停地给触发号，等做完，核对结果。测试相机每 4 帧有一帧是 NG，一个信号正好一帧，所以
// 第 n 件的结果是知道的：漏拍、多拍、错位都会对不上。
void testService() {
    const char* env = std::getenv("OI_PLC_TRIGGERS");
    const int parts = env != nullptr ? std::atoi(env) : 300;
    TempDir dir;
    StationServerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.users_file = (dir.path / "users.json").u8string();
    writeUsersFile(dir.path / "users.json");
    std::vector<Json> stations;
    for (const char* id : {"top", "side"}) {
        Json s = station(id, stations.empty() ? "pattern-1" : "pattern-2");
        s["grab_timeout_ms"] = 10000;
        s["cameras"][0]["driver"] = "acquire.test_pattern";
        s["cameras"][0]["trigger"] = "command";
        s["cameras"][0]["features"] = Json::array(
            {{{"name", "ExposureTime"}, {"value", "500"}}, {{"name", "Width"}, {"value", "64"}}});
        stations.push_back(s);
    }
    writeStationFile(dir.path / "station.json", stations);
    MockPlc plc(20000);
    CHECK(plc.start());
    writeFile(dir.path / "integration.json",
              integrationJson(plcJson(plc.port(), {"top", "side"})).dump());
    StationServer server(testRegistry(), opts);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const auto eng = bearer(loginToken(cli, "zhang"));
    const auto reg = [&](std::size_t station, std::size_t offset) {
        return plc.reg(kStatus + 1 + 4 * station + offset);
    };
    // 没在运行：答复没拍。
    CHECK(waitUntil(
        [&] { return parseBody(cli.Get("/api/v1/integration"))["plc"]["connected"] == true; }));
    CHECK(reg(0, 0) == 0);
    plc.setReg(kCommand, 9);
    CHECK(waitUntil([&] { return reg(0, 3) == 9; }) && reg(0, 2) == 4);
    plc.setReg(kCommand, 0);
    CHECK(waitUntil([&] { return reg(0, 3) == 0; }));

    CHECK(cli.Post("/api/v1/run/start", eng)->status == 200);
    std::atomic<int> wrong{0};
    // 第一个工位每件加 1（1~50 循环，跳过 0），第二个写 1 再写回 0。
    const auto program = [&](std::size_t station, bool handshake) {
        if (!waitUntil([&] { return reg(station, 0) == 1; })) ++wrong;
        for (int i = 1; i <= parts && wrong == 0; ++i) {
            const auto number = static_cast<std::uint16_t>(handshake ? 1 : (i - 1) % 50 + 1);
            const int want = i % 4 == 0 ? 2 : 1;
            plc.setReg(kCommand + station, number);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (reg(station, 3) != number && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            // 看到做完的号时，结果和“拍完的触发号”一定已经是这一件的了。
            if (reg(station, 3) != number || reg(station, 2) != want || reg(station, 1) != number) {
                ++wrong;
                std::cerr << "station " << station << " part " << i << ": done " << reg(station, 3)
                          << " result " << reg(station, 2) << " captured " << reg(station, 1)
                          << "\n";
            }
            if (!handshake) continue;
            plc.setReg(kCommand + station, 0);
            while (reg(station, 3) != 0 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    std::thread second([&] { program(1, true); });
    program(0, false);
    second.join();
    CHECK(wrong == 0);
    const Json run = parseBody(cli.Get("/api/v1/run"));
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(cyclesOf(run, i) == static_cast<std::uint64_t>(parts));
        CHECK(run["stations"][i]["total"]["missed_triggers"] == 0);
    }
    // 停止运行：PLC 看得到不能触发了。
    CHECK(cli.Post("/api/v1/run/stop", eng)->status == 200);
    CHECK(waitUntil([&] { return reg(0, 0) == 0 && reg(1, 0) == 0; }));
    // 界面上关掉：断开。
    const auto admin = bearer(loginToken(cli, "li"));
    auto res = cli.Get("/api/v1/integration/config", admin);
    CHECK(parseBody(res)["content"]["plc"]["stations"] == Json({"top", "side"}));
    Json off = {{"content", parseBody(res)["content"]}};
    off["content"]["plc"]["enabled"] = false;
    auto headers = admin;
    headers.emplace("If-Match", res->get_header_value("ETag"));
    CHECK(cli.Put("/api/v1/integration/config", headers, off.dump(), "application/json")->status ==
          200);
    CHECK(parseBody(cli.Get("/api/v1/integration"))["plc"].is_null());
    server.stop();
}

}  // namespace

int main() {
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PATTERN_PLUGIN_PATH, testRegistry()).ok());
    RUN_TEST(testConfig);
    RUN_TEST(testResults);
    RUN_TEST(testHandshake);
    RUN_TEST(testExistingNumbers);
    RUN_TEST(testAbandoned);
    RUN_TEST(testReconnect);
    RUN_TEST(testStuckPlc);
    RUN_TEST(testService);
    if (g_failures == 0) std::cout << "all plc link tests passed\n";
    return g_failures == 0 ? 0 : 1;
}
