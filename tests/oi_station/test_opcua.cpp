// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OPC UA 服务器（docs/io-opcua.md，任务 029、034），用 open62541 自带的客户端：节点和类型，
// 一次读到的是同一件，订阅不丢，权限和登录，写工件编号，给拍照信号，工位变了节点跟着变，端口
// 被占用时一直重试，和检测服务连起来跑一遍。
//
// 用 ThreadSanitizer 跑时会报 open62541 里 addCallback 的数据竞争：库的定时器用了三个全局变量，
// 测试里服务器和客户端在同一个进程的两个线程里才碰得到。还会报它自己两把锁的先后不一致。
// oi_station 只有一个线程用这个库，两样都碰不到。
#include <httplib.h>  // 要在 open62541.h 前面：它定义 NOMINMAX
#include <open62541.h>

#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "oi/net.h"
#include "opcua_server.h"
#include "part_ids.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using namespace oi::station;
using std::chrono::milliseconds;
using std::chrono::system_clock;
using Anonymous = OpcUaConfig::Anonymous;

int freePort() {
    oi::TcpListener listener;
    CHECK(listener.listen("127.0.0.1", 0).ok());
    return listener.port();
}

// 没有人在监听这个端口。比拿客户端去连快：库的客户端连不上要等几秒才返回。
bool portFree(int port) {
    return oi::TcpListener().listen("127.0.0.1", static_cast<std::uint16_t>(port)).ok();
}

// 不写日志的客户端。
class Client {
public:
    Client() {
        client_ = UA_Client_new();
        UA_ClientConfig* config = UA_Client_getConfig(client_);
        // 库里好几处拿着同一个日志对象，所以只换掉写日志的函数，不换对象。
        config->logging->log = [](void*, UA_LogLevel, UA_LogCategory, const char*, va_list) {};
        config->timeout = 5000;
    }
    ~Client() { UA_Client_delete(client_); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    bool connect(int port) {
        const std::string url = "opc.tcp://127.0.0.1:" + std::to_string(port);
        return ready(UA_Client_connect(client_, url.c_str()));
    }
    bool login(int port, const std::string& user, const std::string& password) {
        const std::string url = "opc.tcp://127.0.0.1:" + std::to_string(port);
        return ready(
            UA_Client_connectUsername(client_, url.c_str(), user.c_str(), password.c_str()));
    }
    // 拿一张随便写的证书当身份。
    bool loginWithCertificate(int port) {
        UA_X509IdentityToken token;
        UA_X509IdentityToken_init(&token);
        token.policyId = UA_STRING(const_cast<char*>("open62541-certificate-policy"));
        token.certificateData = UA_BYTESTRING(const_cast<char*>("any certificate"));
        UA_ExtensionObject_setValueCopy(&UA_Client_getConfig(client_)->userIdentityToken, &token,
                                        &UA_TYPES[UA_TYPES_X509IDENTITYTOKEN]);
        return connect(port);
    }
    void disconnect() { UA_Client_disconnect(client_); }
    UA_Client* raw() { return client_; }
    UA_UInt16 ns() const { return ns_; }

    UA_NodeId node(const std::string& id) const {
        return UA_NODEID_STRING(ns_, const_cast<char*>(id.c_str()));
    }
    // 一次请求读几个变量，换成 JSON：时间是整数，读不到的是 {"status":
    // "Bad..."}，会话被关掉了也是。
    std::vector<Json> read(const std::vector<std::string>& ids) {
        std::vector<UA_ReadValueId> items(ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            UA_ReadValueId_init(&items[i]);
            items[i].nodeId = node(ids[i]);
            items[i].attributeId = UA_ATTRIBUTEID_VALUE;
        }
        UA_ReadRequest request;
        UA_ReadRequest_init(&request);
        request.nodesToRead = items.data();
        request.nodesToReadSize = items.size();
        UA_ReadResponse response = UA_Client_Service_read(client_, request);
        std::vector<Json> out(ids.size());
        const UA_StatusCode code = response.responseHeader.serviceResult;
        CHECK(code != UA_STATUSCODE_GOOD || response.resultsSize == ids.size());
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (i < response.resultsSize) {
                out[i] = toJson(response.results[i]);
            } else {
                out[i]["status"] = UA_StatusCode_name(code);
            }
        }
        UA_ReadResponse_clear(&response);
        return out;
    }
    Json read(const std::string& id) { return read(std::vector<std::string>{id})[0]; }

    std::string write(const std::string& id, const std::string& text) {
        UA_String s = UA_STRING(const_cast<char*>(text.c_str()));
        UA_Variant v;
        UA_Variant_setScalar(&v, &s, &UA_TYPES[UA_TYPES_STRING]);
        return UA_StatusCode_name(UA_Client_writeValueAttribute(client_, node(id), &v));
    }

    std::string write(const std::string& id, std::uint32_t number) {
        UA_Variant v;
        UA_Variant_setScalar(&v, &number, &UA_TYPES[UA_TYPES_UINT32]);
        return UA_StatusCode_name(UA_Client_writeValueAttribute(client_, node(id), &v));
    }

    static Json toJson(const UA_DataValue& value) {
        if (value.hasStatus && value.status != UA_STATUSCODE_GOOD)
            return {{"status", UA_StatusCode_name(value.status)}};
        const UA_Variant& v = value.value;
        if (UA_Variant_isScalar(&v)) return item(v, 0);
        Json out = Json::array();
        for (std::size_t i = 0; i < v.arrayLength; ++i) out.push_back(item(v, i));
        return out;
    }

private:
    bool ready(UA_StatusCode code) {
        if (code != UA_STATUSCODE_GOOD) return false;
        UA_String uri = UA_STRING(const_cast<char*>("urn:openinspect:station"));
        return UA_Client_NamespaceGetIndex(client_, &uri, &ns_) == UA_STATUSCODE_GOOD;
    }
    static Json item(const UA_Variant& v, std::size_t i) {
        if (v.type == &UA_TYPES[UA_TYPES_STRING]) {
            const auto& s = static_cast<const UA_String*>(v.data)[i];
            return s.length == 0 ? std::string()
                                 : std::string(reinterpret_cast<const char*>(s.data), s.length);
        }
        if (v.type == &UA_TYPES[UA_TYPES_BOOLEAN]) return static_cast<const UA_Boolean*>(v.data)[i];
        if (v.type == &UA_TYPES[UA_TYPES_INT32]) return static_cast<const UA_Int32*>(v.data)[i];
        if (v.type == &UA_TYPES[UA_TYPES_UINT32]) return static_cast<const UA_UInt32*>(v.data)[i];
        if (v.type == &UA_TYPES[UA_TYPES_DOUBLE]) return static_cast<const UA_Double*>(v.data)[i];
        if (v.type == &UA_TYPES[UA_TYPES_DATETIME])
            return static_cast<const UA_DateTime*>(v.data)[i];
        return {{"type", "unexpected"}};
    }

