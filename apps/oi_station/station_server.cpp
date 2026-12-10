// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "station_server.h"

#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "audit_log.h"
#include "auth.h"
#include "http_rules.h"
#include "oi/plugin_api.h"
#include "oi/station.h"
#include "password_hash.h"
#include "time_text.h"

#ifndef OI_STATION_VERSION
#error "OI_STATION_VERSION must be defined by CMake"
#endif

namespace oi {
namespace station {
namespace {

using httplib::Request;
using httplib::Response;
using HandlerResponse = httplib::Server::HandlerResponse;

constexpr int kApiVersion = 1;
constexpr std::size_t kMaxBodyBytes = std::size_t{8} * 1024 * 1024;  // 第 1 节：正文最大 8 MiB
// 审计日志里登录用的名字最多记这么多字节：合规的名字（最多 32 个字符）都放得下，乱填的长名字截断。
constexpr std::size_t kMaxAuditNameBytes = 128;
// 审计日志 GET /api/v1/audit 的 limit（第 2 节）。
constexpr std::size_t kDefaultAuditLimit = 100;
constexpr std::size_t kMaxAuditLimit = 1000;
// pre_request_handler 查好的身份放在 Response::user_data 里的这个键下面，交给资源的处理函数。
constexpr char kIdentityKey[] = "oi_station.identity";

// 角色从低到高。kPublic 表示不用登录（第 3 节的表）。
enum class Access { kPublic = 0, kViewer = 1, kEngineer = 2, kAdmin = 3 };

const char* accessName(Access a) {
    switch (a) {
        case Access::kPublic:
            return "public";
        case Access::kViewer:
            return "viewer";
        case Access::kEngineer:
            return "engineer";
        case Access::kAdmin:
            return "admin";
    }
    return "?";
}

Access accessFor(Role role) { return static_cast<Access>(static_cast<int>(role)); }

// 发请求的是谁（第 2 节）。
struct Identity {
    std::string client;                                // 客户端地址
    bool local = false;                                // 从本机来的
    bool authenticated = false;                        // 带了有效的令牌
    std::string user;                                  // 登录的名字（authenticated 时）
    Role user_role = Role::kViewer;                    // 登录的角色（authenticated 时）
    std::chrono::system_clock::time_point expires_at;  // 令牌的有效期（authenticated 时）
    // 能看、能改什么：登录的角色；本机来的没带令牌时为 viewer；别的电脑来的没登录、令牌不对时
    // 为 kPublic（只能用不用登录的资源）。
    Access access = Access::kPublic;
    // 带了令牌但不对、过期时为 "token_invalid"、"token_expired"，要登录的资源返回 401。
    std::string token_error;
};

struct ApiError {
    int http_status = 500;
    std::string code = "Internal";
    std::string reason;
    std::string message;
};

void sendJson(Response& res, int http_status, const Json& body) {
    res.status = http_status;
    res.set_content(dumpJson(body), "application/json");
}

void sendError(Response& res, const ApiError& e) {
    sendJson(res, e.http_status, errorBody(e.code, e.reason, e.message));
}

// 401 都带 WWW-Authenticate 头（RFC 6750）。
void sendUnauthenticated(Response& res, const std::string& reason, const std::string& message) {
    const bool bad_token = reason == "token_invalid" || reason == "token_expired";
    res.set_header("WWW-Authenticate", bad_token ? "Bearer error=\"invalid_token\"" : "Bearer");
    sendError(res, {401, "Unauthenticated", reason, message});
}

// 截到最多 max_bytes 字节，不切断 UTF-8 字符。
std::string truncateUtf8(const std::string& s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
    return s.substr(0, end);
}

// Authorization 头里的令牌：只有一个 Authorization 头、写成 "Bearer <令牌>" 时返回 true。
bool bearerToken(const Request& req, std::string* token) {
    return req.get_header_value_count("Authorization") == 1 &&
           parseBearerToken(req.get_header_value("Authorization"), token);
}

// 查询参数里的整数，只认 1~9 位十进制数字。
bool parseQueryCount(const std::string& text, std::size_t* out) {
    if (text.empty() || text.size() > 9) return false;
    std::size_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<std::size_t>(c - '0');
    }
    *out = value;
    return true;
}

// HTTP 库自己拒绝的请求（请求行或头不对、正文太大、网址太长等）对应的错误码。
const char* codeForHttpStatus(int http_status) {
    switch (http_status) {
        case 401:
            return "Unauthenticated";
        case 403:
            return "PermissionDenied";
        case 404:
            return "NotFound";
        case 409:
        case 412:
        case 428:
            return "FailedPrecondition";
        case 429:
            return "TooManyRequests";
        case 503:
            return "Unavailable";
        case 504:
            return "DeadlineExceeded";
        default:
            break;
    }
    return http_status < 500 ? "InvalidArgument" : "Internal";
}

bool hasBody(const Request& req) {
    return req.get_header_value_u64("Content-Length") > 0 || req.has_header("Transfer-Encoding");
}

std::string joinComma(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) {
        if (!out.empty()) out += ", ";
        out += item;
    }
    return out;
}

}  // namespace

