// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从接口管账号（docs/api/service-api.md 3.26 和第 2 节的改自己的密码，任务
// 035）：谁能做什么，各种错误，
// 改了马上生效（令牌、锁、WebSocket），两个管理员同时互相删，和命令行交替改谁的都不丢，账号文件坏了
// 不会被盖掉，密码和哈希不出现在应答和日志里。OPC UA 那边的在 test_opcua.cpp。
#include <atomic>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "account_cli.h"
#include "event_hub.h"
#include "private_file.h"
#include "run_test_support.h"
#include "station_log.h"
#include "station_server.h"

namespace {

using namespace station_test;
using namespace oi::station;

constexpr const char* kUsers = "/api/v1/users";
constexpr const char* kOwnPassword = "/api/v1/auth/password";
constexpr const char* kLock = "/api/v1/station-file/lock";

Argon2Params cheapParams() {
    Argon2Params p;
    p.memory_kib = 8;
    p.passes = 1;
    p.lanes = 1;
    return p;
}

std::string userPath(const std::string& name) {
    return std::string(kUsers) + "?name=" + httplib::encode_uri_component(name);
}

struct Service {
    TempDir dir;
    FakeClock clock;
    std::unique_ptr<StationServer> server;
    std::unique_ptr<httplib::Client> http;
    httplib::Headers admin;  // li
    std::string seen;        // 收到过的全部正文

    Service() {
        writeUsersFile(file());
        writeStationFile(dir.path / "station.json", {station("top", "a")});
        StationServerOptions o;
        o.station_file = (dir.path / "station.json").u8string();
        o.data_dir = dir.path.u8string();
        o.users_file = file().u8string();
        o.clock = clock.fn();
        o.password_hash = cheapParams();
        o.lock_sweep_interval = std::chrono::milliseconds(20);
        server = std::make_unique<StationServer>(testRegistry(), o);
        CHECK(server->start("127.0.0.1", 0).ok());
        http = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        admin = bearer(loginToken(*http, "li"));
    }
    fs::path file() const { return dir.path / "users.json"; }

