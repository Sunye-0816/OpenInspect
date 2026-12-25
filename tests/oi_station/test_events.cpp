// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务的 WebSocket 推送（docs/api/service-api.md 第 4 节）：
// 1. 订阅的解析；发送队列（4.4）：预览图每个工位只排一张，先丢预览图再丢最旧的结果，
//    全是不能丢的消息时溢出，只有一条时可以超过字节数上限；
// 2. 推送中心，用假的连接：hello 的各种错误（4400）、令牌（4401，连接期间作废也断开）、
//    welcome 排第一、运行状态、相机事件、结果和它后面的预览图、按工位订阅、看不懂的消息回 error、
//    每秒的统计、收得慢的连接丢预览图（dropped 消息）或者用 4429 断开而不影响别的连接、
//    连接数上限、服务退出（1001）；
// 3. 真的服务：用 cpp-httplib 的 WebSocket 客户端连 /api/v1/events，握手前的检查（Origin 403、
//    连接太多 503、不升级的 GET 400），别的电脑来的要登录，开始运行以后收到 run_state、camera、
//    cycle（带流程输出）、预览图和 stats，服务退出时 1001。
// 退出码 = 失败的检查数。
#include <httplib.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "auth.h"
#include "event_hub.h"
#include "run_manager.h"
#include "run_test_support.h"
#include "station_server.h"
#include "users_file.h"

namespace {

using namespace station_test;
using oi::station::EventClient;
using oi::station::EventHub;
using oi::station::EventSocket;
using oi::station::OutgoingMessage;
using oi::station::OutgoingQueue;
using oi::station::RunState;
using oi::station::Subscription;
using oi::station::TokenCheck;
using oi::station::TokenIdentity;
// ---------------------------------------------------------------------------
// 1. 订阅和发送队列
// ---------------------------------------------------------------------------

bool parsed(const std::string& text, Subscription* out, std::string* error = nullptr) {
    std::string e;
    const bool ok = oi::station::parseSubscription(parseText(text), out, &e);
    if (error != nullptr) *error = e;
    return ok;
}

void testParseSubscription() {
    Subscription s;
    CHECK(parsed("{}", &s));
    CHECK(s.all_stations && s.stations.empty() && s.results && s.stats && s.preview_max_side == 0 &&
          s.preview_max_fps == 10.0);
    CHECK(s.wantsStation("top") && s.wantsStation("side"));

    CHECK(parsed(R"({"type": "subscribe", "stations": ["top"], "results": false, "stats": false,
                    "preview": {"max_side": 1024, "max_fps": 5}, "future_field": 1})",
                 &s));
    CHECK(!s.all_stations && s.stations == std::vector<std::string>{"top"} && !s.results &&
          !s.stats && s.preview_max_side == 1024 && s.preview_max_fps == 5.0);
    CHECK(s.wantsStation("top") && !s.wantsStation("side"));

    // 没写的、写成 null 的用默认值；空数组表示一个工位也不要。
    CHECK(parsed(R"({"stations": null, "results": null, "preview": {"max_side": 16}})", &s));
    CHECK(s.all_stations && s.results && s.preview_max_side == 16 && s.preview_max_fps == 10.0);
    CHECK(parsed(R"({"stations": []})", &s) && !s.all_stations && !s.wantsStation("top"));
    CHECK(parsed(R"({"preview": {"max_side": 4096, "max_fps": 30}})", &s) &&
          s.preview_max_side == 4096 && s.preview_max_fps == 30.0);
    CHECK(parsed(R"({"preview": {"max_side": 0, "max_fps": 0.1}})", &s) &&
          s.preview_max_side == 0 && s.preview_max_fps == 0.1);

    // 格式不对：订阅不变。
    s = Subscription();
    s.preview_max_side = 64;
    std::string error;
    for (const char* bad :
         {"[]", "5", R"({"stations": "top"})", R"({"stations": [1]})", R"({"results": "yes"})",
          R"({"stats": 1})", R"({"preview": 5})", R"({"preview": {"max_side": 15}})",
          R"({"preview": {"max_side": 4097}})", R"({"preview": {"max_side": -16}})",
          R"({"preview": {"max_side": 1024.0}})", R"({"preview": {"max_side": "1024"}})",
          R"({"preview": {"max_side": 18446744073709551615}})", R"({"preview": {"max_fps": 0.05}})",
          R"({"preview": {"max_fps": 31}})", R"({"preview": {"max_fps": "10"}})"}) {
        const bool ok = parsed(bad, &s, &error);
        CHECK(!ok && !error.empty());
        if (ok) std::cerr << "  accepted: " << bad << "\n";
    }
    CHECK(s.preview_max_side == 64);
}

OutgoingMessage message(OutgoingMessage::Kind kind, const std::string& station,
                        const std::string& data) {
    OutgoingMessage m;
    m.kind = kind;
    m.binary = kind == OutgoingMessage::Kind::kPreview;
    m.station = station;
    m.data = std::make_shared<const std::string>(data);
    return m;
}