    UA_Client* client_ = nullptr;
    UA_UInt16 ns_ = 0;
};

oi::cli::CycleResult cycle(const std::string& station, std::uint64_t seq) {
    oi::cli::CycleResult r;
    r.station_id = station;
    r.seq = seq;
    r.part_id = "SN" + std::to_string(seq);
    r.outcome = seq % 2 == 0 ? oi::cli::CycleOutcome::kFail : oi::cli::CycleOutcome::kPass;
    r.flow_ms = 12.5;
    std::vector<oi::Measurement> list(2);
    list[0].name = "宽度";
    list[0].value = static_cast<double>(seq);
    list[0].unit = "mm";
    list[0].lower = 1.0;
    list[0].upper = std::numeric_limits<double>::infinity();
    list[0].verdict = oi::Verdict::kPass;
    list[1].name = "孔径";
    list[1].value = std::numeric_limits<double>::quiet_NaN();
    list[1].verdict = oi::Verdict::kFail;
    r.outputs.emplace_back("a.measurements", oi::Value(list));
    r.outputs.emplace_back("b.measurements", oi::Value(std::vector<oi::Measurement>{list[0]}));
    r.outputs.emplace_back("read.text", oi::Value(std::string("批号 2")));
    return r;
}

// 单独的 OPC UA 服务器，工位、账号和工件编号都是假的。
struct Fixture {
    int port = freePort();
    std::mutex mutex;
    std::vector<std::string> stations{"top", "a/b 侧面"};
    std::map<std::string, Role> roles{{"wang", Role::kViewer}, {"zhang", Role::kEngineer}};
    PartIds part_ids;
    oi::cli::TriggerReply reply = oi::cli::TriggerReply::kAccepted;  // 怎么回答拍照信号
    std::vector<std::string> shots;  // 收到了哪些工位的信号，第几个就是信号的编号
    std::unique_ptr<OpcUaServer> server;

    explicit Fixture(Anonymous anonymous = Anonymous::kRead, int slots = 4, bool wait = true) {
        OpcUaServerOptions o;
        o.config.port = port;
        o.config.anonymous = anonymous;
        o.config.max_measurements = slots;
        o.device = "AOI 一号";
        o.version = "1.2.3";
        o.retry = milliseconds(50);
        o.stations = [this] {
            std::lock_guard<std::mutex> lock(mutex);
            return stations;
        };
        o.login = [](const std::string& user, const std::string& password, UserAccount* account) {
            account->name = user;
            return password == "12345678" && (user == "wang" || user == "zhang");
        };
        o.current_role = [this](const UserAccount& account) -> std::optional<Role> {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = roles.find(account.name);
            if (it == roles.end()) return std::nullopt;
            return it->second;
        };
        o.next_part_id = [this](const std::string& id) { return part_ids.next(id); };
        o.set_part_id = [this](const std::string& id, const std::string& part_id) {
            part_ids.set(id, part_id);
        };
        o.trigger = [this](const std::string& id, std::uint64_t* trigger_id) {
            std::lock_guard<std::mutex> lock(mutex);
            if (reply != oi::cli::TriggerReply::kAccepted) return reply;
            shots.push_back(id);
            *trigger_id = shots.size();
            return reply;
        };
        server = std::make_unique<OpcUaServer>(std::move(o));
        server->start();
        if (!wait) return;
        // 还没开始监听时去连，库的客户端要等 1 秒才返回，先给服务器一点时间。
        std::this_thread::sleep_for(milliseconds(50));
        CHECK(waitUntil([&] { return Client().connect(port); }) || anonymous == Anonymous::kNone);
    }
    void state(RunState s) { server->onRunState(s, "", nullptr, system_clock::now()); }
    void camera(const std::string& station, const std::string& s) {
        oi::cli::CameraEvent event;
        event.station_id = station;
        server->onCamera(event, s, system_clock::now());
    }
    void trigger(oi::cli::TriggerEventKind kind, std::uint64_t id = 0,
                 oi::cli::TriggerMiss miss = oi::cli::TriggerMiss::kNoImage) {
        oi::cli::TriggerEvent event;
        event.station_id = "top";
        event.kind = kind;
        event.trigger_id = id;
        event.miss = miss;
        server->onTrigger(event, system_clock::now());
    }
    void answer(oi::cli::TriggerReply r) {
        std::lock_guard<std::mutex> lock(mutex);
        reply = r;
    }
    std::size_t shotCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return shots.size();
    }
};

const std::string kTop = "Stations/top/";
const std::string kResult = "Stations/top/Result/";

