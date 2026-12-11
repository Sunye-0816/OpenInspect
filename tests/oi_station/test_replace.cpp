// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 替换工位文件和流程（docs/api/service-api.md 3.4、3.5 的 PUT）：起服务（假时钟）调接口。
// 1. 按顺序检查：角色、运行中、锁、If-Match、正文、parseStationFile（行号按写出来的文件算）、
//    Flow::fromJson、流程的输入和相机对不上。每次都写审计日志。
// 2. 成功时：写出来的原文、新的版本号和 ETag、备份的文件名和内容（同一毫秒里第二份加
// _2）、审计日志、
//    WebSocket 的 config_changed；共用的流程文件按路径锁、shared_with。
// 3. 文件不在、工位不在、服务没有数据目录。
// 4. 新建流程文件（If-None-Match: *）：GET 不在时的 path、shared_with，已经在了 412，目录一起建，
//    不备份，审计 flow.create；加载出错时 error 带节点 ID。

#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "api_json.h"
#include "config_files.h"
#include "run_test_support.h"
#include "station_server.h"
#include "time_text.h"

namespace {

using namespace station_test;
using Strings = std::vector<std::string>;

// PUT 的正文 {"content": ...}。
std::string contentBody(const Json& content) {
    Json body;
    body["content"] = content;
    body["note"] = "外层不认识的字段不管";
    return body.dump();
}

httplib::Headers withRevision(const std::string& token, const std::string& revision) {
    httplib::Headers h = bearer(token);
    h.emplace("If-Match", "\"" + revision + "\"");
    return h;
}

int statusOf(const httplib::Result& res) { return res ? res->status : -1; }

std::string revisionOf(httplib::Client& cli, const std::string& path) {
    const Json j = parseBody(cli.Get(path));
    return j.is_object() && j["revision"].is_string() ? j["revision"].get<std::string>() : "";
}

// 审计日志里 action 的最后一条。
Json lastAudit(const fs::path& data_dir, const std::string& action) {
    Json last;
    for (const Json& entry : readAuditFile(data_dir / "audit.jsonl")) {
        if (entry.is_object() && entry["action"] == action) last = entry;
    }
    return last;
}

// 目录里还剩下的临时文件（.tmp-）。
int tempFiles(const fs::path& dir) {
    int n = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (entry.path().filename().u8string().find(".tmp-") != std::string::npos) ++n;
    }
    return n;
}

Json stationContent(const std::string& name, const std::vector<Json>& stations) {
    Json j;
    j["format"] = "openinspect.station";
    j["version"] = 1;
    j["name"] = name;
    j["stations"] = stations;
    return j;
}

Json flowStation(const std::string& id, const std::string& camera, const std::string& flow) {
    Json s = station(id, camera);
    s["flow"] = flow;
    return s;
}