OutgoingMessage cycleMsg(const std::string& station, const std::string& data) {
    return message(OutgoingMessage::Kind::kCycle, station, data);
}
OutgoingMessage previewMsg(const std::string& station, const std::string& data) {
    return message(OutgoingMessage::Kind::kPreview, station, data);
}
OutgoingMessage otherMsg(const std::string& data) {
    return message(OutgoingMessage::Kind::kOther, "", data);
}

// 按顺序取出队列里的全部消息。
std::vector<std::string> drain(OutgoingQueue& q) {
    std::vector<std::string> out;
    OutgoingMessage m;
    while (q.pop(&m)) out.push_back(*m.data);
    return out;
}

void testPreviewBatch() {
    auto msg = [](std::uint64_t seq, const char* name) {
        auto m = previewMsg("box", name);
        m.seq = seq;
        return m;
    };
    OutgoingQueue q(4, 100);
    q.push(msg(1, "a"));
    q.push(msg(1, "b"));
    CHECK(q.size() == 2);
    q.pushBatch({msg(2, "c"), msg(2, "d")});
    std::uint64_t photos = 0, cycles = 0;
    q.takeDropped(&photos, &cycles);
    CHECK(photos == 2 && cycles == 0);
    OutgoingMessage m;
    CHECK(q.pop(&m) && *m.data == "c");
    q.pushBatch({msg(3, "e"), msg(3, "f")});
    CHECK(drain(q) == (std::vector<std::string>{"d", "e", "f"}));
    q.push(cycleMsg("box", "result"));
    q.pushBatch({msg(4, "a"), msg(4, "b"), msg(4, "c"), msg(4, "d")});
    q.takeDropped(&photos, &cycles);
    CHECK(photos == 4 && cycles == 0);
    CHECK(drain(q) == std::vector<std::string>{"result"});
    OutgoingQueue tiny(20, 3);
    tiny.pushBatch({msg(5, "123"), msg(5, "456")});
    CHECK(drain(tiny) == (std::vector<std::string>{"123", "456"}));
    CHECK(tiny.bytes() == 0);
}
void testOutgoingQueue() {
    std::uint64_t previews = 0;
    std::uint64_t cycles = 0;
    {
        // 预览图每个工位只排一张：新的排到队尾，在同一件的结果后面。
        OutgoingQueue q(64, 1 << 20);
        q.push(cycleMsg("top", "c1"));
        q.push(previewMsg("top", "p1"));
        q.push(previewMsg("side", "s1"));
        q.push(cycleMsg("top", "c2"));
        q.push(previewMsg("top", "p2"));
        CHECK(q.size() == 4 && q.bytes() == 8);
        CHECK(drain(q) == (std::vector<std::string>{"c1", "s1", "c2", "p2"}));
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 1 && cycles == 0);
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 0 && cycles == 0);
        CHECK(q.size() == 0 && q.bytes() == 0 && !q.overflowed());
    }
    {
        // 条数满了：先丢预览图，再丢最旧的结果，全是不能丢的消息时溢出，以后的都不要。
        OutgoingQueue q(3, 1 << 20);
        q.push(previewMsg("top", "p1"));
        q.push(cycleMsg("top", "c1"));
        q.push(cycleMsg("top", "c2"));
        q.push(otherMsg("o1"));
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 1 && cycles == 0 && q.size() == 3);
        q.push(otherMsg("o2"));
        q.push(otherMsg("o3"));
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 0 && cycles == 2 && !q.overflowed());
        q.push(otherMsg("o4"));
        CHECK(q.overflowed());
        q.push(otherMsg("o5"));
        CHECK(drain(q) == (std::vector<std::string>{"o1", "o2", "o3", "o4"}));
    }
    {
        // 字节数满了：同样先丢能丢的；只有一条时可以超过上限。
        OutgoingQueue q(64, 100);
        q.push(cycleMsg("top", std::string(60, 'a')));
        q.push(cycleMsg("top", std::string(60, 'b')));
        CHECK(q.size() == 1 && q.bytes() == 60);
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 0 && cycles == 1);
        CHECK(drain(q) == (std::vector<std::string>{std::string(60, 'b')}));
        q.push(previewMsg("top", std::string(150, 'p')));
        CHECK(q.size() == 1 && !q.overflowed());
        q.push(otherMsg("o1"));  // 预览图让位
        CHECK(q.size() == 1 && !q.overflowed());
        q.push(otherMsg(std::string(150, 'o')));
        CHECK(q.overflowed());
        q.addDroppedCycles(5);
        q.takeDropped(&previews, &cycles);
        CHECK(previews == 1 && cycles == 5);
    }
    {
        OutgoingQueue q(4, 100);
        CHECK(!q.waitNonEmpty(std::chrono::milliseconds(5)));
        std::thread pusher([&q] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            q.push(otherMsg("x"));
        });
        CHECK(q.waitNonEmpty(std::chrono::milliseconds(5000)));
        pusher.join();
    }
}

