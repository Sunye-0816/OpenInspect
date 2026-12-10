// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务的界面静态文件（docs/api/service-api.md 3.9）和 oi_station --check 的自检请求：
// 1. 纯函数：界面路径的拆分（..、隐藏文件、Windows 上会指到别处的写法和设备名、不合法的 UTF-8）、
//    按扩展名的 Content-Type、哪些路径算接口的；
// 2. 在进程内起服务，界面目录里有 index.html、子目录、中文文件名，还有一个叫 api 的目录，
//    用 cpp-httplib 的客户端请求：文件和它的类型、单页应用的路由给 index.html、有扩展名的
//    找不到时 404、跳出目录和设备名 404、/api 下的不从界面目录给、HEAD、别的方法 405、
//    别的电脑不登录也能拿、Host 头照样查；没给界面目录时这些路径都是 404，界面目录不在时
//    服务不启动；
// 3. 自检：selfCheckAddress 的换法，requestServiceInfo 拿到服务信息，连不上、返回的不是服务信息时
//    报错。
// 退出码 = 失败的检查数。
#include <httplib.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "http_rules.h"
#include "run_test_support.h"
#include "self_check.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::station::StationServer;
using oi::station::StationServerOptions;

// ---------------------------------------------------------------------------
// 1. 纯函数
// ---------------------------------------------------------------------------

void testParseUiPath() {
    using oi::station::parseUiPath;
    using oi::station::UiPath;
    struct Good {
        std::string path;
        std::vector<std::string> segments;
        bool has_extension;
    };
    const Good good[] = {
        {"/", {}, false},
        {"/index.html", {"index.html"}, true},
        {"/assets/app.js", {"assets", "app.js"}, true},
        {"/runs/top", {"runs", "top"}, false},  // 单页应用的路由
        {"/assets/", {"assets"}, false},
        {"/v1.2/report", {"v1.2", "report"}, false},
        {"/v1.2/", {"v1.2"}, false},
        {"/中文.txt", {"中文.txt"}, true},
        {"/a b.txt", {"a b.txt"}, true},
        {"/a..b.js", {"a..b.js"}, true},
        {"/console.js", {"console.js"}, true},  // 不是设备名 CON
        {"/com10.js", {"com10.js"}, true},
        {"/nul1", {"nul1"}, false},
        {"/lpt", {"lpt"}, false},
    };
    for (const auto& g : good) {
        UiPath p;
        const bool ok = parseUiPath(g.path, &p);
        CHECK(ok);
        CHECK(p.segments == g.segments);
        CHECK(p.has_extension == g.has_extension);
        if (!ok || p.segments != g.segments || p.has_extension != g.has_extension) {
            std::cerr << "  (path " << g.path << ")\n";
        }
    }

    const std::string bad[] = {
        "",
        "index.html",
        "//",
        "//evil.example/x",
        "/a//b",
        "/.",
        "/..",
        "/../secret.txt",
        "/assets/../../secret.txt",
        "/./index.html",
        "/.git/config",
        "/assets/.env",
        "/index.html.",
        "/index.html ",
        "/a./b",
        "/assets\\..\\secret.txt",
        "/C:/Windows/win.ini",
        "/index.html::$DATA",
        std::string("/a\0b", 4),
        "/a\tb",
        "/a\x7f",
        "/CON",
        "/con.txt",
        "/Nul",
        "/aux.html",
        "/prn",
        "/COM1",
        "/com9.js",
        "/lpt1",
        "/LPT0.txt",
        "/conin$",
        "/CONOUT$",
        "/COM\xC2\xB9",
        "/lpt\xC2\xB3.js",
        "/con .txt",
        "/assets/nul",
        "/\xFF",
        "/\xC0\xAF",  // 过长编码的 '/'
        "/\xE4\xB8",  // 截断的“中”
    };
    for (const auto& b : bad) {
        UiPath p;
        const bool ok = parseUiPath(b, &p);
        CHECK(!ok);
        if (ok) std::cerr << "  (accepted " << b << ")\n";
    }
}