void testNodes() {
    Fixture f;
    Client c;
    CHECK(c.connect(f.port));
    CHECK(c.read("Device") == "AOI 一号" && c.read("Version") == "1.2.3");
    CHECK(c.read("RunState") == "stopped");
    CHECK(c.read(kTop + "State") == "stopped" && c.read(kTop + "Ready") == false);
    CHECK(c.read("Stations/a%2Fb 侧面/State") == "stopped");
    CHECK(c.read(kResult + "Sequence") == 0 && c.read(kResult + "Json") == "");
    CHECK(c.read(kResult + "Values") == Json({0.0, 0.0, 0.0, 0.0}));
    {
        // 没用到的位置是空字符串，不是 null：有的客户端会把 null 显示成别的东西。
        UA_Variant names;
        UA_Variant_init(&names);
        CHECK(UA_Client_readValueAttribute(c.raw(), c.node(kResult + "Names"), &names) ==
              UA_STATUSCODE_GOOD);
        CHECK(names.arrayLength == 4);
        for (std::size_t i = 0; i < names.arrayLength; ++i)
            CHECK(static_cast<UA_String*>(names.data)[i].data != nullptr);
        UA_Variant_clear(&names);
    }

    // Ready 要正在运行、相机也连着。
    f.state(RunState::kStarting);
    f.camera("top", "waiting_camera");
    f.state(RunState::kRunning);
    CHECK(waitUntil([&] { return c.read("RunState") == "running"; }));
    CHECK(c.read(kTop + "State") == "waiting_camera" && c.read(kTop + "Ready") == false);
    f.camera("top", "running");
    CHECK(waitUntil([&] { return c.read(kTop + "Ready") == true; }));
    f.camera("top", "reconnecting");
    CHECK(waitUntil([&] { return c.read(kTop + "Ready") == false; }));
    f.camera("top", "running");

    const auto time = system_clock::time_point(std::chrono::seconds(1766500000));
    f.server->onCycle(cycle("top", 6), system_clock::now());
    f.server->onCycle(cycle("top", 7), time);
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 2; }));
    CHECK(c.read(kResult + "Time") ==
          UA_DATETIME_UNIX_EPOCH + std::int64_t{1766500000} * UA_DATETIME_SEC);
    CHECK(c.read(kResult + "PartId") == "SN7" && c.read(kResult + "RunSeq") == 7);
    CHECK(c.read(kResult + "Outcome") == 1 && c.read(kResult + "FlowMs") == 12.5);
    CHECK(c.read(kResult + "MeasurementCount") == 3);
    CHECK(c.read(kResult + "Names") == Json({"宽度", "孔径", "宽度", ""}));
    CHECK(c.read(kResult + "Cameras") == Json({"", "", "", ""}));
    CHECK(c.read(kResult + "Units") == Json({"mm", "", "mm", ""}));
    CHECK(c.read(kResult + "Verdicts") == Json({1, 2, 1, 0}));
    const Json values = c.read(kResult + "Values");
    CHECK(values[0] == 7.0 && std::isnan(values[1].get<double>()) && values[2] == 7.0);
    CHECK(c.read(kResult + "Lower") == Json({1.0, 0.0, 1.0, 0.0}));
    CHECK(std::isinf(c.read(kResult + "Upper")[0].get<double>()));
    Json expected = Json::parse(R"({"device": "AOI 一号", "time": null, "station": "top",
        "part_id": "SN7", "seq": 7, "outcome": "pass", "error": null, "measurements": [
        {"name": "宽度", "value": 7.0, "unit": "mm", "lower": 1.0, "upper": null, "verdict": "pass"},
        {"name": "孔径", "value": null, "unit": "", "lower": 0.0, "upper": 0.0, "verdict": "fail"},
        {"name": "宽度", "value": 7.0, "unit": "mm", "lower": 1.0, "upper": null, "verdict": "pass"}],
        "texts": [{"name": "read.text", "value": "批号 2"}]})");
    const Json message = parseText(c.read(kResult + "Json").get<std::string>());
    expected["time"] = message["time"];
    CHECK(message == expected && message["time"].is_string());

    // 几台相机的工位：每项写明是哪台相机的，说不清是哪台时是空的。
    oi::cli::CycleResult multi = cycle("a/b 侧面", 1);
    multi.outputs.emplace_back("c.measurements", multi.outputs[1].second);
    multi.output_inputs = std::make_shared<const std::map<std::string, std::string>>(
        std::map<std::string, std::string>{{"a.measurements", "top"}, {"b.measurements", "side"}});
    const std::string other = "Stations/a%2Fb 侧面/Result/";
    f.server->onCycle(multi, system_clock::now());
    CHECK(waitUntil([&] { return c.read(other + "Sequence") == 1; }));
    CHECK(c.read(other + "Names") == Json({"宽度", "孔径", "宽度", "宽度"}));
    CHECK(c.read(other + "Cameras") == Json({"top", "top", "side", ""}));
    const Json list = parseText(c.read(other + "Json").get<std::string>())["measurements"];
    CHECK(list.size() == 4 && list[0]["camera"] == "top" && list[1]["camera"] == "top" &&
          list[2]["camera"] == "side" && list[3]["camera"].is_null());

    // 出错的件，测量项比数组长的件。
    oi::cli::CycleResult bad = cycle("top", 8);
    bad.part_id.clear();
    bad.outcome = oi::cli::CycleOutcome::kError;
    bad.error_code = oi::StatusCode::kNotFound;
    bad.error_message = "no edge found";
    bad.outputs.clear();
    f.server->onCycle(bad, system_clock::now());
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 3; }));
    CHECK(c.read(kResult + "Outcome") == 3 && c.read(kResult + "Error") == "no edge found");
    CHECK(c.read(kResult + "MeasurementCount") == 0 && c.read(kResult + "PartId") == "");
    CHECK(c.read(kResult + "Values") == Json({0.0, 0.0, 0.0, 0.0}));
    oi::cli::CycleResult many = cycle("top", 9);
    many.outcome = oi::cli::CycleOutcome::kNone;
    many.outputs.push_back(many.outputs[0]);
    f.server->onCycle(many, system_clock::now());
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 4; }));
    CHECK(c.read(kResult + "MeasurementCount") == 5 && c.read(kResult + "Values").size() == 4);
    CHECK(c.read(kResult + "Outcome") == 0);
    const auto counters = [&] {
        Json out = Json::array();
        for (const char* name : {"Total", "Pass", "Fail", "None", "Error"})
            out.push_back(c.read(kTop + "Counters/" + name));
        return out;
    };
    CHECK(counters() == Json({4, 1, 1, 1, 1}));

    // 停了再开始：计数清零，结果和序号留着。
    f.state(RunState::kStopped);
    CHECK(waitUntil([&] { return c.read(kTop + "State") == "stopped"; }));
    CHECK(c.read(kTop + "Ready") == false && counters() == Json({4, 1, 1, 1, 1}));
    f.state(RunState::kStarting);
    CHECK(waitUntil([&] { return counters() == Json({0, 0, 0, 0, 0}); }));
    CHECK(c.read(kResult + "Sequence") == 4);
}

