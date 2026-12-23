// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "integration_config.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <set>
#include <system_error>

#include "config_files.h"
#include "part_ids.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr const char* kFileName = "integration.json";
constexpr const char* kFormat = "openinspect.integration";
constexpr int kMinTimeoutMs = 100;
constexpr int kMaxTimeoutMs = 60000;
constexpr int kMaxMeasurements = 1000;

Status invalid(const std::string& message) { return Status(StatusCode::kInvalidArgument, message); }

Status checkKeys(const Json& object, const std::set<std::string>& allowed,
                 const std::string& where) {
    for (const auto& item : object.items()) {
        if (allowed.count(item.key()) == 0)
            return invalid("unknown key '" + where + item.key() + "'");
    }
    return Status::Ok();
}

// 字节位置（从 1 数）换成行号和列号。不用 JSON 库自己的错误信息：它会带上文件里的内容。
std::string textPosition(const std::string& text, std::size_t byte) {
    const std::size_t end = std::min(text.size(), byte == 0 ? 0 : byte - 1);
    const auto begin = text.begin();
    const auto stop = begin + static_cast<std::ptrdiff_t>(end);
    const auto line = std::count(begin, stop, '\n') + 1;
    const std::size_t line_start = end == 0 ? std::string::npos : text.rfind('\n', end - 1);
    const std::size_t column = end - (line_start == std::string::npos ? 0 : line_start + 1) + 1;
    return "line " + std::to_string(line) + ", column " + std::to_string(column);
}

bool isAlnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// http://主机[:端口][/路径][?查询]
Status parseUrl(const std::string& url, MesConfig* out) {
    constexpr const char* kScheme = "http://";
    if (url.compare(0, 8, "https://") == 0)
        return invalid("'mes.url': https is not supported yet, use http");
    if (url.compare(0, 7, kScheme) != 0) return invalid("'mes.url' must start with http://");
    for (char c : url) {
        if (c <= 0x20 || c >= 0x7F || c == '#')
            return invalid(
                "'mes.url' must be ASCII without spaces and '#'; "
                "write other characters percent-encoded");
    }
    const std::size_t authority_end = std::min(url.find_first_of("/?", 7), url.size());
    std::string authority = url.substr(7, authority_end - 7);
    if (authority.find('@') != std::string::npos)
        return invalid(
            "'mes.url' must not contain a user name or password; "
            "use an Authorization header in 'mes.headers'");
    std::string host;
    std::string port;
    bool ok = true;
    if (!authority.empty() && authority[0] == '[') {
        const std::size_t close = authority.find(']');
        ok = close != std::string::npos;
        if (ok) {
            host = authority.substr(1, close - 1);
            port = authority.substr(close + 1);
            ok = !host.empty() && std::all_of(host.begin(), host.end(), [](char c) {
                return isAlnum(c) || c == ':' || c == '.' || c == '%';
            });
        }
    } else {
        const std::size_t colon = std::min(authority.find(':'), authority.size());
        host = authority.substr(0, colon);
        port = authority.substr(colon);
        ok = !host.empty() && std::all_of(host.begin(), host.end(), [](char c) {
            return isAlnum(c) || c == '-' || c == '.' || c == '_';
        });
    }
    int port_number = 80;
    if (ok && !port.empty()) {
        const char* end = port.data() + port.size();
        const auto r = std::from_chars(port.data() + 1, end, port_number);
        ok = port[0] == ':' && r.ec == std::errc() && r.ptr == end && port_number >= 1 &&
             port_number <= 65535;
    }
    if (!ok) return invalid("'mes.url' must be http://<host>[:<port>][/<path>][?<query>]");
    out->host = host;
    out->port = port_number;
    out->target = url.substr(authority_end);
    if (out->target.empty() || out->target[0] != '/') out->target.insert(0, "/");
    out->display_url = url.substr(0, url.find('?'));
    return Status::Ok();
}

Status parseHeaders(const Json& headers, MesConfig* out) {
    if (!headers.is_object()) return invalid("'mes.headers' must be an object");
    // 这几个由发送的代码自己写。
    static const std::set<std::string> kReserved = {"host", "content-length", "transfer-encoding",
                                                    "connection"};
    for (const auto& item : headers.items()) {
        const std::string& name = item.key();
        const std::string where = "'mes.headers." + name + "'";
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        if (name.empty() || !std::all_of(name.begin(), name.end(),
                                         [](char c) { return isAlnum(c) || c == '-' || c == '_'; }))
            return invalid("'mes.headers' has a name that is not a valid header name");
        if (kReserved.count(lower) != 0) return invalid(where + " is set by the service");
        if (!item.value().is_string()) return invalid(where + " must be a string");
        const auto value = item.value().get<std::string>();
        if (std::any_of(value.begin(), value.end(), [](char c) {
                return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7F;
            }))
            return invalid(where + " must not contain control characters");
        out->headers.emplace_back(name, value);
    }
    return Status::Ok();
}

