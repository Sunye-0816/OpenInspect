// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 锁和读工位文件、流程（docs/api/service-api.md 3.4、3.5、3.7）：
// 1. LockManager（假时钟）：锁定、别人来锁、续期不推送、解锁、管理员解开、过期、令牌失效、
//    退出登录。
// 2. 读文件：版本号、键的顺序、不是 JSON 时给原文、太大的文件、哪些工位共用一个流程文件。
// 3. 起服务调接口：角色、409 locked 带着那把锁、续期、共用流程文件的锁、解别人的锁 403、
//    管理员解开写审计日志；WebSocket 的 welcome 带着锁，退出登录、过期、令牌作废时推
//    lock null；工位文件坏了、文件不在的时候。

#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "api_json.h"
#include "config_files.h"
#include "lock_manager.h"
#include "oi/station.h"
#include "oi/status.h"
#include "run_test_support.h"
#include "station_server.h"
#include "time_text.h"
#include "users_file.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::LockInfo;
using oi::station::LockManager;
using oi::station::LockTarget;
using TimePoint = std::chrono::system_clock::time_point;
using Strings = std::vector<std::string>;
using LockResult = LockManager::Result;

constexpr auto kSec = std::chrono::seconds(1);

// 测试自己拨的时钟。服务里的锁、令牌、审计日志都用它。
class FakeClock {
public:
    TimePoint now() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return now_;
    }
    void advance(std::chrono::seconds d) {
        std::lock_guard<std::mutex> lock(mutex_);
        now_ += d;
    }
    std::function<TimePoint()> fn() {
        return [this] { return now(); };
    }

private:
    mutable std::mutex mutex_;
    TimePoint now_{std::chrono::hours(491000)};  // 2026 年
};

struct LockEvent {
    LockTarget target = LockTarget::kFlow;
    std::string path;
    Strings stations;
    bool has_lock = false;
    std::string user;  // has_lock 时
};

// 记下 LockManager 推出来的变化。
class Recorder final : public oi::station::LockListener {
public:
    void onLock(LockTarget target, const std::string& path, const Strings& stations,
                const LockInfo* lock, TimePoint) override {
        std::lock_guard<std::mutex> l(mutex_);
        events_.push_back({target, path, stations, lock != nullptr, lock ? lock->user : ""});
    }
    std::vector<LockEvent> take() {
        std::lock_guard<std::mutex> l(mutex_);
        std::vector<LockEvent> out;
        out.swap(events_);
        return out;
    }

private:
    std::mutex mutex_;
    std::vector<LockEvent> events_;
};

// ---------------------------------------------------------------------------
// 1. LockManager
// ---------------------------------------------------------------------------

