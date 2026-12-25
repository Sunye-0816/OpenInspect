// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务 oi_station 骨架的测试（docs/api/service-api.md）：
// 1. 请求检查的纯函数：Host 头、本机地址、Content-Type、路径模板，时间的写法，注册表 JSON 里
//    给界面用的字段（label、side_effects、unit、choices、advanced），以及流程错误对应的节点；
// 2. 在进程内起服务（端口 0，由系统分配），用 cpp-httplib 的客户端调接口：服务信息（工位文件名每次
//    都重读）、注册表（示例插件）、相机列表（三个假相机驱动：正常、本机不能用、查找出错）；
// 3. 错误的格式和 HTTP 状态码：未知资源 404、方法不对 405、Host 不对 403、正文太大 413、
//    Content-Type 不对 415；每个返回都带 Cache-Control: no-store；HEAD 不带正文；
// 4. 第二个服务绑同一个端口必须失败（不能两个进程同时监听一个端口）；
// 5. 登录（第 2 节）：登录、me、退出、审计日志接口，本机和别的电脑（用 is_local 模拟）不带令牌时的
//    区别，令牌不对、过期、角色不够、失败次数太多，服务启动和退出的审计日志，监听别的地址要有账号。
// 退出码 = 失败的检查数。
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "api_json.h"
#include "http_rules.h"
#include "oi/camera.h"
#include "oi/plugin_api.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "password_hash.h"
#include "station_server.h"
#include "time_text.h"
#include "users_file.h"

#ifndef OI_TEST_PLUGIN_PATH
#error "OI_TEST_PLUGIN_PATH must be defined by CMake"
#endif

namespace {

namespace fs = std::filesystem;
using oi::station::Json;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// ---------------------------------------------------------------------------
// 假相机驱动
// ---------------------------------------------------------------------------

oi::CameraDriverInfo driverInfo(const std::string& name) {
    oi::CameraDriverInfo info;
    info.name = name;
    info.version = "1.0.0";
    info.license = "Apache-2.0";
    info.summary = "fake driver for oi_station tests";
    return info;
}

oi::CameraDeviceInfo device(const std::string& id, const std::string& transport,
                            const std::string& address) {
    oi::CameraDeviceInfo dev;
    dev.id = id;
    dev.vendor = "Fake";
    dev.model = "M-" + id;
    dev.serial = "S-" + id;
    dev.transport = transport;
    dev.address = address;
    return dev;
}

class FakeDriverBase : public oi::ICameraDriver {
public:
    oi::Status open(const oi::CameraOpenSpec&, std::unique_ptr<oi::ICamera>*) override {
        return oi::Status(oi::StatusCode::kUnavailable, "fake drivers cannot open cameras");
    }
};

// 能找到两台能用的相机，还有一台接上了但是打不开。
class TwoCamerasDriver final : public FakeDriverBase {
public:
    oi::CameraDriverInfo info() const override { return driverInfo("acquire.fake_two"); }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        out->push_back(device("1", "sim", ""));
        out->push_back(device("2", "gige", "192.168.1.20"));
        out->push_back(device("3", "usb3", ""));
        out->back().problem = oi::Status(oi::StatusCode::kFailedPrecondition, "no WinUSB driver");
        return oi::Status::Ok();
    }
};

// 本机没有它要的运行库。
class OffDriver final : public FakeDriverBase {
public:
    oi::CameraDriverInfo info() const override { return driverInfo("acquire.fake_off"); }
    bool available() const override { return false; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        return oi::Status::Ok();
    }
};

// 查找相机时出错，出错以前找到了一台。
class BrokenDriver final : public FakeDriverBase {
public:
    oi::CameraDriverInfo info() const override { return driverInfo("acquire.fake_broken"); }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        out->push_back(device("4", "cxp", ""));
        return oi::Status(oi::StatusCode::kInternal, "network interface went away");
    }
};

std::unique_ptr<oi::ICameraDriver> makeTwoCamerasDriver() {
    return std::make_unique<TwoCamerasDriver>();
}
std::unique_ptr<oi::ICameraDriver> makeOffDriver() { return std::make_unique<OffDriver>(); }
std::unique_ptr<oi::ICameraDriver> makeBrokenDriver() { return std::make_unique<BrokenDriver>(); }

// 写了界面用的各个字段的算子，只用来看注册表 JSON。
class UiFieldsOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.ui_fields";
        i.version = "1.0.0";
        i.license = "Apache-2.0";
        i.summary = "Operator with every UI field";
        i.label = "界面字段";
        i.side_effects = true;
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"count", "std::int64_t"}};
        const std::vector<oi::ParamChoice> mode_choices = {{"fast", "快"}, {"fine"}};
        oi::ParamDef sigma{"sigma", "Smoothing", 1.5, 0.3, 20.0, "平滑", "px"};
        sigma.advanced = true;
        i.params = {
            {"mode", "Mode", std::string("fast"), 0.0, 0.0, "模式", "", mode_choices},
            sigma,
        };
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::IOperator> makeUiFieldsOp() { return std::make_unique<UiFieldsOp>(); }

// 一个参数运行中能改，一个不能。
class NeedsStopOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.needs_stop";
        i.version = "1.0.0";
        i.license = "Apache-2.0";
        i.params = {{"model_path", "Model", std::string()}, {"threshold", "Threshold", 0.5}};
        i.params[0].needs_stop = true;
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::IOperator> makeNeedsStopOp() { return std::make_unique<NeedsStopOp>(); }

// ---------------------------------------------------------------------------
// 工具
// ---------------------------------------------------------------------------

// 每次运行一个新的临时目录（目录名带随机数，同一台机器同时跑几份测试也不会互相踩）。
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               fs::u8path("oi_station_测试_" + std::to_string(rd()) + std::to_string(rd()));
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