// 边写边读：一次读请求里的变量都是同一件的。
void testConsistentRead() {
    Fixture f;
    Client c;
    CHECK(c.connect(f.port));
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (std::uint64_t i = 1; !done; ++i) {
            f.server->onCycle(cycle("top", i), system_clock::now());
            if (i % 5 == 0) std::this_thread::sleep_for(milliseconds(3));
        }
    });
    std::map<std::uint64_t, int> seen;
    int torn = 0;
    // 至少读 3000 次，并且读到 20 件以上：变量每 10 ms 左右才换一次，
    // 读得快的机器读 3000 次的工夫里换不了几件。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; i < 3000 || seen.size() <= 20; ++i) {
        if (std::chrono::steady_clock::now() > deadline) break;
        const auto v = c.read({kResult + "Sequence", kResult + "RunSeq", kResult + "PartId",
                               kResult + "Values", kResult + "Outcome", kResult + "Json"});
        const auto seq = v[1].get<std::uint64_t>();
        ++seen[seq];
        if (seq == 0) continue;
        const bool same = v[0] == seq && v[2] == "SN" + std::to_string(seq) &&
                          v[3][0] == static_cast<double>(seq) && v[4] == (seq % 2 == 0 ? 2 : 1) &&
                          parseText(v[5].get<std::string>())["seq"] == seq;
        if (!same) ++torn;
    }
    done = true;
    writer.join();
    CHECK(torn == 0);
    CHECK(seen.size() > 20);  // 确实读到了很多件
}

// 采样间隔 0、队列够大：每一件都收到，顺序不乱。
void testSubscription() {
    Fixture f;
    Client c;
    CHECK(c.connect(f.port));
    UA_CreateSubscriptionRequest request = UA_CreateSubscriptionRequest_default();
    request.requestedPublishingInterval = 20;
    UA_CreateSubscriptionResponse sub =
        UA_Client_Subscriptions_create(c.raw(), request, nullptr, nullptr, nullptr);
    CHECK(sub.responseHeader.serviceResult == UA_STATUSCODE_GOOD);
    CHECK(sub.revisedPublishingInterval == 20);
    std::string id = kResult + "Json";
    UA_MonitoredItemCreateRequest item = UA_MonitoredItemCreateRequest_default(c.node(id));
    item.requestedParameters.samplingInterval = 0;
    item.requestedParameters.queueSize = 1000;
    std::vector<std::uint64_t> seqs;
    UA_MonitoredItemCreateResult created = UA_Client_MonitoredItems_createDataChange(
        c.raw(), sub.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH, item, &seqs,
        [](UA_Client*, UA_UInt32, void*, UA_UInt32, void* context, UA_DataValue* value) {
            const std::string text = Client::toJson(*value).get<std::string>();
            if (!text.empty())
                static_cast<std::vector<std::uint64_t>*>(context)->push_back(
                    parseText(text)["seq"].get<std::uint64_t>());
        },
        nullptr);
    CHECK(created.statusCode == UA_STATUSCODE_GOOD && created.revisedQueueSize == 1000);
    constexpr std::uint64_t kCount = 500;
    std::thread writer([&] {
        for (std::uint64_t i = 1; i <= kCount; ++i) {
            f.server->onCycle(cycle("top", i), system_clock::now());
            std::this_thread::sleep_for(milliseconds(1));
        }
    });
    CHECK(waitUntil([&] {
        UA_Client_run_iterate(c.raw(), 5);
        return seqs.size() >= kCount;
    }));
    writer.join();
    CHECK(seqs.size() == kCount);
    bool ordered = true;
    for (std::size_t i = 0; i < seqs.size(); ++i) ordered = ordered && seqs[i] == i + 1;
    CHECK(ordered);
}

// 订阅着的时候账号删了：会话关掉，不再收到结果。别的客户端照常。
void testSubscriptionAfterRemove() {
    Fixture f;
    Client c;
    CHECK(c.login(f.port, "wang", "12345678"));
    UA_CreateSubscriptionRequest request = UA_CreateSubscriptionRequest_default();
    request.requestedPublishingInterval = 20;
    const UA_CreateSubscriptionResponse sub =
        UA_Client_Subscriptions_create(c.raw(), request, nullptr, nullptr, nullptr);
    std::string id = kResult + "PartId";
    UA_MonitoredItemCreateRequest item = UA_MonitoredItemCreateRequest_default(c.node(id));
    item.requestedParameters.samplingInterval = 0;
    item.requestedParameters.queueSize = 100;
    std::vector<Json> values;
    const UA_MonitoredItemCreateResult created = UA_Client_MonitoredItems_createDataChange(
        c.raw(), sub.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH, item, &values,
        [](UA_Client*, UA_UInt32, void*, UA_UInt32, void* context, UA_DataValue* value) {
            static_cast<std::vector<Json>*>(context)->push_back(Client::toJson(*value));
        },
        nullptr);
    CHECK(created.statusCode == UA_STATUSCODE_GOOD);
    Client other;
    CHECK(other.login(f.port, "zhang", "12345678"));
    f.server->onCycle(cycle("top", 1), system_clock::now());
    CHECK(waitUntil([&] {
        UA_Client_run_iterate(c.raw(), 5);
        return !values.empty() && values.back() == "SN1";
    }));
    CHECK(f.server->toJson()["sessions"] == 2);
    values.clear();
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        f.roles.erase("wang");
    }
    f.server->onCycle(cycle("top", 2), system_clock::now());
    CHECK(waitUntil([&] { return other.read(id) == "SN2"; }));
    CHECK(waitUntil([&] { return f.server->toJson()["sessions"] == 1; }));
    for (int i = 0; i < 20; ++i) UA_Client_run_iterate(c.raw(), 5);
    CHECK(values.empty());
}