struct StationServer::Impl {
    using Handler = void (Impl::*)(const Request&, Response&, const Identity&);

    struct Route {
        std::string method;   // GET、POST、PUT、DELETE；HEAD 按 GET 处理
        std::string pattern;  // 例如 "/api/v1/info"，":名字" 段匹配一段路径
        Access access;
        Handler handler;
    };

    Impl(const Registry& r, StationServerOptions o)
        : registry(r), options(std::move(o)), auth(authOptionsFor(options)) {
        if (!options.data_dir.empty()) {
            audit = std::make_unique<AuditLog>(options.data_dir, AuditLog::kDefaultMaxBytes,
                                               options.clock);
        }
    }

    static AuthOptions authOptionsFor(const StationServerOptions& o) {
        AuthOptions a;
        a.users_file = o.users_file;
        a.clock = o.clock;
        a.token_lifetime = o.token_lifetime;
        return a;
    }

    const Registry& registry;
    const StationServerOptions options;
    Authenticator auth;
    std::unique_ptr<AuditLog> audit;  // 没有数据目录时为空
    httplib::Server http;
    std::vector<Route> routes;
    std::thread thread;
    // 进到插件里的查询（创建推理后端和相机驱动、查找相机）一次只做一个，插件不用考虑并发。
    std::mutex plugin_mutex;
    std::string started_at;
    int port = 0;
    bool started = false;
    bool stopped = false;

    std::chrono::system_clock::time_point now() const {
        return options.clock ? options.clock() : std::chrono::system_clock::now();
    }

    void setup();
    void addRoute(const std::string& method, const std::string& pattern, Access access,
                  Handler handler);
    const Route* findRoute(const Request& req) const;
    std::vector<std::string> methodsForPath(const std::string& path) const;
    Identity identify(const Request& req);
    bool authorize(const Route& route, const Request& req, Response& res, Identity* who);
    void dispatch(std::size_t index, const Request& req, Response& res);

    // 审计日志里“谁做的”：登录了写名字和角色，没登录为 null。
    static AuditRecord auditRecord(const Identity& who, const std::string& action,
                                   const std::string& target);
    // 写一条审计日志；写不了时只在标准错误输出上报告，请求照常处理。
    void writeAudit(const AuditRecord& record);

    void getInfo(const Request& req, Response& res, const Identity& who);
    void postLogin(const Request& req, Response& res, const Identity& who);
    void postLogout(const Request& req, Response& res, const Identity& who);
    void getMe(const Request& req, Response& res, const Identity& who);
    void getAudit(const Request& req, Response& res, const Identity& who);
    void getRegistry(const Request& req, Response& res, const Identity& who);
    void getCameras(const Request& req, Response& res, const Identity& who);
};