// ---------------------------------------------------------------------------
// 2. 推送中心（假的连接）
// ---------------------------------------------------------------------------

// 假的 WebSocket 连接：测试代替客户端发消息、断开，看服务发了什么、用什么关闭码断开；
// setBlocked(true) 让发送卡住，像客户端不收。
class FakeSocket final : public EventSocket {
public:
    struct Sent {
        bool binary = false;
        std::string data;
    };

    void clientSends(const std::string& data, bool binary = false) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            incoming_.push_back({binary, data});
        }
        cv_.notify_all();
    }
    void clientCloses() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            client_closed_ = true;
            blocked_ = false;
        }
        cv_.notify_all();
    }
    void setBlocked(bool blocked) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            blocked_ = blocked;
        }
        cv_.notify_all();
    }

    ReadResult read(std::string* message) override {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(2),
                     [this] { return !incoming_.empty() || client_closed_; });
        if (!incoming_.empty()) {
            const Sent m = incoming_.front();
            incoming_.pop_front();
            *message = m.data;
            return m.binary ? ReadResult::kBinary : ReadResult::kText;
        }
        return client_closed_ ? ReadResult::kClosed : ReadResult::kTimeout;
    }
    bool sendText(const std::string& text) override { return record(text, false); }
    bool sendBinary(const std::string& data) override { return record(data, true); }
    void close(int code, const std::string& reason) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            close_code_ = code;
            close_reason_ = reason;
        }
        cv_.notify_all();
    }

    // 等到发了至少 count 条（最多等 timeout_ms），返回发了的全部。
    std::vector<Sent> waitSent(std::size_t count, int timeout_ms = 10000) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                     [&] { return sent_.size() >= count; });
        return sent_;
    }
    std::vector<Sent> sent() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return sent_;
    }
    // 等到服务关闭连接，返回关闭码；没关闭时为 0。
    int waitClosed(int timeout_ms = 10000) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return close_code_ != 0; });
        return close_code_;
    }
    int closeCode() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return close_code_;
    }
    std::string closeReason() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return close_reason_;
    }
    // 等到有一次发送卡住了。
    bool waitBlockedSend(int timeout_ms = 10000) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return send_waiting_; });
    }

private:
    bool record(const std::string& data, bool binary) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (blocked_) {
            send_waiting_ = true;
            cv_.notify_all();
            cv_.wait(lock, [this] { return !blocked_; });
            send_waiting_ = false;
        }
        sent_.push_back({binary, data});
        cv_.notify_all();
        return true;
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Sent> incoming_;
    bool client_closed_ = false;
    bool blocked_ = false;
    bool send_waiting_ = false;
    std::vector<Sent> sent_;
    int close_code_ = 0;
    std::string close_reason_;
};

Json textAt(const std::vector<FakeSocket::Sent>& sent, std::size_t i) {
    if (i >= sent.size() || sent[i].binary) return Json();
    return parseText(sent[i].data);
}

std::string typeAt(const std::vector<FakeSocket::Sent>& sent, std::size_t i) {
    const Json j = textAt(sent, i);
    return j.is_object() && j["type"].is_string() ? j["type"].get<std::string>() : "";
}

// 推送中心和它要的运行状态、统计、查令牌（令牌 "good" 是 zhang（engineer），"old" 过期了）。
struct HubTest {
    std::atomic<bool> token_valid{true};
    std::atomic<bool> stats_running{false};
    std::atomic<int> stats_resets{0};
    oi::station::EventHubOptions options;
    std::unique_ptr<EventHub> hub;

    HubTest() {
        options.hello_timeout = std::chrono::milliseconds(200);
        options.stats_interval = std::chrono::milliseconds(50);
        options.token_check_interval = std::chrono::milliseconds(20);
        options.dropped_interval = std::chrono::milliseconds(50);
        options.run_status = [] {
            Json j;
            j["state"] = "stopped";
            return j;
        };
        options.take_stats = [this](Json* stations) {
            if (!stats_running) return false;
            if (stations == nullptr) {
                ++stats_resets;
            } else {
                Json station;
                station["id"] = "top";
                station["state"] = "running";
                *stations = Json::array({station});
            }
            return true;
        };
        options.check_token = [this](const std::string& token, TokenIdentity* identity) {
            if (token == "old") return TokenCheck::kExpired;
            if (token != "good" || !token_valid) return TokenCheck::kInvalid;
            identity->user = "zhang";
            identity->role = oi::station::Role::kEngineer;
            return TokenCheck::kValid;
        };
    }
    void start() {
        hub = std::make_unique<EventHub>(options);
        hub->start();
    }
};

// 一个连着推送中心的假客户端，在自己的线程里跑 serve()。
struct Client {
    FakeSocket socket;
    std::thread thread;

    Client(EventHub& hub, bool local) {
        thread = std::thread([&hub, this, local] {
            EventClient client;
            client.address = local ? "127.0.0.1" : "192.168.1.50";
            client.local = local;
            hub.serve(socket, client);
        });
    }
    ~Client() {
        socket.clientCloses();
        if (thread.joinable()) thread.join();
    }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
};