void testReplace() {
    TempDir dir;
    // top、side 共用 flows/shared.json，back 用 flows/back.json（都是示例流程的拷贝，相对路径）。
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    fs::copy_file(sample, dir.path / "flows" / "shared.json");
    fs::copy_file(sample, dir.path / "flows" / "back.json");
    const std::vector<Json> stations = {flowStation("top", "cam_a", "flows/shared.json"),
                                        flowStation("side", "cam_b", "flows/shared.json"),
                                        flowStation("back", "cam_c", "flows/back.json")};
    const fs::path station_path = dir.path / "station.json";
    writeFile(station_path, stationContent("替换测试", stations).dump(2));
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    FakeClock clock;
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    options.clock = clock.fn();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    httplib::Client cli("127.0.0.1", port);
    // zhang2 是同一个人的另一次登录，算另一个人。wang 是 viewer，li 是 admin。
    const std::string zhang = loginToken(cli, "zhang");
    const std::string zhang2 = loginToken(cli, "zhang");
    const std::string wang = loginToken(cli, "wang");
    const std::string li = loginToken(cli, "li");
    CHECK(!zhang.empty() && !zhang2.empty() && !wang.empty() && !li.empty());

    auto ws = connectEvents(port);
    CHECK(ws->connect());
    CHECK(ws->send(R"({"type": "hello"})"));
    CHECK(nextMessageOfType(*ws, "welcome").is_object());

    const std::string kStationFile = "/api/v1/station-file";
    const std::string kStationLock = "/api/v1/station-file/lock";
    const std::string old_text = fileText(station_path);
    const std::string old_revision = oi::station::contentRevision(old_text);
    CHECK(revisionOf(cli, kStationFile) == old_revision);
    Json renamed = stationContent("一号线", stations);

    // 1. 按顺序检查。viewer 不能改（不写审计日志：没到替换这一步）。
    checkError(cli.Put(kStationFile, withRevision(wang, old_revision), contentBody(renamed),
                       "application/json"),
               403, "PermissionDenied", "", "viewer replaces");
    // 先查锁再查 If-Match：没锁定也没带 If-Match 时是 lock_required。
    checkError(cli.Put(kStationFile, bearer(zhang), contentBody(renamed), "application/json"), 409,
               "FailedPrecondition", "lock_required", "no lock and no If-Match");
    // 没锁定：409 lock_required，写审计日志。
    checkError(cli.Put(kStationFile, withRevision(zhang, old_revision), contentBody(renamed),
                       "application/json"),
               409, "FailedPrecondition", "lock_required", "replace without the lock");
    Json audit = lastAudit(data_dir, "station_file.replace");
    CHECK(audit["user"] == "zhang" && audit["result"] == "FailedPrecondition" &&
          audit["target"] == options.station_file && audit["detail"]["reason"] == "lock_required");
    // 锁在别人手里：409 locked，带着那把锁。
    CHECK(statusOf(cli.Post(kStationLock, bearer(zhang2), "", "application/json")) == 200);
    auto res = cli.Put(kStationFile, withRevision(zhang, old_revision), contentBody(renamed),
                       "application/json");
    checkError(res, 409, "FailedPrecondition", "locked", "replace while someone else locks");
    CHECK(parseBody(res)["lock"]["user"] == "zhang");
    CHECK(lastAudit(data_dir, "station_file.replace")["detail"]["lock_user"] == "zhang");
    CHECK(statusOf(cli.Delete(kStationLock, bearer(zhang2))) == 204);
    CHECK(statusOf(cli.Post(kStationLock, bearer(zhang), "", "application/json")) == 200);
    // 没带 If-Match：428；版本不对：412。
    checkError(cli.Put(kStationFile, bearer(zhang), contentBody(renamed), "application/json"), 428,
               "FailedPrecondition", "revision_required", "replace without If-Match");
    checkError(cli.Put(kStationFile, withRevision(zhang, "0000000000000000"), contentBody(renamed),
                       "application/json"),
               412, "FailedPrecondition", "revision_mismatch", "replace with an old revision");
    // 正文不是 {"content": {...}}。
    checkError(cli.Put(kStationFile, withRevision(zhang, old_revision), R"({"content": [1]})",
                       "application/json"),
               400, "InvalidArgument", "", "content is not an object");
    // parseStationFile 不通过：行号列号按写出来的文件算（"extra" 在第 4 行）。
    Json extra;
    extra["format"] = "openinspect.station";
    extra["version"] = 1;
    extra["extra"] = true;
    extra["stations"] = stations;
    res = cli.Put(kStationFile, withRevision(zhang, old_revision), contentBody(extra),
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "unknown key in the station file");
    const std::string extra_message = parseBody(res)["error"]["message"].get<std::string>();
    CHECK(extra_message.find("line 4, column 12") != std::string::npos &&
          extra_message.find("extra") != std::string::npos);
    CHECK(fileText(station_path) == old_text);  // 检查不通过的都没写
    CHECK(!fs::exists(data_dir / "backups"));

    // 2. 成功：原文是两个空格缩进、键的顺序和请求里一样、末尾一个换行；旧文件备份进数据目录。
    res = cli.Put(kStationFile, withRevision(zhang, old_revision), contentBody(renamed),
                  "application/json");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    const std::string new_text = renamed.dump(2) + "\n";
    const std::string new_revision = oi::station::contentRevision(new_text);
    const std::string stamp = oi::station::formatFileStamp(clock.now()) + "_000";
    CHECK(fileText(station_path) == new_text);
    CHECK(j["revision"] == new_revision && j["backup"] == "backups/" + stamp + "_station.json");
    CHECK(res && res->get_header_value("ETag") == "\"" + new_revision + "\"");
    CHECK(fileText(data_dir / "backups" / (stamp + "_station.json")) == old_text);
    CHECK(revisionOf(cli, kStationFile) == new_revision);
    CHECK(tempFiles(dir.path) == 0);
    audit = lastAudit(data_dir, "station_file.replace");
    CHECK(audit["user"] == "zhang" && audit["role"] == "engineer" && audit["result"] == "ok" &&
          audit["detail"]["old_revision"] == old_revision &&
          audit["detail"]["new_revision"] == new_revision &&
          audit["detail"]["backup"] == j["backup"]);
    j = nextMessageOfType(*ws, "config_changed");
    CHECK(j["what"] == "station_file" && j["stations"] == Json::array() &&
          j["revision"] == new_revision && j["by"] == "zhang" &&
          j["time"] == oi::station::formatLocalTime(clock.now()));

    // 同一毫秒里再替换一次：备份名加 _2。
    renamed["name"] = "一号线（改）";
    res = cli.Put(kStationFile, withRevision(zhang, new_revision), contentBody(renamed),
                  "application/json");
    CHECK(res && res->status == 200 &&
          parseBody(res)["backup"] == "backups/" + stamp + "_station_2.json");
    CHECK(fileText(data_dir / "backups" / (stamp + "_station_2.json")) == new_text);
    CHECK(nextMessageOfType(*ws, "config_changed")["what"] == "station_file");
    const std::string station_revision = revisionOf(cli, kStationFile);

    // 运行中（新的工位文件在开始运行时生效）不能替换：409 running。
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    checkError(cli.Put(kStationFile, withRevision(zhang, station_revision), contentBody(renamed),
                       "application/json"),
               409, "FailedPrecondition", "running", "replace while running");
    // 运行中先于锁检查：没锁的人也是 running。
    checkError(cli.Put(kStationFile, withRevision(zhang2, station_revision), contentBody(renamed),
                       "application/json"),
               409, "FailedPrecondition", "running", "replace while running without the lock");
    CHECK(lastAudit(data_dir, "station_file.replace")["detail"]["reason"] == "running");
    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);

    // 流程：锁的是文件，锁住 top 的流程，从 side 替换也算持有锁；shared_with 是共用的别的工位。
    const std::string kSideFlow = "/api/v1/stations/side/flow";
    const fs::path shared_path = dir.path / "flows" / "shared.json";
    const std::string flow_text = fileText(shared_path);
    const std::string flow_revision = oi::station::contentRevision(flow_text);
    CHECK(revisionOf(cli, kSideFlow) == flow_revision);
    Json flow = Json::parse(flow_text);
    checkError(cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(flow),
                       "application/json"),
               409, "FailedPrecondition", "lock_required", "replace a flow without the lock");
    CHECK(statusOf(cli.Post("/api/v1/stations/top/flow/lock", bearer(zhang), "",
                            "application/json")) == 200);
    // Flow::fromJson 不通过：返回它的错误码，信息带节点 ID。
    Json bad_input = flow;
    bad_input["nodes"][0]["inputs"]["image"] = "input.nope";
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(bad_input),
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "node reads an unknown input");
    CHECK(parseBody(res)["error"]["message"].get<std::string>().find("count") != std::string::npos);
    CHECK(parseBody(res)["error"]["node"] == "count");
    Json bad_op = flow;
    bad_op["nodes"][0]["op"] = "example.no_such_op";
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(bad_op),
                  "application/json");
    checkError(res, 404, "NotFound", "", "unknown operator");
    CHECK(parseBody(res)["error"]["message"].get<std::string>().find("example.no_such_op") !=
          std::string::npos);
    CHECK(parseBody(res)["error"]["node"] == "count");
    // 参数不对：init() 之前由 Flow::fromJson 查出来，也带节点 ID。
    Json bad_param = flow;
    bad_param["nodes"][0]["params"]["threshold"] = 300;
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(bad_param),
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "parameter out of range");
    CHECK(parseBody(res)["error"]["node"] == "count");
    // 不是哪个节点的错：没有 node。
    Json no_nodes = flow;
    no_nodes["nodes"] = Json::array();
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(no_nodes),
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "flow without nodes");
    CHECK(!parseBody(res)["error"].contains("node"));
    // 流程的输入和工位的相机对不上：400 inputs_mismatch。
    Json renamed_input = flow;
    renamed_input["inputs"][0]["name"] = "frame";
    renamed_input["nodes"][0]["inputs"]["image"] = "input.frame";
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(renamed_input),
                  "application/json");
    checkError(res, 400, "InvalidArgument", "inputs_mismatch", "flow input renamed");
    CHECK(!parseBody(res)["error"].contains("node"));
    audit = lastAudit(data_dir, "flow.replace");
    CHECK(audit["target"] == "side" && audit["result"] == "InvalidArgument" &&
          audit["detail"]["reason"] == "inputs_mismatch" &&
          audit["detail"]["shared_with"] == Json::array({"top"}));
    CHECK(fileText(shared_path) == flow_text);

    // 成功：两个工位一起改掉，推一次 config_changed。
    flow["nodes"][0]["params"]["threshold"] = 120;
    res = cli.Put(kSideFlow, withRevision(zhang, flow_revision), contentBody(flow),
                  "application/json");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    const std::string new_flow_text = flow.dump(2) + "\n";
    const std::string new_flow_revision = oi::station::contentRevision(new_flow_text);
    CHECK(fileText(shared_path) == new_flow_text);
    CHECK(j["revision"] == new_flow_revision &&
          j["backup"] == "backups/" + stamp + "_flow_side.json" &&
          j["shared_with"] == Json::array({"top"}));
    CHECK(res && res->get_header_value("ETag") == "\"" + new_flow_revision + "\"");
    CHECK(fileText(data_dir / "backups" / (stamp + "_flow_side.json")) == flow_text);
    CHECK(revisionOf(cli, "/api/v1/stations/top/flow") == new_flow_revision);
    audit = lastAudit(data_dir, "flow.replace");
    CHECK(audit["result"] == "ok" && audit["target"] == "side" &&
          audit["detail"]["path"] == oi::station::displayPath(shared_path.u8string()) &&
          audit["detail"]["old_revision"] == flow_revision &&
          audit["detail"]["new_revision"] == new_flow_revision &&
          audit["detail"]["backup"] == j["backup"]);
    j = nextMessageOfType(*ws, "config_changed");
    CHECK(j["what"] == "flow" && j["stations"] == Json::array({"top", "side"}) &&
          j["revision"] == new_flow_revision && j["by"] == "zhang");
    CHECK(tempFiles(dir.path) == 0);
    // 改过的流程照样能运行。
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);

    // 3. 工位不在：404 station_not_found；流程文件不在：404 file_not_found（都写审计日志）。
    checkError(cli.Put("/api/v1/stations/nope/flow", withRevision(li, "x"), contentBody(flow),
                       "application/json"),
               404, "NotFound", "station_not_found", "replace the flow of an unknown station");
    CHECK(lastAudit(data_dir, "flow.replace")["target"] == "nope");
    std::vector<Json> with_lost = stations;
    with_lost.push_back(flowStation("lost", "cam_d", "flows/missing.json"));
    res = cli.Put(kStationFile, withRevision(zhang, station_revision),
                  contentBody(stationContent("一号线", with_lost)), "application/json");
    CHECK(res && res->status == 200);
    CHECK(statusOf(cli.Post("/api/v1/stations/lost/flow/lock", bearer(li), "",
                            "application/json")) == 200);
    checkError(cli.Put("/api/v1/stations/lost/flow", withRevision(li, "x"), contentBody(flow),
                       "application/json"),
               404, "NotFound", "file_not_found", "replace a missing flow file");

    server.stop();
}