void testAccess() {
    const std::string part = kTop + "NextPartId";
    {
        Fixture f(Anonymous::kRead);
        Client reader;
        CHECK(reader.connect(f.port));
        CHECK(reader.read(part) == "");
        CHECK(reader.write(part, "A") == "BadUserAccessDenied");
        CHECK(!Client().login(f.port, "zhang", "wrong password"));
        CHECK(!Client().login(f.port, "nobody", "12345678"));
        Client viewer;
        CHECK(viewer.login(f.port, "wang", "12345678"));
        CHECK(viewer.write(part, "A") == "BadUserAccessDenied");
        CHECK(f.part_ids.next("top").empty());
        CHECK(reader.write(kTop + "Trigger", 1) == "BadUserAccessDenied");
        CHECK(viewer.write(kTop + "Trigger", 1) == "BadUserAccessDenied" && f.shotCount() == 0);

        Client engineer;
        CHECK(engineer.login(f.port, "zhang", "12345678"));
        CHECK(engineer.write(part, "工件-1") == "Good");
        CHECK(f.part_ids.next("top") == "工件-1" && reader.read(part) == "工件-1");
        CHECK(engineer.write("Stations/a%2Fb 侧面/NextPartId", "B") == "Good");
        CHECK(f.part_ids.next("a/b 侧面") == "B" && f.part_ids.next("top") == "工件-1");
        // 不合法的编号不收，原来的还在。
        CHECK(engineer.write(part, std::string(129, 'x')) == "BadOutOfRange");
        CHECK(engineer.write(part, "a\nb") == "BadOutOfRange");
        CHECK(reader.read(part) == "工件-1");
        // 连着的时候改了角色、删了账号，马上按新的算（任务 035）。
        const auto set_roles = [&f](std::map<std::string, Role> roles) {
            std::lock_guard<std::mutex> lock(f.mutex);
            f.roles = std::move(roles);
        };
        set_roles({{"wang", Role::kEngineer}, {"zhang", Role::kViewer}});
        CHECK(engineer.write(part, "C") == "BadUserAccessDenied");
        CHECK(viewer.write(part, "工件-2") == "Good" && engineer.read(part) == "工件-2");
        set_roles({{"zhang", Role::kEngineer}});
        CHECK(viewer.write(part, "D") != "Good" && viewer.read(part).is_object());
        CHECK(engineer.write(part, "工件-1") == "Good" && reader.read(part) == "工件-1");
        UA_Int32 number = 5;
        UA_Variant v;
        UA_Variant_setScalar(&v, &number, &UA_TYPES[UA_TYPES_INT32]);
        CHECK(UA_Client_writeValueAttribute(engineer.raw(), engineer.node(part), &v) ==
              UA_STATUSCODE_BADTYPEMISMATCH);
        // 用掉以后变空；写空字符串是清掉。
        CHECK(f.part_ids.take("top", 0) == "工件-1");
        CHECK(reader.read(part) == "");
        CHECK(engineer.write(part, "C") == "Good" && engineer.write(part, "") == "Good");
        CHECK(reader.read(part) == "");
        // 别的变量谁都不能写。
        CHECK(engineer.write(kResult + "PartId", "x") == "BadNotWritable");
        CHECK(waitUntil([&] { return f.server->toJson()["sessions"] == 2; }));  // viewer 的关掉了
    }
    {
        Fixture f(Anonymous::kWrite);
        Client c;
        CHECK(c.connect(f.port));
        CHECK(c.write(part, "A") == "Good" && f.part_ids.next("top") == "A");
    }
    {
        Fixture f(Anonymous::kNone, 4, false);
        CHECK(waitUntil([&] { return Client().login(f.port, "wang", "12345678"); }));
        CHECK(!Client().connect(f.port));
        CHECK(!Client().loginWithCertificate(f.port));
    }
}