oi::cli::CycleResult cycleFor(const std::string& station, std::uint64_t seq) {
    oi::cli::CycleResult r;
    r.station_id = station;
    r.seq = seq;
    r.frame_id = seq + 100;
    r.outcome = oi::cli::CycleOutcome::kPass;
    r.flow_ms = 1.5;
    r.latency_ms = 2.5;
    r.image = makeFrame();
    oi::Measurement m;
    m.name = "bright_pixels";
    m.value = 3;
    m.unit = "px";
    m.upper = 10;
    m.verdict = oi::Verdict::kPass;
    r.outputs.emplace_back("count.measurements", oi::Value(std::vector<oi::Measurement>{m}));
    return r;
}

// 直接在测试线程里跑 serve()：客户端先发 messages，返回服务的关闭码（客户端先断开时为 0）。
int helloClose(EventHub& hub, const std::vector<std::pair<std::string, bool>>& messages, bool local,
               bool client_closes = false, std::string* reason = nullptr) {
    FakeSocket socket;
    for (const auto& m : messages) socket.clientSends(m.first, m.second);
    if (client_closes) socket.clientCloses();
    EventClient client;
    client.address = "10.0.0.1";
    client.local = local;
    hub.serve(socket, client);
    CHECK(socket.sent().empty());
    if (reason != nullptr) *reason = socket.closeReason();
    return socket.closeCode();
}

void testHello() {
    HubTest t;
    t.start();
    EventHub& hub = *t.hub;
    std::string reason;
    CHECK(helloClose(hub, {}, true, false, &reason) == oi::station::kCloseBadHello);
    CHECK(reason == "no hello in time");
    CHECK(helloClose(hub, {{"hello", true}}, true) == oi::station::kCloseBadHello);
    CHECK(helloClose(hub, {{"not json", false}}, true) == oi::station::kCloseBadHello);
    CHECK(helloClose(hub, {{R"({"type": "subscribe"})", false}}, true) ==
          oi::station::kCloseBadHello);
    CHECK(helloClose(hub, {{R"({"type": "hello", "token": 5})", false}}, true) ==
          oi::station::kCloseBadHello);
    CHECK(helloClose(hub,
                     {{R"({"type": "hello", "subscribe": {"preview": {"max_side": 8}}})", false}},
                     true, false, &reason) == oi::station::kCloseBadHello);
    CHECK(reason.find("max_side") != std::string::npos);
    // 别的电脑来的没带令牌；令牌不对（本机来的也断开）、过期了。
    CHECK(helloClose(hub, {{R"({"type": "hello"})", false}}, false) ==
          oi::station::kCloseUnauthenticated);
    CHECK(helloClose(hub, {{R"({"type": "hello", "token": null})", false}}, false) ==
          oi::station::kCloseUnauthenticated);
    CHECK(helloClose(hub, {{R"({"type": "hello", "token": "bad"})", false}}, true) ==
          oi::station::kCloseUnauthenticated);
    CHECK(helloClose(hub, {{R"({"type": "hello", "token": "old"})", false}}, true, false,
                     &reason) == oi::station::kCloseUnauthenticated);
    CHECK(reason.find("expired") != std::string::npos);
    // 客户端自己先断开：不用关闭码。
    CHECK(helloClose(hub, {}, true, true) == 0);
    CHECK(hub.connectionCount() == 0);
}