void StationServer::Impl::setup() {
    addRoute("GET", "/api/v1/info", Access::kPublic, &Impl::getInfo);
    addRoute("POST", "/api/v1/auth/login", Access::kPublic, &Impl::postLogin);
    addRoute("POST", "/api/v1/auth/logout", Access::kPublic, &Impl::postLogout);
    addRoute("GET", "/api/v1/auth/me", Access::kViewer, &Impl::getMe);
    addRoute("GET", "/api/v1/audit", Access::kEngineer, &Impl::getAudit);
    addRoute("GET", "/api/v1/registry", Access::kViewer, &Impl::getRegistry);
    addRoute("GET", "/api/v1/cameras", Access::kViewer, &Impl::getCameras);

    http.set_payload_max_length(kMaxBodyBytes);

    // 同一个端口不能被第二个进程绑上：macOS、Linux 上 cpp-httplib 默认用的 SO_REUSEPORT
    // 允许两个进程 同时监听（Linux 还会把连接分给两边），Windows 上的 SO_REUSEADDR
    // 允许别的程序抢端口。
    http.set_socket_options([](socket_t sock) {
#if defined(_WIN32)
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    });

    // 3.10：每个请求（包括静态文件和找不到的路径）先查 Host 头，挡 DNS 重绑定。
    http.set_pre_routing_handler([this](const Request& req, Response& res) {
        if (isAllowedHost(req.get_header_value("Host"), options.allowed_hosts)) {
            return HandlerResponse::Unhandled;
        }
        sendError(res, {403, "PermissionDenied", "host_not_allowed",
                        "Host must be an IP address, localhost or a host name allowed at startup"});
        return HandlerResponse::Handled;
    });

    // 找到资源以后、读正文以前检查身份和 Content-Type，被拒的请求不用先收下正文。查好的身份交给
    // 资源的处理函数（dispatch），一个请求只查一次令牌。
    http.set_pre_request_handler([this](const Request& req, Response& res) {
        const Route* route = findRoute(req);
        if (route == nullptr) return HandlerResponse::Unhandled;
        Identity who;
        if (!authorize(*route, req, res, &who)) return HandlerResponse::Handled;
        res.user_data.set(kIdentityKey, std::move(who));
        return HandlerResponse::Unhandled;
    });

    // 资源自己没写正文的错误（找不到资源、HTTP 库拒绝的请求）都换成第 1 节的错误格式。
    http.set_error_handler([this](const Request& req, Response& res) {
        if (!res.body.empty()) return HandlerResponse::Unhandled;
        if (res.status == 404) {
            const std::vector<std::string> methods = methodsForPath(req.path);
            if (!methods.empty()) {
                res.set_header("Allow", joinComma(methods));
                sendError(res, {405, "InvalidArgument", "method_not_allowed",
                                req.method + " is not allowed on " + req.path});
            } else {
                sendError(res, {404, "NotFound", "", "no such resource: " + req.path});
            }
            return HandlerResponse::Handled;
        }
        sendError(res, {res.status, codeForHttpStatus(res.status), "",
                        httplib::status_message(res.status)});
        return HandlerResponse::Handled;
    });

    http.set_exception_handler([](const Request& req, Response& res, std::exception_ptr ep) {
        std::string what = "unknown exception";
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        std::cerr << "[oi_station] internal error on " << req.method << " " << req.path << ": "
                  << what << "\n";
        sendError(res, {500, "Internal", "", "internal error, see the service log"});
    });

    // 第 1 节：返回都不让缓存。
    http.set_post_routing_handler(
        [](const Request&, Response& res) { res.set_header("Cache-Control", "no-store"); });
}

void StationServer::Impl::addRoute(const std::string& method, const std::string& pattern,
                                   Access access, Handler handler) {
    routes.push_back({method, pattern, access, handler});
    const std::size_t index = routes.size() - 1;
    auto fn = [this, index](const Request& req, Response& res) { dispatch(index, req, res); };
    if (method == "GET") {
        http.Get(pattern, fn);
    } else if (method == "POST") {
        http.Post(pattern, fn);
    } else if (method == "PUT") {
        http.Put(pattern, fn);
    } else if (method == "DELETE") {
        http.Delete(pattern, fn);
    }
}

const StationServer::Impl::Route* StationServer::Impl::findRoute(const Request& req) const {
    const std::string method = req.method == "HEAD" ? "GET" : req.method;
    for (const auto& route : routes) {
        if (route.method == method && route.pattern == req.matched_route) return &route;
    }
    return nullptr;
}