std::string stationJson(const std::string& name) {
    return std::string(R"({"format": "openinspect.station", "version": 1, "name": ")") + name +
           R"(", "stations": [{"id": "top", "flow": "flow.json",)"
           R"( "cameras": [{"driver": "acquire.fake_two", "id": "1"}]}]})";
}

Json parseBody(const httplib::Result& res) {
    if (!res) return Json();
    Json j = Json::parse(res->body, nullptr, false);
    return j.is_discarded() ? Json() : j;
}

// 检查一个错误返回：状态码、第 1 节的错误格式、不缓存。
void checkError(const httplib::Result& res, int http_status, const std::string& code,
                const std::string& reason, const std::string& what) {
    const int failures_before = g_failures;
    CHECK(res);
    if (!res) {
        std::cerr << "  (" << what << ": no response)\n";
        return;
    }
    CHECK(res->status == http_status);
    CHECK(res->get_header_value("Content-Type") == "application/json");
    CHECK(res->get_header_value("Cache-Control") == "no-store");
    Json j = parseBody(res);
    const bool shaped = j.is_object() && j.contains("error") && j["error"].is_object() &&
                        j["error"].contains("code") && j["error"].contains("message") &&
                        j["error"]["message"].is_string();
    CHECK(shaped);
    if (shaped) {
        CHECK(j["error"]["code"] == code);
        if (reason.empty()) {
            CHECK(!j["error"].contains("reason"));
        } else {
            CHECK(j["error"].contains("reason") && j["error"]["reason"] == reason);
        }
    }
    if (g_failures != failures_before) {
        std::cerr << "  (" << what << ": HTTP " << res->status << " " << res->body << ")\n";
    }
}

// 测试里的 JSON 都不用 const：非 const 的 operator[] 遇到缺的键给 null，不会是未定义行为。
Json* findByName(Json& array, const std::string& name) {
    if (!array.is_array()) return nullptr;
    for (auto& item : array) {
        if (item.is_object() && item.contains("name") && item["name"] == name) return &item;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 1. 纯函数
// ---------------------------------------------------------------------------

void testHttpRules() {
    using oi::station::isAllowedHost;
    const std::vector<std::string> none;
    const std::vector<std::string> extra = {"LINE1-PC"};
    CHECK(isAllowedHost("127.0.0.1", none));
    CHECK(isAllowedHost("127.0.0.1:8640", none));
    CHECK(isAllowedHost("192.168.1.10:8640", none));
    CHECK(isAllowedHost("localhost", none));
    CHECK(isAllowedHost("LocalHost:8640", none));
    CHECK(isAllowedHost("[::1]:8640", none));
    CHECK(isAllowedHost("[fe80::1]", none));
    CHECK(isAllowedHost("[::ffff:192.168.1.10]:80", none));
    CHECK(isAllowedHost("line1-pc:8640", extra));
    CHECK(!isAllowedHost("line1-pc:8640", none));
    CHECK(!isAllowedHost("", none));
    CHECK(!isAllowedHost("evil.example", none));
    CHECK(!isAllowedHost("evil.example:8640", extra));
    CHECK(!isAllowedHost("localhost.", none));
    CHECK(!isAllowedHost("127.0.0.1.evil.example", none));
    CHECK(!isAllowedHost("256.0.0.1", none));
    CHECK(!isAllowedHost("1.2.3", none));
    CHECK(!isAllowedHost("1.2.3.4.5", none));
    CHECK(!isAllowedHost("1234.0.0.1", none));
    CHECK(!isAllowedHost("127.0.0.1:", none));
    CHECK(!isAllowedHost("127.0.0.1:80x", none));
    CHECK(!isAllowedHost("[evil.example]", none));
    CHECK(!isAllowedHost("[::1", none));
    CHECK(!isAllowedHost("[::1]x", none));

    // 3.10：WebSocket 握手的 Origin 要和 Host 同源（主机不分大小写，端口按协议补上默认值），
    // 或者是启动参数另外允许的来源。
    using oi::station::isAllowedOrigin;
    const std::vector<std::string> dev = {"http://localhost:5173/"};
    CHECK(isAllowedOrigin("http://127.0.0.1:8640", "127.0.0.1:8640", false, none));
    CHECK(isAllowedOrigin("http://LocalHost:8640", "localhost:8640", false, none));
    CHECK(isAllowedOrigin("http://192.168.1.10", "192.168.1.10:80", false, none));
    CHECK(isAllowedOrigin("http://192.168.1.10:80", "192.168.1.10", false, none));
    CHECK(isAllowedOrigin("http://[::1]:8640", "[::1]:8640", false, none));
    CHECK(isAllowedOrigin("HTTP://line1-pc:8640", "LINE1-PC:8640", false, none));
    CHECK(isAllowedOrigin("http://localhost:5173", "127.0.0.1:8640", false, dev));
    CHECK(isAllowedOrigin("HTTP://LOCALHOST:5173", "127.0.0.1:8640", false, dev));
    CHECK(!isAllowedOrigin("http://localhost:5174", "127.0.0.1:8640", false, dev));
    CHECK(!isAllowedOrigin("http://127.0.0.1:8641", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://localhost:8640", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://evil.example", "127.0.0.1", false, none));
    CHECK(!isAllowedOrigin("https://192.168.1.10", "192.168.1.10", false, none));
    CHECK(!isAllowedOrigin("null", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://127.0.0.1:8640/x", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://user@127.0.0.1:8640", "127.0.0.1:8640", false, none));
    CHECK(!isAllowedOrigin("http://127.0.0.1:86400", "127.0.0.1:86400", false, none));
    CHECK(!isAllowedOrigin("ws://127.0.0.1:8640", "127.0.0.1:8640", false, none));

    using oi::station::isLoopbackAddress;
    CHECK(isLoopbackAddress("127.0.0.1"));
    CHECK(isLoopbackAddress("127.1.2.3"));
    CHECK(isLoopbackAddress("::1"));
    CHECK(isLoopbackAddress("::ffff:127.0.0.1"));
    CHECK(isLoopbackAddress("::FFFF:127.0.0.1"));
    CHECK(!isLoopbackAddress("128.0.0.1"));
    CHECK(!isLoopbackAddress("192.168.1.50"));
    CHECK(!isLoopbackAddress("::ffff:192.168.1.50"));
    CHECK(!isLoopbackAddress("0.0.0.0"));
    CHECK(!isLoopbackAddress("::"));
    CHECK(!isLoopbackAddress("localhost"));
    CHECK(!isLoopbackAddress(""));

    using oi::station::isJsonContentType;
    CHECK(isJsonContentType("application/json"));
    CHECK(isJsonContentType("Application/JSON; charset=utf-8"));
    CHECK(isJsonContentType(" application/json ;charset=UTF-8"));
    CHECK(!isJsonContentType("text/plain"));
    CHECK(!isJsonContentType("application/jsonx"));
    CHECK(!isJsonContentType(""));
    CHECK(oi::station::isMediaType("Application/Octet-Stream", "application/octet-stream"));
    CHECK(!oi::station::isMediaType("application/json", "application/octet-stream"));

    using oi::station::matchPathPattern;
    CHECK(matchPathPattern("/api/v1/info", "/api/v1/info"));
    CHECK(!matchPathPattern("/api/v1/info", "/api/v1/info/"));
    CHECK(!matchPathPattern("/api/v1/info", "/api/v1/infos"));
    CHECK(matchPathPattern("/api/v1/stations/:id/flow", "/api/v1/stations/top/flow"));
    CHECK(!matchPathPattern("/api/v1/stations/:id/flow", "/api/v1/stations//flow"));
    CHECK(!matchPathPattern("/api/v1/stations/:id/flow", "/api/v1/stations/a/b/flow"));
}

void testTimeText() {
    const std::regex rfc3339(R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}[+-]\d{2}:\d{2}$)");
    const std::string now = oi::station::formatLocalTime(std::chrono::system_clock::now());
    CHECK(std::regex_match(now, rfc3339));
    // 毫秒部分来自时间点本身，和时区无关。
    const std::string t = oi::station::formatLocalTime(
        std::chrono::system_clock::time_point(std::chrono::milliseconds(1765343100123LL)));
    CHECK(std::regex_match(t, rfc3339));
    CHECK(t.size() >= 23 && t.substr(19, 4) == ".123");
}

// 流程错误对应的节点（3.5 的 error.node）：核心的错误以 node "<ID>" 开头，前面可能有位置。
void testFlowErrorNode() {
    using oi::station::flowErrorNode;
    CHECK(flowErrorNode("line 12, column 30: node \"gauge\" parameter \"sigma\" must be between "
                        "0.3 and 20") == "gauge");
    CHECK(flowErrorNode("node \"locate_2\" (locate.shape_match): init failed: no template") ==
          "locate_2");
    CHECK(flowErrorNode("line 3, column 9: node \"a\": unknown operator \"x.y\"") == "a");
    // 不是哪个节点的错。
    CHECK(flowErrorNode("line 1, column 1: the flow needs at least one node").empty());
    CHECK(flowErrorNode("line 4, column 11: invalid node id \"1a\" (use letters, digits and '_', "
                        "not starting with a digit)")
              .empty());
    CHECK(flowErrorNode("the flow has a cycle; these nodes are on it or depend on it: \"a\"")
              .empty());
    CHECK(flowErrorNode("flow input \"input.image\" is missing").empty());
    // 节点名只出现在后面（不是错误的主语）时不算；格式不完整时不算。
    CHECK(flowErrorNode("unknown flow output \"node \"a\"\"").empty());
    CHECK(flowErrorNode("line 2: node \"a\" x").empty());
    CHECK(flowErrorNode("node \"\" x").empty());
    CHECK(flowErrorNode("node \"abc").empty());
    CHECK(flowErrorNode("").empty());
}

// 流程错误对应的参数名（3.30 的 error.param）和 paramNeedsStop 辅助函数。
void testFlowErrorParam() {
    using oi::station::flowErrorParam;
    using oi::station::paramNeedsStop;

    CHECK(flowErrorParam("line 12, column 30: node \"gauge\" parameter \"sigma\" must be between "
                         "0.3 and 20") == "sigma");
    CHECK(flowErrorParam("node \"count\" parameter \"max_count\" must be an integer") ==
          "max_count");
    // 算子 init() 报错、非参数错误或格式不完整时为空。
    CHECK(
        flowErrorParam("node \"locate_2\" (locate.shape_match): init failed: no template").empty());
    CHECK(flowErrorParam("line 3, column 9: node \"a\": unknown operator \"x.y\"").empty());
    CHECK(flowErrorParam("line 1, column 1: the flow needs at least one node").empty());
    CHECK(flowErrorParam("node \"a\" parameter \"\" must be int").empty());
    CHECK(flowErrorParam("node \"a\" parameter \"unclosed").empty());
    CHECK(flowErrorParam("unknown \"node \"a\" parameter \"x\"\"").empty());
    CHECK(flowErrorParam("").empty());

    oi::OperatorInfo normal_op;
    oi::OperatorInfo side_effect_op;
    side_effect_op.side_effects = true;
    oi::ParamDef normal_p;
    oi::ParamDef stop_p;
    stop_p.needs_stop = true;
    CHECK(!paramNeedsStop(normal_p, normal_op));
    CHECK(paramNeedsStop(stop_p, normal_op));
    CHECK(paramNeedsStop(normal_p, side_effect_op));
    CHECK(paramNeedsStop(stop_p, side_effect_op));
}

void testRegistryUiFields() {
    oi::Registry registry;
    CHECK(registry.add(&makeUiFieldsOp).ok());
    Json j = oi::station::registryToJson(registry);
    Json* op = findByName(j["operators"], "test.ui_fields");
    CHECK(op != nullptr);
    if (op == nullptr) return;
    CHECK((*op)["label"] == "界面字段");
    CHECK((*op)["side_effects"] == true);
    CHECK((*op)["inputs"].size() == 1 && (*op)["inputs"][0]["label"] == "图像");
    // 没写 label 时是空字符串，字段照样有。
    CHECK((*op)["outputs"].size() == 1 && (*op)["outputs"][0].contains("label") &&
          (*op)["outputs"][0]["label"] == "");

    Json* mode = findByName((*op)["params"], "mode");
    CHECK(mode != nullptr);
    if (mode != nullptr) {
        CHECK((*mode)["label"] == "模式");
        CHECK((*mode)["type"] == "std::string" && (*mode)["default"] == "fast");
        CHECK((*mode)["unit"] == "");
        CHECK((*mode)["choices"] ==
              Json::parse(R"([{"value": "fast", "label": "快"}, {"value": "fine", "label": ""}])"));
        CHECK((*mode)["advanced"] == false);
    }
    Json* sigma = findByName((*op)["params"], "sigma");
    CHECK(sigma != nullptr);
    if (sigma != nullptr) {
        CHECK((*sigma)["label"] == "平滑" && (*sigma)["unit"] == "px");
        CHECK((*sigma)["min"] == 0.3 && (*sigma)["max"] == 20.0);
        // 没有可选值时是空数组。
        CHECK((*sigma)["choices"].is_array() && (*sigma)["choices"].empty());
        CHECK((*sigma)["advanced"] == true);
        // 会影响外部的算子，参数都不能在运行中改。
        CHECK((*sigma)["needs_stop"] == true);
    }

    CHECK(registry.add(&makeNeedsStopOp).ok());
    j = oi::station::registryToJson(registry);
    op = findByName(j["operators"], "test.needs_stop");
    CHECK(op != nullptr);
    if (op == nullptr) return;
    Json* model_path = findByName((*op)["params"], "model_path");
    Json* threshold = findByName((*op)["params"], "threshold");
    CHECK(model_path != nullptr && (*model_path)["needs_stop"] == true);
    CHECK(threshold != nullptr && (*threshold)["needs_stop"] == false);
}

// ---------------------------------------------------------------------------
// 2~4. 在进程内起服务
// ---------------------------------------------------------------------------

void testInfo(httplib::Client& cli, const fs::path& station_file) {
    auto res = cli.Get("/api/v1/info");
    CHECK(res && res->status == 200);
    if (!res) return;
    CHECK(res->get_header_value("Content-Type") == "application/json");
    CHECK(res->get_header_value("Cache-Control") == "no-store");
    Json j = parseBody(res);
    CHECK(j.is_object());
    if (!j.is_object()) return;
    CHECK(j["service"] == "oi_station");
    CHECK(j["service_version"] == OI_STATION_VERSION);
    CHECK(j["api_version"] == 1);
    CHECK(j["plugin_abi_version"] == OI_PLUGIN_ABI_VERSION);
    CHECK(j["station_file_name"] == "一号线");
    CHECK(j["login_required"] == false);
    const std::regex rfc3339(R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}[+-]\d{2}:\d{2}$)");
    CHECK(j["started_at"].is_string() &&
          std::regex_match(j["started_at"].get<std::string>(), rfc3339));

    // 每次都读磁盘上现在的工位文件。
    writeFile(station_file, stationJson("二号线"));
    j = parseBody(cli.Get("/api/v1/info"));
    CHECK(j.is_object() && j["station_file_name"] == "二号线");
    // 格式不对时名字为空，服务照常回答。
    writeFile(station_file, "{ not json");
    res = cli.Get("/api/v1/info");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j.is_object() && j["station_file_name"] == "");
    writeFile(station_file, stationJson("一号线"));

    // HEAD 只有头。
    res = cli.Head("/api/v1/info");
    CHECK(res && res->status == 200 && res->body.empty());
}

void testRegistry(httplib::Client& cli) {
    auto res = cli.Get("/api/v1/registry");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j.is_object() && j.contains("operators") && j.contains("backends") &&
          j.contains("camera_drivers"));
    if (!j.is_object() || !j.contains("operators")) return;

    Json* op = findByName(j["operators"], "example.threshold_count");
    CHECK(op != nullptr);
    if (op != nullptr) {
        CHECK((*op)["license"] == "Apache-2.0");
        CHECK((*op)["label"] == "亮点计数（示例）" && (*op)["side_effects"] == false);
        CHECK((*op)["inputs"].is_array() && (*op)["inputs"].size() == 1 &&
              (*op)["inputs"][0]["type"] == "Image" && (*op)["inputs"][0]["label"] == "图像");
        CHECK((*op)["outputs"].is_array() && (*op)["outputs"].size() == 1 &&
              (*op)["outputs"][0]["type"] == "std::vector<Measurement>");
        Json* threshold = findByName((*op)["params"], "threshold");
        CHECK(threshold != nullptr);
        if (threshold != nullptr) {
            CHECK((*threshold)["type"] == "std::int64_t");
            CHECK((*threshold)["default"] == 128);
            CHECK((*threshold)["label"] == "灰度阈值" && (*threshold)["unit"] == "");
            CHECK((*threshold)["choices"].is_array() && (*threshold)["choices"].empty());
            CHECK((*threshold)["advanced"] == false);
            // 整数参数的范围写成整数。
            CHECK((*threshold)["min"].is_number_integer() && (*threshold)["min"] == 0);
            CHECK((*threshold)["max"].is_number_integer() && (*threshold)["max"] == 255);
        }
        Json* min_count = findByName((*op)["params"], "min_count");
        CHECK(min_count != nullptr);
        // 没声明范围（min == max）时没有 min、max。
        if (min_count != nullptr) CHECK(!min_count->contains("min") && !min_count->contains("max"));
    }

    CHECK(j["backends"].is_array() && j["backends"].empty());
    Json& drivers = j["camera_drivers"];
    CHECK(drivers.is_array() && drivers.size() == 3);
    if (drivers.is_array() && drivers.size() == 3) {
        // 按名字排序。
        CHECK(drivers[0]["name"] == "acquire.fake_broken" && drivers[0]["available"] == true);
        CHECK(drivers[1]["name"] == "acquire.fake_off" && drivers[1]["available"] == false);
        CHECK(drivers[2]["name"] == "acquire.fake_two" && drivers[2]["available"] == true);
        CHECK(drivers[2]["license"] == "Apache-2.0" && drivers[2]["version"] == "1.0.0");
    }
}

void testCameras(httplib::Client& cli) {
    auto res = cli.Get("/api/v1/cameras");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j.is_object() && j.contains("drivers") && j["drivers"].is_array() &&
          j["drivers"].size() == 3);
    if (!j.is_object() || !j.contains("drivers") || j["drivers"].size() != 3) return;
    Json& broken = j["drivers"][0];
    CHECK(broken["name"] == "acquire.fake_broken");
    CHECK(broken["available"] == true);
    CHECK(broken["error"].is_object() && broken["error"]["code"] == "Internal" &&
          broken["error"]["message"] == "network interface went away");
    CHECK(broken["cameras"].is_array() && broken["cameras"].size() == 1 &&
          broken["cameras"][0]["transport"] == "cxp");

    Json& off = j["drivers"][1];
    CHECK(off["name"] == "acquire.fake_off");
    CHECK(off["available"] == false);
    CHECK(off["error"].is_null());
    CHECK(off["cameras"].is_array() && off["cameras"].empty());

    Json& two = j["drivers"][2];
    CHECK(two["name"] == "acquire.fake_two");
    CHECK(two["available"] == true && two["error"].is_null());
    CHECK(two["cameras"].is_array() && two["cameras"].size() == 3);
    if (two["cameras"].is_array() && two["cameras"].size() == 3) {
        Json& cam = two["cameras"][1];
        CHECK(cam["id"] == "2" && cam["vendor"] == "Fake" && cam["model"] == "M-2" &&
              cam["serial"] == "S-2" && cam["transport"] == "gige" &&
              cam["address"] == "192.168.1.20");
        CHECK(cam.contains("problem") && cam["problem"].is_null());
        Json& unusable = two["cameras"][2];
        CHECK(unusable["transport"] == "usb3" && unusable["address"] == "");
        CHECK(unusable["problem"]["code"] == "FailedPrecondition" &&
              unusable["problem"]["message"] == "no WinUSB driver");
    }
}

void testErrors(httplib::Client& cli) {
    checkError(cli.Get("/api/v1/nope"), 404, "NotFound", "", "unknown resource");
    checkError(cli.Get("/api/v2/info"), 404, "NotFound", "", "unknown api version");
    checkError(cli.Get("/api/v1/info/"), 404, "NotFound", "", "trailing slash");

    auto res = cli.Post("/api/v1/info", "{}", "application/json");
    checkError(res, 405, "InvalidArgument", "method_not_allowed", "POST on a GET resource");
    if (res) CHECK(res->get_header_value("Allow") == "GET, HEAD");
    checkError(cli.Delete("/api/v1/registry"), 405, "InvalidArgument", "method_not_allowed",
               "DELETE on a GET resource");

    // 3.10：Host 头。
    checkError(cli.Get("/api/v1/info", httplib::Headers{{"Host", "evil.example"}}), 403,
               "PermissionDenied", "host_not_allowed", "DNS rebinding host");
    checkError(cli.Get("/api/v1/nope", httplib::Headers{{"Host", "evil.example:8640"}}), 403,
               "PermissionDenied", "host_not_allowed", "host is checked before routing");
    for (const char* host : {"line1-pc:8640", "LINE1-PC", "localhost:1", "[::1]:8640"}) {
        res = cli.Get("/api/v1/info", httplib::Headers{{"Host", host}});
        CHECK(res && res->status == 200);
    }

    // 第 1 节：正文必须是 application/json，最大 8 MiB。
    httplib::Request plain;
    plain.method = "GET";
    plain.path = "/api/v1/info";
    plain.body = "hello";
    plain.set_header("Content-Type", "text/plain");
    checkError(cli.send(plain), 415, "InvalidArgument", "", "text/plain body");

    httplib::Request big;
    big.method = "GET";
    big.path = "/api/v1/info";
    big.body.assign(std::size_t{8} * 1024 * 1024 + 1, ' ');
    big.set_header("Content-Type", "application/json");
    checkError(cli.send(big), 413, "InvalidArgument", "", "body over 8 MiB");

    // 8 MiB 以内、类型对的正文不影响只读的资源。
    httplib::Request json_body;
    json_body.method = "GET";
    json_body.path = "/api/v1/info";
    json_body.body = "{}";
    json_body.set_header("Content-Type", "application/json; charset=utf-8");
    res = cli.send(json_body);
    CHECK(res && res->status == 200);
}

void testServer() {
    TempDir dir;
    const fs::path station_file = dir.path / fs::u8path("工位.json");
    writeFile(station_file, stationJson("一号线"));

    oi::Registry registry;
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PLUGIN_PATH, registry).ok());
    CHECK(registry.addCameraDriver(&makeTwoCamerasDriver).ok());
    CHECK(registry.addCameraDriver(&makeOffDriver).ok());
    CHECK(registry.addCameraDriver(&makeBrokenDriver).ok());

    oi::station::StationServerOptions options;
    options.station_file = station_file.u8string();
    options.allowed_hosts = {"LINE1-PC"};
    oi::station::StationServer server(registry, options);
    const oi::Status st = server.start("127.0.0.1", 0);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << "  start failed: " << st.message() << "\n";
        return;
    }
    CHECK(server.port() > 0);
    // 已经启动的服务不能再启动。
    CHECK(server.start("127.0.0.1", 0).code() == oi::StatusCode::kFailedPrecondition);

    httplib::Client cli("127.0.0.1", server.port());
    cli.set_connection_timeout(5);
    cli.set_read_timeout(10);
    testInfo(cli, station_file);
    testRegistry(cli);
    testCameras(cli);
    testErrors(cli);

    // 同一个端口不能再绑第二个服务。
    oi::station::StationServer second(registry, options);
    CHECK(second.start("127.0.0.1", server.port()).code() == oi::StatusCode::kUnavailable);
    CHECK(second.start("127.0.0.1", 70000).code() == oi::StatusCode::kInvalidArgument);

    server.stop();
    server.stop();  // 可以重复调用
    auto res = cli.Get("/api/v1/info");
    CHECK(!res);  // 停止以后连不上
}