void testEvents() {
    HubTest t;
    t.start();
    EventHub& hub = *t.hub;
    auto client = std::make_unique<Client>(hub, true);
    FakeSocket& socket = client->socket;
    socket.clientSends(R"({"type": "hello", "token": null,
        "subscribe": {"stations": ["top"], "preview": {"max_side": 16, "max_fps": 30}}})");

    // welcome 排第一：本机不登录按 viewer，带上运行状态。
    std::vector<FakeSocket::Sent> sent = socket.waitSent(1);
    CHECK(sent.size() == 1);
    Json j = textAt(sent, 0);
    CHECK(j["type"] == "welcome" && j["api_version"] == 1 && j["user"].is_null() &&
          j["role"] == "viewer" && j["server_time"].is_string() && j["run"]["state"] == "stopped" &&
          j["locks"] == Json::array());
    CHECK(!sent.empty() && sent[0].data.rfind(R"({"type":"welcome",)", 0) == 0);
    CHECK(hub.connectionCount() == 1);

    // 运行状态都推；相机事件、结果和预览图只推订阅了的工位；预览图在同一件的结果后面。
    const auto now = std::chrono::system_clock::now();
    hub.onRunState(RunState::kStarting, "zhang", nullptr, now);
    oi::cli::CameraEvent waiting;
    waiting.station_id = "side";
    waiting.kind = oi::cli::CameraEventKind::kWaiting;
    waiting.message = "camera missing is not connected";
    hub.onCamera(waiting, "waiting_camera", now);
    oi::cli::CameraEvent connected;
    connected.station_id = "top";
    connected.kind = oi::cli::CameraEventKind::kConnected;
    hub.onCamera(connected, "running", now);
    hub.onRunState(RunState::kRunning, "zhang", nullptr, now);
    hub.onCycle(cycleFor("side", 1), now);
    hub.onCycle(cycleFor("top", 1), now);
    sent = socket.waitSent(6);
    CHECK(sent.size() == 6);
    if (sent.size() == 6) {
        j = textAt(sent, 1);
        CHECK(j["type"] == "run_state" && j["time"].is_string() && j["state"] == "starting" &&
              j["by"] == "zhang" && j["error"].is_null());
        j = textAt(sent, 2);
        CHECK(j["type"] == "camera" && j["station"] == "top" && j["event"] == "connected" &&
              j["is_reconnect"] == false && j["message"] == "" && j["station_state"] == "running");
        j = textAt(sent, 3);
        CHECK(j["type"] == "run_state" && j["state"] == "running");
        j = textAt(sent, 4);
        CHECK(j["type"] == "cycle" && j["time"].is_string() && j["station"] == "top" &&
              j["seq"] == 1 && j["frame_id"] == 101 && j["outcome"] == "pass" &&
              j["error"].is_null() && j["flow_ms"] == 1.5 && j["latency_ms"] == 2.5);
        const Json& measurement = j["outputs"]["count.measurements"];
        CHECK(measurement["type"] == "std::vector<Measurement>" &&
              measurement["value"][0]["name"] == "bright_pixels" &&
              measurement["value"][0]["verdict"] == "pass");
        CHECK(sent[5].binary);
        const ImageMessage m = parseImageBytes(sent[5].data);
        CHECK(m.ok && m.header["type"] == "preview" && m.header["station"] == "top" &&
              m.header["seq"] == 1 && m.header["frame_id"] == 101 && m.header["x"] == 0 &&
              m.header["width"] == 14 && m.header["height"] == 10 && m.header["depth"] == "u8" &&
              m.header["source_width"] == kFrameWidth && m.pixels.size() == 140);
    }

    // 看不懂的消息回 error，连接不断；改订阅：只要 side 的结果，不要预览图。
    socket.clientSends("not json");
    socket.clientSends("binary", true);
    socket.clientSends(R"({"type": "hello"})");
    socket.clientSends(R"({"type": "subscribe", "stations": ["side"]})");
    socket.clientSends(R"({"type": "subscribe", "preview": {"max_side": 15}})");
    socket.clientSends(R"({"type": "nope"})");
    sent = socket.waitSent(11);
    CHECK(sent.size() == 11);
    for (std::size_t i = 6; i < sent.size(); ++i) {
        j = textAt(sent, i);
        CHECK(j["type"] == "error" && j["code"] == "InvalidArgument" && j["message"].is_string());
    }
    hub.onCycle(cycleFor("top", 2), now);
    oi::cli::CycleResult failed = cycleFor("side", 2);
    failed.outcome = oi::cli::CycleOutcome::kError;
    failed.error_code = oi::StatusCode::kInternal;
    failed.error_message = "count: out of memory";
    failed.outputs.clear();
    hub.onCycle(failed, now);
    const oi::Status failure(oi::StatusCode::kInvalidArgument, "bad station file");
    hub.onRunState(RunState::kStopped, "", &failure, now);
    sent = socket.waitSent(13);
    CHECK(sent.size() == 13);
    j = textAt(sent, 11);
    CHECK(j["type"] == "cycle" && j["station"] == "side" && j["seq"] == 2 &&
          j["outcome"] == "error" && j["error"]["code"] == "Internal" &&
          j["error"]["message"] == "count: out of memory" && j["outputs"].is_object() &&
          j["outputs"].empty());
    j = textAt(sent, 12);
    CHECK(j["type"] == "run_state" && j["state"] == "stopped" && j["by"].is_null() &&
          j["error"]["code"] == "InvalidArgument" && j["error"]["message"] == "bad station file");

    // 每秒的统计：不在运行时不发。
    t.stats_running = true;
    sent = socket.waitSent(14);
    CHECK(typeAt(sent, 13) == "stats");
    j = textAt(sent, 13);
    CHECK(j["time"].is_string() && j["stations"][0]["id"] == "top" &&
          j["stations"][0]["state"] == "running");
    // 不要统计时只清零区间统计。
    socket.clientSends(R"({"type": "subscribe", "stats": false})");
    const int resets = t.stats_resets.load();
    CHECK(waitUntil([&] { return t.stats_resets.load() > resets + 1; }));
    t.stats_running = false;
    const std::size_t count = socket.sent().size();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(socket.sent().size() == count);

    client.reset();
    CHECK(waitUntil([&] { return hub.connectionCount() == 0; }));
}

