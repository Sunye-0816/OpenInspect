// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_station 登录部分的测试（docs/api/service-api.md 第 2 节）：
// 1. RFC 3339 时间的解析、审计日志改名用的时间戳、Authorization 头里的 Bearer 令牌；
// 2.
// 审计日志：字段和顺序、从新到旧读（limit、before、more）、跳过坏行、超过上限时改名、写不了时报错；
// 3. 登录和令牌（假时钟、便宜的哈希参数）：令牌的样子和有效期、失败次数限制和解锁、退出登录、
//    账号文件改了以后令牌作废、文件坏了时拒绝新的登录、一时读不了以后恢复、令牌个数上限、排队太多、
//    多个线程同时登录。
// 退出码 = 失败的检查数。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>  // 它自己包含 windows.h，不和 httplib.h 冲突
#endif

#include "api_json.h"
#include "audit_log.h"
#include "auth.h"
#include "http_rules.h"
#include "password_hash.h"
#include "time_text.h"
#include "users_file.h"

namespace {

namespace fs = std::filesystem;
using oi::StatusCode;
using oi::station::Json;
using oi::station::LoginOutcome;
using oi::station::Role;
using oi::station::TokenCheck;
using Clock = std::chrono::system_clock;
using std::chrono::hours;
using std::chrono::milliseconds;
using std::chrono::minutes;
using std::chrono::seconds;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               fs::u8path("oi_station_登录_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeFile(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

std::vector<std::string> readLines(const fs::path& path) {
    std::vector<std::string> lines;
    std::istringstream in(readFile(path));
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    return lines;
}

// 可以拨动的时钟，多个线程同时读也没问题。
struct FakeClock {
    std::shared_ptr<std::atomic<std::int64_t>> ms =
        std::make_shared<std::atomic<std::int64_t>>(1796879100000LL);  // 2026-12-10T05:05:00Z

    std::function<Clock::time_point()> fn() const {
        auto p = ms;
        return [p] { return Clock::time_point(milliseconds(p->load())); };
    }
    Clock::time_point now() const { return Clock::time_point(milliseconds(ms->load())); }
    void advance(milliseconds d) { ms->fetch_add(d.count()); }
};

Clock::time_point fromMs(std::int64_t ms) { return Clock::time_point(milliseconds(ms)); }

// ---------------------------------------------------------------------------
// 1. 时间、令牌的写法
// ---------------------------------------------------------------------------

void testParseRfc3339() {
    using oi::station::parseRfc3339;
    Clock::time_point t;
    CHECK(parseRfc3339("2026-12-10T13:05:00.123+08:00", &t) && t == fromMs(1796879100123LL));
    CHECK(parseRfc3339("2026-12-10T05:05:00.123Z", &t) && t == fromMs(1796879100123LL));
    CHECK(parseRfc3339("2026-12-10t05:05:00.123z", &t) && t == fromMs(1796879100123LL));
    CHECK(parseRfc3339("2026-12-10T05:05:00.1Z", &t) && t == fromMs(1796879100100LL));
    CHECK(parseRfc3339("2026-12-10T05:05:00.123999999Z", &t) && t == fromMs(1796879100123LL));
    CHECK(parseRfc3339("2026-12-10T00:00:00-05:30", &t) && t == fromMs(1796880600000LL));
    CHECK(parseRfc3339("2024-02-29T00:00:00+00:00", &t) && t == fromMs(1709164800000LL));
    CHECK(parseRfc3339("1969-12-31T23:59:59.500Z", &t) && t == fromMs(-500));
    // 闰秒按 59 秒算。
    CHECK(parseRfc3339("2016-12-31T23:59:60Z", &t) && t == fromMs(1483228799000LL));

    // 格式或数值不对时返回 false，*out 不变。
    const Clock::time_point keep = fromMs(42);
    for (const char* bad : {"",
                            "2026-12-10",
                            "2026-12-10T05:05:00",
                            "2026-12-10 05:05:00Z",
                            "2026-13-01T00:00:00Z",
                            "2026-00-01T00:00:00Z",
                            "2026-02-29T00:00:00Z",
                            "2026-04-31T00:00:00Z",
                            "2026-12-10T24:00:00Z",
                            "2026-12-10T05:60:00Z",
                            "2026-12-10T05:05:61Z",
                            "2026-12-10T05:05:00.Z",
                            "2026-12-10T05:05:00+0800",
                            "2026-12-10T05:05:00+08",
                            "2026-12-10T05:05:00+24:00",
                            "2026-12-10T05:05:00Zx",
                            "2026-12-10T05:05:00.123+08:00 ",
                            "26-12-10T05:05:00Z",
                            "2026-1-10T05:05:00Z",
                            "２０２６-12-10T05:05:00Z"}) {
        t = keep;
        const bool parsed = parseRfc3339(bad, &t);
        CHECK(!parsed && t == keep);
        if (parsed) std::cerr << "  (accepted: " << bad << ")\n";
    }

    // 本地时间写出来再读回去，毫秒不丢。
    for (std::int64_t ms : {1796879100123LL, 1782000000999LL, 0LL, 951782400000LL}) {
        const std::string text = oi::station::formatLocalTime(fromMs(ms));
        CHECK(parseRfc3339(text, &t) && t == fromMs(ms));
    }
}

void testFormatFileStamp() {
    const Clock::time_point t = fromMs(1796879100123LL);
    const std::string stamp = oi::station::formatFileStamp(t);
    CHECK(std::regex_match(stamp, std::regex(R"(^\d{8}_\d{6}$)")));
    // 和同一时刻的本地时间一致：2026-12-10T13:05:00 写成 20261210_130500。
    const std::string local = oi::station::formatLocalTime(t);
    const std::string expected = local.substr(0, 4) + local.substr(5, 2) + local.substr(8, 2) +
                                 "_" + local.substr(11, 2) + local.substr(14, 2) +
                                 local.substr(17, 2);
    CHECK(stamp == expected);
}

void testParseBearerToken() {
    using oi::station::parseBearerToken;
    std::string token;
    CHECK(parseBearerToken("Bearer abc", &token) && token == "abc");
    CHECK(parseBearerToken("bearer abc-._~+/XYZ019==", &token) && token == "abc-._~+/XYZ019==");
    CHECK(parseBearerToken("BEARER   abc", &token) && token == "abc");
    CHECK(parseBearerToken("Bearer " + std::string(256, 'a'), &token) && token.size() == 256);
    token = "keep";
    for (const std::string& bad :
         {std::string(""), std::string("Bearer"), std::string("Bearer "), std::string("Bearerabc"),
          std::string("Basic abc"), std::string("Bearer a b"), std::string("Bearer abc=x"),
          std::string("Bearer =abc"), std::string("Bearer\tabc"), std::string("Bearer abc "),
          std::string("Bearer ") + std::string(257, 'a'), std::string("Bearer 令牌")}) {
        CHECK(!parseBearerToken(bad, &token));
        CHECK(token == "keep");
    }
}

// ---------------------------------------------------------------------------
// 2. 审计日志
// ---------------------------------------------------------------------------

oi::station::AuditRecord record(const std::string& action, const std::string& target = "") {
    oi::station::AuditRecord r;
    r.action = action;
    r.target = target;
    return r;
}

void testAuditLogFields() {
    TempDir dir;
    FakeClock clock;
    const fs::path data_dir = dir.path / fs::u8path("数据/审计");  // 第一次写时建好
    oi::station::AuditLog log(data_dir.u8string(), oi::station::AuditLog::kDefaultMaxBytes,
                              clock.fn());
    CHECK(fs::u8path(log.path()) == data_dir / "audit.jsonl");

    oi::station::AuditRecord full = record("flow.replace", "top");
    full.user = u8"张三";
    full.role = Role::kEngineer;
    full.client = "192.168.1.50";
    full.detail["old_revision"] = "9f2c41d07a1e3b58";
    CHECK(log.append(full).ok());
    oi::station::AuditRecord bare = record("service.start", u8"D:/一号线/station.json");
    bare.result = "Internal";
    CHECK(log.append(bare).ok());

    const std::vector<std::string> lines = readLines(data_dir / "audit.jsonl");
    CHECK(lines.size() == 2);
    if (lines.size() != 2) return;
    Json first = Json::parse(lines[0], nullptr, false);
    CHECK(first.is_object());
    std::vector<std::string> keys;
    for (auto it = first.begin(); it != first.end(); ++it) keys.push_back(it.key());
    CHECK((keys == std::vector<std::string>{"time", "user", "role", "client", "action", "target",
                                            "result", "detail"}));
    CHECK(first["time"] == oi::station::formatLocalTime(clock.now()));
    CHECK(first["user"] == u8"张三" && first["role"] == "engineer" &&
          first["client"] == "192.168.1.50" && first["action"] == "flow.replace" &&
          first["target"] == "top" && first["result"] == "ok" &&
          first["detail"]["old_revision"] == "9f2c41d07a1e3b58");

    Json second = Json::parse(lines[1], nullptr, false);
    CHECK(second.is_object() && second["user"].is_null() && second["role"].is_null() &&
          second["client"].is_null() && second["result"] == "Internal" &&
          second["target"] == u8"D:/一号线/station.json" && !second.contains("detail"));
}

void testAuditLogRead() {
    TempDir dir;
    FakeClock clock;
    oi::station::AuditLog log((dir.path / "data").u8string(),
                              oi::station::AuditLog::kDefaultMaxBytes, clock.fn());
    std::vector<Json> entries;
    bool more = true;
    // 还没有文件。
    CHECK(log.readRecent(10, std::nullopt, &entries, &more).ok() && entries.empty() && !more);

    std::vector<Clock::time_point> times;
    for (int i = 0; i < 5; ++i) {
        times.push_back(clock.now());
        CHECK(log.append(record("test." + std::to_string(i))).ok());
        clock.advance(seconds(1));
    }
    // 中间混进一行坏的、一个空行、一个不是对象的行：跳过。
    {
        std::ofstream out(fs::u8path(log.path()), std::ios::binary | std::ios::app);
        out << "{ broken\n\n[1, 2]\n";
    }
    CHECK(log.append(record("test.5")).ok());

    const auto actions = [&entries] {
        std::vector<std::string> out;
        for (auto& e : entries) out.push_back(e["action"].get<std::string>());
        return out;
    };
    CHECK(log.readRecent(3, std::nullopt, &entries, &more).ok());
    CHECK((actions() == std::vector<std::string>{"test.5", "test.4", "test.3"}) && more);
    CHECK(log.readRecent(6, std::nullopt, &entries, &more).ok());
    CHECK(entries.size() == 6 && !more);
    CHECK(log.readRecent(100, std::nullopt, &entries, &more).ok());
    CHECK(entries.size() == 6 && !more);
    // before：只要更早的（不含同一时刻）。
    CHECK(log.readRecent(10, times[2], &entries, &more).ok());
    CHECK((actions() == std::vector<std::string>{"test.1", "test.0"}) && !more);
    CHECK(log.readRecent(1, times[2], &entries, &more).ok());
    CHECK((actions() == std::vector<std::string>{"test.1"}) && more);
    CHECK(log.readRecent(10, times[0], &entries, &more).ok());
    CHECK(entries.empty() && !more);
}

void testAuditLogRotation() {
    TempDir dir;
    FakeClock clock;
    // 先量一条有多长（几条记录的长度都一样），上限设成两条半。
    std::uintmax_t line = 0;
    {
        TempDir probe;
        oi::station::AuditLog p((probe.path / "data").u8string(),
                                oi::station::AuditLog::kDefaultMaxBytes, clock.fn());
        CHECK(p.append(record("test.a", "x")).ok());
        line = fs::file_size(fs::u8path(p.path()));
    }
    const fs::path data_dir = dir.path / "data";
    oi::station::AuditLog log(data_dir.u8string(), line * 2 + line / 2, clock.fn());
    const auto files = [&data_dir] {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(data_dir)) {
            names.push_back(entry.path().filename().u8string());
        }
        std::sort(names.begin(), names.end());
        return names;
    };
    const auto actions = [](const fs::path& path) {
        std::vector<std::string> out;
        for (const auto& l : readLines(path)) {
            Json j = Json::parse(l, nullptr, false);
            out.push_back(j.is_object() ? j["action"].get<std::string>() : "?");
        }
        return out;
    };
    const std::string stamp = oi::station::formatFileStamp(clock.now());
    const fs::path first = data_dir / ("audit-" + stamp + ".jsonl");
    const fs::path second = data_dir / ("audit-" + stamp + "-1.jsonl");

    CHECK(log.append(record("test.a", "x")).ok());
    CHECK(log.append(record("test.a", "x")).ok());
    CHECK((files() == std::vector<std::string>{"audit.jsonl"}));
    // 第三条写进去就超过上限：先改名，新文件里只有它。
    CHECK(log.append(record("test.b", "x")).ok());
    CHECK((files() == std::vector<std::string>{"audit-" + stamp + ".jsonl", "audit.jsonl"}));
    CHECK((actions(first) == std::vector<std::string>{"test.a", "test.a"}));
    CHECK((actions(data_dir / "audit.jsonl") == std::vector<std::string>{"test.b"}));
    // 同一秒里再改一次名：不覆盖前一个，加 -1。
    CHECK(log.append(record("test.c", "x")).ok());
    CHECK(log.append(record("test.c", "x")).ok());
    CHECK((actions(second) == std::vector<std::string>{"test.b", "test.c"}));
    CHECK((actions(first) == std::vector<std::string>{"test.a", "test.a"}));
    CHECK((actions(data_dir / "audit.jsonl") == std::vector<std::string>{"test.c"}));
    // 读的时候只看当前的文件。
    std::vector<Json> entries;
    bool more = true;
    CHECK(log.readRecent(10, std::nullopt, &entries, &more).ok() && entries.size() == 1 && !more);

    // 一条就超过上限时照样写（空文件不改名）。
    TempDir other;
    oi::station::AuditLog tiny((other.path / "data").u8string(), 10, clock.fn());
    CHECK(tiny.append(record("test.big", std::string(100, 'x'))).ok());
    CHECK(readLines(other.path / "data" / "audit.jsonl").size() == 1);
}

void testAuditLogWriteError() {
    TempDir dir;
    const fs::path blocker = dir.path / "blocker";
    writeFile(blocker, "a file where the data directory should be");
    oi::station::AuditLog log((blocker / "data").u8string());
    const oi::Status st = log.append(record("test.fail"));
    CHECK(st.code() == StatusCode::kInternal);
}

// ---------------------------------------------------------------------------
// 3. 登录和令牌
// ---------------------------------------------------------------------------

struct TestUser {
    std::string name;
    Role role;
    std::string password;
};

// 用便宜的参数算哈希，测试跑得快。
oi::station::Argon2Params cheapParams() {
    oi::station::Argon2Params p;
    p.memory_kib = 8;
    p.passes = 1;
    p.lanes = 1;
    return p;
}

// 账号文件改完以后把修改时间往后拨：服务看修改时间和大小判断文件改过没有，而有的文件系统修改时间
// 只精确到秒，Windows 上也只有十几毫秒，连着改两次、大小又不变（比如改密码）时就看不出来。所有改
// 文件的地方共用一个计数，每次都比上一次多拨 10 秒。
void bumpWriteTime(const fs::path& path) {
    static int bump = 0;
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(path, ec);
    CHECK(!ec);
    fs::last_write_time(path, t + seconds(10 * ++bump), ec);
    CHECK(!ec);
}

void writeUsers(const fs::path& path, const std::vector<TestUser>& users) {
    oi::station::UsersFile file;
    for (const auto& u : users) {
        oi::station::UserAccount account;
        account.name = u.name;
        account.role = u.role;
        CHECK(oi::station::hashPassword(u.password, cheapParams(), &account.password_hash).ok());
        file.users.push_back(account);
    }
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());
    bumpWriteTime(path);
}