// 可选的 enabled，默认 true。
Status parseEnabled(const Json& section, const std::string& name, bool* out) {
    *out = true;
    if (!section.contains("enabled")) return Status::Ok();
    const Json& value = section["enabled"];
    if (!value.is_boolean()) return invalid("'" + name + ".enabled' must be true or false");
    *out = value.get<bool>();
    return Status::Ok();
}

Status parseMes(const Json& j, MesConfig* out) {
    Status st = checkKeys(j, {"enabled", "url", "headers", "timeout_ms", "success"}, "mes.");
    if (!st.ok()) return st;
    if (!j.contains("url") || !j["url"].is_string())
        return invalid("'mes.url' must be given as a string");
    st = parseUrl(j["url"].get<std::string>(), out);
    if (!st.ok()) return st;
    if (j.contains("headers")) {
        st = parseHeaders(j["headers"], out);
        if (!st.ok()) return st;
    }
    if (j.contains("timeout_ms")) {
        const Json& value = j["timeout_ms"];
        if (!value.is_number_integer() || value < kMinTimeoutMs || value > kMaxTimeoutMs)
            return invalid("'mes.timeout_ms' must be an integer from " +
                           std::to_string(kMinTimeoutMs) + " to " + std::to_string(kMaxTimeoutMs));
        out->timeout = std::chrono::milliseconds(value.get<int>());
    }
    if (j.contains("success")) {
        const Json& value = j["success"];
        if (!value.is_object()) return invalid("'mes.success' must be an object");
        st = checkKeys(value, {"pointer", "equals"}, "mes.success.");
        if (!st.ok()) return st;
        if (!value.contains("pointer") || !value["pointer"].is_string())
            return invalid("'mes.success.pointer' must be given as a string");
        if (!value.contains("equals") || value["equals"].is_structured())
            return invalid(
                "'mes.success.equals' must be given as a string, number, true, false or null");
        MesConfig::Success success;
        success.pointer = value["pointer"].get<std::string>();
        success.equals = value["equals"];
        try {
            const Json::json_pointer check(success.pointer);
        } catch (const Json::exception&) {
            return invalid("'mes.success.pointer' must be a JSON pointer such as \"/code\"");
        }
        out->success = std::move(success);
    }
    return Status::Ok();
}

Status parseOpcUa(const Json& j, OpcUaConfig* out) {
    Status st =
        checkKeys(j, {"enabled", "listen", "port", "anonymous", "max_measurements"}, "opcua.");
    if (!st.ok()) return st;
    if (j.contains("listen")) {
        const Json& value = j["listen"];
        if (value.is_string()) out->listen = value.get<std::string>();
        if (!value.is_string() || out->listen.empty() ||
            !std::all_of(out->listen.begin(), out->listen.end(),
                         [](char c) { return isAlnum(c) || c == '.' || c == ':' || c == '-'; }))
            return invalid("'opcua.listen' must be an IP address such as \"0.0.0.0\"");
    }
    if (j.contains("port")) {
        const Json& value = j["port"];
        if (!value.is_number_integer() || value < 1 || value > 65535)
            return invalid("'opcua.port' must be an integer from 1 to 65535");
        out->port = value.get<int>();
    }
    if (j.contains("anonymous")) {
        const Json& value = j["anonymous"];
        if (value == "none")
            out->anonymous = OpcUaConfig::Anonymous::kNone;
        else if (value == "read")
            out->anonymous = OpcUaConfig::Anonymous::kRead;
        else if (value == "write")
            out->anonymous = OpcUaConfig::Anonymous::kWrite;
        else
            return invalid("'opcua.anonymous' must be \"none\", \"read\" or \"write\"");
    }
    if (j.contains("max_measurements")) {
        const Json& value = j["max_measurements"];
        if (!value.is_number_integer() || value < 1 || value > kMaxMeasurements)
            return invalid("'opcua.max_measurements' must be an integer from 1 to " +
                           std::to_string(kMaxMeasurements));
        out->max_measurements = value.get<int>();
    }
    return Status::Ok();
}