void testTokenRevoked() {
    HubTest t;
    t.start();
    Client client(*t.hub, false);
    client.socket.clientSends(R"({"type": "hello", "token": "good"})");
    const std::vector<FakeSocket::Sent> sent = client.socket.waitSent(1);
    const Json j = textAt(sent, 0);
    CHECK(j["type"] == "welcome" && j["user"] == "zhang" && j["role"] == "engineer");
    // 连接期间退出登录、令牌作废：断开。
    t.token_valid = false;
    CHECK(client.socket.waitClosed() == oi::station::kCloseUnauthenticated);
}

void testManyPreviews() {
    HubTest t;
    t.start();
    Client client(*t.hub, true);
    auto& socket = client.socket;
    socket.clientSends(
        R"({"type":"hello","subscribe":{"preview":{"max_side":640,"max_fps":0.1}}})");
    CHECK(socket.waitSent(1).size() == 1);
    auto r = cycleFor("box", 1);
    for (int i = 0; i < 8; ++i) {
        auto image = oi::Image::allocate(2448, 2048, 1, oi::PixelDepth::kU8);
        std::fill_n(image.data.get(), image.stride * 2048, static_cast<std::uint8_t>(i));
        r.images.push_back(
            {"cam" + std::to_string(i), static_cast<std::uint64_t>(i + 1), 0, image});
    }
    r.image = r.images[0].image;
    auto start = std::chrono::steady_clock::now();
    t.hub->onCycle(r, std::chrono::system_clock::now());
    auto sent = socket.waitSent(10);
    std::cout << "8 x 2448x2048 -> 640, including dispatch (ms): "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count()
              << "\n";
    CHECK(sent.size() == 10 && typeAt(sent, 1) == "cycle");
    if (sent.size() != 10) return;
    for (std::size_t j = 0; j < 8; ++j) {
        const auto image = parseImageBytes(sent[j + 2].data);
        CHECK(image.ok && image.header["seq"] == 1 &&
              image.header["input"] == "cam" + std::to_string(j));
        CHECK(image.ok && pixel(image, 0, 0) == static_cast<int>(j));
    }
    r.seq = 2;
    t.hub->onCycle(r, std::chrono::system_clock::now());
    oi::cli::TriggerEvent miss;
    miss.kind = oi::cli::TriggerEventKind::kMissed;
    miss.miss = oi::cli::TriggerMiss::kNoImage;
    miss.station_id = "box";
    miss.missing = {"cam1", "cam5"};
    t.hub->onTrigger(miss, std::chrono::system_clock::now());
    sent = socket.waitSent(12);
    CHECK(sent.size() == 12 && typeAt(sent, 10) == "cycle");
    auto j = textAt(sent, 11);
    CHECK(j["type"] == "trigger_missed" && j["missing"] == miss.missing &&
          j["trigger_id"].is_null());
}