// 拍照信号：写一次拍一张，拍完、做完、结果跟着变；没拍的当场返回错误，也有答复。
void testTrigger() {
    using oi::cli::TriggerEventKind;
    using oi::cli::TriggerMiss;
    using oi::cli::TriggerReply;
    Fixture f(Anonymous::kWrite);
    Client c;
    CHECK(c.connect(f.port));
    const std::string trigger = kTop + "Trigger";
    // Ready、Trigger、TriggerCaptured、TriggerDone、TriggerResult，一次读回来。
    const auto now = [&] {
        return Json(
            c.read(std::vector<std::string>{kTop + "Ready", trigger, kTop + "TriggerCaptured",
                                            kTop + "TriggerDone", kTop + "TriggerResult"}));
    };
    const auto becomes = [&](const Json& want) {
        const bool ok = waitUntil([&] { return now() == want; });
        if (!ok) std::cerr << "want " << want.dump() << ", got " << now().dump() << "\n";
        return ok;
    };
    CHECK(now() == Json({false, 0, 0, 0, 0}));

    // 相机自己出图的工位，Ready 和以前一样；等信号的工位，做着一件时不能给信号。
    f.state(RunState::kStarting);
    f.state(RunState::kRunning);
    f.camera("top", "running");
    CHECK(becomes({true, 0, 0, 0, 0}));
    f.trigger(TriggerEventKind::kNotReady);
    CHECK(becomes({false, 0, 0, 0, 0}));
    f.trigger(TriggerEventKind::kReady);
    CHECK(becomes({true, 0, 0, 0, 0}));

    // 收下以后 Ready 马上变 false，不等队列。
    CHECK(c.write(trigger, 7) == "Good");
    CHECK(now() == Json({false, 7, 0, 0, 0}));
    CHECK(f.shotCount() == 1 && f.shots[0] == "top");
    f.trigger(TriggerEventKind::kMissed, 0, TriggerMiss::kNoImage);
    f.trigger(TriggerEventKind::kCaptured, 1);
    CHECK(becomes({false, 7, 7, 0, 0}));
    // 没等到应答又写一遍：不再拍，正在做的那一件照常答复。
    CHECK(c.write(trigger, 7) == "BadInvalidState");
    CHECK(now() == Json({false, 7, 7, 0, 0}) && f.shotCount() == 1);
    // 别的地方给的信号做完了，和这里没关系。
    oi::cli::CycleResult r = cycle("top", 1);
    r.trigger_id = 99;
    f.server->onCycle(r, system_clock::now());
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 1; }));
    CHECK(now() == Json({false, 7, 7, 0, 0}));
    // 做完了：做完的触发号和这一件的结果一起变。
    f.trigger(TriggerEventKind::kReady);
    r = cycle("top", 2);  // NG
    r.trigger_id = 1;
    f.server->onCycle(r, system_clock::now());
    CHECK(waitUntil([&] {
        const auto v = c.read(std::vector<std::string>{kTop + "TriggerDone", kResult + "RunSeq"});
        CHECK((v[0] == 7) == (v[1] == 2));
        return v[0] == 7;
    }));
    CHECK(now() == Json({true, 7, 7, 7, 2}));

    // 每写一次拍一张：同一个号再写也拍，先清掉上一件的。
    CHECK(c.write(trigger, 7) == "Good");
    CHECK(now() == Json({false, 7, 0, 0, 0}) && f.shotCount() == 2);
    f.trigger(TriggerEventKind::kCaptured, 2);
    f.trigger(TriggerEventKind::kMissed, 2, TriggerMiss::kNoImage);
    f.trigger(TriggerEventKind::kReady);
    CHECK(becomes({true, 7, 7, 7, 6}));

    // 当场没拍：写请求返回错误，原因在 TriggerResult。
    f.answer(TriggerReply::kBusy);
    CHECK(c.write(trigger, 8) == "BadInvalidState");
    CHECK(now() == Json({true, 8, 7, 8, 5}));
    for (const auto refused :
         {TriggerReply::kNotRunning, TriggerReply::kNotReady, TriggerReply::kNotCommand}) {
        f.answer(refused);
        CHECK(c.write(trigger, 9) == "BadInvalidState");
        const Json v = now();
        CHECK(v[1] == 9 && v[3] == 9 && v[4] == 4);
    }
    // 写 0 是清掉，不拍。
    f.answer(TriggerReply::kAccepted);
    CHECK(c.write(trigger, 0) == "Good");
    CHECK(now() == Json({true, 0, 0, 0, 0}) && f.shotCount() == 2);
    // 类型不对的不收。
    CHECK(c.write(trigger, std::string("1")) == "BadTypeMismatch" && f.shotCount() == 2);

    // 做到一半停了：没拍；下次运行换成了相机自己出图，Ready 不再看信号。
    CHECK(c.write(trigger, 10) == "Good");
    f.trigger(TriggerEventKind::kNotReady);
    f.trigger(TriggerEventKind::kMissed, 3, TriggerMiss::kNotRunning);
    f.state(RunState::kStopped);
    CHECK(becomes({false, 10, 0, 10, 4}));
    f.state(RunState::kStarting);
    f.state(RunState::kRunning);
    f.camera("top", "running");
    CHECK(becomes({true, 10, 0, 10, 4}));
}

// 开始运行时工位换了：去掉的节点没了，新的有了，留下的不受影响。
void testStationChange() {
    Fixture f;
    Client c;
    CHECK(c.connect(f.port));
    f.server->onCycle(cycle("top", 1), system_clock::now());
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 1; }));
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        f.stations = {"new", "top"};
    }
    f.state(RunState::kStarting);
    f.state(RunState::kRunning);
    CHECK(waitUntil([&] { return c.read("Stations/new/State") == "stopped"; }));
    const Json gone = {{"status", "BadNodeIdUnknown"}};
    for (const char* id :
         {"", "/State", "/NextPartId", "/Trigger", "/Counters/Total", "/Result/Json"})
        CHECK(c.read("Stations/a%2Fb 侧面" + std::string(id)) == gone);
    CHECK(c.read(kResult + "Sequence") == 1 && c.read(kTop + "NextPartId") == "");
    f.server->onCycle(cycle("new", 1), system_clock::now());
    CHECK(waitUntil([&] { return c.read("Stations/new/Result/PartId") == "SN1"; }));
}

// 端口被别的程序占着：说明原因，一直重试，放开以后就好了。停了马上能用同一个端口再开。
void testPortInUse() {
    oi::TcpListener other;
    CHECK(other.listen("127.0.0.1", 0).ok());
    OpcUaServerOptions o;
    o.config.port = other.port();
    o.device = "d";
    o.retry = milliseconds(50);
    o.stations = [] { return std::vector<std::string>{"top"}; };
    o.next_part_id = [](const std::string&) { return std::string(); };
    for (int round = 0; round < 2; ++round) {
        OpcUaServer server(o);
        server.start();
        if (round == 0) {
            CHECK(waitUntil([&] { return !server.toJson()["error"].is_null(); }));
            const Json state = server.toJson();
            CHECK(state["error"].get<std::string>().find("cannot listen on opc.tcp://127.0.0.1:") ==
                  0);
            CHECK(state["endpoint"] == "opc.tcp://127.0.0.1:" + std::to_string(o.config.port));
            CHECK(state["sessions"] == 0);
            // 没开起来的时候照样收结果。
            server.onCycle(cycle("top", 1), system_clock::now());
            other.close();
        }
        Client c;
        CHECK(waitUntil([&] { return c.connect(o.config.port); }));
        CHECK(server.toJson()["error"].is_null());
        const int expected = round == 0 ? 1 : 0;
        CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == expected; }));
        CHECK(waitUntil([&] { return server.toJson()["sessions"] == 1; }));
        server.stop();
        CHECK(server.toJson()["sessions"] == 0);
    }
}