void testLockManager() {
    FakeClock clock;
    Recorder events;
    oi::station::LockManagerOptions options;
    options.listener = &events;
    options.clock = clock.fn();
    LockManager locks(options);
    const std::string flow_a = "/line/flows/a.json";
    const std::string flow_b = "/line/flows/b.json";
    const std::string station_file = "/line/station.json";
    const TimePoint t0 = clock.now();

    // 锁定：推一次新锁。
    LockInfo lock;
    LockInfo holder;
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"top", "side"}, "tok-zhang", "zhang",
                        "192.168.1.50", &lock) == LockResult::kOk);
    CHECK(lock.target == LockTarget::kFlow && lock.path == flow_a && lock.user == "zhang" &&
          lock.client == "192.168.1.50" && lock.stations == Strings({"top", "side"}));
    CHECK(lock.acquired_at == t0 && lock.expires_at == t0 + 120 * kSec);
    std::vector<LockEvent> e = events.take();
    CHECK(e.size() == 1 && e[0].has_lock && e[0].target == LockTarget::kFlow &&
          e[0].path == flow_a && e[0].stations == Strings({"top", "side"}) && e[0].user == "zhang");

    // 同一个人在另一台电脑上登录（另一个令牌）也算别人：kLockedByOther，带回那把锁。
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"side"}, "tok-zhang-2", "zhang", "192.168.1.51",
                        &holder) == LockResult::kLockedByOther);
    CHECK(holder.client == "192.168.1.50" && holder.expires_at == t0 + 120 * kSec);

    // 30 秒后续期：锁定时间不变，失效时间往后，工位换成新的，不推送。
    clock.advance(30 * kSec);
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"top"}, "tok-zhang", "zhang", "192.168.1.50",
                        &lock) == LockResult::kOk);
    CHECK(lock.acquired_at == t0 && lock.expires_at == t0 + 150 * kSec &&
          lock.stations == Strings({"top"}));
    CHECK(events.take().empty());

    // 工位文件的锁和流程的锁互不影响。
    CHECK(locks.acquire(LockTarget::kStationFile, station_file, {}, "tok-wang", "wang", "127.0.0.1",
                        &lock) == LockResult::kOk);
    CHECK(events.take().size() == 1);
    CHECK(locks.check(LockTarget::kFlow, flow_a, "tok-zhang", &holder) == LockResult::kOk);
    CHECK(locks.check(LockTarget::kFlow, flow_a, "tok-wang", &holder) ==
              LockResult::kLockedByOther &&
          holder.user == "zhang");
    CHECK(locks.check(LockTarget::kFlow, flow_b, "tok-zhang", &holder) == LockResult::kNotLocked);
    CHECK(locks.check(LockTarget::kStationFile, flow_a, "tok-zhang", &holder) ==
          LockResult::kNotLocked);
    CHECK(locks.check(LockTarget::kStationFile, station_file, "tok-wang", &holder) ==
          LockResult::kOk);
    std::vector<LockInfo> list = locks.list();  // 按锁定的先后
    CHECK(list.size() == 2 && list[0].path == flow_a && list[1].path == station_file);

    // 3.7 的 lock 对象。
    Json j = oi::station::lockToJson(list[0]);
    CHECK(j["target"] == "flow" && j["path"] == flow_a && j["stations"] == Json::array({"top"}) &&
          j["user"] == "zhang" && j["client"] == "192.168.1.50" &&
          j["acquired_at"] == oi::station::formatLocalTime(t0) &&
          j["expires_at"] == oi::station::formatLocalTime(t0 + 150 * kSec));
    j = oi::station::lockToJson(list[1]);
    CHECK(j["target"] == "station_file" && j["stations"].is_array() && j["stations"].empty());

    // 解别人的锁：不解开，带回那把锁。解自己的锁推 null；本来就没锁时 kNotLocked。
    CHECK(locks.release(LockTarget::kFlow, flow_a, "tok-wang", &holder) ==
              LockResult::kLockedByOther &&
          holder.user == "zhang");
    CHECK(locks.list().size() == 2 && events.take().empty());
    CHECK(locks.release(LockTarget::kStationFile, station_file, "tok-wang", &holder) ==
          LockResult::kOk);
    e = events.take();
    CHECK(e.size() == 1 && !e[0].has_lock && e[0].target == LockTarget::kStationFile &&
          e[0].path == station_file && e[0].stations.empty());
    CHECK(locks.release(LockTarget::kStationFile, station_file, "tok-wang", &holder) ==
          LockResult::kNotLocked);

    // 管理员不管是谁的都解开。
    CHECK(locks.breakLock(LockTarget::kFlow, flow_a, &holder) && holder.user == "zhang");
    e = events.take();
    CHECK(e.size() == 1 && !e[0].has_lock && e[0].path == flow_a &&
          e[0].stations == Strings({"top"}));
    CHECK(!locks.breakLock(LockTarget::kFlow, flow_a, &holder));
    CHECK(locks.list().empty() && events.take().empty());

    // 120 秒没续期：sweep() 之前就当作没有了，解锁也是 kNotLocked（留给 sweep() 推送）；别人来锁
    // 直接换成新锁，只推一次新锁。
    const TimePoint t1 = clock.now();
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"top"}, "tok-zhang", "zhang", "c1", &lock) ==
          LockResult::kOk);
    events.take();
    clock.advance(119 * kSec);
    CHECK(locks.list().size() == 1);
    clock.advance(kSec);
    CHECK(locks.list().empty());
    CHECK(locks.check(LockTarget::kFlow, flow_a, "tok-zhang", &holder) == LockResult::kNotLocked);
    CHECK(locks.release(LockTarget::kFlow, flow_a, "tok-zhang", &holder) == LockResult::kNotLocked);
    CHECK(!locks.breakLock(LockTarget::kFlow, flow_a, &holder));
    CHECK(events.take().empty());
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"top"}, "tok-wang", "wang", "c2", &lock) ==
          LockResult::kOk);
    CHECK(lock.user == "wang" && lock.acquired_at == t1 + 120 * kSec);
    e = events.take();
    CHECK(e.size() == 1 && e[0].has_lock && e[0].user == "wang");

    // sweep()：过期的去掉，推 null。
    clock.advance(119 * kSec);
    locks.sweep(nullptr);
    CHECK(locks.list().size() == 1 && events.take().empty());
    clock.advance(kSec);
    locks.sweep(nullptr);
    e = events.take();
    CHECK(e.size() == 1 && !e[0].has_lock && e[0].path == flow_a);
    CHECK(locks.list().empty());

    // sweep()：令牌失效（过期、作废）的锁也去掉。
    CHECK(locks.acquire(LockTarget::kFlow, flow_a, {"top"}, "tok-zhang", "zhang", "c1", &lock) ==
          LockResult::kOk);
    CHECK(locks.acquire(LockTarget::kFlow, flow_b, {"back"}, "tok-wang", "wang", "c2", &lock) ==
          LockResult::kOk);
    events.take();
    Strings asked;
    locks.sweep([&asked](const std::string& token) {
        asked.push_back(token);
        return token != "tok-wang";
    });
    CHECK(asked == Strings({"tok-zhang", "tok-wang"}));
    e = events.take();
    CHECK(e.size() == 1 && !e[0].has_lock && e[0].path == flow_b);
    list = locks.list();
    CHECK(list.size() == 1 && list[0].path == flow_a);

    // 退出登录：这个令牌的锁都解开，各推一次 null。
    CHECK(locks.acquire(LockTarget::kStationFile, station_file, {}, "tok-zhang", "zhang", "c1",
                        &lock) == LockResult::kOk);
    CHECK(locks.acquire(LockTarget::kFlow, flow_b, {"back"}, "tok-wang", "wang", "c2", &lock) ==
          LockResult::kOk);
    events.take();
    locks.releaseToken("tok-zhang");
    e = events.take();
    CHECK(e.size() == 2 && !e[0].has_lock && e[0].target == LockTarget::kFlow && !e[1].has_lock &&
          e[1].target == LockTarget::kStationFile);
    list = locks.list();
    CHECK(list.size() == 1 && list[0].user == "wang");
    locks.releaseToken("tok-zhang");
    CHECK(events.take().empty());
}