const std::vector<TestUser> kUsers = {
    {"zhang", Role::kEngineer, "zhang-password"},
    {u8"李四", Role::kViewer, u8"李四的密码-1234"},
    {"admin", Role::kAdmin, "admin-password"},
};

oi::station::AuthOptions authOptions(const fs::path& users, const FakeClock& clock) {
    oi::station::AuthOptions o;
    o.users_file = users.u8string();
    o.clock = clock.fn();
    return o;
}

LoginOutcome login(oi::station::Authenticator& auth, const std::string& client,
                   const std::string& user, const std::string& password,
                   oi::station::LoginResult* result = nullptr) {
    oi::station::LoginResult unused;
    return auth.login(client, user, password, result != nullptr ? result : &unused);
}

TokenCheck check(oi::station::Authenticator& auth, const std::string& token) {
    oi::station::TokenIdentity id;
    return auth.check(token, &id);
}

void testLoginAndTokens() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / fs::u8path("账号.json");
    writeUsers(users, kUsers);
    oi::station::Authenticator auth(authOptions(users, clock));
    CHECK(auth.hasUsersFile());
    CHECK(auth.loadUsers().ok());
    CHECK(auth.userCount() == 3);

    oi::station::LoginResult r;
    CHECK(login(auth, "192.168.1.50", "zhang", "zhang-password", &r) == LoginOutcome::kOk);
    CHECK(std::regex_match(r.token, std::regex("^[A-Za-z0-9_-]{43}$")));
    CHECK(r.identity.user == "zhang" && r.identity.role == Role::kEngineer);
    CHECK(r.identity.expires_at == clock.now() + hours(12));
    const std::string zhang_token = r.token;

    oi::station::TokenIdentity id;
    CHECK(auth.check(zhang_token, &id) == TokenCheck::kValid);
    CHECK(id.user == "zhang" && id.role == Role::kEngineer &&
          id.expires_at == r.identity.expires_at);
    CHECK(check(auth, "") == TokenCheck::kInvalid);
    CHECK(check(auth, zhang_token.substr(1)) == TokenCheck::kInvalid);
    std::string flipped = zhang_token;
    flipped[42] = flipped[42] == 'A' ? 'B' : 'A';
    CHECK(check(auth, flipped) == TokenCheck::kInvalid);

    // 中文名字；名字区分大小写；名字不存在和密码不对一样。
    CHECK(login(auth, "192.168.1.50", u8"李四", u8"李四的密码-1234", &r) == LoginOutcome::kOk);
    CHECK(r.identity.role == Role::kViewer && r.token != zhang_token);
    CHECK(login(auth, "192.168.1.50", "Zhang", "zhang-password") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, "192.168.1.50", "zhang", "Zhang-password") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, "192.168.1.50", "nobody", "zhang-password") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, "192.168.1.50", "zhang", std::string(5000, 'x')) ==
          LoginOutcome::kBadCredentials);
    CHECK(login(auth, "192.168.1.50", "", "") == LoginOutcome::kBadCredentials);

    // 12 小时后过期，不续期。过期的令牌退出登录返回 false，之后就不认识了。
    clock.advance(hours(12) - milliseconds(1));
    CHECK(check(auth, zhang_token) == TokenCheck::kValid);
    clock.advance(milliseconds(1));
    CHECK(check(auth, zhang_token) == TokenCheck::kExpired);
    CHECK(!auth.logout(zhang_token, &id));
    CHECK(check(auth, zhang_token) == TokenCheck::kInvalid);

    // 退出登录：令牌立即作废，再退一次返回 false。
    CHECK(login(auth, "127.0.0.1", "admin", "admin-password", &r) == LoginOutcome::kOk);
    id = oi::station::TokenIdentity{};
    CHECK(auth.logout(r.token, &id));
    CHECK(id.user == "admin" && id.role == Role::kAdmin);
    CHECK(check(auth, r.token) == TokenCheck::kInvalid);
    CHECK(!auth.logout(r.token, &id));
    CHECK(!auth.logout("not-a-token", &id));
}