void testSlowClient() {
    HubTest t;
    t.options.queue_max_messages = 6;
    t.start();
    EventHub& hub = *t.hub;
    Client slow(hub, true);
    Client fast(hub, true);
    slow.socket.clientSends(
        R"({"type": "hello", "subscribe": {"preview": {"max_side": 16, "max_fps": 30}}})");
    fast.socket.clientSends(R"({"type": "hello"})");
    CHECK(slow.socket.waitSent(1).size() == 1 && fast.socket.waitSent(1).size() == 1);

    // 收得慢：没发出去的预览图换成新的，计入 dropped。
    slow.socket.setBlocked(true);
    for (std::uint64_t seq = 1; seq <= 3; ++seq) {
        hub.onCycle(cycleFor("top", seq), std::chrono::system_clock::now());
        if (seq == 1) CHECK(slow.socket.waitBlockedSend());
        // 每秒最多 30 张预览图：隔开 100 毫秒，每件都有预览图。
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(fast.socket.waitSent(4).size() == 4);
    slow.socket.setBlocked(false);
    std::vector<FakeSocket::Sent> sent = slow.socket.waitSent(6);
    CHECK(sent.size() == 6);
    if (sent.size() == 6) {
        CHECK(textAt(sent, 1)["seq"] == 1 && textAt(sent, 2)["seq"] == 2 &&
              textAt(sent, 3)["seq"] == 3);
        const ImageMessage m = parseImageBytes(sent[4].data);
        CHECK(sent[4].binary && m.ok && m.header["seq"] == 3);
        const Json j = textAt(sent, 5);
        CHECK(j["type"] == "dropped" && j["previews"] == 2 && j["cycles"] == 0 &&
              j["time"].is_string());
    }

    // 队列里全是不能丢的消息还放不下：用 4429 断开这个连接，别的连接照常。慢的连接卡在发第 4 件的
    // 结果上，队列里是第 4 件的预览图；再来 7 条运行状态：第 6 条挤掉预览图，第 7 条放不下。
    // 一条一条地推（等快的连接收到再推下一条），快的连接的队列不会满。
    slow.socket.setBlocked(true);
    hub.onCycle(cycleFor("top", 4), std::chrono::system_clock::now());
    CHECK(slow.socket.waitBlockedSend());
    CHECK(fast.socket.waitSent(5).size() == 5);
    for (std::size_t i = 1; i <= 7; ++i) {
        hub.onRunState(RunState::kRunning, "zhang", nullptr, std::chrono::system_clock::now());
        CHECK(fast.socket.waitSent(5 + i).size() == 5 + i);
    }
    slow.socket.setBlocked(false);
    CHECK(slow.socket.waitClosed() == oi::station::kCloseTooSlow);
    // 卡住的那条发完以后，剩下的都不再发。
    CHECK(slow.socket.sent().size() == 7);
    hub.onRunState(RunState::kStopping, "zhang", nullptr, std::chrono::system_clock::now());
    sent = fast.socket.waitSent(13);
    CHECK(sent.size() == 13 && textAt(sent, 12)["state"] == "stopping");
    CHECK(fast.socket.closeCode() == 0);
}

void testConnectionLimitAndStop() {
    HubTest t;
    t.options.max_connections = 2;
    t.options.hello_timeout = std::chrono::milliseconds(10000);
    t.start();
    EventHub& hub = *t.hub;
    Client a(hub, true);
    Client b(hub, true);
    CHECK(waitUntil([&] { return hub.connectionCount() == 2; }));
    CHECK(hub.full());
    // 握手前的检查没挡住的（同时连上来）：用 1013 断开。
    FakeSocket third;
    EventClient client;
    client.local = true;
    hub.serve(third, client);
    CHECK(third.closeCode() == oi::station::kCloseTryAgainLater && hub.connectionCount() == 2);

    a.socket.clientSends(R"({"type": "hello"})");
    CHECK(a.socket.waitSent(1).size() == 1);
    // 服务退出：连着的（不管发没发 hello）都用 1001 断开。
    hub.stop();
    CHECK(a.socket.waitClosed() == oi::station::kCloseGoingAway);
    CHECK(b.socket.waitClosed() == oi::station::kCloseGoingAway);
    hub.stop();  // 可以重复调用
}

// ---------------------------------------------------------------------------
// 3. 真的服务
// ---------------------------------------------------------------------------

void testEventsOverHttp() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a"), station("side", "missing")});
    writeUsersFile(dir.path / "users.json");
    std::atomic<bool> local{true};
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = (dir.path / "data").u8string();
    options.allowed_origins = {"http://localhost:5173"};
    options.is_local = [&local](const std::string&) { return local.load(); };
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    httplib::Client cli("127.0.0.1", port);
    const std::string zhang = loginToken(cli, "zhang");
    CHECK(!zhang.empty());

    // 不升级的 GET；Origin 不同源时握手前就拒绝，同源和启动参数允许的可以连。
    checkError(cli.Get("/api/v1/events"), 400, "InvalidArgument", "", "GET without upgrade");
    {
        auto ws = connectEvents(port, {{"Origin", "http://evil.example"}});
        const auto r = ws->connect();
        CHECK(!r && r.status() == 403);
    }
    for (const std::string& origin :
         {std::string("http://localhost:5173"), "http://127.0.0.1:" + std::to_string(port)}) {
        auto ws = connectEvents(port, {{"Origin", origin}});
        CHECK(ws->connect());
        ws->close();
    }

    // 别的电脑来的：没带令牌 4401，带了令牌按令牌的人。
    local = false;
    const auto deadline = [] {
        return std::chrono::steady_clock::now() + std::chrono::seconds(10);
    };
    std::string msg;
    {
        auto ws = connectEvents(port);
        CHECK(ws->connect());
        CHECK(ws->send(R"({"type": "hello"})"));
        CHECK(readUntil(*ws, &msg, deadline()) == httplib::ws::Fail);
        CHECK(static_cast<int>(ws->close_status()) == oi::station::kCloseUnauthenticated);
    }
    {
        auto ws = connectEvents(port);
        CHECK(ws->connect());
        CHECK(ws->send(R"({"type": "hello", "token": ")" + zhang + R"("})"));
        CHECK(readUntil(*ws, &msg, deadline()) == httplib::ws::Text);
        const Json j = parseText(msg);
        CHECK(j["type"] == "welcome" && j["user"] == "zhang" && j["role"] == "engineer");
        ws->close();
    }
    local = true;

    // 本机不登录，要预览图；开始运行以后收到运行状态、相机事件、结果、预览图和统计。
    auto ws = connectEvents(port);
    CHECK(ws->connect());
    CHECK(ws->send(
        R"({"type": "hello", "subscribe": {"preview": {"max_side": 16, "max_fps": 30}}})"));
    CHECK(readUntil(*ws, &msg, deadline()) == httplib::ws::Text);
    Json j = parseText(msg);
    CHECK(j["type"] == "welcome" && j["user"].is_null() && j["role"] == "viewer" &&
          j["run"]["state"] == "stopped" && j["run"]["stations"].size() == 2);

    auto res = cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200);
    std::vector<std::string> run_states;
    std::set<std::uint64_t> cycle_seqs;
    bool side_waiting = false;
    bool top_connected = false;
    bool outputs_ok = false;
    bool preview_ok = false;
    bool preview_before_cycle = false;
    bool stats_ok = false;
    const auto until = deadline();
    while (!(side_waiting && top_connected && outputs_ok && preview_ok && stats_ok)) {
        const httplib::ws::ReadResult r = readUntil(*ws, &msg, until);
        if (r == httplib::ws::Fail) break;
        if (r == httplib::ws::Binary) {
            const ImageMessage m = parseImageBytes(msg);
            CHECK(m.ok && m.header["type"] == "preview" && m.header["station"] == "top" &&
                  m.header["width"] == 14 && m.header["height"] == 10);
            if (!m.ok) continue;
            if (cycle_seqs.count(m.header["seq"].get<std::uint64_t>()) == 0) {
                preview_before_cycle = true;
            }
            preview_ok = true;
            continue;
        }
        j = parseText(msg);
        const std::string type = j["type"].is_string() ? j["type"].get<std::string>() : "";
        if (type == "run_state") {
            run_states.push_back(j["state"].get<std::string>());
            CHECK(j["by"] == "zhang" && j["error"].is_null());
        } else if (type == "camera") {
            if (j["station"] == "side" && j["event"] == "waiting" &&
                j["station_state"] == "waiting_camera" &&
                j["message"] == "camera missing is not connected") {
                side_waiting = true;
            }
            if (j["station"] == "top" && j["event"] == "connected" && j["is_reconnect"] == false &&
                j["station_state"] == "running") {
                top_connected = true;
            }
        } else if (type == "cycle") {
            CHECK(j["station"] == "top" && j["outcome"] == "pass");
            cycle_seqs.insert(j["seq"].get<std::uint64_t>());
            const Json& out = j["outputs"]["count.measurements"];
            if (out["type"] == "std::vector<Measurement>" &&
                out["value"][0]["name"] == "bright_pixels") {
                outputs_ok = true;
            }
        } else if (type == "stats") {
            stats_ok = j["stations"].size() == 2 && j["stations"][0]["id"] == "top" &&
                       j["stations"][0]["interval"].is_object() &&
                       j["stations"][0]["total"]["cycles"].is_number_unsigned() &&
                       j["stations"][1]["state"] == "waiting_camera";
        }
    }
    CHECK(side_waiting && top_connected && outputs_ok && preview_ok && stats_ok);
    CHECK(!preview_before_cycle);
    CHECK(run_states.size() >= 2 && run_states[0] == "starting" && run_states[1] == "running");

    // 停止：stopping、stopped。
    res = cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200);
    const auto stop_until = deadline();
    while (run_states.empty() || run_states.back() != "stopped") {
        const httplib::ws::ReadResult r = readUntil(*ws, &msg, stop_until);
        if (r == httplib::ws::Fail) break;
        if (r != httplib::ws::Text) continue;
        j = parseText(msg);
        if (j["type"] == "run_state") run_states.push_back(j["state"].get<std::string>());
    }
    CHECK(run_states.size() == 4 && run_states[2] == "stopping" && run_states[3] == "stopped");

    // 服务退出：1001。
    server.stop();
    while (true) {
        const httplib::ws::ReadResult r = readUntil(*ws, &msg, deadline());
        if (r == httplib::ws::Fail) break;
    }
    CHECK(ws->close_status() == httplib::ws::CloseStatus::GoingAway);
}