// ---------------------------------------------------------------------------
// 5. 登录
// ---------------------------------------------------------------------------

using Clock = std::chrono::system_clock;

// 可以拨动的时钟。
struct FakeClock {
    std::shared_ptr<std::atomic<std::int64_t>> ms =
        std::make_shared<std::atomic<std::int64_t>>(1796879100000LL);  // 2026-12-10T05:05:00Z
    std::function<Clock::time_point()> fn() const {
        auto p = ms;
        return [p] { return Clock::time_point(std::chrono::milliseconds(p->load())); };
    }
    Clock::time_point now() const {
        return Clock::time_point(std::chrono::milliseconds(ms->load()));
    }
    void advance(std::chrono::milliseconds d) { ms->fetch_add(d.count()); }
};

void writeUsersFile(const fs::path& path,
                    const std::vector<std::pair<std::string, oi::station::Role>>& users) {
    oi::station::Argon2Params cheap;  // 便宜的参数，测试跑得快
    cheap.memory_kib = 8;
    cheap.passes = 1;
    cheap.lanes = 1;
    oi::station::UsersFile file;
    for (const auto& u : users) {
        oi::station::UserAccount account;
        account.name = u.first;
        account.role = u.second;
        CHECK(oi::station::hashPassword(u.first + "-password", cheap, &account.password_hash).ok());
        file.users.push_back(account);
    }
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());
}