std::vector<std::string> StationServer::Impl::methodsForPath(const std::string& path) const {
    std::vector<std::string> methods;
    for (const auto& route : routes) {
        if (!matchPathPattern(route.pattern, path)) continue;
        methods.push_back(route.method);
        if (route.method == "GET") methods.push_back("HEAD");
    }
    return methods;
}

Identity StationServer::Impl::identify(const Request& req) {
    Identity who;
    who.client = req.remote_addr;
    who.local = options.is_local ? options.is_local(who.client) : isLoopbackAddress(who.client);
    if (!req.has_header("Authorization")) {
        if (who.local) who.access = Access::kViewer;
        return who;
    }
    std::string token;
    TokenIdentity id;
    const TokenCheck check =
        bearerToken(req, &token) ? auth.check(token, &id) : TokenCheck::kInvalid;
    switch (check) {
        case TokenCheck::kValid:
            who.authenticated = true;
            who.user = id.user;
            who.user_role = id.role;
            who.expires_at = id.expires_at;
            who.access = accessFor(id.role);
            break;
        case TokenCheck::kExpired:
            who.token_error = "token_expired";
            break;
        case TokenCheck::kInvalid:
            who.token_error = "token_invalid";
            break;
    }
    return who;
}

bool StationServer::Impl::authorize(const Route& route, const Request& req, Response& res,
                                    Identity* who) {
    *who = identify(req);
    if (route.access != Access::kPublic) {
        // 带了令牌但不对时，本机来的也返回 401，不悄悄当成 viewer，界面才知道该重新登录。
        if (who->token_error == "token_expired") {
            sendUnauthenticated(res, who->token_error, "the token has expired, log in again");
            return false;
        }
        if (!who->token_error.empty()) {
            sendUnauthenticated(res, who->token_error,
                                "unknown token (logged out, or the service restarted), log in "
                                "again");
            return false;
        }
        if (who->access == Access::kPublic) {
            sendUnauthenticated(res, "login_required",
                                "requests from other computers need to log in first");
            return false;
        }
        if (static_cast<int>(who->access) < static_cast<int>(route.access)) {
            sendError(
                res, {403, "PermissionDenied", "",
                      std::string("this request needs the ") + accessName(route.access) + " role"});
            return false;
        }
    }
    if (hasBody(req) && !isJsonContentType(req.get_header_value("Content-Type"))) {
        sendError(res, {415, "InvalidArgument", "", "the request body must be application/json"});
        return false;
    }
    return true;
}

void StationServer::Impl::dispatch(std::size_t index, const Request& req, Response& res) {
    const Route& route = routes[index];
    if (const Identity* checked = res.user_data.get<Identity>(kIdentityKey)) {
        const Identity who = *checked;
        (this->*route.handler)(req, res, who);
        return;
    }
    // pre_request_handler 总会先跑；万一没跑过就在这里再查一次。
    Identity who;
    if (!authorize(route, req, res, &who)) return;
    (this->*route.handler)(req, res, who);
}

AuditRecord StationServer::Impl::auditRecord(const Identity& who, const std::string& action,
                                             const std::string& target) {
    AuditRecord record;
    record.action = action;
    record.target = target;
    if (who.authenticated) {
        record.user = who.user;
        record.role = who.user_role;
    }
    record.client = who.client;
    return record;
}

void StationServer::Impl::writeAudit(const AuditRecord& record) {
    if (!audit) return;
    const Status st = audit->append(record);
    if (!st.ok()) std::cerr << "[oi_station] " << st.message() << "\n";
}

void StationServer::Impl::getInfo(const Request&, Response& res, const Identity& who) {
    // 每次都读磁盘上现在的工位文件；读不了或格式不对时名字为空，服务照常回答。
    StationFile station_file;
    const std::string name =
        loadStationFile(options.station_file, &station_file).ok() ? station_file.name : "";
    Json j;
    j["service"] = "oi_station";
    j["service_version"] = OI_STATION_VERSION;
    j["api_version"] = kApiVersion;
    j["plugin_abi_version"] = OI_PLUGIN_ABI_VERSION;
    j["started_at"] = started_at;
    j["station_file_name"] = name;
    // 本机来的不登录也能看（按 viewer），别的电脑来的要带有效的令牌。
    j["login_required"] = !who.local && !who.authenticated;
    sendJson(res, 200, j);
}

