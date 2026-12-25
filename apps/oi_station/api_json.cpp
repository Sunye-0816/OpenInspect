// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "api_json.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "oi/camera.h"
#include "oi/inference.h"
#include "oi/operator.h"

namespace oi {
namespace station {
namespace {

Json portsToJson(const std::vector<PortDef>& ports) {
    Json out = Json::array();
    for (const auto& port : ports) {
        Json p;
        p["name"] = port.name;
        p["type"] = port.type;
        p["label"] = port.label;
        out.push_back(std::move(p));
    }
    return out;
}

// 范围写成和默认值同样的类型：整数参数的范围都是整数时写成整数，例如 "min": 0。
Json rangeValue(double v, bool integer_param) {
    if (integer_param && std::isfinite(v) && std::floor(v) == v && std::fabs(v) < 9.0e15) {
        return Json(static_cast<std::int64_t>(v));
    }
    return Json(v);
}

Json paramToJson(const ParamDef& def, const OperatorInfo& op) {
    Json p;
    p["name"] = def.name;
    p["label"] = def.label;
    p["description"] = def.description;
    bool numeric = false;
    bool integer = false;
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                p["type"] = "bool";
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                p["type"] = "std::int64_t";
                numeric = true;
                integer = true;
            } else if constexpr (std::is_same_v<T, double>) {
                p["type"] = "double";
                numeric = true;
            } else {
                p["type"] = "std::string";
            }
            p["default"] = v;
        },
        def.default_value);
    if (numeric && def.min < def.max) {
        p["min"] = rangeValue(def.min, integer);
        p["max"] = rangeValue(def.max, integer);
    }
    p["unit"] = def.unit;
    Json choices = Json::array();
    for (const auto& choice : def.choices) {
        Json c;
        c["value"] = choice.value;
        c["label"] = choice.label;
        choices.push_back(std::move(c));
    }
    p["choices"] = std::move(choices);
    p["advanced"] = def.advanced;
    p["needs_stop"] = paramNeedsStop(def, op);
    return p;
}

Json statusToJson(const Status& st) {
    Json e;
    e["code"] = statusCodeName(st.code());
    e["message"] = st.message();
    return e;
}

}  // namespace

const char* statusCodeName(StatusCode code) {
    switch (code) {
        case StatusCode::kOk:
            return "Ok";
        case StatusCode::kInvalidArgument:
            return "InvalidArgument";
        case StatusCode::kNotFound:
            return "NotFound";
        case StatusCode::kAlreadyExists:
            return "AlreadyExists";
        case StatusCode::kFailedPrecondition:
            return "FailedPrecondition";
        case StatusCode::kPermissionDenied:
            return "PermissionDenied";
        case StatusCode::kUnavailable:
            return "Unavailable";
        case StatusCode::kInternal:
            return "Internal";
        case StatusCode::kDeadlineExceeded:
            return "DeadlineExceeded";
    }
    return "Internal";
}

int httpStatusFor(StatusCode code) {
    switch (code) {
        case StatusCode::kOk:
            return 200;
        case StatusCode::kInvalidArgument:
            return 400;
        case StatusCode::kNotFound:
            return 404;
        case StatusCode::kAlreadyExists:
        case StatusCode::kFailedPrecondition:
            return 409;
        case StatusCode::kPermissionDenied:
            return 403;
        case StatusCode::kUnavailable:
            return 503;
        case StatusCode::kInternal:
            return 500;
        case StatusCode::kDeadlineExceeded:
            return 504;
    }
    return 500;
}

Json errorBody(const std::string& code, const std::string& reason, const std::string& message) {
    Json e;
    e["code"] = code;
    if (!reason.empty()) e["reason"] = reason;
    e["message"] = message;
    Json body;
    body["error"] = std::move(e);
    return body;
}

// 跳过可选的 "[line N, column M: ]node \"<ID>\"" 前缀，返回节点 ID，并把 *pos 停在闭引号之后。
std::string parseFlowErrorNodePrefix(const std::string& message, std::size_t* pos) {
    std::size_t i = 0;
    auto digits = [&] {
        const std::size_t start = i;
        while (i < message.size() && message[i] >= '0' && message[i] <= '9') ++i;
        return i > start;
    };
    auto literal = [&](const char* text) {
        const std::string t(text);
        if (message.compare(i, t.size(), t) != 0) return false;
        i += t.size();
        return true;
    };
    if (literal("line ")) {
        if (!digits() || !literal(", column ") || !digits() || !literal(": ")) return "";
    }
    if (!literal("node \"")) return "";
    // 节点 ID 只有字母、数字和下划线（Flow::fromJson 查过）。
    const std::size_t start = i;
    while (i < message.size()) {
        const char c = message[i];
        const bool ok =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) break;
        ++i;
    }
    if (i == start || i >= message.size() || message[i] != '"') return "";
    const std::string node = message.substr(start, i - start);
    if (pos != nullptr) *pos = i + 1;
    return node;
}