void testContentTypes() {
    using oi::station::uiContentType;
    CHECK(uiContentType("index.html") == "text/html; charset=utf-8");
    CHECK(uiContentType("INDEX.HTM") == "text/html; charset=utf-8");
    CHECK(uiContentType("app.4f2a9c.js") == "text/javascript; charset=utf-8");
    CHECK(uiContentType("worker.mjs") == "text/javascript; charset=utf-8");
    CHECK(uiContentType("style.css") == "text/css; charset=utf-8");
    CHECK(uiContentType("说明.txt") == "text/plain; charset=utf-8");
    CHECK(uiContentType("app.js.map") == "application/json");
    CHECK(uiContentType("logo.svg") == "image/svg+xml");
    CHECK(uiContentType("photo.JPEG") == "image/jpeg");
    CHECK(uiContentType("font.woff2") == "font/woff2");
    CHECK(uiContentType("favicon.ico") == "image/x-icon");
    CHECK(uiContentType("model.onnx") == "application/octet-stream");
    CHECK(uiContentType("README") == "application/octet-stream");
}

void testApiPaths() {
    using oi::station::isApiPath;
    CHECK(isApiPath("/api"));
    CHECK(isApiPath("/api/"));
    CHECK(isApiPath("/api/v1/info"));
    CHECK(!isApiPath("/"));
    CHECK(!isApiPath("/apis"));
    CHECK(!isApiPath("/api-docs/index.html"));
    CHECK(!isApiPath("/assets/api/x.js"));
}

// ---------------------------------------------------------------------------
// 2. 起服务
// ---------------------------------------------------------------------------

const char kIndexHtml[] = "<!doctype html><title>OpenInspect</title><div id=\"root\"></div>\n";
const char kAppJs[] = "console.log('界面');\n";

// 检查返回的是界面的 index.html。
void checkIndex(const httplib::Result& res, const std::string& what) {
    const bool ok = res && res->status == 200 && res->body == kIndexHtml &&
                    res->get_header_value("Content-Type") == "text/html; charset=utf-8" &&
                    res->get_header_value("Cache-Control") == "no-store";
    CHECK(ok);
    if (!ok) {
        std::cerr << "  (" << what << ": "
                  << (res ? "HTTP " + std::to_string(res->status) + " " + res->body
                          : std::string("no response"))
                  << ")\n";
    }
}