void StationServer::Impl::postLogin(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("user") || !body.at("user").is_string() ||
        !body.contains("password") || !body.at("password").is_string()) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must be {\"user\": \"<name>\", \"password\": \"<password>\"}"});
        return;
    }
    const std::string user = body.at("user").get<std::string>();
    std::string password = body.at("password").get<std::string>();
    LoginResult result;
    const LoginOutcome outcome = auth.login(who.client, user, password, &result);
    wipeString(&password);

    // 核对过密码的登录（成功、名字或密码不对）和内部错误写审计日志。被锁住、排队太多、没有账号、
    // 账号文件坏了时没有核对密码，不写，免得被人反复请求刷满磁盘。
    AuditRecord record = auditRecord(who, "auth.login", truncateUtf8(user, kMaxAuditNameBytes));
    switch (outcome) {
        case LoginOutcome::kOk: {
            record.user = result.identity.user;
            record.role = result.identity.role;
            writeAudit(record);
            Json j;
            j["token"] = result.token;
            j["user"] = result.identity.user;
            j["role"] = roleName(result.identity.role);
            j["expires_at"] = formatLocalTime(result.identity.expires_at);
            sendJson(res, 200, j);
            return;
        }
        case LoginOutcome::kBadCredentials:
            record.result = "Unauthenticated";
            record.detail["reason"] = "bad_credentials";
            if (result.locked_for_sec > 0) record.detail["locked_for_sec"] = result.locked_for_sec;
            writeAudit(record);
            sendUnauthenticated(res, "bad_credentials", "wrong user name or password");
            return;
        case LoginOutcome::kLockedOut:
            res.set_header("Retry-After", std::to_string(result.retry_after_sec));
            sendError(res, {429, "TooManyRequests", "",
                            "too many failed logins with this name from this computer, try again "
                            "in " +
                                std::to_string(result.retry_after_sec) + " s"});
            return;
        case LoginOutcome::kNoAccounts:
            sendError(res, {409, "FailedPrecondition", "",
                            "the service was started without a users file (--users), nobody can "
                            "log in"});
            return;
        case LoginOutcome::kUsersFileInvalid:
            sendError(res, {503, "Unavailable", "",
                            "the users file cannot be read, see the service log"});
            return;
        case LoginOutcome::kBusy:
            res.set_header("Retry-After", "1");
            sendError(res, {503, "Unavailable", "", "too many logins at once, try again"});
            return;
        case LoginOutcome::kInternal:
            record.result = "Internal";
            writeAudit(record);
            sendError(res, {500, "Internal", "", "cannot create a token, see the service log"});
            return;
    }
}

void StationServer::Impl::postLogout(const Request& req, Response& res, const Identity& who) {
    // 没带令牌、令牌不对或过期都返回 204。只有有效的令牌写审计日志。
    std::string token;
    TokenIdentity id;
    if (bearerToken(req, &token) && auth.logout(token, &id)) {
        AuditRecord record = auditRecord(who, "auth.logout", id.user);
        record.user = id.user;
        record.role = id.role;
        writeAudit(record);
    }
    res.status = 204;
}

void StationServer::Impl::getMe(const Request&, Response& res, const Identity& who) {
    Json j;
    if (who.authenticated) {
        j["user"] = who.user;
        j["role"] = roleName(who.user_role);
        j["expires_at"] = formatLocalTime(who.expires_at);
    } else {
        j["user"] = nullptr;
        j["role"] = accessName(who.access);
        j["expires_at"] = nullptr;
    }
    j["client"] = who.client;
    sendJson(res, 200, j);
}