// ---------------------------------------------------------------------------
// 2. 读文件
// ---------------------------------------------------------------------------

void testConfigFiles() {
    TempDir dir;
    const fs::path sub = dir.path / fs::u8path("配置");
    fs::create_directories(sub / "flows");

    // 版本号：16 个小写十六进制字符；内容一样就一样，变了就变。
    const std::string r = oi::station::contentRevision("{}");
    CHECK(r.size() == 16 && r.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(oi::station::contentRevision("{}") == r);
    CHECK(oi::station::contentRevision("{} ") != r);
    CHECK(oi::station::contentRevision("").size() == 16);

    oi::station::ConfigText file;
    CHECK(oi::station::readConfigText((sub / "none.json").u8string(), &file).code() ==
          StatusCode::kNotFound);
    CHECK(oi::station::readConfigText(sub.u8string(), &file).code() == StatusCode::kNotFound);

    // 键的顺序和文件里一样；路径是绝对路径，分隔符是 /。
    const std::string text = "{\"z\": 1, \"a\": [true, null], \"名字\": \"一号线\"}\n";
    writeFile(sub / "a.json", text);
    CHECK(oi::station::readConfigText((sub / "a.json").u8string(), &file).ok());
    CHECK(file.bytes == text && file.revision == oi::station::contentRevision(text));
    CHECK(file.path == oi::station::displayPath((sub / "a.json").u8string()));
    CHECK(file.path.find('\\') == std::string::npos && fs::u8path(file.path).is_absolute());
    Json j = oi::station::configFileJson(file);
    Strings keys;
    for (auto it = j.begin(); it != j.end(); ++it) keys.push_back(it.key());
    CHECK(keys == Strings({"path", "revision", "content", "text"}));
    CHECK(j["content"].dump() == "{\"z\":1,\"a\":[true,null],\"名字\":\"一号线\"}");
    CHECK(j["text"].is_null() && j["path"] == file.path && j["revision"] == file.revision);

    // 不是合法的 JSON：content 为 null，text 是原文。
    writeFile(sub / "bad.json", "{ \"stations\": [");
    CHECK(oi::station::readConfigText((sub / "bad.json").u8string(), &file).ok());
    j = oi::station::configFileJson(file);
    CHECK(j["content"].is_null() && j["text"] == "{ \"stations\": [");

    // 最大 8 MiB。
    writeFile(sub / "big.json", std::string(oi::station::kMaxConfigFileBytes, ' '));
    CHECK(oi::station::readConfigText((sub / "big.json").u8string(), &file).ok());
    writeFile(sub / "big.json", std::string(oi::station::kMaxConfigFileBytes + 1, ' '));
    CHECK(oi::station::readConfigText((sub / "big.json").u8string(), &file).code() ==
          StatusCode::kInvalidArgument);

    // 去掉 . 和 .. 以后一样的路径是同一个文件。
    CHECK(oi::station::displayPath((sub / "a.json").u8string()) ==
          oi::station::displayPath((sub / "." / ".." / fs::u8path("配置") / "a.json").u8string()));

    // 工位用哪个流程文件、和谁共用：按解析后的路径比较。
    writeFile(sub / "flows" / "a.json", "{}");
    writeFile(sub / "flows" / "b.json", "{}");
    Json top = station("top", "cam_a");
    top["flow"] = "flows/a.json";
    Json side = station("side", "cam_b");
    side["flow"] = "./flows/../flows/a.json";
    Json back = station("back", "cam_c");
    back["flow"] = "flows/b.json";
    Json content;
    content["format"] = "openinspect.station";
    content["version"] = 1;
    content["name"] = "共用流程";
    content["stations"] = Json::array({top, side, back});
    oi::StationFile parsed;
    CHECK(oi::parseStationFile(content.dump(2), sub.u8string(), &parsed).ok());
    oi::station::FlowRef ref;
    CHECK(oi::station::findStationFlow(parsed, "side", &ref));
    CHECK(ref.path == oi::station::displayPath((sub / "flows" / "a.json").u8string()) &&
          ref.stations == Strings({"top", "side"}));
    CHECK(oi::station::findStationFlow(parsed, "back", &ref) && ref.stations == Strings({"back"}));
    CHECK(!oi::station::findStationFlow(parsed, "nope", &ref));
}

// ---------------------------------------------------------------------------
// 3. 起服务调接口
// ---------------------------------------------------------------------------

std::string fileText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// 读到下一条 lock 消息，跳过别的消息；10 秒内没有时返回 null。
Json nextLockMessage(WsClient& ws) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string msg;
    while (true) {
        const httplib::ws::ReadResult r = readUntil(ws, &msg, deadline);
        if (r == httplib::ws::Fail) return Json();
        if (r != httplib::ws::Text) continue;
        Json j = parseText(msg);
        if (j["type"] == "lock") return j;
    }
}