void testTooManyConnections() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    std::vector<std::unique_ptr<WsClient>> clients;
    std::string msg;
    for (int i = 0; i < 8; ++i) {
        clients.push_back(connectEvents(port));
        CHECK(clients.back()->connect());
        // 服务在握手以后才数上这个连接（EventHub::serve），收到 welcome 时一定数上了；不等的话，
        // 机器慢时第 9 个会在握手前的检查里漏过去，握手以后才用 1013 断开。
        CHECK(clients.back()->send(R"({"type": "hello"})"));
        CHECK(readUntil(*clients.back(), &msg,
                        std::chrono::steady_clock::now() + std::chrono::seconds(10)) ==
              httplib::ws::Text);
        CHECK(parseText(msg)["type"] == "welcome");
    }
    auto ninth = connectEvents(port);
    const auto r = ninth->connect();
    CHECK(!r && r.status() == 503);
    // 断开一个就又能连。
    clients.back()->close();
    clients.pop_back();
    CHECK(waitUntil([&] {
        auto ws = connectEvents(port);
        if (!ws->connect()) return false;
        ws->close();
        return true;
    }));
    server.stop();
}

}  // namespace

int main() {
    testRegistry();
    testParseSubscription();
    testOutgoingQueue();
    testPreviewBatch();
    testManyPreviews();
    testHello();
    testEvents();
    testTokenRevoked();
    testSlowClient();
    testConnectionLimitAndStop();
    testEventsOverHttp();
    testTooManyConnections();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station events tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