void testLockout() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / "users.json";
    writeUsers(users, kUsers);
    oi::station::Authenticator auth(authOptions(users, clock));
    CHECK(auth.loadUsers().ok());
    const std::string a = "192.168.1.50";
    const std::string b = "192.168.1.51";

    // 连续失败 5 次，第 5 次报告锁了 300 秒。
    oi::station::LoginResult r;
    for (int i = 1; i <= 5; ++i) {
        r = oi::station::LoginResult{};
        CHECK(login(auth, a, u8"李四", "wrong-password", &r) == LoginOutcome::kBadCredentials);
        CHECK(r.locked_for_sec == (i == 5 ? 300 : 0));
        clock.advance(seconds(1));
    }
    // 锁着的时候密码对了也不行，Retry-After 给剩下的秒数（向上取整）。
    clock.advance(milliseconds(500));
    r = oi::station::LoginResult{};
    CHECK(login(auth, a, u8"李四", u8"李四的密码-1234", &r) == LoginOutcome::kLockedOut);
    CHECK(r.retry_after_sec == 299 && r.token.empty());
    // 只锁这个地址的这个名字。
    CHECK(login(auth, b, u8"李四", u8"李四的密码-1234") == LoginOutcome::kOk);
    CHECK(login(auth, a, "zhang", "zhang-password") == LoginOutcome::kOk);
    // 锁着的时候再试不延长。
    clock.advance(seconds(298));
    r = oi::station::LoginResult{};
    CHECK(login(auth, a, u8"李四", "wrong-password", &r) == LoginOutcome::kLockedOut);
    CHECK(r.retry_after_sec == 1);
    clock.advance(milliseconds(500));
    CHECK(login(auth, a, u8"李四", u8"李四的密码-1234") == LoginOutcome::kOk);

    // 登录成功时清零：4 次失败、成功、再 4 次失败，还没锁。
    for (int i = 0; i < 4; ++i)
        CHECK(login(auth, a, "zhang", "wrong") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, a, "zhang", "zhang-password") == LoginOutcome::kOk);
    for (int i = 0; i < 4; ++i)
        CHECK(login(auth, a, "zhang", "wrong") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, a, "zhang", "zhang-password") == LoginOutcome::kOk);

    // 15 分钟没再失败，之前的不算连续。
    for (int i = 0; i < 4; ++i)
        CHECK(login(auth, a, "admin", "wrong") == LoginOutcome::kBadCredentials);
    clock.advance(minutes(16));
    r = oi::station::LoginResult{};
    CHECK(login(auth, a, "admin", "wrong", &r) == LoginOutcome::kBadCredentials);
    CHECK(r.locked_for_sec == 0);
    CHECK(login(auth, a, "admin", "admin-password") == LoginOutcome::kOk);

    // 不存在的名字也会锁（不暴露名字存不存在）。
    for (int i = 0; i < 5; ++i)
        CHECK(login(auth, a, "ghost", "x") == LoginOutcome::kBadCredentials);
    CHECK(login(auth, a, "ghost", "x") == LoginOutcome::kLockedOut);
}