httplib::Result postLock(httplib::Client& cli, const std::string& path, const std::string& token) {
    return cli.Post(path, bearer(token), "", "application/json");
}

void testOverHttp() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    // top、side 共用示例流程；back 用工位文件旁边的一份拷贝（相对路径）。
    fs::copy_file(fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json", dir.path / "other.json");
    Json back = station("back", "cam_c");
    back["flow"] = "other.json";
    writeStationFile(station_path, {station("top", "cam_a"), station("side", "cam_b"), back});
    const fs::path users_path = dir.path / "users.json";
    writeUsersFile(users_path);

    FakeClock clock;
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = users_path.u8string();
    options.data_dir = (dir.path / "data").u8string();
    options.clock = clock.fn();
    options.lock_sweep_interval = std::chrono::milliseconds(20);
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    httplib::Client cli("127.0.0.1", port);
    const std::string zhang = loginToken(cli, "zhang");
    // 同一个人又登录一次，算另一个人。wang 是 viewer，li 是 admin。
    const std::string zhang2 = loginToken(cli, "zhang");
    const std::string wang = loginToken(cli, "wang");
    const std::string li = loginToken(cli, "li");
    CHECK(!zhang.empty() && !zhang2.empty() && !wang.empty() && !li.empty());

    const std::string station_file = oi::station::displayPath(station_path.u8string());
    const std::string shared_flow =
        oi::station::displayPath(OI_CLI_TEST_DATA_DIR "/count_bright.json");
    const std::string back_flow = oi::station::displayPath((dir.path / "other.json").u8string());
    const std::string kStationLock = "/api/v1/station-file/lock";
    const auto flowLock = [](const std::string& id) {
        return "/api/v1/stations/" + id + "/flow/lock";
    };

    // 读工位文件（本机不登录按 viewer）：内容的键顺序和文件里一样，ETag 是版本号。
    auto res = cli.Get("/api/v1/station-file");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j["path"] == station_file &&
          j["revision"] == oi::station::contentRevision(fileText(station_path)));
    CHECK(res && res->get_header_value("ETag") == "\"" + j["revision"].get<std::string>() + "\"");
    Strings keys;
    for (auto it = j["content"].begin(); it != j["content"].end(); ++it) keys.push_back(it.key());
    CHECK(keys == Strings({"format", "version", "name", "stations"}));
    CHECK(j["text"].is_null() && j["problem"].is_null() && j["content"]["stations"].size() == 3);

    // 读流程：路径按工位文件解析；shared_with 是共用这个文件的别的工位。
    res = cli.Get("/api/v1/stations/side/flow", bearer(wang));
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j["station"] == "side" && j["path"] == shared_flow &&
          j["shared_with"] == Json::array({"top"}) &&
          j["content"]["format"] == "openinspect.flow" && j["text"].is_null() &&
          !j.contains("problem"));
    CHECK(res && res->get_header_value("ETag") == "\"" + j["revision"].get<std::string>() + "\"");
    res = cli.Get("/api/v1/stations/back/flow");
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["path"] == back_flow && j["shared_with"].is_array() &&
          j["shared_with"].empty());
    checkError(cli.Get("/api/v1/stations/nope/flow"), 404, "NotFound", "station_not_found",
               "flow of an unknown station");
    checkError(postLock(cli, flowLock("nope"), zhang), 404, "NotFound", "station_not_found",
               "lock the flow of an unknown station");

    // 锁要 engineer。
    checkError(cli.Post(kStationLock, "", "application/json"), 403, "PermissionDenied", "",
               "local viewer locks");
    checkError(postLock(cli, kStationLock, wang), 403, "PermissionDenied", "", "viewer locks");
    checkError(cli.Delete(kStationLock, bearer(wang)), 403, "PermissionDenied", "",
               "viewer unlocks");

    // 锁定工位文件；同一个人的另一次登录来锁是 409 locked，带着那把锁。
    const TimePoint t0 = clock.now();
    res = postLock(cli, kStationLock, zhang);
    CHECK(res && res->status == 200);
    const Json station_lock = parseBody(res)["lock"];
    CHECK(station_lock["target"] == "station_file" && station_lock["path"] == station_file &&
          station_lock["stations"] == Json::array() && station_lock["user"] == "zhang" &&
          station_lock["client"] == "127.0.0.1" &&
          station_lock["acquired_at"] == oi::station::formatLocalTime(t0) &&
          station_lock["expires_at"] == oi::station::formatLocalTime(t0 + 120 * kSec));
    res = postLock(cli, kStationLock, zhang2);
    checkError(res, 409, "FailedPrecondition", "locked", "second login locks the station file");
    CHECK(parseBody(res)["lock"] == station_lock);

    // 30 秒后续期：锁定时间不变。
    clock.advance(30 * kSec);
    res = postLock(cli, kStationLock, zhang);
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["lock"]["acquired_at"] == station_lock["acquired_at"] &&
          j["lock"]["expires_at"] == oi::station::formatLocalTime(t0 + 150 * kSec));

    // 锁的是文件：锁住 top 的流程，共用它的 side 别人就锁不了；自己从 side 锁就是续期。
    res = postLock(cli, flowLock("top"), zhang);
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["lock"]["target"] == "flow" &&
          j["lock"]["path"] == shared_flow &&
          j["lock"]["stations"] == Json::array({"top", "side"}));
    res = postLock(cli, flowLock("side"), zhang2);
    checkError(res, 409, "FailedPrecondition", "locked", "lock a shared flow file");
    CHECK(parseBody(res)["lock"]["path"] == shared_flow);
    res = postLock(cli, flowLock("side"), zhang);
    CHECK(res && res->status == 200);
    res = postLock(cli, flowLock("back"), zhang2);
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["lock"]["path"] == back_flow &&
          j["lock"]["stations"] == Json::array({"back"}));

    // 现在的锁，viewer 也能看，按锁定的先后。
    res = cli.Get("/api/v1/locks", bearer(wang));
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["locks"].size() == 3);
    if (j["locks"].size() == 3) {
        CHECK(j["locks"][0]["target"] == "station_file" && j["locks"][1]["path"] == shared_flow &&
              j["locks"][2]["path"] == back_flow);
    }

    // 解别人的锁：engineer 403 locked（带着那把锁，锁还在），管理员可以解开（写审计日志）；本来
    // 就没锁 204。
    res = cli.Delete(flowLock("back"), bearer(zhang));
    checkError(res, 403, "PermissionDenied", "locked", "unlock someone else's lock");
    CHECK(parseBody(res)["lock"]["path"] == back_flow);
    CHECK(parseBody(cli.Get("/api/v1/locks"))["locks"].size() == 3);
    res = cli.Delete(flowLock("back"), bearer(li));
    CHECK(res && res->status == 204);
    res = cli.Delete(flowLock("back"), bearer(zhang));
    CHECK(res && res->status == 204);
    res = cli.Delete(kStationLock, bearer(zhang));
    CHECK(res && res->status == 204);
    j = parseBody(cli.Get("/api/v1/locks"));
    CHECK(j["locks"].size() == 1 && j["locks"][0]["path"] == shared_flow);
    int breaks = 0;
    for (const Json& entry : readAuditFile(dir.path / "data" / "audit.jsonl")) {
        if (entry["action"] != "lock.break") continue;
        ++breaks;
        CHECK(entry["user"] == "li" && entry["role"] == "admin" && entry["target"] == back_flow &&
              entry["result"] == "ok" && entry["detail"]["target"] == "flow" &&
              entry["detail"]["stations"] == Json::array({"back"}) &&
              entry["detail"]["lock_user"] == "zhang" &&
              entry["detail"]["lock_client"] == "127.0.0.1");
    }
    CHECK(breaks == 1);

    // WebSocket：welcome 带着现在的锁。
    auto ws = connectEvents(port);
    CHECK(ws->connect());
    CHECK(ws->send(R"({"type": "hello"})"));
    std::string msg;
    CHECK(readUntil(*ws, &msg, std::chrono::steady_clock::now() + std::chrono::seconds(10)) ==
          httplib::ws::Text);
    j = parseText(msg);
    CHECK(j["type"] == "welcome" && j["locks"].size() == 1 &&
          j["locks"][0]["path"] == shared_flow && j["locks"][0]["user"] == "zhang");

    // 退出登录：它的锁解开，推 lock null（不用订阅）。
    res = cli.Post("/api/v1/auth/logout", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 204);
    j = nextLockMessage(*ws);
    CHECK(j["target"] == "flow" && j["path"] == shared_flow &&
          j["stations"] == Json::array({"top", "side"}) && j.contains("lock") &&
          j["lock"].is_null() && j["time"] == oi::station::formatLocalTime(clock.now()));

    // 锁定推 lock 对象；续期不推，所以 121 秒后收到的下一条就是过期解开的 null。
    res = postLock(cli, flowLock("back"), zhang2);
    CHECK(res && res->status == 200);
    j = nextLockMessage(*ws);
    CHECK(j["target"] == "flow" && j["path"] == back_flow && j["lock"]["user"] == "zhang" &&
          j["lock"]["stations"] == Json::array({"back"}));
    res = postLock(cli, flowLock("back"), zhang2);
    CHECK(res && res->status == 200);
    clock.advance(121 * kSec);
    j = nextLockMessage(*ws);
    CHECK(j["path"] == back_flow && j.contains("lock") && j["lock"].is_null());

    // 令牌作废（账号被删掉）：服务每隔一会儿查一次，它的锁解开。
    res = postLock(cli, kStationLock, zhang2);
    CHECK(res && res->status == 200);
    j = nextLockMessage(*ws);
    CHECK(j["target"] == "station_file" && j["lock"]["user"] == "zhang");
    oi::station::UsersFile users;
    CHECK(oi::station::loadUsersFile(users_path.u8string(), &users).ok());
    users.users.erase(
        std::remove_if(users.users.begin(), users.users.end(),
                       [](const oi::station::UserAccount& u) { return u.name == "zhang"; }),
        users.users.end());
    CHECK(oi::station::saveUsersFile(users_path.u8string(), users).ok());  // 大小变了，一定看得出
    clock.advance(2 * kSec);  // 账号文件最多每秒查一次
    j = nextLockMessage(*ws);
    CHECK(j["target"] == "station_file" && j["path"] == station_file && j.contains("lock") &&
          j["lock"].is_null());
    j = parseBody(cli.Get("/api/v1/locks"));
    CHECK(j["locks"].is_array() && j["locks"].empty());

    // 工位文件不是 JSON：给原文和 problem；工位文件的锁不用读它，坏了也能锁（好去改它）；流程的
    // 接口不知道工位用哪个流程，409 station_file_invalid。
    writeFile(station_path, "{ \"stations\": [");
    res = cli.Get("/api/v1/station-file");
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["content"].is_null() && j["text"] == "{ \"stations\": [" &&
          j["problem"]["code"] == "InvalidArgument" && j["problem"]["message"].is_string());
    CHECK(res && res->get_header_value("ETag") ==
                     "\"" + oi::station::contentRevision("{ \"stations\": [") + "\"");
    checkError(cli.Get("/api/v1/stations/top/flow"), 409, "FailedPrecondition",
               "station_file_invalid", "flow with a broken station file");
    checkError(postLock(cli, flowLock("top"), li), 409, "FailedPrecondition",
               "station_file_invalid", "lock a flow with a broken station file");
    checkError(cli.Delete(flowLock("top"), bearer(li)), 409, "FailedPrecondition",
               "station_file_invalid", "unlock a flow with a broken station file");
    res = postLock(cli, kStationLock, li);
    CHECK(res && res->status == 200);
    res = cli.Delete(kStationLock, bearer(li));
    CHECK(res && res->status == 204);

    // 是 JSON 但检查不通过：content 照样给，problem 写着原因。
    Json bad;
    bad["format"] = "openinspect.station";
    bad["version"] = 1;
    bad["extra"] = true;
    bad["stations"] = Json::array({station("top", "cam_a")});
    writeFile(station_path, bad.dump(2));
    j = parseBody(cli.Get("/api/v1/station-file"));
    CHECK(j["content"]["extra"] == true && j["text"].is_null() &&
          j["problem"]["code"] == "InvalidArgument");

    // 流程文件不在：404 file_not_found。锁的只是路径，照样能锁。
    Json lost = station("lost", "cam_d");
    lost["flow"] = "missing.json";
    writeStationFile(station_path, {station("top", "cam_a"), lost});
    checkError(cli.Get("/api/v1/stations/lost/flow"), 404, "NotFound", "file_not_found",
               "missing flow file");
    res = postLock(cli, flowLock("lost"), li);
    CHECK(res && res->status == 200 &&
          parseBody(res)["lock"]["path"] ==
              oi::station::displayPath((dir.path / "missing.json").u8string()));
    res = cli.Delete(flowLock("lost"), bearer(li));
    CHECK(res && res->status == 204);
    j = parseBody(cli.Get("/api/v1/stations/top/flow"));
    CHECK(j["path"] == shared_flow && j["shared_with"].empty());

    // 工位文件不在：404 file_not_found。
    fs::remove(station_path);
    checkError(cli.Get("/api/v1/station-file"), 404, "NotFound", "file_not_found",
               "missing station file");
    checkError(cli.Get("/api/v1/stations/top/flow"), 404, "NotFound", "file_not_found",
               "flow with a missing station file");

    server.stop();
}

}  // namespace

int main() {
    testRegistry();
    testLockManager();
    testConfigFiles();
    testOverHttp();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station lock tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