std::vector<Json> readAuditFile(const fs::path& path) {
    std::vector<Json> entries;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) entries.push_back(Json::parse(line, nullptr, false));
    return entries;
}

httplib::Headers bearer(const std::string& token) {
    return httplib::Headers{{"Authorization", "Bearer " + token}};
}

httplib::Result login(httplib::Client& cli, const std::string& user, const std::string& password) {
    Json body;
    body["user"] = user;
    body["password"] = password;
    return cli.Post("/api/v1/auth/login", oi::station::dumpJson(body), "application/json");
}

std::string loginToken(httplib::Client& cli, const std::string& user) {
    auto res = login(cli, user, user + "-password");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    return j.is_object() && j["token"].is_string() ? j["token"].get<std::string>() : "";
}

// GET /api/v1/audit，返回 entries（出错时为空数组）。
Json auditEntries(httplib::Client& cli, const std::string& token, const std::string& query,
                  bool* more = nullptr) {
    auto res = cli.Get("/api/v1/audit" + query, bearer(token));
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    if (!j.is_object() || !j["entries"].is_array() || !j["more"].is_boolean()) {
        CHECK(false);
        return Json::array();
    }
    if (more != nullptr) *more = j["more"].get<bool>();
    return j["entries"];
}

void testLoginOverHttp(httplib::Client& cli, FakeClock& clock,
                       const std::shared_ptr<std::atomic<bool>>& remote) {
    // 本机不带令牌：按 viewer。
    Json j = parseBody(cli.Get("/api/v1/info"));
    CHECK(j.is_object() && j["login_required"] == false);
    auto res = cli.Get("/api/v1/auth/me");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j.is_object() && j["user"].is_null() && j["role"] == "viewer" &&
          j["expires_at"].is_null() && j["client"] == "127.0.0.1");
    checkError(cli.Get("/api/v1/audit"), 403, "PermissionDenied", "", "audit needs engineer");

    // 登录请求的格式。
    checkError(cli.Post("/api/v1/auth/login", "", "application/json"), 400, "InvalidArgument", "",
               "login without body");
    checkError(cli.Post("/api/v1/auth/login", R"({"user": "zhang"})", "application/json"), 400,
               "InvalidArgument", "", "login without password");
    checkError(
        cli.Post("/api/v1/auth/login", R"({"user": 1, "password": "x"})", "application/json"), 400,
        "InvalidArgument", "", "login with a number as name");
    checkError(cli.Post("/api/v1/auth/login", R"({"user": "zhang", "password": "zhang-password"})",
                        "text/plain"),
               415, "InvalidArgument", "", "login as text/plain");
    res = login(cli, "zhang", "wrong-password");
    checkError(res, 401, "Unauthenticated", "bad_credentials", "wrong password");
    if (res) CHECK(res->get_header_value("WWW-Authenticate") == "Bearer");
    checkError(login(cli, "nobody", "zhang-password"), 401, "Unauthenticated", "bad_credentials",
               "unknown name");

    // 登录成功。
    res = login(cli, "zhang", "zhang-password");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j.is_object() && j["user"] == "zhang" && j["role"] == "engineer" &&
          j["expires_at"] == oi::station::formatLocalTime(clock.now() + std::chrono::hours(12)));
    const std::string zhang =
        j.is_object() && j["token"].is_string() ? j["token"].get<std::string>() : "";
    CHECK(std::regex_match(zhang, std::regex("^[A-Za-z0-9_-]{43}$")));

    res = cli.Get("/api/v1/auth/me", bearer(zhang));
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j.is_object() && j["user"] == "zhang" && j["role"] == "engineer" &&
          j["expires_at"] == oi::station::formatLocalTime(clock.now() + std::chrono::hours(12)) &&
          j["client"] == "127.0.0.1");

    // 审计日志：从新到旧，成功和失败的登录都有，失败的没有 user。
    bool more = true;
    Json entries = auditEntries(cli, zhang, "", &more);
    CHECK(!more && entries.size() == 4);
    if (entries.size() == 4) {
        CHECK(entries[0]["action"] == "auth.login" && entries[0]["target"] == "zhang" &&
              entries[0]["result"] == "ok" && entries[0]["user"] == "zhang" &&
              entries[0]["role"] == "engineer" && entries[0]["client"] == "127.0.0.1" &&
              !entries[0].contains("detail"));
        CHECK(entries[1]["action"] == "auth.login" && entries[1]["target"] == "nobody" &&
              entries[1]["result"] == "Unauthenticated" && entries[1]["user"].is_null() &&
              entries[1]["role"].is_null() && entries[1]["detail"]["reason"] == "bad_credentials");
        CHECK(entries[2]["target"] == "zhang" && entries[2]["result"] == "Unauthenticated");
        CHECK(entries[3]["action"] == "service.start" && entries[3]["client"].is_null());
    }
    entries = auditEntries(cli, zhang, "?limit=1", &more);
    CHECK(entries.size() == 1 && more);
    // before：本地时间的写法里有 '+'，编码成 %2B 和直接写（查询参数里会被解成空格）都认。
    clock.advance(std::chrono::seconds(1));
    CHECK(login(cli, "li", "wrong-password"));
    clock.advance(std::chrono::seconds(1));
    const std::string before = oi::station::formatLocalTime(clock.now());  // 不含这一刻的
    CHECK(login(cli, "li", "wrong-password"));
    std::string encoded = before;
    const std::size_t plus = encoded.find('+');
    if (plus != std::string::npos) encoded.replace(plus, 1, "%2B");
    for (const std::string& query : {"?before=" + encoded, "?before=" + before}) {
        entries = auditEntries(cli, zhang, query + "&limit=2", &more);
        CHECK(entries.size() == 2 && more);
        if (entries.size() == 2) {
            CHECK(entries[0]["target"] == "li" && entries[1]["target"] == "zhang");
        }
    }
    for (const char* query : {"?limit=0", "?limit=1001", "?limit=abc", "?limit=-1",
                              "?limit=", "?before=yesterday", "?before=2026-12-10"}) {
        checkError(cli.Get(std::string("/api/v1/audit") + query, bearer(zhang)), 400,
                   "InvalidArgument", "", query);
    }

    // 令牌不对：本机来的也返回 401，不当成 viewer。不用登录的资源照常。
    std::string flipped = zhang;
    flipped[0] = flipped[0] == 'A' ? 'B' : 'A';
    res = cli.Get("/api/v1/registry", bearer(flipped));
    checkError(res, 401, "Unauthenticated", "token_invalid", "unknown token");
    if (res) CHECK(res->get_header_value("WWW-Authenticate") == "Bearer error=\"invalid_token\"");
    checkError(
        cli.Get("/api/v1/auth/me", httplib::Headers{{"Authorization", "Basic emhhbmc6eA=="}}), 401,
        "Unauthenticated", "token_invalid", "basic auth");
    res = cli.Get("/api/v1/info", bearer(flipped));
    CHECK(res && res->status == 200);

    // 角色不够。
    const std::string li = loginToken(cli, "li");
    checkError(cli.Get("/api/v1/audit", bearer(li)), 403, "PermissionDenied", "", "viewer audit");
    res = cli.Get("/api/v1/registry", bearer(li));
    CHECK(res && res->status == 200);

    // 别的电脑来的：不带令牌只能看服务信息、登录、退出。
    remote->store(true);
    j = parseBody(cli.Get("/api/v1/info"));
    CHECK(j.is_object() && j["login_required"] == true);
    res = cli.Get("/api/v1/registry");
    checkError(res, 401, "Unauthenticated", "login_required", "remote without token");
    if (res) CHECK(res->get_header_value("WWW-Authenticate") == "Bearer");
    checkError(cli.Get("/api/v1/auth/me"), 401, "Unauthenticated", "login_required",
               "remote me without token");
    res = cli.Post("/api/v1/auth/logout", "", "application/json");
    CHECK(res && res->status == 204 && res->body.empty());
    j = parseBody(cli.Get("/api/v1/info", bearer(li)));
    CHECK(j.is_object() && j["login_required"] == false);
    res = cli.Get("/api/v1/registry", bearer(li));
    CHECK(res && res->status == 200);

    // 连续失败 5 次后锁 5 分钟：第 6 次密码对了也返回 429，Retry-After 是剩下的秒数。
    for (int i = 0; i < 5; ++i) {
        checkError(login(cli, "admin", "wrong-password"), 401, "Unauthenticated", "bad_credentials",
                   "admin wrong password");
    }
    res = login(cli, "admin", "admin-password");
    checkError(res, 429, "TooManyRequests", "", "locked out");
    if (res) CHECK(res->get_header_value("Retry-After") == "300");
    entries = auditEntries(cli, zhang, "?limit=1");
    CHECK(entries.size() == 1 && entries[0]["target"] == "admin" &&
          entries[0]["detail"]["locked_for_sec"] == 300);  // 被锁住的那次没有核对密码，不记
    clock.advance(std::chrono::seconds(300));
    const std::string admin = loginToken(cli, "admin");
    remote->store(false);

    // 退出登录：令牌立即作废，写审计日志；没带令牌、令牌不对也返回 204。
    res = cli.Post("/api/v1/auth/logout", bearer(admin));
    CHECK(res && res->status == 204 && res->body.empty());
    if (res) CHECK(res->get_header_value("Cache-Control") == "no-store");
    checkError(cli.Get("/api/v1/auth/me", bearer(admin)), 401, "Unauthenticated", "token_invalid",
               "after logout");
    res = cli.Post("/api/v1/auth/logout", bearer(admin));
    CHECK(res && res->status == 204);
    res = cli.Post("/api/v1/auth/logout", bearer("not a token"));
    CHECK(res && res->status == 204);
    entries = auditEntries(cli, zhang, "?limit=1");
    CHECK(entries.size() == 1 && entries[0]["action"] == "auth.logout" &&
          entries[0]["target"] == "admin" && entries[0]["user"] == "admin" &&
          entries[0]["role"] == "admin" && entries[0]["result"] == "ok");

    // 12 小时后过期。
    clock.advance(std::chrono::hours(12));
    checkError(cli.Get("/api/v1/auth/me", bearer(zhang)), 401, "Unauthenticated", "token_expired",
               "expired token");
}