// 读出账号文件，改一下再存回去（没改的账号哈希原样保留），把修改时间往后拨。
// 计数不能放在这里：每个 lambda 是一个新的实例，各有各的计数，每次都只拨一样多。
template <typename Fn>
void editUsers(const fs::path& path, Fn fn) {
    oi::station::UsersFile file;
    CHECK(oi::station::loadUsersFile(path.u8string(), &file).ok());
    fn(&file);
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());
    bumpWriteTime(path);
}

void testUsersFileChanges() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / "users.json";
    std::vector<TestUser> all = kUsers;
    all.push_back({"wang", Role::kViewer, "wang-password"});
    writeUsers(users, all);
    oi::station::Authenticator auth(authOptions(users, clock));
    CHECK(auth.loadUsers().ok());

    const auto login_token = [&](const std::string& name, const std::string& password) {
        oi::station::LoginResult r;
        CHECK(login(auth, "c", name, password, &r) == LoginOutcome::kOk);
        return r.token;
    };
    const std::string zhang = login_token("zhang", "zhang-password");
    const std::string li = login_token(u8"李四", u8"李四的密码-1234");
    const std::string admin = login_token("admin", "admin-password");
    const std::string wang = login_token("wang", "wang-password");

    // 改角色：zhang 的令牌作废，别人的照常；新登录拿到新角色。查令牌时最多每秒看一次文件。
    editUsers(users, [](oi::station::UsersFile* f) { f->find("zhang")->role = Role::kViewer; });
    CHECK(check(auth, zhang) == TokenCheck::kValid);  // 还没到一秒
    clock.advance(seconds(2));
    CHECK(check(auth, zhang) == TokenCheck::kInvalid);
    CHECK(check(auth, li) == TokenCheck::kValid && check(auth, admin) == TokenCheck::kValid &&
          check(auth, wang) == TokenCheck::kValid);
    oi::station::LoginResult r;
    CHECK(login(auth, "c", "zhang", "zhang-password", &r) == LoginOutcome::kOk);
    CHECK(r.identity.role == Role::kViewer);

    // 改密码：李四的令牌作废，旧密码不能登录。登录时总是重读文件。
    editUsers(users, [](oi::station::UsersFile* f) {
        CHECK(oi::station::hashPassword(u8"李四的新密码-5678", cheapParams(),
                                        &f->find(u8"李四")->password_hash)
                  .ok());
    });
    CHECK(login(auth, "c", u8"李四", u8"李四的密码-1234") == LoginOutcome::kBadCredentials);
    CHECK(check(auth, li) == TokenCheck::kInvalid);
    CHECK(login(auth, "c", u8"李四", u8"李四的新密码-5678") == LoginOutcome::kOk);

    // 删账号：admin 的令牌作废，不能再登录。
    editUsers(users, [](oi::station::UsersFile* f) {
        f->users.erase(
            std::remove_if(f->users.begin(), f->users.end(),
                           [](const oi::station::UserAccount& u) { return u.name == "admin"; }),
            f->users.end());
    });
    CHECK(login(auth, "c", "admin", "admin-password") == LoginOutcome::kBadCredentials);
    CHECK(check(auth, admin) == TokenCheck::kInvalid);
    CHECK(check(auth, wang) == TokenCheck::kValid);
    CHECK(auth.userCount() == 3);

    // 文件坏了：拒绝新的登录，已经发出的令牌照常能用；改好后恢复。
    const std::string good = readFile(users);
    std::error_code ec;
    writeFile(users, "{ broken");
    bumpWriteTime(users);
    CHECK(login(auth, "c", "wang", "wang-password") == LoginOutcome::kUsersFileInvalid);
    CHECK(auth.userCount() == 0);
    clock.advance(seconds(2));
    CHECK(check(auth, wang) == TokenCheck::kValid);
    writeFile(users, good);
    bumpWriteTime(users);
    CHECK(login(auth, "c", "wang", "wang-password") == LoginOutcome::kOk);
    CHECK(check(auth, wang) == TokenCheck::kValid);

    // 文件被删掉：同样拒绝新的登录。
    fs::remove(users, ec);
    CHECK(login(auth, "c", "wang", "wang-password") == LoginOutcome::kUsersFileInvalid);
    CHECK(check(auth, wang) == TokenCheck::kValid);
}