httplib::Headers createHeaders(const std::string& token, const std::string& value = "*") {
    httplib::Headers h = bearer(token);
    h.emplace("If-None-Match", value);
    return h;
}

void testCreateFlow() {
    TempDir dir;
    // top 用已有的 flows/top.json；new、new2 共用还不存在的 flows/新流程/new.json（目录也不在）。
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    fs::copy_file(sample, dir.path / "flows" / "top.json");
    const std::vector<Json> stations = {flowStation("top", "cam_a", "flows/top.json"),
                                        flowStation("new", "cam_b", "flows/新流程/new.json"),
                                        flowStation("new2", "cam_c", "flows/新流程/new.json")};
    const fs::path station_path = dir.path / "station.json";
    writeFile(station_path, stationContent("新建测试", stations).dump(2));
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    const fs::path new_path = dir.path / "flows" / fs::u8path("新流程") / "new.json";

    FakeClock clock;
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    options.clock = clock.fn();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    httplib::Client cli("127.0.0.1", port);
    const std::string zhang = loginToken(cli, "zhang");
    CHECK(!zhang.empty());
    auto ws = connectEvents(port);
    CHECK(ws->connect());
    CHECK(ws->send(R"({"type": "hello"})"));
    CHECK(nextMessageOfType(*ws, "welcome").is_object());

    // GET：文件不在时 404，正文另带 path 和 shared_with，界面拿来提示新建。
    const std::string kNewFlow = "/api/v1/stations/new/flow";
    auto res = cli.Get(kNewFlow);
    checkError(res, 404, "NotFound", "file_not_found", "get a missing flow file");
    Json j = parseBody(res);
    CHECK(j["path"] == oi::station::displayPath(new_path.u8string()));
    CHECK(j["shared_with"] == Json::array({"new2"}));

    Json flow = Json::parse(fileText(sample));
    CHECK(statusOf(cli.Post("/api/v1/stations/new/flow/lock", bearer(zhang), "",
                            "application/json")) == 200);
    // If-Match、If-None-Match 都没带：428；If-None-Match 不是 *：400。
    checkError(cli.Put(kNewFlow, bearer(zhang), contentBody(flow), "application/json"), 428,
               "FailedPrecondition", "revision_required", "create without If-None-Match");
    checkError(
        cli.Put(kNewFlow, createHeaders(zhang, "\"abc\""), contentBody(flow), "application/json"),
        400, "InvalidArgument", "", "If-None-Match is not *");
    CHECK(lastAudit(data_dir, "flow.create")["result"] == "InvalidArgument");
    // 加载不通过：不建文件，也不建目录；错误带节点 ID。
    Json bad = flow;
    bad["nodes"][0]["op"] = "example.no_such_op";
    res = cli.Put(kNewFlow, createHeaders(zhang), contentBody(bad), "application/json");
    checkError(res, 404, "NotFound", "", "create a flow with an unknown operator");
    CHECK(parseBody(res)["error"]["node"] == "count");
    CHECK(!fs::exists(new_path.parent_path()));

    // 成功：目录一起建，原文同替换，不备份（backup 为 null），审计 flow.create，推 config_changed。
    res = cli.Put(kNewFlow, createHeaders(zhang), contentBody(flow), "application/json");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    const std::string text = flow.dump(2) + "\n";
    const std::string revision = oi::station::contentRevision(text);
    CHECK(fileText(new_path) == text);
    CHECK(j["revision"] == revision && j["backup"].is_null() &&
          j["shared_with"] == Json::array({"new2"}));
    CHECK(res && res->get_header_value("ETag") == "\"" + revision + "\"");
    CHECK(!fs::exists(data_dir / "backups"));
    Json audit = lastAudit(data_dir, "flow.create");
    CHECK(audit["user"] == "zhang" && audit["result"] == "ok" && audit["target"] == "new" &&
          audit["detail"]["new_revision"] == revision && audit["detail"]["backup"].is_null() &&
          !audit["detail"].contains("old_revision"));
    j = nextMessageOfType(*ws, "config_changed");
    CHECK(j["what"] == "flow" && j["stations"] == Json::array({"new", "new2"}) &&
          j["revision"] == revision);
    CHECK(revisionOf(cli, "/api/v1/stations/new2/flow") == revision);
    CHECK(tempFiles(dir.path) == 0);

    // 已经在了：412 file_exists，要重新读一遍；文件不变。
    res = cli.Put(kNewFlow, createHeaders(zhang), contentBody(flow), "application/json");
    checkError(res, 412, "FailedPrecondition", "file_exists", "create an existing flow file");
    CHECK(parseBody(res)["error"]["message"].get<std::string>().find(revision) !=
          std::string::npos);
    CHECK(lastAudit(data_dir, "flow.create")["detail"]["reason"] == "file_exists");
    CHECK(fileText(new_path) == text);
    // 建好以后照常带 If-Match 替换，旧文件备份。
    flow["nodes"][0]["params"]["threshold"] = 90;
    res = cli.Put(kNewFlow, withRevision(zhang, revision), contentBody(flow), "application/json");
    CHECK(res && res->status == 200 && parseBody(res)["backup"].is_string());
    // 带 If-Match 而文件不在：404 file_not_found（不会新建）。
    fs::remove(new_path);
    checkError(
        cli.Put(kNewFlow, withRevision(zhang, revision), contentBody(flow), "application/json"),
        404, "NotFound", "file_not_found", "replace a flow file that was deleted");
    CHECK(!fs::exists(new_path));
    server.stop();
}

// 没有数据目录（只有嵌进别的程序时会这样，oi_station 默认用工位文件旁边的目录）：不能备份就不替换。
void testNoDataDir() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    CHECK(statusOf(cli.Post("/api/v1/station-file/lock", bearer(zhang), "", "application/json")) ==
          200);
    const std::string text = fileText(station_path);
    Json content = Json::parse(text);
    content["name"] = "没有数据目录";
    checkError(
        cli.Put("/api/v1/station-file", withRevision(zhang, oi::station::contentRevision(text)),
                contentBody(content), "application/json"),
        500, "Internal", "", "replace without a data directory");
    CHECK(fileText(station_path) == text && !fs::exists(fs::path("backups")));
    server.stop();
}

}  // namespace

int main() {
    testRegistry();
    testReplace();
    testCreateFlow();
    testNoDataDir();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station replace tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