void testServeFiles() {
    TempDir dir;
    const fs::path station_file = dir.path / fs::u8path("工位.json");
    writeStationFile(station_file, {station("top", "1")});
    const fs::path ui = dir.path / fs::u8path("界面");
    fs::create_directories(ui / "assets");
    fs::create_directories(ui / "api" / "v1");
    writeFile(ui / "index.html", kIndexHtml);
    writeFile(ui / "assets" / "app.js", kAppJs);
    writeFile(ui / fs::u8path("说明.txt"), "中文文件名\n");
    writeFile(ui / "assets" / "logo.unknown", "<script>alert(1)</script>");
    // 界面目录里叫 api 的目录不会盖住接口。
    writeFile(ui / "api" / "v1" / "info", "not the service information\n");
    writeFile(ui / "api" / "v1" / "nope", "not served\n");
    writeFile(dir.path / "secret.txt", "outside the user interface directory\n");

    std::atomic<bool> local{true};
    StationServerOptions options;
    options.station_file = station_file.u8string();
    options.ui_dir = ui.u8string();
    options.is_local = [&local](const std::string&) { return local.load(); };
    StationServer server(testRegistry(), options);
    const oi::Status st = server.start("127.0.0.1", 0);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << "  start failed: " << st.message() << "\n";
        return;
    }
    httplib::Client cli("127.0.0.1", server.port());
    cli.set_connection_timeout(5);
    cli.set_read_timeout(10);

    // 文件和它的类型。不缓存（第 1 节），不让浏览器按内容猜类型。
    auto res = cli.Get("/");
    checkIndex(res, "/");
    if (res) CHECK(res->get_header_value("X-Content-Type-Options") == "nosniff");
    checkIndex(cli.Get("/index.html"), "/index.html");
    res = cli.Get("/assets/app.js");
    CHECK(res && res->status == 200 && res->body == kAppJs);
    if (res) {
        CHECK(res->get_header_value("Content-Type") == "text/javascript; charset=utf-8");
        CHECK(res->get_header_value("Cache-Control") == "no-store");
        CHECK(res->get_header_value("X-Content-Type-Options") == "nosniff");
    }
    res = cli.Get("/说明.txt");  // 客户端按 UTF-8 编码路径，服务按 UTF-8 打开文件
    CHECK(res && res->status == 200 && res->body == "中文文件名\n");
    if (res) CHECK(res->get_header_value("Content-Type") == "text/plain; charset=utf-8");
    res = cli.Get("/assets/logo.unknown");
    CHECK(res && res->status == 200);
    if (res) CHECK(res->get_header_value("Content-Type") == "application/octet-stream");

    // 单页应用的路由：找不到、最后一段没有扩展名的给 index.html，目录也一样。
    for (const char* path :
         {"/runs/top", "/stations/top/flow", "/assets", "/assets/", "/v1.2/report", "/a.b/"}) {
        checkIndex(cli.Get(path), path);
    }
    // 有扩展名的找不到时 404。
    checkError(cli.Get("/missing.js"), 404, "NotFound", "", "missing file with an extension");
    checkError(cli.Get("/assets/missing.css"), 404, "NotFound", "", "missing asset");

    // 跳出界面目录、隐藏文件、Windows 上会指到别处的写法和设备名都是 404，不给 index.html。
    // 用不编码路径的客户端原样发出去，服务先解码再检查。
    httplib::Client raw("127.0.0.1", server.port());
    raw.set_path_encode(false);
    raw.set_connection_timeout(5);
    raw.set_read_timeout(10);
    for (const char* path :
         {"/../secret.txt", "/assets/../../secret.txt", "/%2e%2e/secret.txt",
          "/assets/..%2F..%2Fsecret.txt", "/..%5Csecret.txt", "/assets%5C..%5C..%5Csecret.txt",
          "/.hidden", "/CON", "/com1", "/nul.txt", "/%00", "/%FF", "/index.html.", "/index.html%20",
          "/index.html::$DATA", "//index.html"}) {
        checkError(raw.Get(path), 404, "NotFound", "", path);
    }

    // /api 下面的是接口，不从界面目录给。
    res = cli.Get("/api/v1/info");
    CHECK(res && res->status == 200 && parseBody(res)["service"] == "oi_station");
    checkError(cli.Get("/api/v1/nope"), 404, "NotFound", "", "unknown api resource");
    checkError(cli.Get("/api"), 404, "NotFound", "", "/api itself");
    checkError(cli.Post("/api/v1/nope", "{}", "application/json"), 404, "NotFound", "",
               "POST on an unknown api resource");

    // HEAD 只给头。
    res = cli.Head("/assets/app.js");
    CHECK(res && res->status == 200 && res->body.empty());
    if (res) {
        CHECK(res->get_header_value("Content-Length") == std::to_string(sizeof(kAppJs) - 1));
    }

    // 静态文件只能 GET 和 HEAD。
    res = cli.Post("/index.html", "{}", "application/json");
    checkError(res, 405, "InvalidArgument", "method_not_allowed", "POST on a file");
    if (res) CHECK(res->get_header_value("Allow") == "GET, HEAD");
    res = cli.Delete("/runs/top");
    checkError(res, 405, "InvalidArgument", "method_not_allowed", "DELETE on a route");
    if (res) CHECK(res->get_header_value("Allow") == "GET, HEAD");
    res = cli.Post("/api/v1/info", "{}", "application/json");
    checkError(res, 405, "InvalidArgument", "method_not_allowed", "POST on the info resource");
    if (res) CHECK(res->get_header_value("Allow") == "GET, HEAD");

    // 别的电脑来的不登录也能拿界面的文件，接口照样要登录。
    local = false;
    checkIndex(cli.Get("/"), "/ from another computer");
    res = cli.Get("/assets/app.js");
    CHECK(res && res->status == 200 && res->body == kAppJs);
    checkError(cli.Get("/api/v1/registry"), 401, "Unauthenticated", "login_required",
               "the registry from another computer");
    local = true;

    // 3.10：Host 头照样查。
    checkError(cli.Get("/", httplib::Headers{{"Host", "evil.example"}}), 403, "PermissionDenied",
               "host_not_allowed", "DNS rebinding host on a file");

    // 文件随时从磁盘上读：删掉以后 404；index.html 也没有时单页应用的路由也是 404。
    fs::remove(ui / "assets" / "app.js");
    checkError(cli.Get("/assets/app.js"), 404, "NotFound", "", "deleted file");
    fs::remove(ui / "index.html");
    checkError(cli.Get("/"), 404, "NotFound", "", "/ without index.html");
    checkError(cli.Get("/runs/top"), 404, "NotFound", "", "route without index.html");

    server.stop();
}