bool paramNeedsStop(const ParamDef& def, const OperatorInfo& op) {
    return def.needs_stop || op.side_effects;
}

std::string flowErrorNode(const std::string& message) {
    return parseFlowErrorNodePrefix(message, nullptr);
}

std::string flowErrorParam(const std::string& message) {
    std::size_t i = 0;
    if (parseFlowErrorNodePrefix(message, &i).empty()) return "";
    const std::string prefix = " parameter \"";
    if (message.compare(i, prefix.size(), prefix) != 0) return "";
    i += prefix.size();
    const std::size_t end = message.find('"', i);
    if (end == std::string::npos || end == i) return "";
    return message.substr(i, end - i);
}

Json registryToJson(const Registry& registry) {
    Json operators = Json::array();
    for (const auto& info : registry.list()) {  // list() 已按名字排序
        Json op;
        op["name"] = info.name;
        op["label"] = info.label;
        op["version"] = info.version;
        op["license"] = info.license;
        op["summary"] = info.summary;
        op["side_effects"] = info.side_effects;
        op["inputs"] = portsToJson(info.inputs);
        op["outputs"] = portsToJson(info.outputs);
        Json params = Json::array();
        for (const auto& def : info.params) {
            params.push_back(paramToJson(def, info));
        }
        op["params"] = std::move(params);
        operators.push_back(std::move(op));
    }

    std::vector<BackendInfo> backend_infos = registry.listBackends();  // 按优先级排的
    std::sort(backend_infos.begin(), backend_infos.end(),
              [](const BackendInfo& a, const BackendInfo& b) { return a.name < b.name; });
    Json backends = Json::array();
    for (const auto& info : backend_infos) {
        std::unique_ptr<IInferenceBackend> instance;
        const bool available = registry.createBackend(info.name, &instance).ok();
        Json b;
        b["name"] = info.name;
        b["version"] = info.version;
        b["license"] = info.license;
        b["summary"] = info.summary;
        b["priority"] = info.priority;
        b["available"] = available;
        backends.push_back(std::move(b));
    }

    Json drivers = Json::array();
    for (const auto& info : registry.listCameraDrivers()) {  // 已按名字排序
        std::unique_ptr<ICameraDriver> instance;
        const bool available =
            registry.createCameraDriver(info.name, &instance).ok() && instance != nullptr;
        Json d;
        d["name"] = info.name;
        d["version"] = info.version;
        d["license"] = info.license;
        d["summary"] = info.summary;
        d["available"] = available;
        drivers.push_back(std::move(d));
    }

    Json out;
    out["operators"] = std::move(operators);
    out["backends"] = std::move(backends);
    out["camera_drivers"] = std::move(drivers);
    return out;
}

Json camerasToJson(const Registry& registry) {
    Json drivers = Json::array();
    for (const auto& info : registry.listCameraDrivers()) {
        Json d;
        d["name"] = info.name;
        Json cameras = Json::array();
        std::unique_ptr<ICameraDriver> driver;
        const Status create_st = registry.createCameraDriver(info.name, &driver);
        if (!create_st.ok() || driver == nullptr) {
            d["available"] = false;
            // 驱动在本机不能用是正常情况，不算出错；别的失败（插件的问题）写进 error。
            if (create_st.code() == StatusCode::kUnavailable) {
                d["error"] = nullptr;
            } else if (create_st.ok()) {
                d["error"] = statusToJson(
                    Status(StatusCode::kInternal, "camera driver factory returned no instance"));
            } else {
                d["error"] = statusToJson(create_st);
            }
        } else {
            std::vector<CameraDeviceInfo> devices;
            const Status enum_st = driver->enumerate(&devices);
            d["available"] = true;
            if (enum_st.ok()) {
                d["error"] = nullptr;
                for (const auto& dev : devices) {
                    Json c;
                    c["id"] = dev.id;
                    c["vendor"] = dev.vendor;
                    c["model"] = dev.model;
                    c["serial"] = dev.serial;
                    c["transport"] = dev.transport;
                    c["address"] = dev.address;
                    c["problem"] = dev.problem.ok() ? Json(nullptr) : statusToJson(dev.problem);
                    cameras.push_back(std::move(c));
                }
            } else {
                d["error"] = statusToJson(enum_st);
            }
        }
        d["cameras"] = std::move(cameras);
        drivers.push_back(std::move(d));
    }
    Json out;
    out["drivers"] = std::move(drivers);
    return out;
}

std::string dumpJson(const Json& value) {
    return value.dump(-1, ' ', false, Json::error_handler_t::replace);
}

}  // namespace station
}  // namespace oi