void testLogin() {
    TempDir dir;
    const fs::path station_file = dir.path / fs::u8path("工位.json");
    writeFile(station_file, stationJson("一号线"));
    const fs::path users = dir.path / fs::u8path("账号.json");
    writeUsersFile(users, {{"zhang", oi::station::Role::kEngineer},
                           {"li", oi::station::Role::kViewer},
                           {"admin", oi::station::Role::kAdmin}});
    const fs::path data_dir = dir.path / fs::u8path("数据");
    const fs::path audit_file = data_dir / "audit.jsonl";

    oi::Registry registry;
    FakeClock clock;
    auto remote = std::make_shared<std::atomic<bool>>(false);
    oi::station::StationServerOptions options;
    options.station_file = station_file.u8string();
    options.users_file = users.u8string();
    options.data_dir = data_dir.u8string();
    options.clock = clock.fn();
    // 测试的请求都从 127.0.0.1 来，remote 为 true 时当成别的电脑。
    options.is_local = [remote](const std::string& client) {
        return !remote->load() && oi::station::isLoopbackAddress(client);
    };
    {
        oi::station::StationServer server(registry, options);
        const oi::Status st = server.start("127.0.0.1", 0);
        CHECK(st.ok());
        if (!st.ok()) {
            std::cerr << "  start failed: " << st.message() << "\n";
            return;
        }
        // 启动写 service.start：服务自己做的，user、role、client 都是 null。
        std::vector<Json> audit = readAuditFile(audit_file);
        CHECK(audit.size() == 1);
        if (audit.size() == 1) {
            CHECK(audit[0]["action"] == "service.start" &&
                  audit[0]["target"] == station_file.u8string() && audit[0]["user"].is_null() &&
                  audit[0]["role"].is_null() && audit[0]["client"].is_null() &&
                  audit[0]["result"] == "ok" && audit[0]["detail"]["port"] == server.port() &&
                  audit[0]["detail"]["address"] == "127.0.0.1" &&
                  audit[0]["detail"]["users"] == 3 &&
                  audit[0]["detail"]["service_version"] == OI_STATION_VERSION);
        }

        httplib::Client cli("127.0.0.1", server.port());
        cli.set_connection_timeout(5);
        cli.set_read_timeout(10);
        testLoginOverHttp(cli, clock, remote);

        server.stop();
        audit = readAuditFile(audit_file);
        CHECK(!audit.empty() && audit.back()["action"] == "service.stop" &&
              audit.back()["target"] == station_file.u8string() && audit.back()["user"].is_null());
        server.stop();  // 不再写第二条
        CHECK(readAuditFile(audit_file).size() == audit.size());
    }

    // 监听本机以外的地址时必须有账号（在绑端口之前就拒绝）。
    {
        oi::station::StationServerOptions no_users = options;
        no_users.users_file.clear();
        oi::station::StationServer server(registry, no_users);
        CHECK(server.start("0.0.0.0", 0).code() == oi::StatusCode::kFailedPrecondition);
        CHECK(server.start("192.168.1.10", 0).code() == oi::StatusCode::kFailedPrecondition);
    }
    {
        const fs::path empty_users = dir.path / "empty.json";
        writeUsersFile(empty_users, {});
        oi::station::StationServerOptions empty = options;
        empty.users_file = empty_users.u8string();
        oi::station::StationServer server(registry, empty);
        CHECK(server.start("0.0.0.0", 0).code() == oi::StatusCode::kFailedPrecondition);
    }
    // 账号文件不存在、格式不对：不启动。
    {
        oi::station::StationServerOptions missing = options;
        missing.users_file = (dir.path / "missing.json").u8string();
        oi::station::StationServer server(registry, missing);
        CHECK(server.start("127.0.0.1", 0).code() == oi::StatusCode::kNotFound);
    }
    {
        const fs::path broken = dir.path / "broken.json";
        writeFile(broken, "{ broken");
        oi::station::StationServerOptions bad = options;
        bad.users_file = broken.u8string();
        oi::station::StationServer server(registry, bad);
        CHECK(server.start("127.0.0.1", 0).code() == oi::StatusCode::kInvalidArgument);
    }
    // 写不了审计日志：不启动，端口也放开了。
    {
        const fs::path blocker = dir.path / "blocker";
        writeFile(blocker, "a file where the data directory should be");
        oi::station::StationServerOptions blocked = options;
        blocked.data_dir = (blocker / "data").u8string();
        oi::station::StationServer server(registry, blocked);
        CHECK(server.start("127.0.0.1", 0).code() == oi::StatusCode::kInternal);
    }
    // 没有账号文件的服务：本机照常用，登录返回 409。
    {
        oi::station::StationServerOptions no_users = options;
        no_users.users_file.clear();
        no_users.data_dir.clear();
        oi::station::StationServer server(registry, no_users);
        CHECK(server.start("127.0.0.1", 0).ok());
        httplib::Client cli("127.0.0.1", server.port());
        cli.set_connection_timeout(5);
        cli.set_read_timeout(10);
        checkError(login(cli, "zhang", "zhang-password"), 409, "FailedPrecondition", "",
                   "login without users file");
        auto res = cli.Get("/api/v1/registry");
        CHECK(res && res->status == 200);
    }
}

}  // namespace

int main() {
    testHttpRules();
    testTimeText();
    testFlowErrorNode();
    testFlowErrorParam();
    testRegistryUiFields();
    testServer();
    testLogin();
    if (g_failures == 0) std::cout << "all tests passed (0 failures)\n";
    return g_failures;
}