void testWithoutUiDir() {
    TempDir dir;
    const fs::path station_file = dir.path / fs::u8path("工位.json");
    writeStationFile(station_file, {station("top", "1")});
    writeFile(dir.path / "index.html", kIndexHtml);

    StationServerOptions options;
    options.station_file = station_file.u8string();
    StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    cli.set_connection_timeout(5);
    cli.set_read_timeout(10);
    for (const char* path : {"/", "/index.html", "/runs/top"}) {
        checkError(cli.Get(path), 404, "NotFound", "", path);
    }
    checkError(cli.Post("/index.html", "{}", "application/json"), 404, "NotFound", "",
               "POST without a user interface");
    auto res = cli.Get("/api/v1/info");
    CHECK(res && res->status == 200);
    server.stop();

    // 界面目录不在、或者不是目录时不启动。
    for (const fs::path& ui : {dir.path / fs::u8path("没有"), dir.path / "index.html"}) {
        options.ui_dir = ui.u8string();
        StationServer bad(testRegistry(), options);
        const oi::Status st = bad.start("127.0.0.1", 0);
        CHECK(st.code() == oi::StatusCode::kNotFound);
        CHECK(st.message().find("user interface directory not found") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// 3. 自检
// ---------------------------------------------------------------------------

void testSelfCheck() {
    using oi::station::requestServiceInfo;
    using oi::station::selfCheckAddress;
    CHECK(selfCheckAddress("0.0.0.0") == "127.0.0.1");
    CHECK(selfCheckAddress("::") == "::1");
    CHECK(selfCheckAddress("localhost") == "127.0.0.1");
    CHECK(selfCheckAddress("127.0.0.1") == "127.0.0.1");
    CHECK(selfCheckAddress("192.168.1.20") == "192.168.1.20");

    TempDir dir;
    const fs::path station_file = dir.path / fs::u8path("工位.json");
    writeStationFile(station_file, {station("top", "1")});
    StationServerOptions options;
    options.station_file = station_file.u8string();
    StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();
    std::string body;
    oi::Status st = requestServiceInfo("127.0.0.1", port, &body);
    CHECK(st.ok());
    if (!st.ok()) std::cerr << "  self check failed: " << st.message() << "\n";
    Json info = Json::parse(body, nullptr, false);
    CHECK(info.is_object());
    if (info.is_object()) {
        CHECK(info["service"] == "oi_station");
        CHECK(info["station_file_name"] == "运行测试");
    }
    server.stop();

    // 服务停了：连不上，*body 不动。
    body = "unchanged";
    st = requestServiceInfo("127.0.0.1", port, &body);
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(body == "unchanged");

    // 端口上是别的服务：返回的不是 oi_station 的服务信息，或者状态码不是 200。
    std::atomic<int> mode{0};
    httplib::Server other;
    other.Get("/api/v1/info", [&mode](const httplib::Request&, httplib::Response& res) {
        if (mode.load() == 0) {
            res.set_content(R"({"service": "other", "api_version": 1})", "application/json");
        } else if (mode.load() == 1) {
            res.set_content("not json", "text/plain");
        } else {
            res.status = 503;
            res.set_content(R"({"error": {}})", "application/json");
        }
    });
    const int other_port = other.bind_to_any_port("127.0.0.1");
    CHECK(other_port > 0);
    std::thread thread([&other] { other.listen_after_bind(); });
    other.wait_until_ready();
    for (int m = 0; m < 3; ++m) {
        mode = m;
        st = requestServiceInfo("127.0.0.1", other_port, &body);
        CHECK(st.code() == oi::StatusCode::kInternal);
        CHECK(body == "unchanged");
    }
    other.stop();
    thread.join();
}

}  // namespace

int main() {
    testParseUiPath();
    testContentTypes();
    testApiPaths();
    testServeFiles();
    testWithoutUiDir();
    testSelfCheck();
    const int failures = g_failures.load();
    if (failures == 0) std::cout << "all tests passed (0 failures)\n";
    return failures;
}