// 占住账号文件，别的打开都失败，时间和大小不变：杀毒软件、备份软件会这样。root 读什么都行，占不住。
struct HeldFile {
    explicit HeldFile(const fs::path& p) : path(p) {
#if defined(_WIN32)
        handle = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
#else
        fs::permissions(path, fs::perms::none);
#endif
    }
    ~HeldFile() {
#if defined(_WIN32)
        CloseHandle(handle);
#else
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
#endif
    }
    bool held() const { return !std::ifstream(path); }

    fs::path path;
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
#endif
};

// 一时读不了：能读以后马上又能登录，不用等文件再变。
void testUsersFileHeld() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / "users.json";
    std::vector<TestUser> all = kUsers;
    writeUsers(users, all);
    oi::station::Authenticator auth(authOptions(users, clock));
    CHECK(auth.loadUsers().ok());
    all.push_back({"li", Role::kAdmin, "li-password"});
    writeUsers(users, all);  // 文件变了，要重新读
    {
        const HeldFile file(users);
        if (!file.held()) return;
        CHECK(login(auth, "c", "li", "li-password") == LoginOutcome::kUsersFileInvalid);
    }
    CHECK(login(auth, "c", "li", "li-password") == LoginOutcome::kOk);
}

void testNoUsersFile() {
    FakeClock clock;
    oi::station::AuthOptions o;
    o.clock = clock.fn();
    oi::station::Authenticator none(o);
    CHECK(!none.hasUsersFile());
    CHECK(none.loadUsers().ok());
    CHECK(none.userCount() == 0);
    CHECK(login(none, "127.0.0.1", "zhang", "zhang-password") == LoginOutcome::kNoAccounts);

    TempDir dir;
    oi::station::Authenticator missing(authOptions(dir.path / "missing.json", clock));
    CHECK(missing.loadUsers().code() == StatusCode::kNotFound);
    const fs::path broken = dir.path / "broken.json";
    writeFile(broken, "{ broken");
    oi::station::Authenticator bad(authOptions(broken, clock));
    CHECK(bad.loadUsers().code() == StatusCode::kInvalidArgument);
    CHECK(login(bad, "c", "zhang", "zhang-password") == LoginOutcome::kUsersFileInvalid);
}

