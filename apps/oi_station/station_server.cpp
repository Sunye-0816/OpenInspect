// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "station_server.h"

#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "http_rules.h"
#include "oi/plugin_api.h"
#include "oi/station.h"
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

// 发请求的是谁。还没有登录功能：服务只监听本机，来的都按 viewer。
struct Identity {
    Access role = Access::kViewer;
    std::string client;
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

    Impl(const Registry& r, StationServerOptions o) : registry(r), options(std::move(o)) {}

    const Registry& registry;
    const StationServerOptions options;
    httplib::Server http;
    std::vector<Route> routes;
    std::thread thread;
    // 进到插件里的查询（创建推理后端和相机驱动、查找相机）一次只做一个，插件不用考虑并发。
    std::mutex plugin_mutex;
    std::string started_at;
    int port = 0;
    bool started = false;

    void setup();
    void addRoute(const std::string& method, const std::string& pattern, Access access,
                  Handler handler);
    const Route* findRoute(const Request& req) const;
    std::vector<std::string> methodsForPath(const std::string& path) const;
    Identity identify(const Request& req) const;
    bool authorize(const Route& route, const Request& req, Response& res, Identity* who) const;
    void dispatch(std::size_t index, const Request& req, Response& res);

    void getInfo(const Request& req, Response& res, const Identity& who);
    void getRegistry(const Request& req, Response& res, const Identity& who);
    void getCameras(const Request& req, Response& res, const Identity& who);
};

void StationServer::Impl::setup() {
    addRoute("GET", "/api/v1/info", Access::kPublic, &Impl::getInfo);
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

    // 找到资源以后、读正文以前检查身份和 Content-Type，被拒的请求不用先收下正文。
    http.set_pre_request_handler([this](const Request& req, Response& res) {
        const Route* route = findRoute(req);
        if (route == nullptr) return HandlerResponse::Unhandled;
        Identity who;
        return authorize(*route, req, res, &who) ? HandlerResponse::Unhandled
                                                 : HandlerResponse::Handled;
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

Identity StationServer::Impl::identify(const Request& req) const {
    Identity who;
    who.role = Access::kViewer;
    who.client = req.remote_addr;
    return who;
}

bool StationServer::Impl::authorize(const Route& route, const Request& req, Response& res,
                                    Identity* who) const {
    *who = identify(req);
    if (route.access != Access::kPublic &&
        static_cast<int>(who->role) < static_cast<int>(route.access)) {
        sendError(res,
                  {403, "PermissionDenied", "",
                   std::string("this request needs the ") + accessName(route.access) + " role"});
        return false;
    }
    if (hasBody(req) && !isJsonContentType(req.get_header_value("Content-Type"))) {
        sendError(res, {415, "InvalidArgument", "", "the request body must be application/json"});
        return false;
    }
    return true;
}

void StationServer::Impl::dispatch(std::size_t index, const Request& req, Response& res) {
    const Route& route = routes[index];
    Identity who;
    if (!authorize(route, req, res, &who)) return;
    (this->*route.handler)(req, res, who);
}

void StationServer::Impl::getInfo(const Request&, Response& res, const Identity&) {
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
    j["login_required"] = false;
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
    impl_->started_at = formatLocalTime(std::chrono::system_clock::now());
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
}

}  // namespace station
}  // namespace oi