// 和检测服务连起来：PLC 写编号，下一件带着它，记录、OPC UA 里都是这个编号。
void testService() {
    TempDir dir;
    writeUsersFile(dir.path / "users.json");
    writeStationFile(dir.path / "station.json", {station("top", "a"), station("side", "missing")});
    const int port = freePort();
    Json config = {{"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}};
    config["opcua"] = {{"port", port}};
    writeFile(dir.path / "integration.json", config.dump());
    StationServerOptions options;
    options.station_file = (dir.path / "station.json").u8string();
    options.data_dir = dir.path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    StationServer server(testRegistry(), options);
    // 端口传 0 时，系统可能正好把刚挑给 OPC UA 的那个端口给了网页。
    int web_port = freePort();
    while (web_port == port) web_port = freePort();
    CHECK(server.start("127.0.0.1", web_port).ok());
    httplib::Client http("127.0.0.1", server.port());
    const auto who = bearer(loginToken(http, "zhang"));

    Client plc;
    CHECK(waitUntil([&] { return plc.login(port, "zhang", "zhang-password"); }));
    CHECK(plc.read("Stations/side/State") == "stopped");
    CHECK(http.Post("/api/v1/run/start", who)->status == 200);
    CHECK(waitUntil([&] { return plc.read(kTop + "Ready") == true; }));
    CHECK(plc.read("Stations/side/Ready") == false);
    CHECK(plc.read("Stations/side/State") == "waiting_camera");
    for (int i = 0; i < 5; ++i) {
        const std::string id = "PLC-" + std::to_string(i);
        CHECK(plc.write(kTop + "NextPartId", id) == "Good");
        CHECK(waitUntil([&] { return plc.read(kTop + "NextPartId") == ""; }));
        CHECK(waitUntil([&] {
            const auto res = http.Get("/api/v1/records?part_id=" + id, who);
            return res && parseBody(res)["records"].size() == 1;
        }));
    }
    const Json state = parseBody(http.Get("/api/v1/integration", who));
    CHECK(state["opcua"]["endpoint"] == "opc.tcp://127.0.0.1:" + std::to_string(port));
    CHECK(state["opcua"]["error"].is_null() && state["mes"].is_null());
    CHECK(http.Post("/api/v1/run/stop", who)->status == 200);
    CHECK(waitUntil([&] { return plc.read("RunState") == "stopped"; }));
    CHECK(plc.read(kTop + "Counters/Total") ==
          parseBody(http.Get("/api/v1/run", who))["stations"][0]["total"]["cycles"]);

    CHECK(!Client().login(port, "zhang", "wrong password"));

    int ok = 0;
    int denied = 0;
    for (const auto& entry : readAuditFile(dir.path / "audit.jsonl")) {
        if (entry["action"] != "auth.login" || entry["client"] != "opcua") continue;
        CHECK(entry["target"] == "zhang");
        ++(entry["result"] == "ok" ? ok : denied);
    }
    CHECK(ok >= 1 && denied == 1);

    // 在界面上改了密码、删了账号（任务 035）：连着的 PLC 马上读写不了，要重新登录。
    const auto admin = bearer(loginToken(http, "li"));
    auto res = http.Put("/api/v1/users?name=zhang", admin, R"({"password": "zhang-password-2"})",
                        "application/json");
    CHECK(res && res->status == 200);
    CHECK(plc.write(kTop + "NextPartId", "PLC-9") != "Good" && plc.read("RunState").is_object());
    Client again;
    CHECK(again.login(port, "zhang", "zhang-password-2"));
    CHECK(again.write(kTop + "NextPartId", "PLC-9") == "Good");
    res = http.Delete("/api/v1/users?name=zhang", admin);
    CHECK(res && res->status == 204);
    CHECK(again.write(kTop + "NextPartId", "PLC-10") != "Good");
    server.stop();
}

// 客户端写触发号，服务拍一张、检测、交出结果，连着做 40 件。
void testTriggerService() {
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PATTERN_PLUGIN_PATH, testRegistry()).ok());
    TempDir dir;
    writeUsersFile(dir.path / "users.json");
    Json s = station("top", "pattern-1");
    s["grab_timeout_ms"] = 10000;
    s["cameras"][0]["driver"] = "acquire.test_pattern";
    s["cameras"][0]["trigger"] = "command";
    writeStationFile(dir.path / "station.json", {s});
    const int port = freePort();
    Json config = {{"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}};
    config["opcua"] = {{"port", port}};
    writeFile(dir.path / "integration.json", config.dump());
    StationServerOptions options;
    options.station_file = (dir.path / "station.json").u8string();
    options.data_dir = dir.path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    StationServer server(testRegistry(), options);
    int web_port = freePort();
    while (web_port == port) web_port = freePort();
    CHECK(server.start("127.0.0.1", web_port).ok());
    httplib::Client http("127.0.0.1", server.port());
    const auto who = bearer(loginToken(http, "zhang"));
    Client plc;
    CHECK(waitUntil([&] { return plc.login(port, "zhang", "zhang-password"); }));
    CHECK(plc.write(kTop + "Trigger", 5) == "BadInvalidState");  // 没在运行
    CHECK(plc.read(kTop + "TriggerDone") == 5 && plc.read(kTop + "TriggerResult") == 4);
    CHECK(http.Post("/api/v1/run/start", who)->status == 200);

    const std::vector<std::string> names{kTop + "TriggerDone", kTop + "TriggerCaptured",
                                         kTop + "TriggerResult", kResult + "PartId",
                                         kResult + "Outcome"};
    bool good = true;
    for (std::uint32_t i = 1; i <= 40 && good; ++i) {
        const std::string part = "SN" + std::to_string(i);
        const Json want = {i, i, i % 4 == 0 ? 2 : 1, part, i % 4 == 0 ? 2 : 1};
        CHECK(waitUntil([&] { return plc.read(kTop + "Ready") == true; }));
        CHECK(plc.write(kTop + "NextPartId", part) == "Good");
        CHECK(plc.write(kTop + "Trigger", i) == "Good");
        Json got;
        CHECK(waitUntil([&] {
            got = plc.read(names);
            return got[0] == i;
        }));
        good = got == want;
        if (!good) std::cerr << "want " << want.dump() << ", got " << got.dump() << "\n";
        CHECK(good);
    }
    CHECK(plc.read(kTop + "Counters/Total") == 40);
    CHECK(http.Post("/api/v1/run/stop", who)->status == 200);
    CHECK(waitUntil([&] { return plc.read(kTop + "Ready") == false; }));
    server.stop();
}

// 打开时已经在运行（任务 031）：状态和计数从现在的接着，还在队列里的那几件不数两遍。
void testStartWhileRunning() {
    OpcUaServerOptions o;
    o.config.port = freePort();
    o.device = "d";
    o.stations = [] { return std::vector<std::string>{"top"}; };
    o.next_part_id = [](const std::string&) { return std::string(); };
    OpcUaServer server(o);
    server.onCycle(cycle("top", 9), system_clock::now());
    server.onCycle(cycle("top", 10), system_clock::now());
    server.onCycle(cycle("top", 11), system_clock::now());
    // 第 11 件是取完状态才检测完的。
    server.start(Json::parse(R"({"state": "running", "stations": [{"id": "top", "state": "running",
        "trigger_ready": false, "total": {"cycles": 10, "pass_count": 4, "fail_count": 3,
                                          "none_count": 2, "error_count": 1}}]})"));
    std::this_thread::sleep_for(milliseconds(50));
    Client c;
    CHECK(waitUntil([&] { return c.connect(o.config.port); }));
    CHECK(waitUntil([&] { return c.read(kResult + "Sequence") == 3; }));
    // 等信号的工位正在做一件。
    CHECK(c.read("RunState") == "running" && c.read(kTop + "State") == "running");
    CHECK(c.read(kTop + "Ready") == false);
    const auto counters = [&] {
        Json out = Json::array();
        for (const char* name : {"Total", "Pass", "Fail", "None", "Error"})
            out.push_back(c.read(kTop + "Counters/" + name));
        return out;
    };
    CHECK(counters() == Json({11, 5, 3, 2, 1}));
    server.onRunState(RunState::kStarting, "", nullptr, system_clock::now());
    server.onCycle(cycle("top", 1), system_clock::now());
    CHECK(waitUntil([&] { return counters() == Json({1, 1, 0, 0, 0}); }));
}