void testSessionLimit() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / "users.json";
    writeUsers(users, kUsers);
    oi::station::AuthOptions o = authOptions(users, clock);
    o.max_sessions = 3;
    o.token_lifetime = seconds(100);
    oi::station::Authenticator auth(o);
    CHECK(auth.loadUsers().ok());

    const auto login_token = [&] {
        oi::station::LoginResult r;
        CHECK(login(auth, "c", "zhang", "zhang-password", &r) == LoginOutcome::kOk);
        return r.token;
    };
    const std::string a = login_token();
    clock.advance(seconds(50));
    const std::string b = login_token();
    clock.advance(seconds(70));  // a 过期了，b 还有效
    const std::string c = login_token();
    CHECK(check(auth, a) == TokenCheck::kExpired);
    const std::string d = login_token();  // 满了：先丢过期的 a
    CHECK(check(auth, a) == TokenCheck::kInvalid);
    CHECK(check(auth, b) == TokenCheck::kValid);
    const std::string e = login_token();  // 再丢最早登录的 b
    CHECK(check(auth, b) == TokenCheck::kInvalid);
    CHECK(check(auth, c) == TokenCheck::kValid && check(auth, d) == TokenCheck::kValid &&
          check(auth, e) == TokenCheck::kValid);
}

void testBusyAndConcurrent() {
    TempDir dir;
    FakeClock clock;
    const fs::path users = dir.path / "users.json";
    writeUsers(users, kUsers);

    oi::station::AuthOptions busy_options = authOptions(users, clock);
    busy_options.max_pending_logins = 0;
    oi::station::Authenticator busy(busy_options);
    CHECK(busy.loadUsers().ok());
    CHECK(login(busy, "c", "zhang", "zhang-password") == LoginOutcome::kBusy);

    // 多个线程同时登录、查令牌、退出登录（用 ThreadSanitizer 跑时检查数据竞争）。
    oi::station::AuthOptions o = authOptions(users, clock);
    o.max_pending_logins = 1000;
    oi::station::Authenticator auth(o);
    CHECK(auth.loadUsers().ok());
    constexpr int kThreads = 8;
    constexpr int kRounds = 4;
    std::vector<std::vector<std::string>> tokens(kThreads);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            const TestUser& u = kUsers[static_cast<std::size_t>(t) % kUsers.size()];
            const std::string client = "10.0.0." + std::to_string(t);
            for (int i = 0; i < kRounds; ++i) {
                oi::station::LoginResult ok;
                if (auth.login(client, u.name, u.password, &ok) != LoginOutcome::kOk) {
                    ++failures;
                    continue;
                }
                tokens[static_cast<std::size_t>(t)].push_back(ok.token);
                oi::station::TokenIdentity id;
                if (auth.check(ok.token, &id) != TokenCheck::kValid || id.user != u.name) {
                    ++failures;
                }
                oi::station::LoginResult bad;
                if (auth.login(client, u.name, "wrong-password", &bad) !=
                    LoginOutcome::kBadCredentials) {
                    ++failures;
                }
                if (i % 2 == 1 && !auth.logout(ok.token, &id)) ++failures;
                clock.advance(milliseconds(10));
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK(failures == 0);
    std::set<std::string> unique;
    for (const auto& list : tokens) unique.insert(list.begin(), list.end());
    CHECK(unique.size() == static_cast<std::size_t>(kThreads * kRounds));
}

}  // namespace

int main() {
    testParseRfc3339();
    testFormatFileStamp();
    testParseBearerToken();
    testAuditLogFields();
    testAuditLogRead();
    testAuditLogRotation();
    testAuditLogWriteError();
    testLoginAndTokens();
    testLockout();
    testUsersFileChanges();
    testUsersFileHeld();
    testNoUsersFile();
    testSessionLimit();
    testBusyAndConcurrent();
    if (g_failures == 0) std::cout << "all tests passed (0 failures)\n";
    return g_failures;
}