// 一段（opcua、mes）。关掉的也要写对，只是 *out 为空。
template <typename T>
Status parseSection(const Json& root, const std::string& name, Status (*parse)(const Json&, T*),
                    std::optional<T>* out) {
    if (!root.contains(name)) return Status::Ok();
    const Json& section = root[name];
    if (!section.is_object()) return invalid("'" + name + "' must be an object");
    T parsed;
    bool enabled = true;
    Status st = parse(section, &parsed);
    if (st.ok()) st = parseEnabled(section, name, &enabled);
    if (st.ok() && enabled) *out = std::move(parsed);
    return st;
}

// 文件内容里的请求头，没有时为空指针。
const Json* findHeaders(const Json& content) {
    if (!content.is_object() || !content.contains("mes")) return nullptr;
    const Json& mes = content["mes"];
    if (!mes.is_object() || !mes.contains("headers")) return nullptr;
    const Json& headers = mes["headers"];
    return headers.is_object() ? &headers : nullptr;
}

}  // namespace

bool operator==(const MesConfig& a, const MesConfig& b) {
    const auto same_success = [&] {
        if (a.success.has_value() != b.success.has_value()) return false;
        return !a.success ||
               (a.success->pointer == b.success->pointer && a.success->equals == b.success->equals);
    };
    return a.host == b.host && a.port == b.port && a.target == b.target && a.headers == b.headers &&
           a.timeout == b.timeout && same_success();
}

bool operator==(const OpcUaConfig& a, const OpcUaConfig& b) {
    return a.listen == b.listen && a.port == b.port && a.anonymous == b.anonymous &&
           a.max_measurements == b.max_measurements;
}

void hideHeaderValues(Json* content) {
    if (findHeaders(*content) == nullptr) return;
    for (auto& value : (*content)["mes"]["headers"]) value = nullptr;
}

Status fillHeaderValues(const Json& saved, Json* content) {
    if (findHeaders(*content) == nullptr) return Status::Ok();
    const Json* known = findHeaders(saved);
    Json& headers = (*content)["mes"]["headers"];
    for (auto it = headers.begin(); it != headers.end(); ++it) {
        if (!it.value().is_null()) continue;
        if (known == nullptr || !known->contains(it.key()))
            return invalid("'mes.headers." + it.key() + "' has no saved value; give one");
        it.value() = known->at(it.key());
    }
    return Status::Ok();
}

std::string integrationConfigPath(const std::string& data_dir) {
    return (fs::u8path(data_dir) / kFileName).u8string();
}

Status parseIntegrationConfig(const std::string& json_text, IntegrationConfig* out) {
    Json root;
    try {
        root = Json::parse(json_text);
    } catch (const Json::parse_error& e) {
        return invalid(textPosition(json_text, e.byte) + ": not valid JSON");
    }
    if (!root.is_object()) return invalid("the top level must be a JSON object");
    Status st = checkKeys(root, {"format", "version", "device", "opcua", "mes"}, "");
    if (!st.ok()) return st;
    if (!root.contains("format") || root["format"] != kFormat)
        return invalid("'format' must be \"" + std::string(kFormat) + "\"");
    if (!root.contains("version") || root["version"] != 1) return invalid("'version' must be 1");
    IntegrationConfig config;
    // 名字的限制和工件编号一样。
    if (!root.contains("device") || !root["device"].is_string() ||
        !PartIds::isValid(root["device"].get<std::string>()))
        return invalid("'device' must be given as 1 to " + std::to_string(PartIds::kMaxBytes) +
                       " bytes without control characters");
    config.device = root["device"].get<std::string>();
    st = parseSection(root, "opcua", &parseOpcUa, &config.opcua);
    if (st.ok()) st = parseSection(root, "mes", &parseMes, &config.mes);
    if (!st.ok()) return st;
    *out = std::move(config);
    return Status::Ok();
}

Status loadIntegrationConfig(const std::string& data_dir, IntegrationConfig* out) {
    ConfigText file;
    Status st = readConfigText(integrationConfigPath(data_dir), &file);
    if (st.code() == StatusCode::kNotFound) {
        *out = IntegrationConfig();
        return Status::Ok();
    }
    if (st.ok()) st = parseIntegrationConfig(file.bytes, out);
    if (st.ok()) return st;
    return Status(st.code(), std::string(kFileName) + ": " + st.message());
}

}  // namespace station
}  // namespace oi