    httplib::Result keep(httplib::Result res) {
        if (res) seen += res->body;
        return res;
    }
    httplib::Result get(const httplib::Headers& who) { return keep(http->Get(kUsers, who)); }
    httplib::Result post(const Json& body, const httplib::Headers& who) {
        return keep(http->Post(kUsers, who, body.dump(), "application/json"));
    }
    httplib::Result put(const std::string& name, const Json& body, const httplib::Headers& who) {
        return keep(http->Put(userPath(name), who, body.dump(), "application/json"));
    }
    httplib::Result remove(const std::string& name, const httplib::Headers& who) {
        return keep(http->Delete(userPath(name), who));
    }
    httplib::Result changeOwn(const std::string& old_password, const std::string& new_password,
                              const httplib::Headers& who) {
        const Json body = {{"old_password", old_password}, {"new_password", new_password}};
        return keep(http->Put(kOwnPassword, who, body.dump(), "application/json"));
    }
    // 名字和角色，按顺序，例如 "zhang engineer, li admin"。
    std::string list() {
        std::string out;
        const Json j = parseBody(get(admin));
        for (const auto& user : j["users"]) {
            CHECK(user.size() == 2);
            out += (out.empty() ? "" : ", ") + user["name"].get<std::string>() + " " +
                   user["role"].get<std::string>();
        }
        return out;
    }
    httplib::Result login(const std::string& user, const std::string& password) {
        const Json body = {{"user", user}, {"password", password}};
        return http->Post("/api/v1/auth/login", body.dump(), "application/json");
    }
    httplib::Headers loginAs(const std::string& user, const std::string& password) {
        const auto res = login(user, password);
        CHECK(res && res->status == 200);
        const Json j = parseBody(res);
        return bearer(j.is_object() ? j.value("token", "") : "");
    }
    // 令牌还能不能用：能用时给出角色，不能用时给出 reason。
    std::string me(const httplib::Headers& who) {
        const auto res = http->Get("/api/v1/auth/me", who);
        const Json j = parseBody(res);
        return res && res->status == 200 ? j["role"].get<std::string>()
                                         : j["error"]["reason"].get<std::string>();
    }
    std::vector<Json> audit() const {
        std::vector<Json> out;
        for (const auto& entry : readAuditFile(dir.path / "audit.jsonl")) {
            if (entry["action"].get<std::string>().find("user.") == 0) out.push_back(entry);
        }
        return out;
    }
};

void testRoles() {
    Service s;
    const Json user = {{"name", "zhao"}, {"role", "admin"}, {"password", "zhao-password"}};
    for (const char* name : {"wang", "zhang", ""}) {
        const auto who = *name == 0 ? httplib::Headers{} : bearer(loginToken(*s.http, name));
        checkError(s.get(who), 403, "PermissionDenied", "", name);
        checkError(s.post(user, who), 403, "PermissionDenied", "", name);
        checkError(s.put("wang", {{"role", "admin"}}, who), 403, "PermissionDenied", "", name);
        checkError(s.remove("li", who), 403, "PermissionDenied", "", name);
    }
    // 本机没登录的没有自己的密码。
    checkError(s.changeOwn("li-password", "li-password-2", {}), 401, "Unauthenticated",
               "login_required", "not logged in");
    CHECK(s.list() == "zhang engineer, wang viewer, li admin");
    CHECK(s.audit().empty());
}

void testManage() {
    Service s;
    const fs::path log = s.dir.path / "station.log";
    CHECK(openStationLogFile(log.u8string()).ok());
    const auto add = [&](const std::string& name, const std::string& role,
                         const std::string& password) {
        return s.post({{"name", name}, {"role", role}, {"password", password}}, s.admin);
    };

    // 加：中文名字，放在路径里会出问题的名字。
    const auto added = add("李四", "engineer", "li-si-secret");
    CHECK(added && added->status == 200);
    CHECK(parseBody(added) == parseText(R"({"user": {"name": "李四", "role": "engineer"}})"));
    CHECK(isPrivate(s.file()));
    for (const char* name : {"..", "a/b", "x+y&z=%41?"}) {
        const std::string path = userPath(name);
        CHECK(add(name, "viewer", "odd-secret")->status == 200);
        CHECK(s.me(s.loginAs(name, "odd-secret")) == "viewer");
        CHECK(s.put(name, {{"role", "engineer"}}, s.admin)->status == 200);
        CHECK(s.me(s.loginAs(name, "odd-secret")) == "engineer");
        CHECK(s.remove(name, s.admin)->status == 204);
    }
    checkError(add("zhang", "viewer", "zhang-secret"), 409, "AlreadyExists", "user_exists",
               "same name");
    checkError(add("li si", "viewer", "li-si-secret"), 400, "InvalidArgument", "bad_name", "space");
    checkError(add("zhao", "viewer", "secret7"), 400, "InvalidArgument", "bad_password", "short");
    checkError(add("zhao", "root", "zhao-secret"), 400, "InvalidArgument", "", "role");
    for (const char* body : {"[]", "{", R"({"name": 1, "role": "viewer", "password": "secret-12"})",
                             R"({"name": "zhao", "role": "viewer"})"}) {
        checkError(s.http->Post(kUsers, s.admin, body, "application/json"), 400, "InvalidArgument",
                   "", body);
    }
    CHECK(s.list() == "zhang engineer, wang viewer, li admin, 李四 engineer");

    // 改角色：已经登录着的令牌作废，锁解开，WebSocket 断开。
    auto who = s.loginAs("李四", "li-si-secret");
    CHECK(s.http->Post(kLock, who)->status == 200);
    auto ws = connectEvents(s.server->port());
    CHECK(ws->connect());
    const std::string token = who.begin()->second.substr(7);
    CHECK(ws->send(Json{{"type", "hello"}, {"token", token}}.dump()));
    CHECK(nextMessageOfType(*ws, "welcome")["locks"].size() == 1);
    // 角色没变：什么都不动。
    const std::string before = fileText(s.file());
    CHECK(s.put("李四", {{"role", "engineer"}}, s.admin)->status == 200);
    CHECK(fileText(s.file()) == before && s.me(who) == "engineer");
    const auto changed = s.put("李四", {{"role", "viewer"}}, s.admin);
    CHECK(changed && changed->status == 200 && parseBody(changed)["user"]["role"] == "viewer");
    CHECK(s.me(who) == "token_invalid");
    CHECK(waitUntil(
        [&] { return parseBody(s.http->Get("/api/v1/locks", s.admin))["locks"].empty(); }));
    CHECK(nextMessageOfType(*ws, "never").is_null());
    CHECK(static_cast<int>(ws->close_status()) == kCloseUnauthenticated);
    CHECK(s.me(s.loginAs("李四", "li-si-secret")) == "viewer");

    // 重设密码。
    who = s.loginAs("李四", "li-si-secret");
    const auto reset = s.put("李四", {{"password", "new-si-secret"}}, s.admin);
    CHECK(reset && reset->status == 200 && parseBody(reset)["user"]["role"] == "viewer");
    CHECK(s.me(who) == "token_invalid" && s.login("李四", "li-si-secret")->status == 401);
    who = s.loginAs("李四", "new-si-secret");
    checkError(s.put("李四", {{"password", "short"}}, s.admin), 400, "InvalidArgument",
               "bad_password", "short");
    for (const Json& body : {Json::object(), Json{{"role", "root"}}, Json{{"password", 1}},
                             Json{{"role", "viewer"}, {"password", "both-secret"}}}) {
        checkError(s.put("李四", body, s.admin), 400, "InvalidArgument", "", body.dump());
    }

    // 删。
    CHECK(s.me(who) == "viewer");
    CHECK(s.remove("李四", s.admin)->status == 204);
    CHECK(s.me(who) == "token_invalid" && s.login("李四", "new-si-secret")->status == 401);
    checkError(s.remove("李四", s.admin), 404, "NotFound", "user_not_found", "gone");
    checkError(s.put("李四", {{"role", "admin"}}, s.admin), 404, "NotFound", "user_not_found",
               "gone");
    checkError(s.put("李四", {{"password", "new-si-secret"}}, s.admin), 404, "NotFound",
               "user_not_found", "gone");
    checkError(s.http->Delete(kUsers, s.admin), 400, "InvalidArgument", "", "no name");

    // 自己的不能在这里改。
    checkError(s.remove("li", s.admin), 409, "FailedPrecondition", "own_account", "self");
    checkError(s.put("li", {{"role", "viewer"}}, s.admin), 409, "FailedPrecondition", "own_account",
               "self");
    checkError(s.put("li", {{"password", "li-secret-2"}}, s.admin), 409, "FailedPrecondition",
               "own_account", "self");
    CHECK(s.me(s.admin) == "admin" && s.list() == "zhang engineer, wang viewer, li admin");

    // 审计日志：成功的和没成的，都写着谁改的。
    std::string actions;
    for (const auto& entry : s.audit()) {
        CHECK(entry["user"] == "li" && entry["role"] == "admin" && entry["client"] == "127.0.0.1");
        if (entry["target"] != "李四") continue;
        actions += entry["action"].get<std::string>().substr(5) + " " +
                   entry["result"].get<std::string>() + "\n";
        if (entry["action"] == "user.set_role" && entry["result"] == "ok")
            CHECK(entry["detail"] == Json({{"old_role", "engineer"}, {"new_role", "viewer"}}));
        if (entry["action"] == "user.set_role" && entry["result"] == "NotFound")
            CHECK(entry["detail"]["new_role"] == "admin" && !entry["detail"].contains("old_role"));
        if (entry["action"] == "user.remove" && entry["result"] == "ok")
            CHECK(entry["detail"] == Json({{"role", "viewer"}}));
    }
    CHECK(actions ==
          "add ok\nset_role ok\nset_password ok\nset_password InvalidArgument\nremove ok\n"
          "remove NotFound\nset_role NotFound\nset_password NotFound\n");
    s.server->stop();
    closeStationLogFile();
    for (const std::string& text : {s.seen, fileText(s.dir.path / "audit.jsonl"), fileText(log)}) {
        CHECK(text.find("secret") == std::string::npos);
        CHECK(text.find("argon2") == std::string::npos);
    }
}

void testOwnPassword() {
    Service s;
    const auto here = s.loginAs("wang", "wang-password");
    const auto there = s.loginAs("wang", "wang-password");
    checkError(s.changeOwn("wrong-secret", "wang-secret-2", here), 403, "PermissionDenied",
               "wrong_password", "wrong old password");
    checkError(s.changeOwn("wang-password", "short", here), 400, "InvalidArgument", "bad_password",
               "short");
    for (const char* body : {"[]", R"({"old_password": "wang-password"})",
                             R"({"old_password": 1, "new_password": "wang-secret-2"})"}) {
        checkError(s.http->Put(kOwnPassword, here, body, "application/json"), 400,
                   "InvalidArgument", "", body);
    }
    CHECK(s.me(here) == "viewer" && s.me(there) == "viewer");

    // 这次登录接着能用，别处的作废。
    CHECK(s.changeOwn("wang-password", "wang-secret-2", here)->status == 204);
    CHECK(s.me(here) == "viewer" && s.me(there) == "token_invalid");
    CHECK(s.login("wang", "wang-password")->status == 401);
    s.clock.advance(std::chrono::seconds(2));  // 又读了一遍账号文件
    CHECK(s.me(here) == "viewer");
    (void)s.loginAs("wang", "wang-secret-2");  // 顺便把失败次数清零

    // 猜旧密码和登录一样会被锁住，锁住以后对的也不行。
    for (int i = 0; i < 5; ++i) {
        checkError(s.changeOwn("wrong-secret", "wang-secret-3", here), 403, "PermissionDenied",
                   "wrong_password", "guessing");
    }
    const auto locked = s.changeOwn("wang-secret-2", "wang-secret-3", here);
    checkError(locked, 429, "TooManyRequests", "", "locked out");
    CHECK(locked && locked->get_header_value("Retry-After") == "300");
    CHECK(s.login("wang", "wang-secret-2")->status == 429);
    s.clock.advance(std::chrono::seconds(301));
    CHECK(s.changeOwn("wang-secret-2", "wang-secret-3", here)->status == 204);

    // 管理员改自己的也从这里改，改完还能管账号。
    CHECK(s.changeOwn("li-password", "li-secret-2", s.admin)->status == 204);
    CHECK(s.list() == "zhang engineer, wang viewer, li admin");

    const std::vector<Json> audit = s.audit();
    CHECK(audit.size() == 10);
    for (const auto& entry : audit)
        CHECK(entry["action"] == "user.set_password" && entry["target"] == entry["user"]);
    CHECK(audit[0]["result"] == "PermissionDenied" &&
          audit[0]["detail"]["reason"] == "wrong_password");
    CHECK(audit[7]["detail"]["locked_for_sec"] == 300 && audit[8]["result"] == "ok");
    CHECK(fileText(s.dir.path / "audit.jsonl").find("secret") == std::string::npos);
    CHECK(s.seen.find("secret") == std::string::npos);
}

// 两个管理员同时互相删、互相降成操作工：先到的那个成，另一个自己已经不是管理员了。总剩一个。
void testRemoveEachOther() {
    Service s;
    CHECK(s.post({{"name", "chen"}, {"role", "admin"}, {"password", "chen-password"}}, s.admin)
              ->status == 200);
    std::string left = "li";
    for (int round = 0; round < 20; ++round) {
        const auto li = bearer(loginToken(*s.http, "li"));
        const auto chen = bearer(loginToken(*s.http, "chen"));
        const auto change = [&](const httplib::Headers& who, const std::string& other) {
            httplib::Client http("127.0.0.1", s.server->port());
            const auto res = round % 2 == 0 ? http.Delete(userPath(other), who)
                                            : http.Put(userPath(other), who,
                                                       R"({"role": "viewer"})", "application/json");
            return res ? res->status : 0;
        };
        int by_chen = 0;
        std::thread other([&] { by_chen = change(chen, "li"); });
        const int by_li = change(li, "chen");
        other.join();
        const int done = round % 2 == 0 ? 204 : 200;
        CHECK((by_li == done && by_chen == 401) || (by_li == 401 && by_chen == done));
        left = by_li == done ? "li" : "chen";
        const std::string gone = left == "li" ? "chen" : "li";
        s.admin = left == "li" ? li : chen;
        CHECK(s.me(s.admin) == "admin");
        // 恢复成两个管理员。
        const auto back =
            round % 2 == 0
                ? s.post({{"name", gone}, {"role", "admin"}, {"password", gone + "-password"}},
                         s.admin)
                : s.put(gone, {{"role", "admin"}}, s.admin);
        CHECK(back && back->status == 200);
    }
}

// 命令行和界面一起改：谁的都不丢，命令行删掉的管理员不能再改。
void testWithCommandLine() {
    Service s;
    const auto command = [&](AccountAction action, const std::string& name, Role role) {
        AccountCommand c;
        c.action = action;
        c.users_file = s.file().u8string();
        c.name = name;
        c.role = role;
        AccountCommandOptions o;
        o.hash_params = cheapParams();
        o.read_password = [&](const std::string&, std::string* out) {
            *out = name + "-password";
            return oi::Status::Ok();
        };
        std::ostringstream out;
        return runAccountCommand(c, o, out);
    };
    // 时钟不走、文件时间可能一样：每次还是在最新的上面改。
    for (int i = 0; i < 10; ++i) {
        const std::string n = std::to_string(i);
        CHECK(command(AccountAction::kAdd, "c" + n, Role::kViewer).ok());
        CHECK(s.post({{"name", "u" + n}, {"role", "viewer"}, {"password", "u-password"}}, s.admin)
                  ->status == 200);
        CHECK(command(AccountAction::kSetRole, "u" + n, Role::kEngineer).ok());
        CHECK(s.put("c" + n, {{"role", "engineer"}}, s.admin)->status == 200);
    }
    std::string expected = "zhang engineer, wang viewer, li admin";
    for (int i = 0; i < 10; ++i) {
        const std::string n = std::to_string(i);
        expected += ", c" + n + " engineer, u" + n + " engineer";
    }
    CHECK(s.list() == expected);

    // 坏了的文件：不列、不改、不盖掉。
    const std::string good = fileText(s.file());
    writeFile(s.file(), "{ broken");
    checkError(s.get(s.admin), 503, "Unavailable", "", "broken file");
    checkError(
        s.post({{"name", "zhao"}, {"role", "viewer"}, {"password", "zhao-password"}}, s.admin), 503,
        "Unavailable", "", "broken file");
    checkError(s.remove("zhang", s.admin), 503, "Unavailable", "", "broken file");
    CHECK(fileText(s.file()) == "{ broken");
    writeFile(s.file(), good);
    CHECK(s.list() == expected);

    CHECK(command(AccountAction::kRemove, "li", Role::kViewer).ok());
    checkError(s.remove("zhang", s.admin), 401, "Unauthenticated", "token_invalid", "removed");

    // 一个账号都没有时说清楚，不是“名字或密码不对”。
    CHECK(saveUsersFile(s.file().u8string(), UsersFile{}).ok());
    checkError(s.login("li", "li-password"), 409, "FailedPrecondition", "no_users", "no users");
}

}  // namespace

int main() {
    RUN_TEST(testRoles);
    RUN_TEST(testManage);
    RUN_TEST(testOwnPassword);
    RUN_TEST(testRemoveEachOther);
    RUN_TEST(testWithCommandLine);
    if (g_failures.load() == 0) std::cout << "all user tests passed\n";
    return g_failures.load() == 0 ? 0 : 1;
}