void StationServer::Impl::getAudit(const Request& req, Response& res, const Identity&) {
    std::size_t limit = kDefaultAuditLimit;
    if (req.has_param("limit") && (!parseQueryCount(req.get_param_value("limit"), &limit) ||
                                   limit < 1 || limit > kMaxAuditLimit)) {
        sendError(res, {400, "InvalidArgument", "", "limit must be an integer 1..1000"});
        return;
    }
    std::optional<std::chrono::system_clock::time_point> before;
    if (req.has_param("before")) {
        std::string text = req.get_param_value("before");
        // 查询参数里没编码的 '+' 会被解成空格，时区偏移 "+08:00" 就成了 " 08:00"。
        if (text.size() > 6 && text[text.size() - 6] == ' ') text[text.size() - 6] = '+';
        std::chrono::system_clock::time_point t;
        if (!parseRfc3339(text, &t)) {
            sendError(res, {400, "InvalidArgument", "",
                            "before must be an RFC 3339 time, e.g. 2026-12-10T13:05:00.000+08:00"});
            return;
        }
        before = t;
    }
    Json j;
    j["entries"] = Json::array();
    bool more = false;
    if (audit) {
        std::vector<Json> entries;
        const Status st = audit->readRecent(limit, before, &entries, &more);
        if (!st.ok()) {
            std::cerr << "[oi_station] " << st.message() << "\n";
            sendError(res, {500, "Internal", "", "cannot read the audit log, see the service log"});
            return;
        }
        for (auto& entry : entries) j["entries"].push_back(std::move(entry));
    }
    j["more"] = more;
    sendJson(res, 200, j);
}

void StationServer::Impl::getRegistry(const Request&, Response& res, const Identity&) {
    std::lock_guard<std::mutex> lock(plugin_mutex);
    sendJson(res, 200, registryToJson(registry));
}

void StationServer::Impl::getCameras(const Request&, Response& res, const Identity&) {
    std::lock_guard<std::mutex> lock(plugin_mutex);
    sendJson(res, 200, camerasToJson(registry));
}

StationServer::StationServer(const Registry& registry, StationServerOptions options)
    : impl_(std::make_unique<Impl>(registry, std::move(options))) {
    impl_->setup();
}

StationServer::~StationServer() { stop(); }

Status StationServer::start(const std::string& address, int port) {
    if (impl_->started) return Status(StatusCode::kFailedPrecondition, "server already started");
    if (port < 0 || port > 65535) {
        return Status(StatusCode::kInvalidArgument, "port must be 0..65535");
    }
    Status st = impl_->auth.loadUsers();
    if (!st.ok()) return st;
    // 第 2 节：监听本机以外的地址时必须有账号。
    const bool loopback = address == "localhost" || isLoopbackAddress(address);
    if (!loopback && impl_->auth.userCount() == 0) {
        return Status(StatusCode::kFailedPrecondition,
                      "listening on " + address +
                          " lets other computers connect, so it needs a users file with at least "
                          "one account (--users)");
    }
    int bound = -1;
    if (port == 0) {
        bound = impl_->http.bind_to_any_port(address);
    } else if (impl_->http.bind_to_port(address, port)) {
        bound = port;
    }
    if (bound <= 0) {
        return Status(StatusCode::kUnavailable, "cannot listen on " + address + " port " +
                                                    std::to_string(port) +
                                                    " (address not available or port in use)");
    }
    impl_->port = bound;
    impl_->started_at = formatLocalTime(impl_->now());
    if (impl_->audit) {
        // 写不了审计日志就不启动：之后的登录和改动也记不下来。
        AuditRecord record;
        record.action = "service.start";
        record.target = impl_->options.station_file;
        record.detail["address"] = address;
        record.detail["port"] = bound;
        record.detail["service_version"] = OI_STATION_VERSION;
        record.detail["users"] = impl_->auth.userCount();
        st = impl_->audit->append(record);
        if (!st.ok()) {
            impl_->http.stop();
            return st;
        }
    }
    impl_->started = true;
    Impl* impl = impl_.get();
    impl_->thread = std::thread([impl] { impl->http.listen_after_bind(); });
    impl_->http.wait_until_ready();
    return Status::Ok();
}

int StationServer::port() const { return impl_->port; }

void StationServer::stop() {
    impl_->http.stop();
    if (impl_->thread.joinable()) impl_->thread.join();
    if (impl_->started && !impl_->stopped) {
        impl_->stopped = true;
        AuditRecord record;
        record.action = "service.stop";
        record.target = impl_->options.station_file;
        impl_->writeAudit(record);
    }
}

}  // namespace station
}  // namespace oi