// 从接口改设置（3.16，任务 031）：运行中打开、换端口、关掉；改 MES 时 OPC UA 的客户端不断。
void testSettings() {
    TempDir dir;
    writeUsersFile(dir.path / "users.json");
    writeStationFile(dir.path / "station.json", {station("top", "a")});
    StationServerOptions options;
    options.station_file = (dir.path / "station.json").u8string();
    options.data_dir = dir.path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client http("127.0.0.1", server.port());
    const auto who = bearer(loginToken(http, "li"));
    auto ws = connectEvents(server.port());
    CHECK(ws->connect() && ws->send(R"({"type": "hello", "token": null})"));
    CHECK(nextMessageOfType(*ws, "welcome").is_object());
    std::string revision;
    const auto save = [&](const Json& content) {
        httplib::Headers headers = who;
        if (revision.empty())
            headers.emplace("If-None-Match", "*");
        else
            headers.emplace("If-Match", "\"" + revision + "\"");
        const auto res = http.Put("/api/v1/integration/config", headers,
                                  Json{{"content", content}}.dump(), "application/json");
        CHECK(res && res->status == 200);
        revision = parseBody(res)["revision"].get<std::string>();
        const Json pushed = nextMessageOfType(*ws, "config_changed");
        CHECK(pushed["what"] == "integration" && pushed["stations"] == Json::array());
        CHECK(pushed["revision"] == revision && pushed["by"] == "li");
    };
    const auto opcua = [&] { return parseBody(http.Get("/api/v1/integration", who))["opcua"]; };

    CHECK(http.Post("/api/v1/run/start", who)->status == 200);
    CHECK(waitUntil([&] { return cyclesOf(parseBody(http.Get("/api/v1/run", who)), 0) > 20; }));
    const int port = freePort();
    Json config = {{"format", "openinspect.integration"}, {"version", 1}, {"device", "AOI-01"}};
    config["opcua"] = {{"port", port}};
    save(config);
    Client plc;
    CHECK(waitUntil([&] { return plc.connect(port); }));
    CHECK(plc.read(kTop + "Ready") == true && plc.read("Device") == "AOI-01");
    CHECK(waitUntil([&] { return plc.read(kResult + "Sequence").get<int>() > 20; }));

    // 只改 MES：还是同一个连接，接着数。
    config["mes"] = {{"url", "http://127.0.0.1:" + std::to_string(freePort()) + "/"}};
    const int sequence = plc.read(kResult + "Sequence").get<int>();
    save(config);
    CHECK(plc.read(kResult + "Sequence").get<int>() >= sequence);

    // 换端口：旧的关掉，新的能连。
    const int other = freePort();
    config["opcua"]["port"] = other;
    save(config);
    CHECK(opcua()["endpoint"] == "opc.tcp://127.0.0.1:" + std::to_string(other));
    Client next;
    CHECK(waitUntil([&] { return next.connect(other); }));
    CHECK(portFree(port));
    CHECK(http.Post("/api/v1/run/stop", who)->status == 200);
    CHECK(waitUntil([&] { return next.read("RunState") == "stopped"; }));
    const Json total = parseBody(http.Get("/api/v1/run", who))["stations"][0]["total"];
    CHECK(next.read(kTop + "Counters/Total") == total["cycles"]);
    CHECK(next.read(kTop + "Counters/Pass") == total["pass_count"]);

    config["opcua"]["enabled"] = false;
    save(config);
    CHECK(opcua().is_null() && portFree(other));
}

}  // namespace

int main() {
    RUN_TEST(testNodes);
    RUN_TEST(testConsistentRead);
    RUN_TEST(testSubscription);
    RUN_TEST(testSubscriptionAfterRemove);
    RUN_TEST(testAccess);
    RUN_TEST(testTrigger);
    RUN_TEST(testStationChange);
    RUN_TEST(testPortInUse);
    RUN_TEST(testService);
    RUN_TEST(testTriggerService);
    RUN_TEST(testStartWhileRunning);
    RUN_TEST(testSettings);
    if (g_failures.load() == 0) std::cout << "all OPC UA tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
