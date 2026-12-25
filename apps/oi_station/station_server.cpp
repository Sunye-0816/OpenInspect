// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "station_server.h"

#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "acceleration_check.h"
#include "api_json.h"
#include "audit_log.h"
#include "auth.h"
#include "base64.h"
#include "camera_tuner.h"
#include "config_files.h"
#include "entry_name.h"
#include "event_hub.h"
#include "file_write.h"
#include "flow_try.h"
#include "font_library.h"
#include "http_rules.h"
#include "image_decode.h"
#include "image_message.h"
#include "integration.h"
#include "integration_config.h"
#include "live_runner.h"
#include "lock_manager.h"
#include "log_tail.h"
#include "model_library.h"
#include "oi/flow.h"
#include "oi/ocr_font_file.h"
#include "oi/plugin_api.h"
#include "oi/station.h"
#include "output_json.h"
#include "password_hash.h"
#include "python_scripts.h"
#include "recorder.h"
#include "run_manager.h"
#include "sample_store.h"
#include "secure_web.h"
#include "station_log.h"
#include "time_text.h"
#include "tls_client.h"
#include "training_service.h"
#include "upload_store.h"
#include "utf8_text.h"

#ifndef OI_STATION_VERSION
#error "OI_STATION_VERSION must be defined by CMake"
#endif

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;
using httplib::Request;
using httplib::Response;
using HandlerResponse = httplib::Server::HandlerResponse;

constexpr int kApiVersion = 1;
constexpr std::size_t kMaxBodyBytes = std::size_t{8} * 1024 * 1024;  // 第 1 节：正文最大 8 MiB
// 3.12：上传样图的正文最大 64 MiB，解码以后最大 256 MiB，名字最长 255 字节。
constexpr std::size_t kMaxSampleBodyBytes = std::size_t{64} * 1024 * 1024;
constexpr std::size_t kMaxSampleImageBytes = std::size_t{256} * 1024 * 1024;
constexpr std::size_t kMaxSampleNameBytes = 255;
// 3.17：上传的大文件最大 4 GiB。
constexpr std::size_t kMaxUploadBytes = std::size_t{4} * 1024 * 1024 * 1024;
// 审计日志里登录用的名字最多记这么多字节：合规的名字（最多 32 个字符）都放得下，乱填的长名字截断。
constexpr std::size_t kMaxAuditNameBytes = 128;
constexpr std::size_t kMaxCheckImages = 50;  // 3.25
// 审计日志 GET /api/v1/audit 的 limit（第 2 节）。
constexpr std::size_t kDefaultAuditLimit = 100;
constexpr std::size_t kMaxAuditLimit = 1000;
// pre_request_handler 查好的身份放在 Response::user_data 里的这个键下面，交给资源的处理函数。
constexpr char kIdentityKey[] = "oi_station.identity";
// 3.8：整张缩小图的长边、原图局部的大小。
constexpr int kDefaultMaxSide = 1024;
constexpr int kMinMaxSide = 16;
constexpr int kMaxMaxSide = 4096;
constexpr std::int64_t kMaxRegionPixels = 1024 * 1024;
// 第 4 节：WebSocket 的路径；服务每 30 秒发一次 ping，连续 2 次没回就断开；客户端消息最多 64 KiB。
constexpr char kEventsPath[] = "/api/v1/events";
constexpr time_t kPingIntervalSec = 30;
constexpr int kMaxMissedPongs = 2;
constexpr std::size_t kMaxClientMessageBytes = 64 * 1024;
// 连接线程读客户端消息时最多等多久，然后去发送队列里的消息。
constexpr std::chrono::milliseconds kEventReadTimeout{10};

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
    std::string token;                                 // 登录的令牌（authenticated 时）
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
    std::string node{};   // 加载流程出错时对应的节点 ID（3.5、3.30），空时不写
    std::string param{};  // 改参数出错时对应的参数名（3.30），空时不写
    Json extra = Json::object();  // error 里另外带的字段
};

void sendJson(Response& res, int http_status, const Json& body) {
    res.status = http_status;
    res.set_content(dumpJson(body), "application/json");
}

void sendError(Response& res, const ApiError& e) {
    Json body = errorBody(e.code, e.reason, e.message);
    if (!e.node.empty()) body["error"]["node"] = e.node;
    if (!e.param.empty()) body["error"]["param"] = e.param;
    body["error"].update(e.extra);
    sendJson(res, e.http_status, body);
}

// 请求是不是从加密的端口来的（3.29）。
bool isSecure(const Request& req) {
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
    return req.ssl != nullptr;
#else
    (void)req;
    return false;
#endif
}

const ApiError kNoDataDir = {409, "FailedPrecondition", "", "the service has no data directory"};

// Status 对应的错误（第 1 节的表）。
ApiError errorFor(const Status& st, const std::string& reason = "") {
    return {httpStatusFor(st.code()), statusCodeName(st.code()), reason, st.message()};
}

void sendStatus(Response& res, const Status& st, const std::string& reason = "") {
    sendError(res, errorFor(st, reason));
}

// 锁在别人手里（3.7）：正文在 error 之外再带一个 lock，写着谁锁的。
void sendLocked(Response& res, int http_status, const char* code, const LockInfo& lock,
                const std::string& message) {
    Json body = errorBody(code, "locked", message);
    body["lock"] = lockToJson(lock);
    sendJson(res, http_status, body);
}

// If-Match 里的版本号：去掉两边的引号。
std::string ifMatchRevision(const Request& req) {
    std::string v = req.get_header_value("If-Match");
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    return v;
}

const ApiError kNoEncryption = {409, "FailedPrecondition", "not_supported",
                                "this build has no encryption"};
const ApiError kNoOpcUaCertificate = {404, "NotFound", "no_certificate",
                                      "OPC UA encryption has never been turned on"};

const ApiError kNoIfMatch = {428, "FailedPrecondition", "revision_required",
                             "send If-Match with the revision you read (GET returns it in ETag)"};

// 标注的错误（3.23）：版本不对是 412，别的同 errorFor()。
ApiError labelsError(const Status& st, const std::string& reason) {
    ApiError e = errorFor(st, reason);
    if (reason == "revision_mismatch") e.http_status = 412;
    return e;
}

void setEtag(Response& res, const Json& revision) {
    res.set_header("ETag", "\"" + revision.get<std::string>() + "\"");
}

Json stringsJson(const std::vector<std::string>& items) {
    Json j = Json::array();
    for (const auto& item : items) j.push_back(item);
    return j;
}

// 和 station 共用这个流程文件的别的工位（3.5 的 shared_with）。
std::vector<std::string> sharedWith(const FlowRef& flow, const std::string& station) {
    std::vector<std::string> out;
    for (const auto& s : flow.stations) {
        if (s != station) out.push_back(s);
    }
    return out;
}

// 3.26 的 user 对象。
Json userJson(const std::string& name, Role role) {
    return Json{{"name", name}, {"role", roleName(role)}};
}

// 正文里的 role。
bool readRole(const Json& body, Role* role) {
    const auto it = body.find("role");
    return it != body.end() && it->is_string() && parseRole(it->get<std::string>(), role);
}

Json statusJson(const Status& st) {
    Json j;
    j["code"] = statusCodeName(st.code());
    j["message"] = st.message();
    return j;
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

// 3.30：按 JSON 比较两个参数值是否相同（12 与 12.0 算一样；不把超出 2^53 的整数错当相等；
// 布尔与数字不算一样）。注意 nlohmann::json 的 is_number_integer() 对无符号整数也返回 true，
// 所以要先判断 is_number_unsigned()。
bool jsonNumbersEqual(const Json& a, const Json& b) {
    if (!a.is_number_float() && !b.is_number_float()) {
        if (a.is_number_unsigned() && b.is_number_unsigned()) {
            return a.get<std::uint64_t>() == b.get<std::uint64_t>();
        }
        if (a.is_number_unsigned()) {
            const std::int64_t y = b.get<std::int64_t>();
            return y >= 0 && a.get<std::uint64_t>() == static_cast<std::uint64_t>(y);
        }
        if (b.is_number_unsigned()) {
            const std::int64_t x = a.get<std::int64_t>();
            return x >= 0 && static_cast<std::uint64_t>(x) == b.get<std::uint64_t>();
        }
        return a.get<std::int64_t>() == b.get<std::int64_t>();
    }
    if (a.is_number_float() && b.is_number_float()) {
        return a.get<double>() == b.get<double>();
    }
    auto exactIntDouble = [](const Json& n, double d) -> bool {
        if (!std::isfinite(d) || std::trunc(d) != d) return false;
        if (n.is_number_unsigned()) {
            const std::uint64_t u = n.get<std::uint64_t>();
            return u <= (std::uint64_t{1} << 53) && static_cast<double>(u) == d;
        }
        const std::int64_t x = n.get<std::int64_t>();
        return x >= -(std::int64_t{1} << 53) && x <= (std::int64_t{1} << 53) &&
               static_cast<double>(x) == d;
    };
    return a.is_number_float() ? exactIntDouble(b, a.get<double>())
                               : exactIntDouble(a, b.get<double>());
}

bool jsonValuesEqual(const Json& a, const Json& b) {
    if (a.is_number() && b.is_number()) return jsonNumbersEqual(a, b);
    if (a.type() != b.type()) return false;
    if (a.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (!jsonValuesEqual(a[i], b[i])) return false;
        }
        return true;
    }
    if (a.is_object()) {
        if (a.size() != b.size()) return false;
        for (auto it = a.begin(); it != a.end(); ++it) {
            const auto other = b.find(it.key());
            if (other == b.end() || !jsonValuesEqual(it.value(), other.value())) return false;
        }
        return true;
    }
    return a == b;
}

// 审计日志里单个参数的值（3.30）：文字超过 200 字节截掉，不切断 UTF-8 字符。
Json auditParamValue(const Json& v) {
    if (v.is_string()) return Json(truncateUtf8(v.get<std::string>(), 200));
    return v;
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

// 查询参数里的整数，可以带负号，只认 1~9 位十进制数字。
bool parseQueryInt(const std::string& text, int* out) {
    const bool negative = !text.empty() && text[0] == '-';
    std::size_t count = 0;
    if (!parseQueryCount(negative ? text.substr(1) : text, &count)) return false;
    *out = negative ? -static_cast<int>(count) : static_cast<int>(count);
    return true;
}

// 路径里的检测序号、样图编号：1~20 位十进制数字，不超过 uint64。
bool parseSeq(const std::string& text, std::uint64_t* out) {
    if (text.empty() || text.size() > 20) return false;
    std::uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

bool parseRecordId(const std::string& text, std::int64_t* out) {
    std::uint64_t n = 0;
    if (!parseSeq(text, &n) || !n || n > INT64_MAX) return false;
    *out = static_cast<std::int64_t>(n);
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

// 第 5 节的头。
Json imageHeader(const char* type, const std::string& station, const KeptFrame& frame, int x, int y,
                 const Image& pixels) {
    auto header =
        imageMessageHeader(type, station, frame.seq, frame.frame_id, x, y, pixels, frame.image);
    if (!frame.images.empty()) header["input"] = frame.input;
    return header;
}

// 3.12、3.17 的 name 参数：给人看的名字，可以不带。不合要求时写好错误返回，返回 false。
bool parseNameQuery(const Request& req, Response& res, std::string* name) {
    if (!req.has_param("name")) return true;
    *name = req.get_param_value("name");
    if (name->size() <= kMaxSampleNameBytes && isValidUtf8(*name)) return true;
    sendError(res, {400, "InvalidArgument", "",
                    "name must be UTF-8 text of at most " + std::to_string(kMaxSampleNameBytes) +
                        " bytes"});
    return false;
}

// 路径里的任务编号；不是编号时返回 0，后面当成没有这个任务。
std::int64_t jobIdOf(const Request& req) {
    std::uint64_t id = 0;
    return parseSeq(req.path_params.at("job"), &id) ? static_cast<std::int64_t>(id) : 0;
}

void sendNoSuchJob(const Request& req, Response& res) {
    sendError(res,
              {404, "NotFound", "job_not_found", "no training job " + req.path_params.at("job")});
}

// 3.18 的模型对象。
Json modelJson(const ModelInfo& model, const std::vector<FlowPaths>& flows) {
    Json j;
    j["name"] = model.name;
    j["path"] = model.dir + "/model.onnx";
    j["meta"] = model.meta;
    j["problem"] = nullptr;
    if (!model.problem_code.empty()) {
        j["problem"] = {{"code", model.problem_code}, {"message", model.problem_message}};
    }
    j["evaluation_only"] = model.evaluation_only;
    j["suggested_threshold"] =
        model.suggested_threshold ? Json(*model.suggested_threshold) : Json(nullptr);
    j["can_continue"] = model.can_continue;
    j["size_bytes"] = model.size_bytes;
    j["time"] = formatLocalTime(model.time);
    j["used_by"] = stringsJson(stationsUsing(flows, model.dir));
    return j;
}

// 找不到字模文件：名字不合规则，或者没有这个文件（3.28）。
ApiError noSuchFont(const std::string& name) {
    if (!isValidEntryName(name)) {
        return {400, "InvalidArgument", "bad_name", "not a valid font name"};
    }
    return {404, "NotFound", "font_not_found", "no font named '" + name + "'"};
}

ApiError noSuchPythonOperator(const std::string& name) {
    return {404, "NotFound", "operator_not_found", "no Python operator '" + name + "'"};
}

// a 里有、b 里没有的包，写进审计日志。
Json packagesOnlyIn(const std::vector<python::Package>& a, const std::vector<python::Package>& b) {
    Json list = Json::array();
    for (const python::Package& p : a) {
        const bool in_both = std::any_of(b.begin(), b.end(), [&p](const python::Package& other) {
            return other.name == p.name && other.sha256 == p.sha256;
        });
        if (in_both) continue;
        list.push_back({{"name", p.name}, {"version", p.version}, {"sha256", p.sha256}});
    }
    return list;
}

// 3.28 的 font 对象。
Json fontJson(const FontInfo& font, const std::vector<FlowPaths>& flows) {
    Json j;
    j["name"] = font.name;
    j["path"] = font.path;
    j["revision"] = font.revision;
    j["glyphs"] = font.glyphs;
    j["chars"] = stringsJson(font.chars);
    j["problem"] = nullptr;
    if (!font.problem.empty()) j["problem"] = {{"code", "bad_font"}, {"message", font.problem}};
    j["size_bytes"] = font.size_bytes;
    j["time"] = formatLocalTime(font.time);
    j["used_by"] = stringsJson(stationsUsingFile(flows, font.path));
    return j;
}

// 3.12 的 sample 对象。
Json sampleJson(const Sample& sample) {
    Json j;
    j["id"] = sample.id;
    j["name"] = sample.name;
    j["width"] = sample.image.width;
    j["height"] = sample.image.height;
    j["channels"] = sample.image.channels;
    j["depth"] = depthName(sample.image.depth);
    j["uploaded_by"] = sample.uploaded_by;
    j["time"] = sample.time;
    return j;
}

// 锁的查询参数 id（3.7）：没带时 *has_id = false；带了但为空时写 400 并返回 false。
bool parseLockIdQuery(const Request& req, Response& res, bool* has_id, std::string* id) {
    *has_id = req.has_param("id");
    id->clear();
    if (!*has_id) return true;
    *id = req.get_param_value("id");
    if (id->empty()) {
        sendError(res, {400, "InvalidArgument", "", "id must not be empty"});
        return false;
    }
    return true;
}

// 整张缩小图的 max_side 参数（3.8、3.12），默认 1024。不对时写好错误返回 false。
bool parseMaxSide(const Request& req, Response& res, int* max_side) {
    *max_side = kDefaultMaxSide;
    if (!req.has_param("max_side")) return true;
    std::size_t value = 0;
    if (!parseQueryCount(req.get_param_value("max_side"), &value) || value < kMinMaxSide ||
        value > kMaxMaxSide) {
        sendError(res, {400, "InvalidArgument", "",
                        "max_side must be an integer " + std::to_string(kMinMaxSide) + ".." +
                            std::to_string(kMaxMaxSide)});
        return false;
    }
    *max_side = static_cast<int>(value);
    return true;
}

// 日志最后几行的 tail 参数（3.22、3.32），默认 200。不对时写好错误返回 false。
bool parseTail(const Request& req, Response& res, std::size_t* lines) {
    *lines = 200;
    if (!req.has_param("tail")) return true;
    if (parseQueryCount(req.get_param_value("tail"), lines) && *lines >= 1 && *lines <= 2000) {
        return true;
    }
    sendError(res, {400, "InvalidArgument", "", "tail must be 1 to 2000"});
    return false;
}

// 原图局部的 x、y、w、h 参数（3.8、3.12）。
struct RegionQuery {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// 不对时写好错误返回 false。
bool parseRegionQuery(const Request& req, Response& res, RegionQuery* q) {
    const bool parsed = req.has_param("x") && req.has_param("y") && req.has_param("w") &&
                        req.has_param("h") && parseQueryInt(req.get_param_value("x"), &q->x) &&
                        parseQueryInt(req.get_param_value("y"), &q->y) &&
                        parseQueryInt(req.get_param_value("w"), &q->w) &&
                        parseQueryInt(req.get_param_value("h"), &q->h);
    if (!parsed) {
        sendError(res, {400, "InvalidArgument", "", "x, y, w and h must all be integers"});
        return false;
    }
    if (q->w < 1 || q->h < 1 || static_cast<std::int64_t>(q->w) * q->h > kMaxRegionPixels) {
        sendError(res, {400, "InvalidArgument", "",
                        "w and h must be at least 1 and w * h at most " +
                            std::to_string(kMaxRegionPixels)});
        return false;
    }
    return true;
}

// 整张缩小图（3.8、3.12）：长边不超过 max_side，换成 8 位。header 给出第 5 节的头。
void sendDownscaled(Response& res, const Image& source, int max_side,
                    const std::function<Json(const Image& pixels)>& header) {
    const Image small_image = downscaleTo8Bit(source, max_side);
    if (small_image.empty()) {
        sendError(
            res, {500, "Internal", "",
                  "cannot convert an image with " + std::to_string(source.channels) + " channels"});
        return;
    }
    res.status = 200;
    res.set_content(encodeImageMessage(header(small_image), small_image),
                    "application/octet-stream");
}

// 原图局部（3.8、3.12）：从 (x, y) 起宽 w、高 h，超出原图的部分裁掉。header 给出第 5 节的头。
void sendRegion(Response& res, const Image& source, int x, int y, int w, int h,
                const std::function<Json(int x, int y, const Image& pixels)>& header) {
    Image region;
    int out_x = 0;
    int out_y = 0;
    if (!cropImage(source, x, y, w, h, &region, &out_x, &out_y)) {
        sendError(res, {400, "InvalidArgument", "out_of_image",
                        "the region lies outside the " + std::to_string(source.width) + "x" +
                            std::to_string(source.height) + " image"});
        return;
    }
    res.status = 200;
    res.set_content(encodeImageMessage(header(out_x, out_y, region), region),
                    "application/octet-stream");
}

// 推送中心用的 WebSocket 连接（cpp-httplib）。
class HttplibEventSocket : public EventSocket {
public:
    explicit HttplibEventSocket(httplib::ws::WebSocket& ws) : ws_(ws) {
        ws_.set_read_timeout(kEventReadTimeout);
    }

    ReadResult read(std::string* message) override {
        switch (ws_.read(*message)) {
            case httplib::ws::Text:
                return ReadResult::kText;
            case httplib::ws::Binary:
                return ReadResult::kBinary;
            case httplib::ws::Timeout:
                return ReadResult::kTimeout;
            case httplib::ws::Fail:
                break;
        }
        return ReadResult::kClosed;
    }
    bool sendText(const std::string& text) override { return ws_.send(text); }
    bool sendBinary(const std::string& data) override { return ws_.send(data.data(), data.size()); }
    void close(int code, const std::string& reason) override {
        ws_.close(static_cast<httplib::ws::CloseStatus>(code), reason);
    }

private:
    httplib::ws::WebSocket& ws_;
};

}  // namespace

struct StationServer::Impl {
    using Handler = void (Impl::*)(const Request&, Response&, const Identity&);

    // 请求的正文是什么、最多多大：
    // kJson    JSON，8 MiB。
    // kImage   图片文件（application/octet-stream），64 MiB（3.12、3.20）。
    // kUpload  大文件（application/octet-stream），4 GiB，边收边写盘（3.17）。
    enum class Body { kJson, kImage, kUpload };

    struct Route {
        std::string method;   // GET、POST、PUT、DELETE；HEAD 按 GET 处理
        std::string pattern;  // 例如 "/api/v1/info"，":名字" 段匹配一段路径
        Access access;
        Handler handler;
        Body body = Body::kJson;
    };

    Impl(Registry& r, StationServerOptions o)
        : registry(r),
          options(std::move(o)),
          scripts(&r, pythonOptions()),
          auth(authOptionsFor(options)),
          hub(hubOptions()),
          locks(lockOptionsFor(options, &hub)),
          integration(integrationOptions()),
          run(registry, runOptions()),
          tuner(registry, plugin_mutex, options.camera_tune_idle),
          uploads(uploadOptionsFor(options)),
          models((fs::u8path(options.station_file).parent_path() / "models").u8string()),
          fonts((fs::u8path(options.station_file).parent_path() / "fonts").u8string()),
          training(trainingOptions()),
          acceleration(accelerationOptions()),
          acceleration_check(checkOptions()),
          secure_web(secureWebOptions()) {
        if (!options.data_dir.empty()) {
            audit = std::make_unique<AuditLog>(options.data_dir, AuditLog::kDefaultMaxBytes,
                                               options.clock);
        }
    }

    PythonScripts::Options pythonOptions() const {
        PythonScripts::Options p;
        p.dir = (fs::u8path(options.station_file).parent_path() / "python").u8string();
        p.home = options.python_home;
        p.interpreter = options.python_interpreter;
        return p;
    }

    SecureWebOptions secureWebOptions() {
        SecureWebOptions s;
        s.data_dir = options.data_dir;
        s.extra_names = options.allowed_hosts;
        s.configure = [this](httplib::Server& server) { configure(server); };
        s.clock = options.clock;
        return s;
    }

    static AuthOptions authOptionsFor(const StationServerOptions& o) {
        AuthOptions a;
        a.users_file = o.users_file;
        a.clock = o.clock;
        a.token_lifetime = o.token_lifetime;
        a.hash_params = o.password_hash;
        return a;
    }

    static LockManagerOptions lockOptionsFor(const StationServerOptions& o,
                                             LockListener* listener) {
        LockManagerOptions l;
        l.lifetime = o.lock_lifetime;
        l.listener = listener;
        l.clock = o.clock;
        return l;
    }

    static UploadStoreOptions uploadOptionsFor(const StationServerOptions& o) {
        UploadStoreOptions u;
        // 没有数据目录时不能上传，见 postUpload。
        if (!o.data_dir.empty()) u.dir = (fs::u8path(o.data_dir) / "uploads").u8string();
        u.clock = o.clock;
        return u;
    }

    // models、uploads 在 training 之前构造；hub 比它活得久。
    TrainingServiceOptions trainingOptions() {
        TrainingServiceOptions t;
        t.data_dir = options.data_dir;
        t.tools = options.training_tools;
        if (options.find_gpus) t.find_gpus = options.find_gpus;
        if (options.check_sites) t.check_sites = options.check_sites;
        t.clock = options.clock;
        t.models = &models;
        t.uploads = &uploads;
        t.on_job = [this](const Json& job, const Json& epoch_result) {
            hub.trainingJob(job, epoch_result, now());
        };
        t.on_model_added = [this](const std::string& model, const std::string& by) {
            hub.modelsChanged(model, "added", by, now());
        };
        return t;
    }

    // uploads 在 acceleration 之前构造。
    AccelerationOptions accelerationOptions() {
        AccelerationOptions a;
        a.data_dir = options.data_dir;
        a.plugin = options.acceleration;
        a.package = options.runtime_package;
        a.uploads = &uploads;
        if (options.find_gpus) a.find_gpus = options.find_gpus;
        a.clock = options.clock;
        return a;
    }

    AccelerationCheckOptions checkOptions() {
        AccelerationCheckOptions c;
        c.registry = &registry;
        c.acceleration = &acceleration;
        c.data_dir = options.data_dir;
        c.service_version = OI_STATION_VERSION;
        c.clock = options.clock;
        c.on_change = [this](const Json& check) { hub.accelerationCheck(check, now()); };
        return c;
    }

    RunManagerOptions runOptions() {
        RunManagerOptions r;
        r.station_file = options.station_file;
        r.data_dir = options.data_dir;
        r.records.after_write = [this] { integration.recordsWritten(); };
        r.keep_frames = options.keep_frames;
        r.write_image = options.write_image;
        r.listener = &listeners;
        r.operator_revision = [this](const std::string& op) { return scripts.loadedRevision(op); };
        r.clock = options.clock;
        return r;
    }

    // run 在 integration 之后构造，这些函数等服务启动以后才会被调用。
    IntegrationOptions integrationOptions() {
        IntegrationOptions i;
        i.data_dir = options.data_dir;
        i.version = OI_STATION_VERSION;
        i.run_status = [this] { return run.toJson(); };
        i.login = [this](const std::string& user, const std::string& password,
                         UserAccount* account) { return loginOpcUa(user, password, account); };
        i.current_role = [this](const UserAccount& account) { return auth.currentRole(account); };
        i.part_ids = [this]() -> PartIds& { return run.partIds(); };
        i.trigger = [this](const std::string& station, std::uint64_t* trigger_id) {
            return run.trigger(station, trigger_id);
        };
        i.clock = options.clock;
        return i;
    }

    // 推送中心要的运行状态、统计和查令牌都在这里接上；hub 在 run 之前构造，这些函数等服务启动以后
    // 才会被调用。
    EventHubOptions hubOptions() {
        EventHubOptions h;
        h.run_status = [this] { return run.toJson(); };
        h.locks_status = [this] { return locksJson(); };
        h.take_stats = [this](Json* stations) { return run.takeStats(stations); };
        h.check_token = [this](const std::string& token, TokenIdentity* identity) {
            return auth.check(token, identity);
        };
        h.clock = options.clock;
        return h;
    }

    const Registry& registry;
    const StationServerOptions options;
    // Python 算子（3.32）。登记、去掉时拿着 edit_mutex。
    PythonScripts scripts;
    // 一次只存、删一个脚本，或者装一次包。在 edit_mutex 之前拿：检查脚本、装包可能要很久。
    std::mutex python_mutex;
    std::thread python_loader;  // 服务启动时登记全部脚本，做完以前一直拿着 edit_mutex
    Authenticator auth;
    // hub 要比 run、locks 活得久：它们变化时会通知它。
    EventHub hub;
    LockManager locks;
    // 对接（3.16）。要比 run 活得久：运行中的事、写进库里的记录都会通知它。
    Integration integration;
    // 一次只存一份对接设置。
    std::mutex integration_mutex;
    // 运行中的事给界面的推送和对接。
    struct Listeners final : RunListener {
        explicit Listeners(Impl* i) : impl(i) {}
        void onRunState(RunState state, const std::string& by, const Status* error,
                        TimePoint time) override {
            impl->hub.onRunState(state, by, error, time);
            impl->integration.onRunState(state, by, error, time);
        }
        void onCycle(const cli::CycleResult& result, TimePoint time) override {
            impl->hub.onCycle(result, time);
            impl->integration.onCycle(result, time);
        }
        void onCamera(const cli::CameraEvent& event, const std::string& station_state,
                      TimePoint time) override {
            impl->hub.onCamera(event, station_state, time);
            impl->integration.onCamera(event, station_state, time);
        }
        void onTrigger(const cli::TriggerEvent& event, TimePoint time) override {
            impl->integration.onTrigger(event, time);
            impl->hub.onTrigger(event, time);
        }
        Impl* impl;
    };
    Listeners listeners{this};
    RunManager run;
    std::unique_ptr<AuditLog> audit;  // 没有数据目录时为空
    httplib::Server http;
    std::vector<Route> routes;
    std::thread thread;
    // 每隔 lock_sweep_interval 去掉过期的锁、令牌失效的锁（3.7）和放了太久的上传（3.17）。
    std::thread lock_sweeper;
    std::mutex sweeper_mutex;
    std::condition_variable sweeper_wake;
    bool sweeper_stop = false;
    // 进到插件里的查询（创建推理后端和相机驱动、查找相机）一次只做一个，插件不用考虑并发。
    std::mutex plugin_mutex;
    // 替换工位文件、流程（3.4、3.5）、试跑（3.11）和开始运行一次只做一个：替换要在停止的时候做完，
    // 开始运行读到的是替换前或者替换后的完整文件，试跑跑完了才开始运行。
    std::mutex edit_mutex;
    // 试跑同一时间只跑一个（3.11）：拿不到这个锁就是别人正在试跑。在 edit_mutex 之前拿。
    std::mutex try_mutex;
    // 最近一次试跑加载好的流程（3.11）。在 edit_mutex 里读写，在 plugin_mutex 里放掉。
    struct TriedFlow {
        std::string station;
        std::string path;  // 流程文件的路径，相对路径参数按它的目录解析
        std::string text;  // 加载的原文（去掉不运行的节点以后）
        std::unique_ptr<Flow> flow;
    };
    TriedFlow tried;
    // edit_mutex 管线程的启停，replay_mutex 管进度、结果和取消标志。join 时不持有后者。
    std::thread replay_thread;
    std::mutex replay_mutex;
    std::int64_t replay_id = 0;
    bool cancel_replay = false;
    Json replay, replay_results;
    std::chrono::steady_clock::time_point next_replay_event{};
    void getOrCancelReplay(const Request&, Response&, const Identity&);
    using Inputs = std::vector<std::string>;
    void startReplay(Response&, const std::string&, const Inputs&, bool, const RecordFilter&,
                     const std::set<std::int64_t>&);
    void runReplay(std::vector<ReplayInput>, Inputs, bool);
    using Images = std::map<std::string, Image>;
    bool decodePart(const ReplayInput& row, const Inputs& inputs, Images& images, std::string& why,
                    bool cache);
    static bool matches(const Inputs& inputs, const cli::SavedPart& files);
    void stopReplay();
    void notifyReplay();
    bool decodeRecord(std::int64_t, const std::string&, const Json&, Image*, std::string*,
                      bool use_cache = true);
    // 调曝光（3.31）。打开时拿着 edit_mutex，开始运行时放开。
    CameraTuner tuner;
    void postTune(const Request& req, Response& res, const Identity& who);
    void putTune(const Request& req, Response& res, const Identity& who);
    void postTuneShot(const Request& req, Response& res, const Identity& who);
    void deleteTune(const Request& req, Response& res, const Identity& who);
    // 运行记录的最近两张解码图，合计最多 256 MiB。
    struct RecordImage {
        std::int64_t id;
        std::string input;
        std::string file;
        fs::file_time_type stamp;
        std::uintmax_t bytes;
        Image image;
    };
    std::mutex record_decode_mutex;
    std::deque<RecordImage> record_cache;  // 几台相机的工位留最近两件的图
    // 样图（3.12）。上传的同一时间只解码一张：解码时内存里会多出一张最大 256 MiB 的图。
    SampleStore samples;
    std::mutex sample_decode_mutex;
    // 上传的大文件（3.17）和模型库（3.18）。
    UploadStore uploads;
    ModelLibrary models;
    FontLibrary fonts;  // 字模库（3.28）
    // 训练环境、数据集、权重和训练任务（3.19~3.22）。
    TrainingService training;
    // 显卡加速（3.25），和上次推给界面的状态。
    Acceleration acceleration;
    std::mutex acceleration_mutex;
    std::string acceleration_state;
    AccelerationCheck acceleration_check;
    // 加密的端口（3.29）。最后构造：它的请求线程要用上面的一切。
    std::mutex https_mutex;  // 一次只改一样
    SecureWeb secure_web;
    std::string started_at;
    int port = 0;
    bool started = false;
    bool stopped = false;

    std::chrono::system_clock::time_point now() const {
        return options.clock ? options.clock() : std::chrono::system_clock::now();
    }

    void setup();
    // 给一个 HTTP 服务器挂上全部资源、检查和上限。加密和不加密的端口各调用一次。
    void configure(httplib::Server& server);
    void addRoute(const std::string& method, const std::string& pattern, Access access,
                  Handler handler, Body body = Body::kJson);
    const Route* findRoute(const Request& req) const;
    std::vector<std::string> methodsForPath(const std::string& path) const;
    // 没有这个资源（404），或者有但不能用这个方法（405）。
    void sendNoSuchResource(const Request& req, Response& res) const;
    bool isLocal(const std::string& client) const {
        return options.is_local ? options.is_local(client) : isLoopbackAddress(client);
    }
    // 3.10：设了别的电脑只能用加密连接时，转走或者拒绝不加密的请求。处理好了返回 true。
    bool refusePlainHttp(const Request& req, Response& res) const;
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
    // 名字和密码没通过时的应答和审计日志，postLogin 和 putPassword 共用。wrong 是密码不对时的应答。
    void failLogin(Response& res, LoginOutcome outcome, const LoginResult& result,
                   const ApiError& wrong, AuditRecord* record);
    void putPassword(const Request& req, Response& res, const Identity& who);
    void getUsers(const Request& req, Response& res, const Identity& who);
    void postUser(const Request& req, Response& res, const Identity& who);
    void putUser(const Request& req, Response& res, const Identity& who);
    void deleteUser(const Request& req, Response& res, const Identity& who);
    // 查询参数里的名字；没带，或者是自己的，写好错误返回 false。
    bool parseUserQuery(const Request& req, Response& res, const Identity& who, std::string* name);
    // 改账号没成：返回错误，写审计日志。
    void failUserChange(Response& res, const Status& st, const std::string& reason,
                        AuditRecord* record);
    void getAudit(const Request& req, Response& res, const Identity& who);
    void getRegistry(const Request& req, Response& res, const Identity& who);
    void getCameras(const Request& req, Response& res, const Identity& who);
    void getRun(const Request& req, Response& res, const Identity& who);
    void postRunStart(const Request& req, Response& res, const Identity& who);
    void postRunStop(const Request& req, Response& res, const Identity& who);
    void getFrames(const Request& req, Response& res, const Identity& who);
    void getFrameImage(const Request& req, Response& res, const Identity& who);
    void getFrameRegion(const Request& req, Response& res, const Identity& who);
    void getEvents(const Request& req, Response& res, const Identity& who);
    void getStationFile(const Request& req, Response& res, const Identity& who);
    void getFlow(const Request& req, Response& res, const Identity& who);
    void getLocks(const Request& req, Response& res, const Identity& who);
    void postStationFileLock(const Request& req, Response& res, const Identity& who);
    void deleteStationFileLock(const Request& req, Response& res, const Identity& who);
    void postFlowLock(const Request& req, Response& res, const Identity& who);
    void deleteFlowLock(const Request& req, Response& res, const Identity& who);
    void putStationFile(const Request& req, Response& res, const Identity& who);
    void putFlow(const Request& req, Response& res, const Identity& who);
    void putFlowParams(const Request& req, Response& res, const Identity& who);
    void postFlowTry(const Request& req, Response& res, const Identity& who);
    void putPart(const Request& req, Response& res, const Identity& who);
    void postTrigger(const Request& req, Response& res, const Identity& who);
    void getIntegration(const Request& req, Response& res, const Identity& who);
    void getIntegrationConfig(const Request& req, Response& res, const Identity& who);
    void putIntegrationConfig(const Request& req, Response& res, const Identity& who);
    void postIntegrationMesTest(const Request& req, Response& res, const Identity& who);
    void postMesCertificate(const Request& req, Response& res, const Identity& who);
    void getOpcUaCertificate(const Request& req, Response& res, const Identity& who);
    void postOpcUaCertificate(const Request& req, Response& res, const Identity& who);
    void getOpcUaClients(const Request& req, Response& res, const Identity& who);
    void postOpcUaClient(const Request& req, Response& res, const Identity& who);
    void deleteOpcUaClient(const Request& req, Response& res, const Identity& who);
    bool queryRecords(Response&, const RecordFilter*, std::int64_t, Json*,
                      std::string* file = nullptr, cli::SavedPart* files = nullptr);
    bool recordImage(Response&, std::int64_t, Json*, Image*, const Request* req = nullptr);
    void getRecords(const Request&, Response&, const Identity&);
    void getRecord(const Request&, Response&, const Identity&);
    void getHttps(const Request& req, Response& res, const Identity& who);
    void putHttps(const Request& req, Response& res, const Identity& who);
    void postHttpsCertificate(const Request& req, Response& res, const Identity& who);
    // 改加密设置以前的检查：这个版本有加密、有数据目录，正文是 JSON 对象。不行时写好错误返回
    // false。
    bool parseHttpsBody(const Request& req, Response& res, Json* body);
    // 改好了：写审计日志，推 config_changed，返回现在的状态。
    void finishHttps(Response& res, const Identity& who, AuditRecord* record);
    void getSamples(const Request& req, Response& res, const Identity& who);
    void postSample(const Request& req, Response& res, const Identity& who);
    void getSampleImage(const Request& req, Response& res, const Identity& who);
    void getSampleRegion(const Request& req, Response& res, const Identity& who);
    void deleteSample(const Request& req, Response& res, const Identity& who);
    void postUpload(const Request& req, Response& res, const Identity& who,
                    const httplib::ContentReader& reader);
    void deleteUpload(const Request& req, Response& res, const Identity& who);
    void getModels(const Request& req, Response& res, const Identity& who);
    void getModel(const Request& req, Response& res, const Identity& who);
    void getModelFile(const Request& req, Response& res, const Identity& who);
    void postModel(const Request& req, Response& res, const Identity& who);
    void deleteModel(const Request& req, Response& res, const Identity& who);
    void getFonts(const Request& req, Response& res, const Identity& who);
    void getFont(const Request& req, Response& res, const Identity& who);
    void putFont(const Request& req, Response& res, const Identity& who);
    void deleteFont(const Request& req, Response& res, const Identity& who);
    // 换掉、删掉字模文件以前，把旧的存进数据目录的 backups/。
    Status backUpFont(const std::string& name, const std::string& bytes, std::string* backup);
    // 3.32 的 operator 对象。
    Json pythonJson(const PythonScriptInfo& script, const std::vector<FlowPaths>& flows) const;
    // 找路径里的脚本；找不到时写好错误返回 false。
    bool lookupPython(const Request& req, Response& res, PythonScriptInfo* script,
                      ConfigText* file);
    Status backUpPython(const std::string& name, const std::string& bytes, std::string* backup);
    void getPython(const Request& req, Response& res, const Identity& who);
    void getPythonOperator(const Request& req, Response& res, const Identity& who);
    void putPythonOperator(const Request& req, Response& res, const Identity& who);
    void deletePythonOperator(const Request& req, Response& res, const Identity& who);
    void getPythonLog(const Request& req, Response& res, const Identity& who);
    void postPythonPackages(const Request& req, Response& res, const Identity& who);
    void deletePythonPackage(const Request& req, Response& res, const Identity& who);
    // 装、删包，写审计日志、推消息。不行时写好错误返回，返回 false。
    bool changePythonPackages(Response& res, const Identity& who,
                              const std::vector<python::PackageFile>& add,
                              const std::string& remove, AuditRecord* record);
    // 3.25。状态和上次推的不一样，或者 who 改了设置时推给界面。
    Json accelerationJson(const Identity* who = nullptr);
    // 有没有别的事占着显卡。拿着 edit_mutex 时调用，结果才不会马上变。
    StationBusy stationBusy();
    // 改显卡加速的时候不能在运行、试跑、批量重跑。能改时两个锁都拿着，不能时写好错误返回 false。
    bool lockIdle(Response& res, AuditRecord* record, std::unique_lock<std::mutex>* trying,
                  std::unique_lock<std::mutex>* edit);
    void getAcceleration(const Request& req, Response& res, const Identity& who);
    void putAcceleration(const Request& req, Response& res, const Identity& who);
    void postRuntime(const Request& req, Response& res, const Identity& who);
    void deleteRuntime(const Request& req, Response& res, const Identity& who);
    // 读请求，找模型和图。不对时写好错误返回 false。
    bool parseCheck(const Json& body, Response& res, CheckRequest* out);
    bool addCheckRecords(const std::set<std::int64_t>& ids, Response& res, CheckRequest* out);
    void finishCheck(const Json& check, const Identity& who);
    void getCheck(const Request& req, Response& res, const Identity& who);
    void postCheck(const Request& req, Response& res, const Identity& who);
    void deleteCheck(const Request& req, Response& res, const Identity& who);
    void getTraining(const Request& req, Response& res, const Identity& who);
    void postTrainingEnv(const Request& req, Response& res, const Identity& who);
    void deleteTrainingEnv(const Request& req, Response& res, const Identity& who);
    void getDatasets(const Request& req, Response& res, const Identity& who);
    void getDataset(const Request& req, Response& res, const Identity& who);
    void postDataset(const Request& req, Response& res, const Identity& who);
    void getDatasetFile(const Request& req, Response& res, const Identity& who);
    void putDatasetFile(const Request& req, Response& res, const Identity& who);
    void deleteDataset(const Request& req, Response& res, const Identity& who);
    void getDatasetImages(const Request& req, Response& res, const Identity& who);
    void getLabels(const Request& req, Response& res, const Identity& who);
    void putLabels(const Request& req, Response& res, const Identity& who);
    void deleteLabels(const Request& req, Response& res, const Identity& who);
    void putClasses(const Request& req, Response& res, const Identity& who);
    void getWeights(const Request& req, Response& res, const Identity& who);
    void deleteWeights(const Request& req, Response& res, const Identity& who);
    void getJobs(const Request& req, Response& res, const Identity& who);
    void postJob(const Request& req, Response& res, const Identity& who);
    void getJob(const Request& req, Response& res, const Identity& who);
    void getJobLog(const Request& req, Response& res, const Identity& who);
    void postJobStop(const Request& req, Response& res, const Identity& who);
    void deleteJob(const Request& req, Response& res, const Identity& who);
    void getAssistant(const Request& req, Response& res, const Identity& who);
    void postAssistant(const Request& req, Response& res, const Identity& who);
    void deleteAssistant(const Request& req, Response& res, const Identity& who);
    // 问标注助手：路径的最后一段是要它做什么。
    void askAssistant(const Request& req, Response& res, const Identity& who);
    // 找路径里的模型；找不到时写好错误返回，返回 false。
    bool lookupModel(const Request& req, Response& res, ModelInfo* model);
    // 各个工位的流程用到的文件；工位文件读不了时为空。
    std::vector<FlowPaths> flowPaths() const;
    // 放掉试跑留着的流程（算子在插件的锁里放掉）。拿着 edit_mutex 调用。
    void releaseTriedFlow();
    // 同上，批量重跑正在用它时不放。流程用到的文件要换、要删时调用。
    void releaseIdleTriedFlow();
    // 3.9：界面目录里的文件（GET、HEAD，不用登录）。
    void serveUiFile(const Request& req, Response& res);
    // WebSocket 的握手前检查（3.10、第 4 节）：Origin、连接数。通过时返回 true。
    bool checkEventsHandshake(const Request& req, Response& res);
    void serveEvents(const Request& req, httplib::ws::WebSocket& ws);

    // 开始运行并写审计日志 run.start。auto_start：服务启动后自动开始的。现在不能开始（HTTP 的
    // 409）时 *conflict 是 reason："running"（不是
    // stopped）、"job_running"（正在训练、转换），这时不算一次 开始，不写审计日志；否则为空。
    Status startRun(const Identity& who, bool auto_start, std::string* conflict);
    // 停止运行；这次调用停下来的才写审计日志 run.stop，service_exit 时写明是服务退出。
    Status stopRun(const Identity& who, bool service_exit);
    // 找 {id}、{seq} 指的那一帧；找不到时写好错误返回，返回 false。
    bool lookupFrame(const Request& req, Response& res, std::string* station, KeptFrame* frame);
    // 找路径里的样图编号指的那一张；找不到时写好错误返回，返回 false。
    bool lookupSample(const Request& req, Response& res, Sample* sample);
    // 按磁盘上现在的工位文件找工位 station 的流程文件（第 1 节、3.5）。找不到时返回 false，
    // *error 是要返回的错误。station_file 不为空时给出解析好的工位文件。
    bool findFlow(const std::string& station, FlowRef* flow, StationFile* station_file,
                  ApiError* error);
    // 同 findFlow，工位是路径里的 {id}；找不到时写好错误返回 false。
    bool lookupFlow(const Request& req, Response& res, std::string* station, FlowRef* flow);
    // 替换（3.4、3.5）共用的第 1~3 步：运行中、锁、If-Match，再检查正文是 {"content": {...}}。
    // 通过时 *current 是现在的文件，*content 是新内容；不通过时写好错误和审计日志，返回 false。
    // create 为 true 时是新建（3.5，带 If-None-Match: *）：第 3 步改成检查文件不在，*current 为空。
    bool checkReplace(const Request& req, Response& res, const Identity& who, LockTarget target,
                      const std::string& path, const std::string& what, bool create,
                      AuditRecord* record, ConfigText* current, Json* content);
    // 锁的检查（3.4、3.5、3.30 共用）。
    bool checkEditLock(Response& res, const Identity& who, LockTarget target,
                       const std::string& path, const std::string& what, AuditRecord* record);
    // 版本检查（If-None-Match / If-Match 与读当前文件，3.4、3.5、3.16、3.30 共用）。
    bool checkFileRevision(const Request& req, Response& res, const std::string& path,
                           const std::string& what, bool create, AuditRecord* record,
                           ConfigText* current);
    // 版本检查 + 解析正文 {"content": {...}}（3.16 的设置只要这些）。
    bool checkRevision(const Request& req, Response& res, const std::string& path,
                       const std::string& what, bool create, AuditRecord* record,
                       ConfigText* current, Json* content);
    // 替换失败：返回错误，同时写审计日志（result 是错误码，detail 带 reason 和 message）。
    void failReplace(Response& res, const ApiError& e, AuditRecord* record);
    // 锁定（续期）、解锁（3.7）。what 是错误信息里锁住的东西，例如 "the station file"。
    void acquireLock(const Request& req, Response& res, const Identity& who, LockTarget target,
                     const std::string& path, std::vector<std::string> stations,
                     const std::string& what);
    void releaseLock(const Request& req, Response& res, const Identity& who, LockTarget target,
                     const std::string& path, const std::string& what);
    void writeLockBreakAudit(const Identity& who, const LockInfo& broken);
    Json locksJson() const;
    void sweepLocks();
    bool loginOpcUa(const std::string& user, const std::string& password, UserAccount* account);
};

void StationServer::Impl::setup() {
    addRoute("GET", "/api/v1/info", Access::kPublic, &Impl::getInfo);
    addRoute("POST", "/api/v1/auth/login", Access::kPublic, &Impl::postLogin);
    addRoute("POST", "/api/v1/auth/logout", Access::kPublic, &Impl::postLogout);
    addRoute("GET", "/api/v1/auth/me", Access::kViewer, &Impl::getMe);
    addRoute("PUT", "/api/v1/auth/password", Access::kViewer, &Impl::putPassword);
    addRoute("GET", "/api/v1/users", Access::kAdmin, &Impl::getUsers);
    addRoute("POST", "/api/v1/users", Access::kAdmin, &Impl::postUser);
    addRoute("PUT", "/api/v1/users", Access::kAdmin, &Impl::putUser);
    addRoute("DELETE", "/api/v1/users", Access::kAdmin, &Impl::deleteUser);
    addRoute("GET", "/api/v1/audit", Access::kEngineer, &Impl::getAudit);
    addRoute("GET", "/api/v1/registry", Access::kViewer, &Impl::getRegistry);
    addRoute("GET", "/api/v1/cameras", Access::kViewer, &Impl::getCameras);
    addRoute("GET", "/api/v1/run", Access::kViewer, &Impl::getRun);
    addRoute("POST", "/api/v1/run/start", Access::kEngineer, &Impl::postRunStart);
    addRoute("POST", "/api/v1/run/stop", Access::kEngineer, &Impl::postRunStop);
    addRoute("GET", "/api/v1/station-file", Access::kViewer, &Impl::getStationFile);
    addRoute("PUT", "/api/v1/station-file", Access::kEngineer, &Impl::putStationFile);
    addRoute("POST", "/api/v1/station-file/lock", Access::kEngineer, &Impl::postStationFileLock);
    addRoute("DELETE", "/api/v1/station-file/lock", Access::kEngineer,
             &Impl::deleteStationFileLock);
    addRoute("GET", "/api/v1/stations/:id/flow", Access::kViewer, &Impl::getFlow);
    addRoute("PUT", "/api/v1/stations/:id/flow", Access::kEngineer, &Impl::putFlow);
    addRoute("PUT", "/api/v1/stations/:id/flow/params", Access::kEngineer, &Impl::putFlowParams);
    addRoute("POST", "/api/v1/stations/:id/flow/replay", Access::kEngineer, &Impl::postFlowTry);
    addRoute("GET", "/api/v1/stations/:id/flow/replay/:n", Access::kViewer,
             &Impl::getOrCancelReplay);
    addRoute("DELETE", "/api/v1/stations/:id/flow/replay/:n", Access::kEngineer,
             &Impl::getOrCancelReplay);
    addRoute("POST", "/api/v1/stations/:id/flow/try", Access::kEngineer, &Impl::postFlowTry);
    addRoute("PUT", "/api/v1/stations/:id/part", Access::kEngineer, &Impl::putPart);
    addRoute("POST", "/api/v1/stations/:id/trigger", Access::kEngineer, &Impl::postTrigger);
    addRoute("POST", "/api/v1/stations/:id/camera/tune", Access::kEngineer, &Impl::postTune);
    addRoute("PUT", "/api/v1/stations/:id/camera/tune/:tune", Access::kEngineer, &Impl::putTune);
    addRoute("DELETE", "/api/v1/stations/:id/camera/tune/:tune", Access::kEngineer,
             &Impl::deleteTune);
    addRoute("POST", "/api/v1/stations/:id/camera/tune/:tune/shot", Access::kEngineer,
             &Impl::postTuneShot);
    addRoute("POST", "/api/v1/stations/:id/flow/lock", Access::kEngineer, &Impl::postFlowLock);
    addRoute("DELETE", "/api/v1/stations/:id/flow/lock", Access::kEngineer, &Impl::deleteFlowLock);
    addRoute("GET", "/api/v1/integration", Access::kViewer, &Impl::getIntegration);
    addRoute("GET", "/api/v1/integration/config", Access::kAdmin, &Impl::getIntegrationConfig);
    addRoute("PUT", "/api/v1/integration/config", Access::kAdmin, &Impl::putIntegrationConfig);
    addRoute("POST", "/api/v1/integration/mes/test", Access::kAdmin, &Impl::postIntegrationMesTest);
    addRoute("POST", "/api/v1/integration/mes/certificate", Access::kAdmin,
             &Impl::postMesCertificate);
    addRoute("GET", "/api/v1/integration/opcua/certificate", Access::kAdmin,
             &Impl::getOpcUaCertificate);
    addRoute("POST", "/api/v1/integration/opcua/certificate", Access::kAdmin,
             &Impl::postOpcUaCertificate);
    addRoute("GET", "/api/v1/integration/opcua/clients", Access::kAdmin, &Impl::getOpcUaClients);
    addRoute("POST", "/api/v1/integration/opcua/clients", Access::kAdmin, &Impl::postOpcUaClient);
    addRoute("DELETE", "/api/v1/integration/opcua/clients/:sha256", Access::kAdmin,
             &Impl::deleteOpcUaClient);
    addRoute("GET", "/api/v1/locks", Access::kViewer, &Impl::getLocks);
    addRoute("GET", "/api/v1/stations/:id/frames", Access::kViewer, &Impl::getFrames);
    addRoute("GET", "/api/v1/stations/:id/frames/:seq/image", Access::kViewer,
             &Impl::getFrameImage);
    addRoute("GET", "/api/v1/stations/:id/frames/:seq/region", Access::kViewer,
             &Impl::getFrameRegion);
    addRoute("GET", "/api/v1/records", Access::kViewer, &Impl::getRecords);
    addRoute("GET", "/api/v1/records/:record", Access::kViewer, &Impl::getRecord);
    addRoute("GET", "/api/v1/records/:record/image", Access::kViewer, &Impl::getRecord);
    addRoute("GET", "/api/v1/records/:record/region", Access::kViewer, &Impl::getRecord);
    addRoute("GET", "/api/v1/samples", Access::kViewer, &Impl::getSamples);
    addRoute("POST", "/api/v1/samples", Access::kEngineer, &Impl::postSample, Body::kImage);
    addRoute("GET", "/api/v1/samples/:sample/image", Access::kViewer, &Impl::getSampleImage);
    addRoute("GET", "/api/v1/samples/:sample/region", Access::kViewer, &Impl::getSampleRegion);
    addRoute("DELETE", "/api/v1/samples/:sample", Access::kEngineer, &Impl::deleteSample);
    // 边收边写盘，要用 HTTP 库的另一种处理函数，见 configure()。
    addRoute("POST", "/api/v1/uploads", Access::kEngineer, nullptr, Body::kUpload);
    addRoute("DELETE", "/api/v1/uploads/:upload", Access::kEngineer, &Impl::deleteUpload);
    addRoute("GET", "/api/v1/models", Access::kViewer, &Impl::getModels);
    addRoute("POST", "/api/v1/models", Access::kEngineer, &Impl::postModel);
    addRoute("GET", "/api/v1/models/:model", Access::kViewer, &Impl::getModel);
    addRoute("DELETE", "/api/v1/models/:model", Access::kEngineer, &Impl::deleteModel);
    addRoute("GET", "/api/v1/models/:model/files/:file", Access::kEngineer, &Impl::getModelFile);
    addRoute("GET", "/api/v1/fonts", Access::kViewer, &Impl::getFonts);
    addRoute("GET", "/api/v1/fonts/:font", Access::kViewer, &Impl::getFont);
    addRoute("PUT", "/api/v1/fonts/:font", Access::kEngineer, &Impl::putFont);
    addRoute("DELETE", "/api/v1/fonts/:font", Access::kEngineer, &Impl::deleteFont);
    addRoute("GET", "/api/v1/python", Access::kViewer, &Impl::getPython);
    addRoute("GET", "/api/v1/python/operators/:name", Access::kEngineer, &Impl::getPythonOperator);
    addRoute("PUT", "/api/v1/python/operators/:name", Access::kAdmin, &Impl::putPythonOperator);
    addRoute("DELETE", "/api/v1/python/operators/:name", Access::kAdmin,
             &Impl::deletePythonOperator);
    addRoute("GET", "/api/v1/python/operators/:name/log", Access::kEngineer, &Impl::getPythonLog);
    addRoute("POST", "/api/v1/python/packages", Access::kAdmin, &Impl::postPythonPackages);
    addRoute("DELETE", "/api/v1/python/packages/:package", Access::kAdmin,
             &Impl::deletePythonPackage);
    addRoute("GET", "/api/v1/acceleration", Access::kViewer, &Impl::getAcceleration);
    addRoute("PUT", "/api/v1/acceleration", Access::kAdmin, &Impl::putAcceleration);
    addRoute("POST", "/api/v1/acceleration/runtime", Access::kAdmin, &Impl::postRuntime);
    addRoute("DELETE", "/api/v1/acceleration/runtime", Access::kAdmin, &Impl::deleteRuntime);
    addRoute("GET", "/api/v1/acceleration/check", Access::kViewer, &Impl::getCheck);
    addRoute("POST", "/api/v1/acceleration/check", Access::kEngineer, &Impl::postCheck);
    addRoute("DELETE", "/api/v1/acceleration/check", Access::kEngineer, &Impl::deleteCheck);
    addRoute("GET", "/api/v1/training", Access::kViewer, &Impl::getTraining);
    addRoute("POST", "/api/v1/training/env", Access::kAdmin, &Impl::postTrainingEnv);
    addRoute("DELETE", "/api/v1/training/env", Access::kAdmin, &Impl::deleteTrainingEnv);
    addRoute("GET", "/api/v1/training/datasets", Access::kEngineer, &Impl::getDatasets);
    addRoute("POST", "/api/v1/training/datasets", Access::kEngineer, &Impl::postDataset);
    addRoute("GET", "/api/v1/training/datasets/:dataset", Access::kEngineer, &Impl::getDataset);
    addRoute("DELETE", "/api/v1/training/datasets/:dataset", Access::kEngineer,
             &Impl::deleteDataset);
    addRoute("GET", "/api/v1/training/datasets/:dataset/files", Access::kEngineer,
             &Impl::getDatasetFile);
    addRoute("PUT", "/api/v1/training/datasets/:dataset/files", Access::kEngineer,
             &Impl::putDatasetFile, Body::kImage);
    addRoute("GET", "/api/v1/training/datasets/:dataset/images", Access::kEngineer,
             &Impl::getDatasetImages);
    addRoute("GET", "/api/v1/training/datasets/:dataset/labels", Access::kEngineer,
             &Impl::getLabels);
    addRoute("PUT", "/api/v1/training/datasets/:dataset/labels", Access::kEngineer,
             &Impl::putLabels);
    addRoute("DELETE", "/api/v1/training/datasets/:dataset/labels", Access::kEngineer,
             &Impl::deleteLabels);
    addRoute("PUT", "/api/v1/training/datasets/:dataset/classes", Access::kEngineer,
             &Impl::putClasses);
    addRoute("GET", "/api/v1/training/weights", Access::kEngineer, &Impl::getWeights);
    addRoute("DELETE", "/api/v1/training/weights/:weights", Access::kEngineer,
             &Impl::deleteWeights);
    addRoute("GET", "/api/v1/training/jobs", Access::kViewer, &Impl::getJobs);
    addRoute("POST", "/api/v1/training/jobs", Access::kEngineer, &Impl::postJob);
    addRoute("GET", "/api/v1/training/jobs/:job", Access::kViewer, &Impl::getJob);
    addRoute("DELETE", "/api/v1/training/jobs/:job", Access::kEngineer, &Impl::deleteJob);
    addRoute("GET", "/api/v1/training/jobs/:job/log", Access::kEngineer, &Impl::getJobLog);
    addRoute("POST", "/api/v1/training/jobs/:job/stop", Access::kEngineer, &Impl::postJobStop);
    addRoute("GET", "/api/v1/training/assistant", Access::kEngineer, &Impl::getAssistant);
    addRoute("POST", "/api/v1/training/assistant", Access::kEngineer, &Impl::postAssistant);
    addRoute("DELETE", "/api/v1/training/assistant", Access::kEngineer, &Impl::deleteAssistant);
    for (const char* method : {"segment", "find", "prepare"}) {
        addRoute("POST", std::string("/api/v1/training/assistant/") + method, Access::kEngineer,
                 &Impl::askAssistant);
    }
    // WebSocket 在 hello 里查令牌（浏览器的 WebSocket 不能带 Authorization 头），握手本身不用登录。
    // 不升级的 GET 返回 400。
    addRoute("GET", kEventsPath, Access::kPublic, &Impl::getEvents);
    addRoute("GET", "/api/v1/https", Access::kViewer, &Impl::getHttps);
    addRoute("PUT", "/api/v1/https", Access::kAdmin, &Impl::putHttps);
    addRoute("POST", "/api/v1/https/certificate", Access::kAdmin, &Impl::postHttpsCertificate);

    configure(http);
}

void StationServer::Impl::configure(httplib::Server& server) {
    for (std::size_t index = 0; index < routes.size(); ++index) {
        const Route& route = routes[index];
        if (route.body == Body::kUpload) {
            server.Post(route.pattern, [this](const Request& req, Response& res,
                                              const httplib::ContentReader& reader) {
                // pre_request_handler 通过了才会走到这里，身份一定在。
                postUpload(req, res, *res.user_data.get<Identity>(kIdentityKey), reader);
            });
            continue;
        }
        auto fn = [this, index](const Request& req, Response& res) { dispatch(index, req, res); };
        if (route.method == "GET") {
            server.Get(route.pattern, fn);
        } else if (route.method == "POST") {
            server.Post(route.pattern, fn);
        } else if (route.method == "PUT") {
            server.Put(route.pattern, fn);
        } else if (route.method == "DELETE") {
            server.Delete(route.pattern, fn);
        }
    }
    server.WebSocket(kEventsPath, [this](const Request& req, httplib::ws::WebSocket& ws) {
        serveEvents(req, ws);
    });
    server.set_websocket_ping_interval(kPingIntervalSec);
    server.set_websocket_max_missed_pongs(kMaxMissedPongs);
    server.set_websocket_max_message_length(kMaxClientMessageBytes);

    // 正文的上限按资源在 authorize 里先查 Content-Length（见 Body），这里只是兜底。
    server.set_payload_max_length(kMaxUploadBytes);

    // 同一个端口不能被第二个进程绑上：macOS、Linux 上 cpp-httplib 默认用的 SO_REUSEPORT
    // 允许两个进程 同时监听（Linux 还会把连接分给两边），Windows 上的 SO_REUSEADDR
    // 允许别的程序抢端口。
    server.set_socket_options([](socket_t sock) {
#if defined(_WIN32)
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    });

    // 3.10：每个请求（包括静态文件和找不到的路径）先查 Host 头，挡 DNS 重绑定。然后是 3.9：有界面
    // 目录时，不在 /api/ 下的 GET 直接给界面的文件，不用登录。
    server.set_pre_routing_handler([this](const Request& req, Response& res) {
        if (!isAllowedHost(req.get_header_value("Host"), options.allowed_hosts)) {
            sendError(res,
                      {403, "PermissionDenied", "host_not_allowed",
                       "Host must be an IP address, localhost or a host name allowed at startup"});
            return HandlerResponse::Handled;
        }
        if (refusePlainHttp(req, res)) return HandlerResponse::Handled;
        if (!options.ui_dir.empty() && (req.method == "GET" || req.method == "HEAD") &&
            !isApiPath(req.path)) {
            serveUiFile(req, res);
            return HandlerResponse::Handled;
        }
        // 没有这个资源时不收正文：不然 HTTP 库会先把它收进内存，没登录的也能发。
        if (hasBody(req)) {
            const std::vector<std::string> methods = methodsForPath(req.path);
            if (std::find(methods.begin(), methods.end(), req.method) == methods.end()) {
                sendNoSuchResource(req, res);
                return HandlerResponse::Handled;
            }
        }
        return HandlerResponse::Unhandled;
    });

    // 找到资源以后、读正文以前检查身份和 Content-Type，被拒的请求不用先收下正文。查好的身份交给
    // 资源的处理函数（dispatch），一个请求只查一次令牌。
    server.set_pre_request_handler([this](const Request& req, Response& res) {
        const Route* route = findRoute(req);
        if (route == nullptr) return HandlerResponse::Unhandled;
        if (route->pattern == kEventsPath && !checkEventsHandshake(req, res)) {
            return HandlerResponse::Handled;
        }
        Identity who;
        if (!authorize(*route, req, res, &who)) return HandlerResponse::Handled;
        res.user_data.set(kIdentityKey, std::move(who));
        return HandlerResponse::Unhandled;
    });

    // 资源自己没写正文的错误（找不到资源、HTTP 库拒绝的请求）都换成第 1 节的错误格式。
    server.set_error_handler([this](const Request& req, Response& res) {
        if (!res.body.empty()) return HandlerResponse::Unhandled;
        if (res.status == 404) {
            sendNoSuchResource(req, res);
            return HandlerResponse::Handled;
        }
        sendError(res, {res.status, codeForHttpStatus(res.status), "",
                        httplib::status_message(res.status)});
        return HandlerResponse::Handled;
    });

    server.set_exception_handler([](const Request& req, Response& res, std::exception_ptr ep) {
        std::string what = "unknown exception";
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        logError("[oi_station] internal error on " + req.method + " " + req.path + ": " + what);
        sendError(res, {500, "Internal", "", "internal error, see the service log"});
    });

    // 第 1 节：返回都不让缓存。
    server.set_post_routing_handler(
        [](const Request&, Response& res) { res.set_header("Cache-Control", "no-store"); });
}

void StationServer::Impl::addRoute(const std::string& method, const std::string& pattern,
                                   Access access, Handler handler, Body body) {
    routes.push_back({method, pattern, access, handler, body});
}

bool StationServer::Impl::refusePlainHttp(const Request& req, Response& res) const {
    if (!secure_web.httpsOnly() || isSecure(req) || isLocal(req.remote_addr)) return false;
    if ((req.method == "GET" || req.method == "HEAD") && !isApiPath(req.path)) {
        // 307：以后管理员改回来时，浏览器不会记着旧的。
        res.set_redirect(httpsUrl(req.get_header_value("Host"), secure_web.httpsPort(), req.target),
                         307);
        return true;
    }
    sendError(res, {403, "PermissionDenied", "https_required",
                    "other computers must use https:// on port " +
                        std::to_string(secure_web.httpsPort())});
    return true;
}

const StationServer::Impl::Route* StationServer::Impl::findRoute(const Request& req) const {
    const std::string method = req.method == "HEAD" ? "GET" : req.method;
    for (const auto& route : routes) {
        if (route.method == method && route.pattern == req.matched_route) return &route;
    }
    return nullptr;
}

std::vector<std::string> StationServer::Impl::methodsForPath(const std::string& path) const {
    // 界面的静态文件只能 GET、HEAD（3.9）。
    if (!options.ui_dir.empty() && !isApiPath(path)) return {"GET", "HEAD"};
    std::vector<std::string> methods;
    for (const auto& route : routes) {
        if (!matchPathPattern(route.pattern, path)) continue;
        methods.push_back(route.method);
        if (route.method == "GET") methods.push_back("HEAD");
    }
    return methods;
}

void StationServer::Impl::sendNoSuchResource(const Request& req, Response& res) const {
    const std::vector<std::string> methods = methodsForPath(req.path);
    if (methods.empty()) {
        sendError(res, {404, "NotFound", "", "no such resource: " + req.path});
        return;
    }
    res.set_header("Allow", joinComma(methods));
    sendError(res, {405, "InvalidArgument", "method_not_allowed",
                    req.method + " is not allowed on " + req.path});
}

Identity StationServer::Impl::identify(const Request& req) {
    Identity who;
    who.client = req.remote_addr;
    who.local = isLocal(who.client);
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
            who.token = token;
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
    if (hasBody(req)) {
        const std::string media =
            route.body == Body::kJson ? "application/json" : "application/octet-stream";
        if (!isMediaType(req.get_header_value("Content-Type"), media)) {
            sendError(res, {415, "InvalidArgument", "", "the request body must be " + media});
            return false;
        }
        // 收正文以前就按 Content-Length 查上限，太大的不用先收下。分块传输的正文不收：收下来才
        // 知道有多大。浏览器发的请求都带 Content-Length。
        if (req.has_header("Transfer-Encoding")) {
            sendError(res, {411, "InvalidArgument", "",
                            "the request body must be sent with a Content-Length header"});
            return false;
        }
        const std::size_t limit = route.body == Body::kUpload  ? kMaxUploadBytes
                                  : route.body == Body::kImage ? kMaxSampleBodyBytes
                                                               : kMaxBodyBytes;
        if (req.get_header_value_u64("Content-Length") > limit) {
            sendError(res,
                      {413, "InvalidArgument", "",
                       "the request body is larger than " + std::to_string(limit >> 20) + " MiB"});
            return false;
        }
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
    if (!who.client.empty()) record.client = who.client;  // 服务自己做的为 null
    return record;
}

void StationServer::Impl::writeAudit(const AuditRecord& record) {
    if (!audit) return;
    const Status st = audit->append(record);
    if (!st.ok()) logError("[oi_station] " + st.message());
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
    if (outcome != LoginOutcome::kOk) {
        failLogin(res, outcome, result,
                  {401, "Unauthenticated", "bad_credentials", "wrong user name or password"},
                  &record);
        return;
    }
    record.user = result.identity.user;
    record.role = result.identity.role;
    writeAudit(record);
    Json j;
    j["token"] = result.token;
    j["user"] = result.identity.user;
    j["role"] = roleName(result.identity.role);
    j["expires_at"] = formatLocalTime(result.identity.expires_at);
    sendJson(res, 200, j);
}

void StationServer::Impl::failLogin(Response& res, LoginOutcome outcome, const LoginResult& result,
                                    const ApiError& wrong, AuditRecord* record) {
    switch (outcome) {
        case LoginOutcome::kOk:
            return;
        case LoginOutcome::kBadCredentials:
            record->result = wrong.code;
            record->detail["reason"] = wrong.reason;
            if (result.locked_for_sec > 0) record->detail["locked_for_sec"] = result.locked_for_sec;
            writeAudit(*record);
            if (wrong.http_status == 401) {
                sendUnauthenticated(res, wrong.reason, wrong.message);
            } else {
                sendError(res, wrong);
            }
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
        case LoginOutcome::kNoUsers:
            sendError(res, {409, "FailedPrecondition", "no_users",
                            "there are no users yet, add the first one on the station computer"});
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
            record->result = "Internal";
            writeAudit(*record);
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
        locks.releaseToken(token);  // 3.7：退出登录时它的锁一起解开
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

void StationServer::Impl::putPassword(const Request& req, Response& res, const Identity& who) {
    if (!who.authenticated) {
        sendUnauthenticated(res, "login_required", "log in to change your password");
        return;
    }
    Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("old_password") || !body["old_password"].is_string() ||
        !body.contains("new_password") || !body["new_password"].is_string()) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must be {\"old_password\": \"...\", \"new_password\": \"...\"}"});
        return;
    }
    AuditRecord record = auditRecord(who, "user.set_password", who.user);
    UserAccount account;
    LoginResult result;
    const LoginOutcome outcome =
        auth.checkPassword(who.client, who.user, body["old_password"].get_ref<const std::string&>(),
                           &account, &result);
    if (outcome != LoginOutcome::kOk) {
        failLogin(res, outcome, result,
                  {403, "PermissionDenied", "wrong_password", "the old password is wrong"},
                  &record);
    } else {
        std::string reason;
        Role role = who.user_role;
        const Status st =
            auth.setPassword(who.token, who.user,
                             body["new_password"].get_ref<const std::string&>(), &role, &reason);
        if (st.ok()) {
            writeAudit(record);
            res.status = 204;
        } else {
            failUserChange(res, st, reason, &record);
        }
    }
    for (const char* key : {"old_password", "new_password"})
        wipeString(&body[key].get_ref<std::string&>());
}

bool StationServer::Impl::parseUserQuery(const Request& req, Response& res, const Identity& who,
                                         std::string* name) {
    *name = req.get_param_value("name");
    if (name->empty()) {
        sendError(res, {400, "InvalidArgument", "", "send the user name as ?name=<name>"});
        return false;
    }
    if (*name == who.user) {
        sendError(res, {409, "FailedPrecondition", "own_account",
                        "you cannot remove your own account or change its role; change your own "
                        "password with PUT /api/v1/auth/password"});
        return false;
    }
    return true;
}

void StationServer::Impl::failUserChange(Response& res, const Status& st, const std::string& reason,
                                         AuditRecord* record) {
    if (reason == "token_invalid") {
        sendUnauthenticated(res, reason, st.message());  // 正在改的人自己刚被别人改了
        return;
    }
    if (st.code() == StatusCode::kUnavailable) res.set_header("Retry-After", "1");
    failReplace(res, errorFor(st, reason), record);
}

void StationServer::Impl::getUsers(const Request&, Response& res, const Identity&) {
    std::vector<UserAccount> users;
    const Status st = auth.listUsers(&users);
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    Json j;
    j["users"] = Json::array();
    for (const auto& user : users) j["users"].push_back(userJson(user.name, user.role));
    sendJson(res, 200, j);
}

void StationServer::Impl::postUser(const Request& req, Response& res, const Identity& who) {
    Json body = Json::parse(req.body, nullptr, false);
    Role role = Role::kViewer;
    if (!body.is_object() || !body.contains("name") || !body["name"].is_string() ||
        !body.contains("password") || !body["password"].is_string() || !readRole(body, &role)) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must be {\"name\": \"...\", \"role\": \"viewer|engineer|admin\", "
                        "\"password\": \"...\"}"});
        return;
    }
    const std::string name = body["name"].get<std::string>();
    std::string& password = body["password"].get_ref<std::string&>();
    AuditRecord record = auditRecord(who, "user.add", truncateUtf8(name, kMaxAuditNameBytes));
    record.detail["role"] = roleName(role);
    std::string reason;
    const Status st = auth.addUser(who.token, name, role, password, &reason);
    wipeString(&password);
    if (!st.ok()) {
        failUserChange(res, st, reason, &record);
        return;
    }
    writeAudit(record);
    sendJson(res, 200, Json{{"user", userJson(name, role)}});
}

void StationServer::Impl::putUser(const Request& req, Response& res, const Identity& who) {
    std::string name;
    if (!parseUserQuery(req, res, who, &name)) return;
    Json body = Json::parse(req.body, nullptr, false);
    const bool has_role = body.is_object() && body.contains("role");
    const bool has_password = body.is_object() && body.contains("password");
    Role role = Role::kViewer;
    if (has_role == has_password || (has_role && !readRole(body, &role)) ||
        (has_password && !body["password"].is_string())) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must be {\"role\": \"viewer|engineer|admin\"} or {\"password\": "
                        "\"...\"}"});
        return;
    }
    AuditRecord record = auditRecord(who, has_role ? "user.set_role" : "user.set_password",
                                     truncateUtf8(name, kMaxAuditNameBytes));
    std::string reason;
    Status st;
    Role old_role = role;
    if (has_role) {
        st = auth.setRole(who.token, name, role, &old_role, &reason);
        if (st.ok()) record.detail["old_role"] = roleName(old_role);
        record.detail["new_role"] = roleName(role);
    } else {
        std::string& password = body["password"].get_ref<std::string&>();
        st = auth.setPassword(who.token, name, password, &role, &reason);
        wipeString(&password);
    }
    if (!st.ok()) {
        failUserChange(res, st, reason, &record);
        return;
    }
    if (has_password || old_role != role) writeAudit(record);
    sendJson(res, 200, Json{{"user", userJson(name, role)}});
}

void StationServer::Impl::deleteUser(const Request& req, Response& res, const Identity& who) {
    std::string name;
    if (!parseUserQuery(req, res, who, &name)) return;
    AuditRecord record = auditRecord(who, "user.remove", truncateUtf8(name, kMaxAuditNameBytes));
    std::string reason;
    Role role = Role::kViewer;
    const Status st = auth.removeUser(who.token, name, &role, &reason);
    if (!st.ok()) {
        failUserChange(res, st, reason, &record);
        return;
    }
    record.detail["role"] = roleName(role);
    writeAudit(record);
    res.status = 204;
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
            logError("[oi_station] " + st.message());
            sendError(res, {500, "Internal", "", "cannot read the audit log, see the service log"});
            return;
        }
        for (auto& entry : entries) j["entries"].push_back(std::move(entry));
    }
    j["more"] = more;
    sendJson(res, 200, j);
}

void StationServer::Impl::getRegistry(const Request&, Response& res, const Identity&) {
    scripts.waitLoaded();
    std::lock_guard<std::mutex> lock(plugin_mutex);
    sendJson(res, 200, registryToJson(registry));
}

void StationServer::Impl::getCameras(const Request&, Response& res, const Identity&) {
    std::lock_guard<std::mutex> lock(plugin_mutex);
    sendJson(res, 200, camerasToJson(registry));
}

Status StationServer::Impl::startRun(const Identity& who, bool auto_start, std::string* conflict) {
    std::lock_guard<std::mutex> edit(edit_mutex);  // 等正在做的替换、试跑做完
    conflict->clear();
    if (training.blocksRun()) {
        *conflict = "job_running";
        return Status(
            StatusCode::kFailedPrecondition,
            "a training job is running; wait for it or cancel it before starting the run");
    }
    if (acceleration_check.running()) {
        *conflict = "check_running";
        return Status(StatusCode::kFailedPrecondition,
                      "a GPU check is running; wait for it or cancel it before starting the run");
    }
    training.stopAssistant();
    stopReplay();
    tuner.closeAny();  // 3.31：把相机让给运行
    // 3.11：开始运行时放掉试跑留着的流程，带模型的流程不用在内存里放两份。
    releaseTriedFlow();
    if (run.state() == RunState::kStopped) {
        if (acceleration.prepareRun()) accelerationJson();
    }
    bool not_stopped = false;
    const Status st = run.start(who.authenticated ? who.user : "", &not_stopped);
    if (not_stopped) {
        *conflict = "running";
        return st;
    }
    AuditRecord record = auditRecord(who, "run.start", "");
    if (st.ok()) {
        Json stations = Json::array();
        for (const auto& id : run.stationIds()) stations.push_back(id);
        record.detail["stations"] = std::move(stations);
    } else {
        record.result = statusCodeName(st.code());
        record.detail["message"] = st.message();
    }
    if (auto_start) record.detail["auto_start"] = true;
    writeAudit(record);
    return st;
}

Status StationServer::Impl::stopRun(const Identity& who, bool service_exit) {
    bool stopped_here = false;
    const Status st = run.stop(who.authenticated ? who.user : "", &stopped_here);
    if (stopped_here) {
        AuditRecord record = auditRecord(who, "run.stop", "");
        if (service_exit) record.detail["reason"] = "service_exit";
        writeAudit(record);
    }
    return st;
}

void StationServer::Impl::getRun(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, run.toJson());
}

void StationServer::Impl::postRunStart(const Request&, Response& res, const Identity& who) {
    std::string conflict;
    const Status st = startRun(who, false, &conflict);
    if (!conflict.empty()) {
        sendError(res, {409, "FailedPrecondition", conflict, st.message()});
        return;
    }
    if (!st.ok()) {
        sendError(res, {httpStatusFor(st.code()), statusCodeName(st.code()), "", st.message()});
        return;
    }
    sendJson(res, 200, run.toJson());
}

void StationServer::Impl::postRunStop(const Request&, Response& res, const Identity& who) {
    const Status st = stopRun(who, false);
    if (!st.ok()) {
        // 只有正在开始时会失败。
        sendError(res, {409, "FailedPrecondition", "starting", st.message()});
        return;
    }
    sendJson(res, 200, run.toJson());
}

void StationServer::Impl::getFrames(const Request& req, Response& res, const Identity&) {
    const std::string station = req.path_params.at("id");
    std::vector<KeptFrame> frames;
    if (!run.listFrames(station, &frames)) {
        sendError(res, {404, "NotFound", "station_not_found",
                        "no station '" + station + "' in the current or last run"});
        return;
    }
    Json list = Json::array();
    for (const auto& frame : frames) {
        Json j;
        j["seq"] = frame.seq;
        j["frame_id"] = frame.frame_id;
        j["time"] = formatLocalTime(frame.time);
        j["width"] = frame.image.width;
        j["height"] = frame.image.height;
        j["channels"] = frame.image.channels;
        j["depth"] = depthName(frame.image.depth);
        if (!frame.images.empty()) j["images"] = cycleImages(frame.images);
        list.push_back(std::move(j));
    }
    Json body;
    body["frames"] = std::move(list);
    sendJson(res, 200, body);
}

void StationServer::Impl::postTune(const Request& req, Response& res, const Identity& who) {
    std::string input;
    if (hasBody(req)) {
        const Json body = Json::parse(req.body, nullptr, false);
        bool ok = body.is_object();
        if (ok && body.contains("input")) {
            ok = body["input"].is_string();
            if (ok) input = body["input"].get<std::string>();
            ok = ok && !input.empty();
        }
        if (!ok) {
            sendError(res, {400, "InvalidArgument", "",
                            "the body must be {\"input\": <the input of one of the station's "
                            "cameras>} or empty"});
            return;
        }
    }
    std::lock_guard<std::mutex> edit(edit_mutex);  // 打开相机的时候不会开始运行
    if (run.state() != RunState::kStopped) {
        sendError(res, {409, "FailedPrecondition", "running",
                        "stop the run before tuning a camera, it is using the cameras"});
        return;
    }
    const std::string station = req.path_params.at("id");
    FlowRef flow;
    StationFile file;
    ApiError error;
    if (!findFlow(station, &flow, &file, &error)) {
        sendError(res, error);
        return;
    }
    const auto config = std::find_if(file.stations.begin(), file.stations.end(),
                                     [&](const StationConfig& s) { return s.id == station; });
    const std::vector<StationCamera>& cameras = config->cameras;
    const auto camera =
        input.empty() ? cameras.begin()
                      : std::find_if(cameras.begin(), cameras.end(),
                                     [&](const StationCamera& c) { return c.input == input; });
    if (camera == cameras.end()) {
        sendError(res, {404, "NotFound", "input_not_found",
                        "station '" + station + "' has no camera for input '" + input + "'"});
        return;
    }
    Json body;
    std::string reason;
    const Status st = tuner.open(*config, static_cast<std::size_t>(camera - cameras.begin()),
                                 who.token, who.user, &body, &reason);
    if (!st.ok()) {
        sendStatus(res, st, reason);
        return;
    }
    sendJson(res, 200, body);
}

void StationServer::Impl::putTune(const Request& req, Response& res, const Identity&) {
    const Json body = Json::parse(req.body, nullptr, false);
    std::optional<double> exposure;
    std::optional<double> gain;
    const std::pair<const char*, std::optional<double>*> items[] = {{"exposure", &exposure},
                                                                    {"gain", &gain}};
    bool ok = body.is_object();
    for (const auto& [key, value] : items) {
        if (!ok || !body.contains(key)) continue;
        ok = body[key].is_number();
        if (ok) *value = body[key].get<double>();
    }
    if (!ok || (!exposure && !gain)) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must have exposure, gain or both, as numbers"});
        return;
    }
    Json now_set;
    std::string reason;
    const Status st = tuner.set(req.path_params.at("tune"), exposure, gain, &now_set, &reason);
    if (!st.ok()) {
        sendStatus(res, st, reason);
        return;
    }
    sendJson(res, 200, now_set);
}

void StationServer::Impl::postTuneShot(const Request& req, Response& res, const Identity&) {
    int max_side = 0;
    if (!parseMaxSide(req, res, &max_side)) return;
    TuneShot shot;
    std::string reason;
    const Status st = tuner.shoot(req.path_params.at("tune"), &shot, &reason);
    if (!st.ok()) {
        sendStatus(res, st, reason);
        return;
    }
    const auto optional = [](const std::optional<double>& v) { return v ? Json(*v) : Json(); };
    const Brightness brightness = measureBrightness(shot.image);
    Json tune;
    tune["exposure"] = optional(shot.exposure);
    tune["gain"] = optional(shot.gain);
    tune["mean"] = brightness.mean;
    tune["saturated"] = brightness.saturated;
    sendDownscaled(res, shot.image, max_side, [&](const Image& pixels) {
        return tuneMessageHeader(shot.station, shot.input, tune, pixels, shot.image);
    });
}

void StationServer::Impl::deleteTune(const Request& req, Response& res, const Identity&) {
    tuner.close(req.path_params.at("tune"));
    res.status = 204;
}

bool StationServer::Impl::lookupFrame(const Request& req, Response& res, std::string* station,
                                      KeptFrame* frame) {
    *station = req.path_params.at("id");
    std::uint64_t seq = 0;
    if (!parseSeq(req.path_params.at("seq"), &seq)) {
        sendError(res, {400, "InvalidArgument", "", "seq must be a non-negative integer"});
        return false;
    }
    switch (run.findFrame(*station, seq, frame)) {
        case FrameLookup::kFound: {
            if (!req.has_param("input")) return true;
            const auto input = req.get_param_value("input");
            if (frame->input == input) return true;
            for (auto& img : frame->images)
                if (img.input == input) {
                    frame->image = img.image;
                    frame->frame_id = img.frame_id;
                    frame->input = input;
                    return true;
                }
            sendError(res, {404, "NotFound", "input_not_found", "unknown camera input"});
            return false;
        }
        case FrameLookup::kNoStation:
            sendError(res, {404, "NotFound", "station_not_found",
                            "no station '" + *station + "' in the current or last run"});
            return false;
        case FrameLookup::kGone:
            break;
    }
    sendError(
        res, {404, "NotFound", "frame_gone",
              "frame " + std::to_string(seq) + " of station '" + *station + "' is no longer kept"});
    return false;
}

void StationServer::Impl::getFrameImage(const Request& req, Response& res, const Identity&) {
    int max_side = 0;
    if (!parseMaxSide(req, res, &max_side)) return;
    std::string station;
    KeptFrame frame;
    if (!lookupFrame(req, res, &station, &frame)) return;
    sendDownscaled(res, frame.image, max_side, [&](const Image& pixels) {
        return imageHeader("image", station, frame, 0, 0, pixels);
    });
}

void StationServer::Impl::getFrameRegion(const Request& req, Response& res, const Identity&) {
    RegionQuery q;
    if (!parseRegionQuery(req, res, &q)) return;
    std::string station;
    KeptFrame frame;
    if (!lookupFrame(req, res, &station, &frame)) return;
    sendRegion(res, frame.image, q.x, q.y, q.w, q.h, [&](int x, int y, const Image& pixels) {
        return imageHeader("region", station, frame, x, y, pixels);
    });
}

void StationServer::Impl::getStationFile(const Request&, Response& res, const Identity&) {
    ConfigText file;
    const Status st = readConfigText(options.station_file, &file);
    if (!st.ok()) {
        sendStatus(res, st, st.code() == StatusCode::kNotFound ? "file_not_found" : "");
        return;
    }
    Json j = configFileJson(file);
    // 检查不通过时服务照样运行，界面拿着 problem 让人改好（3.4）。相对路径的解析同
    // loadStationFile。
    StationFile parsed;
    const Status problem = parseStationFile(
        file.bytes, std::filesystem::u8path(options.station_file).parent_path().u8string(),
        &parsed);
    j["problem"] = problem.ok() ? Json(nullptr) : statusJson(problem);
    res.set_header("ETag", "\"" + file.revision + "\"");
    sendJson(res, 200, j);
}

bool StationServer::Impl::findFlow(const std::string& station, FlowRef* flow,
                                   StationFile* station_file, ApiError* error) {
    StationFile parsed;
    const Status st = loadStationFile(options.station_file, &parsed);
    if (st.code() == StatusCode::kNotFound) {
        *error = errorFor(st, "file_not_found");
        return false;
    }
    if (!st.ok()) {
        // 工位文件坏了就找不到工位用哪个流程，先把工位文件改好。
        *error = {409, "FailedPrecondition", "station_file_invalid",
                  "fix the station file first: " + st.message()};
        return false;
    }
    if (!findStationFlow(parsed, station, flow)) {
        *error = {404, "NotFound", "station_not_found",
                  "no station '" + station + "' in the station file"};
        return false;
    }
    if (station_file != nullptr) *station_file = std::move(parsed);
    return true;
}

bool StationServer::Impl::lookupFlow(const Request& req, Response& res, std::string* station,
                                     FlowRef* flow) {
    *station = req.path_params.at("id");
    ApiError error;
    if (findFlow(*station, flow, nullptr, &error)) return true;
    sendError(res, error);
    return false;
}

void StationServer::Impl::getFlow(const Request& req, Response& res, const Identity&) {
    std::string station;
    FlowRef flow;
    if (!lookupFlow(req, res, &station, &flow)) return;
    const Json shared_with = stringsJson(sharedWith(flow, station));
    ConfigText file;
    const Status st = readConfigText(flow.path, &file);
    if (st.code() == StatusCode::kNotFound) {
        // 界面拿 path 和 shared_with 提示新建（PUT 带 If-None-Match: *）。
        Json j = errorBody(statusCodeName(st.code()), "file_not_found", st.message());
        j["path"] = flow.path;
        j["shared_with"] = shared_with;
        sendJson(res, 404, j);
        return;
    }
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    Json body = configFileJson(file);
    Json j;
    j["station"] = station;
    j["path"] = file.path;
    j["shared_with"] = shared_with;
    j["revision"] = file.revision;
    j["content"] = std::move(body["content"]);
    j["text"] = std::move(body["text"]);
    res.set_header("ETag", "\"" + file.revision + "\"");
    sendJson(res, 200, j);
}

Json StationServer::Impl::locksJson() const {
    Json list = Json::array();
    for (const auto& lock : locks.list()) list.push_back(lockToJson(lock));
    return list;
}

void StationServer::Impl::getLocks(const Request&, Response& res, const Identity&) {
    Json j;
    j["locks"] = locksJson();
    sendJson(res, 200, j);
}

void StationServer::Impl::writeLockBreakAudit(const Identity& who, const LockInfo& broken) {
    AuditRecord record = auditRecord(who, "lock.break", broken.path);
    record.detail["target"] = lockTargetName(broken.target);
    record.detail["stations"] = Json::array();
    for (const auto& s : broken.stations) record.detail["stations"].push_back(s);
    record.detail["lock_id"] = broken.id;
    record.detail["lock_user"] = broken.user;
    record.detail["lock_client"] = broken.client;
    writeAudit(record);
}

void StationServer::Impl::acquireLock(const Request& req, Response& res, const Identity& who,
                                      LockTarget target, const std::string& path,
                                      std::vector<std::string> stations, const std::string& what) {
    bool has_id = false;
    std::string id;
    if (!parseLockIdQuery(req, res, &has_id, &id)) return;
    LockInfo lock;
    const LockManager::Result r =
        has_id ? locks.renew(target, path, std::move(stations), who.token, id, &lock)
               : locks.acquire(target, path, std::move(stations), who.token, who.user, who.client,
                               &lock);
    switch (r) {
        case LockManager::Result::kOk: {
            Json j;
            j["lock"] = lockToJson(lock);
            sendJson(res, 200, j);
            return;
        }
        case LockManager::Result::kNotLocked:
            sendError(res,
                      {409, "FailedPrecondition", "lock_lost", "the lock on " + what + " is gone"});
            return;
        case LockManager::Result::kLockedByOther:
            sendLocked(res, 409, "FailedPrecondition", lock, lock.user + " is editing " + what);
            return;
        case LockManager::Result::kInternal:
            sendError(res, {500, "Internal", "", "failed to generate lock id"});
            return;
    }
}

void StationServer::Impl::releaseLock(const Request& req, Response& res, const Identity& who,
                                      LockTarget target, const std::string& path,
                                      const std::string& what) {
    bool has_id = false;
    std::string id;
    if (!parseLockIdQuery(req, res, &has_id, &id)) return;
    if (has_id) {
        LockInfo info;
        bool broken = false;
        const bool allow_break = who.user_role == Role::kAdmin;
        const LockManager::Result r =
            locks.releaseById(target, path, who.token, id, allow_break, &info, &broken);
        if (r == LockManager::Result::kLockedByOther) {
            sendLocked(res, 403, "PermissionDenied", info,
                       info.user + " is editing " + what +
                           "; only an admin can unlock someone else's lock");
            return;
        }
        if (r == LockManager::Result::kOk && broken) writeLockBreakAudit(who, info);
        res.status = 204;
        return;
    }
    LockInfo holder;
    if (locks.release(target, path, who.token, &holder) == LockManager::Result::kLockedByOther) {
        if (who.user_role != Role::kAdmin) {
            sendLocked(res, 403, "PermissionDenied", holder,
                       holder.user + " is editing " + what +
                           "; only an admin can unlock someone else's lock");
            return;
        }
        LockInfo broken;
        if (locks.breakLock(target, path, &broken)) writeLockBreakAudit(who, broken);
    }
    res.status = 204;  // 本来就没锁也是 204
}

void StationServer::Impl::postStationFileLock(const Request& req, Response& res,
                                              const Identity& who) {
    acquireLock(req, res, who, LockTarget::kStationFile, displayPath(options.station_file), {},
                "the station file");
}

void StationServer::Impl::deleteStationFileLock(const Request& req, Response& res,
                                                const Identity& who) {
    releaseLock(req, res, who, LockTarget::kStationFile, displayPath(options.station_file),
                "the station file");
}

void StationServer::Impl::postFlowLock(const Request& req, Response& res, const Identity& who) {
    std::string station;
    FlowRef flow;
    if (!lookupFlow(req, res, &station, &flow)) return;
    acquireLock(req, res, who, LockTarget::kFlow, flow.path, flow.stations,
                "the flow of station '" + station + "'");
}

void StationServer::Impl::deleteFlowLock(const Request& req, Response& res, const Identity& who) {
    std::string station;
    FlowRef flow;
    if (!lookupFlow(req, res, &station, &flow)) return;
    releaseLock(req, res, who, LockTarget::kFlow, flow.path,
                "the flow of station '" + station + "'");
}

void StationServer::Impl::failReplace(Response& res, const ApiError& e, AuditRecord* record) {
    record->result = e.code;
    if (!e.reason.empty()) record->detail["reason"] = e.reason;
    record->detail["message"] = e.message;
    writeAudit(*record);
    sendError(res, e);
}

bool StationServer::Impl::checkEditLock(Response& res, const Identity& who, LockTarget target,
                                        const std::string& path, const std::string& what,
                                        AuditRecord* record) {
    LockInfo holder;
    switch (locks.check(target, path, who.token, &holder)) {
        case LockManager::Result::kOk:
            return true;
        case LockManager::Result::kNotLocked:
            failReplace(res,
                        {409, "FailedPrecondition", "lock_required",
                         "lock " + what + " before replacing it (POST .../lock)"},
                        record);
            return false;
        case LockManager::Result::kLockedByOther: {
            const std::string message = holder.user + " is editing " + what;
            record->result = "FailedPrecondition";
            record->detail["reason"] = "locked";
            record->detail["message"] = message;
            record->detail["lock_user"] = holder.user;
            writeAudit(*record);
            sendLocked(res, 409, "FailedPrecondition", holder, message);
            return false;
        }
        case LockManager::Result::kInternal:
            failReplace(res, {500, "Internal", "", "unexpected lock check error"}, record);
            return false;
    }
    return false;
}

bool StationServer::Impl::checkReplace(const Request& req, Response& res, const Identity& who,
                                       LockTarget target, const std::string& path,
                                       const std::string& what, bool create, AuditRecord* record,
                                       ConfigText* current, Json* content) {
    // 1. 运行中（包括正在开始、正在停止）不能替换。
    if (run.state() != RunState::kStopped) {
        failReplace(res,
                    {409, "FailedPrecondition", "running",
                     "stop the run before replacing " + what + " (format version 1)"},
                    record);
        return false;
    }
    // 2. 要先锁定。
    if (!checkEditLock(res, who, target, path, what, record)) return false;
    return checkRevision(req, res, path, what, create, record, current, content);
}

bool StationServer::Impl::checkFileRevision(const Request& req, Response& res,
                                            const std::string& path, const std::string& what,
                                            bool create, AuditRecord* record, ConfigText* current) {
    // 3. 新建：文件要不在（别人刚建好时要重新读一遍）。
    if (create) {
        if (req.get_header_value("If-None-Match") != "*") {
            failReplace(res,
                        {400, "InvalidArgument", "",
                         "If-None-Match must be * (create the file only if it does not exist)"},
                        record);
            return false;
        }
        ConfigText existing;
        const Status st = readConfigText(path, &existing);
        if (st.ok()) {
            failReplace(
                res,
                {412, "FailedPrecondition", "file_exists",
                 what + " already exists (revision " + existing.revision + "); read it again"},
                record);
            return false;
        }
        if (st.code() != StatusCode::kNotFound) {
            failReplace(res, errorFor(st), record);
            return false;
        }
    }
    // 3. 替换：要带 If-Match，和文件现在的版本一样（读的时候以后没人改过）。
    if (!create && !req.has_header("If-Match")) {
        failReplace(res, kNoIfMatch, record);
        return false;
    }
    const Status st = create ? Status::Ok() : readConfigText(path, current);
    if (!st.ok()) {
        failReplace(res, errorFor(st, st.code() == StatusCode::kNotFound ? "file_not_found" : ""),
                    record);
        return false;
    }
    if (!create && ifMatchRevision(req) != current->revision) {
        failReplace(res,
                    {412, "FailedPrecondition", "revision_mismatch",
                     what + " was changed after you read it (now revision " + current->revision +
                         "); read it again"},
                    record);
        return false;
    }
    if (!create) record->detail["old_revision"] = current->revision;
    return true;
}

bool StationServer::Impl::checkRevision(const Request& req, Response& res, const std::string& path,
                                        const std::string& what, bool create, AuditRecord* record,
                                        ConfigText* current, Json* content) {
    if (!checkFileRevision(req, res, path, what, create, record, current)) return false;
    // 正文是 {"content": {...}}，外层不认识的字段不管（第 1 节）。
    Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("content") || !body["content"].is_object()) {
        failReplace(res, {400, "InvalidArgument", "", "the body must be {\"content\": {...}}"},
                    record);
        return false;
    }
    *content = std::move(body["content"]);
    return true;
}

void StationServer::Impl::putStationFile(const Request& req, Response& res, const Identity& who) {
    std::lock_guard<std::mutex> edit(edit_mutex);
    AuditRecord record = auditRecord(who, "station_file.replace", options.station_file);
    const std::string path = displayPath(options.station_file);
    ConfigText current;
    Json content;
    if (!checkReplace(req, res, who, LockTarget::kStationFile, path, "the station file", false,
                      &record, &current, &content)) {
        return;
    }
    // 4. 按要写的原文检查，行号列号和写出来的文件对得上。相对路径的解析同 loadStationFile。
    const std::string text = configFileText(content);
    if (text.size() > kMaxConfigFileBytes) {
        failReplace(res,
                    {400, "InvalidArgument", "", "the station file would be larger than 8 MiB"},
                    &record);
        return;
    }
    StationFile parsed;
    Status st = parseStationFile(
        text, std::filesystem::u8path(options.station_file).parent_path().u8string(), &parsed);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    // 5. 先备份旧文件，再替换。
    std::string backup;
    if (options.data_dir.empty()) {
        st = Status(StatusCode::kInternal, "the service has no data directory to keep backups in");
    } else {
        st = writeBackup(options.data_dir, "station", current.bytes, now(), &backup);
    }
    if (st.ok()) st = replaceFileDurably(options.station_file, text);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    // 6. 审计日志、推送。新的工位文件下次开始运行时生效。
    const std::string revision = contentRevision(text);
    record.detail["new_revision"] = revision;
    record.detail["backup"] = backup;
    writeAudit(record);
    hub.configChanged("station_file", {}, revision, who.user, now());
    res.set_header("ETag", "\"" + revision + "\"");
    Json j;
    j["revision"] = revision;
    j["backup"] = backup;
    sendJson(res, 200, j);
}

void StationServer::Impl::putFlow(const Request& req, Response& res, const Identity& who) {
    std::lock_guard<std::mutex> edit(edit_mutex);
    const std::string station = req.path_params.at("id");
    // 带 If-None-Match、不带 If-Match 是新建流程文件（3.5）。
    const bool create = !req.has_header("If-Match") && req.has_header("If-None-Match");
    AuditRecord record = auditRecord(who, create ? "flow.create" : "flow.replace", station);
    FlowRef flow;
    StationFile station_file;
    ApiError error;
    if (!findFlow(station, &flow, &station_file, &error)) {
        failReplace(res, error, &record);
        return;
    }
    const std::vector<std::string> shared_with = sharedWith(flow, station);
    record.detail["path"] = flow.path;
    record.detail["shared_with"] = stringsJson(shared_with);
    const std::string what = "the flow of station '" + station + "'";
    ConfigText current;
    Json content;
    if (!checkReplace(req, res, who, LockTarget::kFlow, flow.path, what, create, &record, &current,
                      &content)) {
        return;
    }
    // 4. 按要写的原文加载一遍（会创建算子、调用 init()，带模型的要加载模型），再检查流程的输入和
    //    用这个文件的每个工位的相机对得上。相对路径参数按流程文件所在的目录解析。
    const std::string text = configFileText(content);
    if (text.size() > kMaxConfigFileBytes) {
        failReplace(res, {400, "InvalidArgument", "", "the flow file would be larger than 8 MiB"},
                    &record);
        return;
    }
    Status st;
    std::string reason;
    {
        std::lock_guard<std::mutex> plugins(plugin_mutex);
        std::unique_ptr<Flow> loaded;
        st = Flow::fromJson(text, registry, &loaded,
                            std::filesystem::u8path(flow.path).parent_path().u8string());
        for (const auto& cfg : station_file.stations) {
            if (!st.ok()) break;
            if (std::find(flow.stations.begin(), flow.stations.end(), cfg.id) ==
                flow.stations.end()) {
                continue;
            }
            st = cli::checkStationInputs(cfg, loaded->inputs());
            if (!st.ok()) reason = "inputs_mismatch";
        }
        loaded.reset();  // 算子在插件的锁里放掉
    }
    if (!st.ok()) {
        ApiError e = errorFor(st, reason);
        // 能对应到节点时带上节点 ID，界面拿它标出节点；输入对不上不是哪个节点的错。
        if (reason.empty()) e.node = flowErrorNode(st.message());
        failReplace(res, e, &record);
        return;
    }
    // 5. 先备份旧文件，再替换。新建时没有旧文件，不备份；目录不在时一起建。
    std::string backup;
    if (create) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(flow.path).parent_path(), ec);
        if (ec) {
            st = Status(StatusCode::kInternal,
                        "cannot create the directory of " + flow.path + ": " + ec.message());
        }
    } else if (options.data_dir.empty()) {
        st = Status(StatusCode::kInternal, "the service has no data directory to keep backups in");
    } else {
        st = writeBackup(options.data_dir, "flow_" + station, current.bytes, now(), &backup);
    }
    if (st.ok()) st = replaceFileDurably(flow.path, text);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    // 6. 审计日志、推送。
    const std::string revision = contentRevision(text);
    const Json backup_json = create ? Json(nullptr) : Json(backup);
    record.detail["new_revision"] = revision;
    record.detail["backup"] = backup_json;
    writeAudit(record);
    const Json empty_applied = Json::array();
    hub.configChanged("flow", flow.stations, revision, who.user, now(), &empty_applied);
    res.set_header("ETag", "\"" + revision + "\"");
    Json j;
    j["revision"] = revision;
    j["backup"] = backup_json;
    j["shared_with"] = stringsJson(shared_with);
    sendJson(res, 200, j);
}

void StationServer::Impl::putFlowParams(const Request& req, Response& res, const Identity& who) {
    // 拿 edit_mutex：startRun 也拿它，所以正在开始运行时这里自然等它开始完（3.30 第 1 步）。
    std::lock_guard<std::mutex> edit(edit_mutex);
    const std::string station = req.path_params.at("id");
    AuditRecord record = auditRecord(who, "flow.params", station);
    FlowRef flow;
    StationFile station_file;
    ApiError error;
    if (!findFlow(station, &flow, &station_file, &error)) {
        failReplace(res, error, &record);
        return;
    }
    const std::vector<std::string> shared_with = sharedWith(flow, station);
    record.detail["path"] = flow.path;
    record.detail["shared_with"] = stringsJson(shared_with);
    const std::string what = "the flow of station '" + station + "'";

    // 1. 正在停止：409 stopping，停完再改。
    if (run.state() == RunState::kStopping) {
        failReplace(res,
                    {409, "FailedPrecondition", "stopping",
                     "the run is stopping; wait for it to stop before changing parameters"},
                    &record);
        return;
    }

    // 2. 锁和版本（同 3.4 的第 2、3 步）。
    if (!checkEditLock(res, who, LockTarget::kFlow, flow.path, what, &record)) return;
    ConfigText current;
    if (!checkFileRevision(req, res, flow.path, what, false, &record, &current)) return;

    // 3. 检查 changes、节点和参数名：400。
    Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("changes") || !body["changes"].is_array() ||
        body["changes"].empty() || body["changes"].size() > 200) {
        failReplace(res,
                    {400, "InvalidArgument", "",
                     "the body must be {\"changes\": [...]} with 1 to 200 items"},
                    &record);
        return;
    }

    Json content = Json::parse(current.bytes, nullptr, false);
    if (!content.is_object() || !content.contains("nodes") || !content["nodes"].is_array()) {
        failReplace(res, {400, "InvalidArgument", "", "the flow file is not a valid flow JSON"},
                    &record);
        return;
    }

    std::map<std::string, std::size_t> node_indices;
    Json& nodes_json = content["nodes"];
    for (std::size_t i = 0; i < nodes_json.size(); ++i) {
        if (nodes_json[i].is_object() && nodes_json[i].contains("id") &&
            nodes_json[i]["id"].is_string()) {
            node_indices.emplace(nodes_json[i]["id"].get<std::string>(), i);
        }
    }

    std::map<std::string, OperatorInfo> op_infos;
    {
        std::lock_guard<std::mutex> plugins(plugin_mutex);
        for (const auto& info : registry.list()) op_infos.emplace(info.name, info);
    }

    struct ResolvedChange {
        std::size_t node_index = 0;
        std::string node;
        std::string param;
        Json old_value;  // 文件里没写时为 null
        Json new_value;
        bool needs_stop = false;
    };

    std::set<std::pair<std::string, std::string>> seen;
    std::vector<ResolvedChange> effective;
    effective.reserve(body["changes"].size());

    for (const auto& item : body["changes"]) {
        if (!item.is_object() || !item.contains("node") || !item["node"].is_string() ||
            !item.contains("param") || !item["param"].is_string() || !item.contains("value")) {
            failReplace(res,
                        {400, "InvalidArgument", "",
                         "each change must be {\"node\": \"...\", \"param\": \"...\", \"value\": "
                         "...}"},
                        &record);
            return;
        }
        const std::string node_id = item["node"].get<std::string>();
        const std::string param_name = item["param"].get<std::string>();
        if (node_id.empty() || param_name.empty()) {
            failReplace(res,
                        {400, "InvalidArgument", "", "change node and param must not be empty"},
                        &record);
            return;
        }
        if (!seen.emplace(node_id, param_name).second) {
            ApiError e{
                400, "InvalidArgument", "",
                "duplicate change for parameter '" + param_name + "' of node '" + node_id + "'"};
            e.node = node_id;
            e.param = param_name;
            failReplace(res, e, &record);
            return;
        }
        const auto node_it = node_indices.find(node_id);
        if (node_it == node_indices.end()) {
            ApiError e{400, "InvalidArgument", "", "node '" + node_id + "' is not in the flow"};
            e.node = node_id;
            failReplace(res, e, &record);
            return;
        }
        Json& node_obj = nodes_json[node_it->second];
        if (!node_obj.contains("op") || !node_obj["op"].is_string()) {
            ApiError e{400, "InvalidArgument", "",
                       "node '" + node_id + "' in the flow has no operator name"};
            e.node = node_id;
            failReplace(res, e, &record);
            return;
        }
        const std::string op_name = node_obj["op"].get<std::string>();
        const auto op_it = op_infos.find(op_name);
        if (op_it == op_infos.end()) {
            ApiError e{400, "InvalidArgument", "",
                       "node '" + node_id + "' uses unknown operator '" + op_name + "'"};
            e.node = node_id;
            failReplace(res, e, &record);
            return;
        }
        const OperatorInfo& op_info = op_it->second;
        const ParamDef* param_def = nullptr;
        for (const auto& def : op_info.params) {
            if (def.name == param_name) {
                param_def = &def;
                break;
            }
        }
        if (param_def == nullptr) {
            ApiError e{400, "InvalidArgument", "",
                       "operator '" + op_name + "' on node '" + node_id + "' has no parameter '" +
                           param_name + "'"};
            e.node = node_id;
            e.param = param_name;
            failReplace(res, e, &record);
            return;
        }
        if (node_obj.contains("params") && !node_obj["params"].is_object()) {
            ApiError e{400, "InvalidArgument", "",
                       "node '" + node_id + "' params in the flow file must be an object"};
            e.node = node_id;
            failReplace(res, e, &record);
            return;
        }

        const bool has_old = node_obj.contains("params") && node_obj["params"].contains(param_name);
        const Json old_val = has_old ? node_obj["params"][param_name] : Json(nullptr);
        const Json& new_val = item["value"];
        // 值和文件里一样的那几项先去掉（12 和 12.0 算一样；文件里没写且新值为 null 也算一样）。
        const bool unchanged =
            (!has_old && new_val.is_null()) || (has_old && jsonValuesEqual(old_val, new_val));
        if (unchanged) continue;

        effective.push_back({node_it->second, node_id, param_name, old_val, new_val,
                             paramNeedsStop(*param_def, op_info)});
    }

    // 去掉未改项后一项都不剩：什么都不做，不写备份、不写文件、不写审计日志、不推消息。
    if (effective.empty()) {
        res.set_header("ETag", "\"" + current.revision + "\"");
        Json j;
        j["revision"] = current.revision;
        j["backup"] = nullptr;
        j["shared_with"] = stringsJson(shared_with);
        j["applied"] = Json::array();
        sendJson(res, 200, j);
        return;
    }

    // 拍下当前运行快照；若中途已进入 stopping，按第 1 步返回 409 stopping。
    RunManager::FlowSwapSnapshot snap = run.snapshotFlow(flow.path, station);
    RunManager::PreparedFlowSwap prepared;
    std::vector<std::shared_ptr<Flow>> discarded_flows;
    auto releaseFlowsInPluginLock = [&] {
        std::lock_guard<std::mutex> plugins(plugin_mutex);
        discarded_flows.clear();
        prepared = RunManager::PreparedFlowSwap{};
        snap = RunManager::FlowSwapSnapshot{};
    };

    if (snap.state == RunState::kStopping) {
        releaseFlowsInPluginLock();
        failReplace(res,
                    {409, "FailedPrecondition", "stopping",
                     "the run is stopping; wait for it to stop before changing parameters"},
                    &record);
        return;
    }
    const bool running = snap.state == RunState::kRunning;

    // 4. 正在运行时，参数的 needs_stop 为 true：409 needs_stop。
    if (running) {
        for (const auto& c : effective) {
            if (c.needs_stop) {
                releaseFlowsInPluginLock();
                ApiError e{409, "FailedPrecondition", "needs_stop",
                           "parameter '" + c.param + "' of node '" + c.node +
                               "' can only be changed while stopped"};
                e.node = c.node;
                e.param = c.param;
                failReplace(res, e, &record);
                return;
            }
        }
    }

    // 5. 正在运行时，流程文件和正在跑的不一样：409 flow_file_changed。
    if (running) {
        bool file_changed = snap.station_path_changed || snap.targets.empty();
        for (const auto& t : snap.targets) {
            if (t.flow_revision != current.revision) file_changed = true;
        }
        if (file_changed) {
            releaseFlowsInPluginLock();
            failReplace(res,
                        {409, "FailedPrecondition", "flow_file_changed",
                         "the flow file was changed after the run started; stop and start the run "
                         "before changing parameters"},
                        &record);
            return;
        }
    }

    // 5. 正在运行时，要改的节点的脚本换过了：409 operator_changed。
    for (const auto& c : effective) {
        const std::string op = nodes_json[c.node_index]["op"].get<std::string>();
        const bool changed =
            std::any_of(snap.targets.begin(), snap.targets.end(), [&](const auto& t) {
                const auto it = t.operator_revisions.find(op);
                return it != t.operator_revisions.end() && it->second != scripts.loadedRevision(op);
            });
        if (!running || !changed) continue;
        releaseFlowsInPluginLock();
        ApiError e{409, "FailedPrecondition", "operator_changed",
                   "the script of node '" + c.node +
                       "' was changed after the run started; stop and start the run before "
                       "changing its parameters"};
        e.node = c.node;
        e.param = c.param;
        failReplace(res, e, &record);
        return;
    }

    // 生成新流程原文，保留原有不认识的字段和节点顺序。
    for (const auto& c : effective) {
        Json& node_obj = nodes_json[c.node_index];
        if (!node_obj.contains("params")) node_obj["params"] = Json::object();
        if (c.new_value.is_null()) {
            node_obj["params"].erase(c.param);
        } else {
            node_obj["params"][c.param] = c.new_value;
        }
    }
    const std::string new_text = configFileText(content);
    if (new_text.size() > kMaxConfigFileBytes) {
        releaseFlowsInPluginLock();
        failReplace(res, {400, "InvalidArgument", "", "the flow file would be larger than 8 MiB"},
                    &record);
        return;
    }
    const std::string new_revision = contentRevision(new_text);
    const std::string base_dir = std::filesystem::u8path(flow.path).parent_path().u8string();

    // 6. 加载校验新流程：运行中只重建改了参数的节点（传 previous），停机时全量加载。
    Status st;
    std::string reason;
    {
        std::lock_guard<std::mutex> plugins(plugin_mutex);
        if (running) {
            st = run.prepareFlowSwap(snap, new_text, new_revision, base_dir, &prepared, &reason);
        } else {
            std::unique_ptr<Flow> loaded;
            st = Flow::fromJson(new_text, registry, &loaded, base_dir);
            for (const auto& cfg : station_file.stations) {
                if (!st.ok()) break;
                if (std::find(flow.stations.begin(), flow.stations.end(), cfg.id) ==
                    flow.stations.end()) {
                    continue;
                }
                st = cli::checkStationInputs(cfg, loaded->inputs());
                if (!st.ok()) reason = "inputs_mismatch";
            }
            loaded.reset();
        }
        if (!st.ok()) {
            prepared = RunManager::PreparedFlowSwap{};
            snap = RunManager::FlowSwapSnapshot{};
        }
    }
    if (!st.ok()) {
        ApiError e = errorFor(st, reason);
        if (reason.empty()) {
            e.node = flowErrorNode(st.message());
            e.param = flowErrorParam(st.message());
            // 算子 init() 报的错没有参数名时：若这个节点这次只改了一个参数，param 填那一个。
            if (!e.node.empty() && e.param.empty()) {
                std::string only_param;
                int count = 0;
                for (const auto& c : effective) {
                    if (c.node == e.node) {
                        only_param = c.param;
                        ++count;
                    }
                }
                if (count == 1) e.param = only_param;
            }
        }
        failReplace(res, e, &record);
        return;
    }

    // 7. 先备份旧文件、写新文件；失败时正在跑的不变。
    std::string backup;
    if (options.data_dir.empty()) {
        st = Status(StatusCode::kInternal, "the service has no data directory to keep backups in");
    } else {
        st = writeBackup(options.data_dir, "flow_" + station, current.bytes, now(), &backup);
    }
    if (st.ok()) st = replaceFileDurably(flow.path, new_text);
    if (!st.ok()) {
        releaseFlowsInPluginLock();
        failReplace(res, errorFor(st), &record);
        return;
    }

    // 8. 换到每个正在运行的工位上（等 swapFlow 时不拿 plugin_mutex），再在 plugin_mutex
    // 内释放旧流程。
    std::vector<RunManager::AppliedStation> applied;
    if (running) {
        run.applyFlowSwap(&prepared, &applied, &discarded_flows);
    }
    releaseFlowsInPluginLock();

    // 9. 写审计日志 flow.params，WebSocket 推 config_changed（带 applied）。
    Json applied_json = Json::array();
    for (const auto& item : applied) {
        Json a;
        a["station"] = item.station;
        a["from_seq"] = item.from_seq;
        applied_json.push_back(std::move(a));
    }
    Json changes_audit = Json::array();
    for (const auto& c : effective) {
        Json item;
        item["node"] = c.node;
        item["param"] = c.param;
        item["old"] = auditParamValue(c.old_value);
        item["new"] = auditParamValue(c.new_value);
        changes_audit.push_back(std::move(item));
    }
    record.detail["changes"] = std::move(changes_audit);
    record.detail["applied"] = applied_json;
    record.detail["new_revision"] = new_revision;
    record.detail["backup"] = backup;
    writeAudit(record);
    hub.configChanged("flow", flow.stations, new_revision, who.user, now(), &applied_json);

    res.set_header("ETag", "\"" + new_revision + "\"");
    Json j;
    j["revision"] = new_revision;
    j["backup"] = backup;
    j["shared_with"] = stringsJson(shared_with);
    j["applied"] = std::move(applied_json);
    sendJson(res, 200, j);
}

void StationServer::Impl::releaseIdleTriedFlow() {
    {
        std::lock_guard<std::mutex> lock(replay_mutex);
        if (!replay.is_null() && replay["state"] == "running") {
            tried.text.clear();  // 重跑完以后，下次试跑也不再用它
            return;
        }
    }
    releaseTriedFlow();
}

void StationServer::Impl::releaseTriedFlow() {
    std::lock_guard<std::mutex> plugins(plugin_mutex);
    tried.flow.reset();
    tried.station.clear();
    tried.path.clear();
    tried.text.clear();
}

namespace {
bool replayFilter(const Json& selection, RecordFilter& filter, std::set<std::int64_t>& ids) {
    filter.limit = 1000;
    const bool conditions = selection.contains("outcome") || selection.contains("from") ||
                            selection.contains("to") || selection.contains("limit");
    if (conditions == selection.contains("ids")) return false;
    if (!conditions) {
        const auto& a = selection.at("ids");
        if (!a.is_array() || a.empty() || a.size() > 1000) return false;
        for (const auto& id : a) {
            if (!id.is_number_unsigned() || id == 0 || id.get<std::uint64_t>() > INT64_MAX)
                return false;
            ids.insert(id.get<std::int64_t>());
        }
        return true;
    }
    if (selection.contains("limit")) {
        const auto& n = selection.at("limit");
        if (!n.is_number_unsigned() || n == 0 || n.get<std::uint64_t>() > 1000) return false;
        filter.limit = n.get<std::int64_t>();
    }
    if (selection.contains("outcome")) {
        const auto& a = selection.at("outcome");
        if (!a.is_array()) return false;
        for (const auto& v : a) {
            if (v != "pass" && v != "none" && v != "fail" && v != "error") return false;
            filter.outcomes.insert(v.get<std::string>());
        }
    }
    for (std::string name : {"from", "to"}) {
        if (!selection.contains(name)) continue;
        const auto& value = selection.at(name);
        std::chrono::system_clock::time_point time;
        if (!value.is_string() || !parseRfc3339(value.get<std::string>(), &time)) return false;
        (name == "from" ? filter.from : filter.to) =
            std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
    }
    return true;
}
}  // namespace

void StationServer::Impl::stopReplay() {
    if (!replay_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(replay_mutex);
        cancel_replay = true;
    }
    replay_thread.join();
}

void StationServer::Impl::getOrCancelReplay(const Request& req, Response& res, const Identity&) {
    std::int64_t id = 0;
    std::lock_guard<std::mutex> lock(replay_mutex);
    if (!parseRecordId(req.path_params.at("n"), &id) || replay.is_null() || id != replay_id ||
        req.path_params.at("id") != replay["station"])
        return sendError(res,
                         {404, "NotFound", "replay_not_found", "replay is no longer available"});
    if (req.method == "DELETE") {
        cancel_replay = true;
        res.status = 204;
    } else {
        Json body = {{"replay", replay}};
        body["replay"]["results"] = replay_results;
        sendJson(res, 200, body);
    }
}

// 在 edit_mutex 下选记录、启动线程。重跑线程不拿 edit_mutex，试跑和开始运行不能并发使用 tried。
bool StationServer::Impl::matches(const Inputs& inputs, const cli::SavedPart& files) {
    if (files.empty()) return inputs.size() == 1;
    if (inputs.size() != files.size()) return false;
    return std::all_of(inputs.begin(), inputs.end(), [&](auto& input) {
        return std::any_of(files.begin(), files.end(),
                           [&](auto& file) { return file.input == input; });
    });
}

bool StationServer::Impl::decodePart(const ReplayInput& row, const Inputs& inputs, Images& images,
                                     std::string& why, bool cache) {
    if (row.files.empty())
        return decodeRecord(row.id, row.path, row.image, &images[inputs.front()], &why, cache);
    for (std::size_t i = 0; i < row.files.size(); ++i) {
        auto& file = row.files[i];
        if (!decodeRecord(row.id, file.path, row.images.at(i), &images[file.input], &why, cache))
            return false;
    }
    return true;
}

void StationServer::Impl::startReplay(Response& res, const std::string& station,
                                      const Inputs& inputs, bool execute,
                                      const RecordFilter& filter,
                                      const std::set<std::int64_t>& ids) {
    std::vector<ReplayInput> rows;
    const ApiError unavailable{503, "Unavailable", "records_unavailable",
                               "record database is unavailable"};
    if (!run.recordsAvailable()) return sendError(res, unavailable);
    try {
        rows = RecordStore::selectReplay(fs::u8path(options.data_dir) / "records" / "records.db",
                                         filter, ids);
    } catch (const std::exception& e) {
        logError(std::string("[records] replay: ") + e.what());
        return sendError(res, unavailable);
    }
    if (!ids.empty() && ids.size() != rows.size())
        return sendError(res, {404, "NotFound", "record_not_found", "record not found"});
    for (const auto& row : rows)
        if (row.station != station)
            return sendError(res, {400, "InvalidArgument", "station_mismatch",
                                   "record belongs to another station"});
    const int count = static_cast<int>(rows.size());
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [&](const ReplayInput& row) {
                                  if (!matches(inputs, row.files)) return true;
                                  for (auto& file : row.files) {
                                      std::error_code error;
                                      if (!fs::is_regular_file(
                                              fs::symlink_status(fs::u8path(file.path), error)))
                                          return true;
                                  }
                                  std::error_code ec;
                                  return row.path.empty() ||
                                         !fs::is_regular_file(
                                             fs::symlink_status(fs::u8path(row.path), ec));
                              }),
               rows.end());
    stopReplay();
    std::lock_guard<std::mutex> lock(replay_mutex);
    const auto time = formatLocalTime(now());
    cancel_replay = false;
    replay_results = Json::array();
    const int total = static_cast<int>(rows.size());
    replay = {{"id", ++replay_id},
              {"station", station},
              {"state", total ? "running" : "done"},
              {"total", total},
              {"done", 0},
              {"skipped", count - total},
              {"errors", 0},
              {"changed", 0},
              {"started_at", time},
              {"finished_at", total ? Json(nullptr) : Json(time)},
              {"error", nullptr}};
    if (total) {
        try {
            replay_thread = std::thread(&Impl::runReplay, this, std::move(rows), inputs, execute);
        } catch (const std::system_error& e) {
            replay["state"] = "failed";
            replay["finished_at"] = time;
            replay["error"] = cycleError(StatusCode::kInternal, e.what());
        }
    }
    notifyReplay();
    sendJson(res, 202, {{"replay", replay}});
}

void StationServer::Impl::notifyReplay() {
    auto t = std::chrono::steady_clock::now();
    if (replay["state"] == "running") {
        if (t < next_replay_event) return;
        next_replay_event = t + std::chrono::milliseconds(200);
    }
    hub.onReplay(replay);
}

void StationServer::Impl::runReplay(std::vector<ReplayInput> rows, Inputs inputs, bool execute) {
    try {
        for (const auto& row : rows) {
            {
                std::lock_guard<std::mutex> lock(replay_mutex);
                if (cancel_replay) break;
            }
            Images images;
            std::string why;
            if (!decodePart(row, inputs, images, why, false)) {
                std::lock_guard<std::mutex> lock(replay_mutex);
                --replay["total"].get_ref<Json::number_integer_t&>();
                ++replay["skipped"].get_ref<Json::number_integer_t&>();
                notifyReplay();
                continue;
            }
            cli::CycleOutcome outcome = cli::CycleOutcome::kNone;
            Json error = nullptr;
            // 全部节点因副作用被去掉时没有流程可运行，判定为 none。
            if (execute) {
                Context ctx;
                for (auto& item : images) ctx.set("input." + item.first, item.second);
                FlowRunReport report;
                auto st = tried.flow->run(ctx, &report);
                if (st.ok())
                    outcome = cli::verdictOutcome(cli::overallVerdict(ctx, tried.flow->outputs()));
                else {
                    outcome = cli::CycleOutcome::kError;
                    error = cycleError(st.code(), st.message());
                }
            }
            const auto after = cycleOutcomeName(outcome);
            std::lock_guard<std::mutex> lock(replay_mutex);
            replay_results.push_back(
                {{"record", row.id}, {"before", row.outcome}, {"after", after}, {"error", error}});
            ++replay["done"].get_ref<Json::number_integer_t&>();
            if (row.outcome != after) ++replay["changed"].get_ref<Json::number_integer_t&>();
            if (!error.is_null()) ++replay["errors"].get_ref<Json::number_integer_t&>();
            notifyReplay();
        }
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(replay_mutex);
        replay["error"] = cycleError(StatusCode::kInternal, e.what());
    }
    std::lock_guard<std::mutex> lock(replay_mutex);
    replay["state"] = !replay["error"].is_null() ? "failed" : cancel_replay ? "cancelled" : "done";
    replay["finished_at"] = formatLocalTime(now());
    notifyReplay();
}

void StationServer::Impl::postFlowTry(const Request& req, Response& res, const Identity&) {
    // 1. 正在运行（包括正在开始、正在停止）不试跑，免得和产线抢 CPU、显卡。
    const ApiError running{409, "FailedPrecondition", "running",
                           "stop the run before trying a flow (format version 1)"};
    if (run.state() != RunState::kStopped) {
        sendError(res, running);
        return;
    }
    // 2. 同一时间只跑一个。
    std::unique_lock<std::mutex> trying(try_mutex, std::try_to_lock);
    bool active;
    {
        std::lock_guard<std::mutex> lock(replay_mutex);
        active = !replay.is_null() && replay["state"] == "running";
    }
    if (!trying.owns_lock() || active || acceleration_check.running()) {
        sendError(res, {409, "FailedPrecondition", "busy",
                        "another try, replay or GPU check is running"});
        return;
    }
    // 等正在做的替换、开始运行做完；试跑没跑完时开始运行要等着（3.6）。
    std::lock_guard<std::mutex> edit(edit_mutex);
    if (run.state() != RunState::kStopped) {
        sendError(res, running);
        return;
    }
    TryRequest request;
    const bool batch = req.path.substr(req.path.rfind('/') + 1) == "replay";
    Json records;
    RecordFilter filter;
    std::set<std::int64_t> ids;
    Status st = parseTryRequest(req.body, &request, batch ? &records : nullptr);
    if (st.ok() && batch && !replayFilter(records, filter, ids))
        return sendError(res, {400, "InvalidArgument", "", "invalid records selector"});
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    // 3. 找流程和图。
    const std::string station = req.path_params.at("id");
    FlowRef flow;
    StationFile station_file;
    ApiError error;
    if (!findFlow(station, &flow, &station_file, &error)) {
        sendError(res, error);
        return;
    }
    Json content;
    std::string text;  // 流程的原文：请求里的内容按服务写成文本，不带时是磁盘上的文件
    if (request.has_content) {
        content = std::move(request.content);
        text = configFileText(content);
        if (text.size() > kMaxConfigFileBytes) {
            sendError(res,
                      {400, "InvalidArgument", "", "the flow file would be larger than 8 MiB"});
            return;
        }
    } else {
        ConfigText file;
        st = readConfigText(flow.path, &file);
        if (!st.ok()) {
            sendStatus(res, st, st.code() == StatusCode::kNotFound ? "file_not_found" : "");
            return;
        }
        text = std::move(file.bytes);
        // 不是合法的 JSON 时 content 为 discarded，什么都不去掉，加载时报行号列号。
        content = Json::parse(text, nullptr, false);
    }
    Inputs inputs;
    for (const auto& cfg : station_file.stations)
        if (cfg.id == station)
            for (const auto& cam : cfg.cameras) inputs.push_back(cam.input);
    const bool multi = inputs.size() > 1;
    Images images;
    Json image_json;
    const ApiError mismatch{400, "InvalidArgument", "images_mismatch",
                            "images do not match the station cameras"};
    if (batch) {
        filter.stations.insert(station);
    } else if (request.use_frame) {
        KeptFrame frame;
        if (run.findFrame(station, request.frame, &frame) != FrameLookup::kFound) {
            return sendError(res, {404, "NotFound", "frame_gone",
                                   "frame " + std::to_string(request.frame) + " of station '" +
                                       station + "' is no longer kept"});
        }
        if (frame.images.empty())
            images[inputs.front()] = frame.image;
        else
            for (auto& item : frame.images) images[item.input] = item.image;
        image_json["frame"] = request.frame;
    } else if (request.record) {
        Json row;
        ReplayInput record{};
        record.id = request.record;
        if (!queryRecords(res, nullptr, request.record, &row, &record.path, &record.files)) return;
        if (record.path.empty())
            return sendError(res, {404, "NotFound", "image_gone", "no saved image"});
        if (!matches(inputs, record.files)) return sendError(res, mismatch);
        record.image = row.at("image");
        if (multi) record.images = row.at("images");
        std::string why;
        if (!decodePart(record, inputs, images, why, true))
            return sendError(res, {404, "NotFound", "image_gone", why});
        image_json["record"] = request.record;
    } else {
        if (multi) {
            if (request.samples.size() != inputs.size()) return sendError(res, mismatch);
            for (auto& name : inputs)
                if (!request.samples.count(name)) return sendError(res, mismatch);
        } else {
            if (!request.sample) return sendError(res, mismatch);
            request.samples[inputs.front()] = request.sample;
            image_json["sample"] = request.sample;
        }
        for (auto& entry : request.samples) {
            Sample sample;
            if (!samples.find(entry.second, &sample))
                return sendError(res, {404, "NotFound", "sample_not_found",
                                       "sample " + std::to_string(entry.second) + " is not kept"});
            images[entry.first] = sample.image;
        }
    }
    if (!batch) {
        if (images.size() != inputs.size()) return sendError(res, mismatch);
        for (auto& input : inputs) {
            if (!images.count(input)) return sendError(res, mismatch);
            if (!multi) continue;
            auto item = imageSizeJson(images.at(input));
            item["input"] = input;
            if (request.samples.count(input)) item["sample"] = request.samples.at(input);
            image_json["images"].push_back(std::move(item));
        }
        image_json.update(imageSizeJson(images.at(inputs.front())));
    }

    // 4. 去掉试跑时不运行的节点，加载（同一个工位、同样的原文时用留着的），检查输入。
    const OperatorIndex ops = operatorIndex(registry);
    const std::set<std::string> skipped = skippedNodes(content, ops);
    auto nodes = [&](const FlowRunReport& report, const Context& ctx) {
        auto result = tryNodesJson(content, skipped, report, ctx, ops);
        if (multi) {
            auto sources = outputInputs(content, registry.list());
            for (auto& node : result) {
                const auto& input = sources[node.at("id").get<std::string>()];
                node["input"] = input.empty() ? Json(nullptr) : Json(input);
            }
        }
        return result;
    };
    std::string load_text = text;
    if (!skipped.empty()) {
        const Json kept = withoutNodes(content, skipped);
        if (kept.at("nodes").empty()) {
            // 全部节点都跳过：什么都不跑。
            if (batch) return startReplay(res, station, inputs, false, filter, ids);
            Json body;
            body["image"] = std::move(image_json);
            body["reused"] = false;
            body["load_ms"] = 0.0;
            body["total_ms"] = 0.0;
            body["error"] = nullptr;
            body["nodes"] = nodes(FlowRunReport{}, Context{});
            sendJson(res, 200, body);
            return;
        }
        load_text = configFileText(kept);
    }
    const bool reused = !request.reload && tried.flow != nullptr && tried.station == station &&
                        tried.path == flow.path && tried.text == load_text;
    double load_ms = 0.0;
    if (!reused) {
        releaseTriedFlow();  // 先放掉旧的，带模型的流程不用在内存里放两份
        std::unique_ptr<Flow> loaded;
        {
            std::lock_guard<std::mutex> plugins(plugin_mutex);
            const auto load_start = std::chrono::steady_clock::now();
            st = Flow::fromJson(load_text, registry, &loaded,
                                std::filesystem::u8path(flow.path).parent_path().u8string());
            load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                load_start)
                          .count();
        }
        if (!st.ok()) {
            ApiError e = errorFor(st);
            e.node = flowErrorNode(st.message());
            sendError(res, e);
            return;
        }
        tried.station = station;
        tried.path = flow.path;
        tried.text = load_text;
        tried.flow = std::move(loaded);
    }
    for (const auto& cfg : station_file.stations) {
        if (std::find(flow.stations.begin(), flow.stations.end(), cfg.id) == flow.stations.end()) {
            continue;
        }
        st = cli::checkStationInputs(cfg, tried.flow->inputs());
        if (!st.ok()) {
            sendStatus(res, st, "inputs_mismatch");
            return;
        }
    }

    if (batch) return startReplay(res, station, inputs, true, filter, ids);
    // 5. 一件的所有图一起放进流程，跑一次。
    Context ctx;
    for (auto& item : images) ctx.set("input." + item.first, item.second);
    FlowRunReport report;
    const Status run_status = tried.flow->run(ctx, &report);
    Json body;
    body["image"] = std::move(image_json);
    body["reused"] = reused;
    body["load_ms"] = load_ms;
    body["total_ms"] = report.total_ms;
    body["error"] = tryErrorJson(run_status, report);
    body["nodes"] = nodes(report, ctx);
    sendJson(res, 200, body);
}

// 3.15：给下一件的工件编号。
void StationServer::Impl::putPart(const Request& req, Response& res, const Identity&) {
    std::string station;
    FlowRef flow;
    if (!lookupFlow(req, res, &station, &flow)) return;
    const Json body = Json::parse(req.body, nullptr, false);
    std::string part_id;
    bool ok = body.is_object() && body.contains("part_id");
    if (ok && !body["part_id"].is_null()) {
        ok = body["part_id"].is_string();
        if (ok) part_id = body["part_id"].get<std::string>();
        ok = ok && (part_id.empty() || PartIds::isValid(part_id));
    }
    if (!ok) {
        sendError(res,
                  {400, "InvalidArgument", "",
                   "the body must be {\"part_id\": <1 to " + std::to_string(PartIds::kMaxBytes) +
                       " bytes of UTF-8 without control characters, or null>}"});
        return;
    }
    run.partIds().set(station, part_id);
    Json j;
    j["station"] = station;
    j["part_id"] = part_id.empty() ? Json(nullptr) : Json(part_id);
    sendJson(res, 200, j);
}

void StationServer::Impl::postTrigger(const Request& req, Response& res, const Identity&) {
    const std::string station = req.path_params.at("id");
    std::uint64_t trigger_id = 0;
    switch (run.trigger(station, &trigger_id)) {
        case cli::TriggerReply::kAccepted:
            sendJson(res, 200, {{"station", station}, {"trigger_id", trigger_id}});
            return;
        case cli::TriggerReply::kNoStation:
            sendError(res, {404, "NotFound", "station_not_found",
                            "no station '" + station + "' in the station file"});
            return;
        case cli::TriggerReply::kNotRunning:
            sendError(res, {409, "FailedPrecondition", "not_running", "the run is not running"});
            return;
        case cli::TriggerReply::kNotCommand:
            sendError(res,
                      {409, "FailedPrecondition", "not_command",
                       "station '" + station +
                           "' does not wait for photo signals; set \"trigger\" of its camera to "
                           "\"command\" in the station file"});
            return;
        case cli::TriggerReply::kNotReady:
            sendError(res, {409, "FailedPrecondition", "not_ready",
                            "the camera of station '" + station + "' is not connected"});
            return;
        case cli::TriggerReply::kBusy:
            sendError(res, {409, "FailedPrecondition", "busy",
                            "station '" + station + "' has not finished the previous part"});
            return;
    }
}

// 3.13 的查询只用独立只读连接；记录线程失败后即使文件还在，也不能返回过时的结果。
bool StationServer::Impl::queryRecords(Response& res, const RecordFilter* filter, std::int64_t id,
                                       Json* row, std::string* file, cli::SavedPart* files) {
    if (run.recordsAvailable()) {
        try {
            auto db = fs::u8path(options.data_dir) / "records" / "records.db";
            *row = filter ? RecordStore::list(db, *filter) : RecordStore::find(db, id, file, files);
            if (!row->is_null()) return true;
            sendError(res, {404, "NotFound", "record_not_found",
                            "record " + std::to_string(id) + " not found"});
            return false;
        } catch (const std::exception& e) {
            logError(std::string("[records] query: ") + e.what());
        }
    }
    sendError(res, {503, "Unavailable", "records_unavailable", "record database is unavailable"});
    return false;
}

void StationServer::Impl::getRecords(const Request& req, Response& res, const Identity&) {
    RecordFilter f;
    auto bad = [&](const std::string& name) {
        sendError(res, {400, "InvalidArgument", "", "invalid " + name});
    };
    for (auto name : {"before", "limit", "from", "to", "part_id"})
        if (req.get_param_value_count(name) > 1) return bad(name);
    for (std::size_t i = 0; i < req.get_param_value_count("station"); ++i) {
        auto s = req.get_param_value("station", i);
        if (s.empty()) return bad("station");
        f.stations.insert(s);
    }
    for (std::size_t i = 0; i < req.get_param_value_count("outcome"); ++i) {
        auto s = req.get_param_value("outcome", i);
        if (s != "pass" && s != "fail" && s != "none" && s != "error") return bad("outcome");
        f.outcomes.insert(s);
    }
    if (req.has_param("before") && !parseRecordId(req.get_param_value("before"), &f.before))
        return bad("before");
    if (req.has_param("part_id")) {
        f.part_id = req.get_param_value("part_id");
        if (!PartIds::isValid(f.part_id)) return bad("part_id");
    }
    if (req.has_param("limit") &&
        (!parseRecordId(req.get_param_value("limit"), &f.limit) || f.limit > 1000))
        return bad("limit");
    for (std::string name : {"from", "to"}) {
        if (!req.has_param(name)) continue;
        std::chrono::system_clock::time_point time;
        if (!parseRfc3339(req.get_param_value(name), &time)) return bad(name);
        (name == "from" ? f.from : f.to) =
            std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
    }
    Json page;
    if (queryRecords(res, &f, 0, &page)) sendJson(res, 200, page);
}

bool StationServer::Impl::recordImage(Response& res, std::int64_t id, Json* row, Image* image,
                                      const Request* req) {
    std::string file;
    cli::SavedPart files;
    if (!queryRecords(res, nullptr, id, row, &file, &files)) return false;
    const bool selected = req && req->has_param("input");
    bool found = !selected;
    if (!files.empty()) {
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (selected && files[i].input != req->get_param_value("input")) continue;
            const auto meta = row->at("images").at(i);
            (*row)["input"] = files[i].input;
            (*row)["image"] = meta;
            (*row)["frame_id"] = meta.at("frame_id");
            file = files[i].path;
            found = true;
            break;
        }
    } else if (selected && !file.empty()) {
        // 单相机旧记录不存相机名，按当前工位的唯一输入核对。
        StationFile cfg;
        if (loadStationFile(options.station_file, &cfg).ok())
            for (auto& station : cfg.stations)
                if (station.id == row->at("station") && station.cameras.size() == 1 &&
                    station.cameras.front().input == req->get_param_value("input"))
                    found = true;
    }
    if (!found && !file.empty()) {
        sendError(res, {404, "NotFound", "input_not_found", "unknown camera input"});
        return false;
    }
    std::string why;
    if (decodeRecord(id, file, row->at("image"), image, &why)) return true;
    sendError(res, {404, "NotFound", "image_gone", why});
    return false;
}

bool StationServer::Impl::decodeRecord(std::int64_t id, const std::string& file,
                                       const Json& expected, Image* image, std::string* error,
                                       bool use_cache) {
    auto gone = [&](const std::string& why, bool report = false) {
        const auto message = "record " + std::to_string(id) + ": " + why;
        if (report) logError("[records] " + message);
        *error = message;
        return false;
    };
    if (file.empty()) return gone("no saved image");
    const auto path = fs::u8path(file);
    std::lock_guard<std::mutex> lock(record_decode_mutex);
    std::error_code ec;
    auto stamp = fs::last_write_time(path, ec);
    if (ec == std::errc::no_such_file_or_directory) return gone("image file no longer exists");
    if (ec || !fs::is_regular_file(fs::symlink_status(path, ec)))
        return gone("cannot read image file", true);
    const auto bytes = fs::file_size(path, ec);
    if (ec || bytes > 2 * kMaxSampleImageBytes) return gone("cannot read image file", true);
    // 每次重新查库和文件，命中时只共享像素，避免清理后仍能取到旧图。
    // 批量重跑只用一次，仍串行解码，但不读写记录页最近两张图的缓存。
    const std::string input = expected.is_object() ? expected.value("input", "") : "";
    if (use_cache) {
        for (auto it = record_cache.begin(); it != record_cache.end(); ++it) {
            if (it->id != id || it->input != input) continue;
            if (it->file == file && it->stamp == stamp && it->bytes == bytes) *image = it->image;
            record_cache.erase(it);
            break;
        }
    }
    if (image->empty()) {
        std::string data(static_cast<std::size_t>(bytes), '\0'), reason;
        if (!std::ifstream(path, std::ios::binary)
                 .read(data.data(), static_cast<std::streamsize>(bytes)))
            return gone("cannot read image file", true);
        if (options.on_record_decode) options.on_record_decode();
        if (!decodeImageFile(data, kMaxSampleImageBytes, image, &reason).ok())
            return gone("cannot decode image file", true);
    }
    auto dimensions = imageSizeJson(*image);
    if (expected.contains("input")) {
        for (const auto& field : dimensions.items())
            if (!expected.contains(field.key()) || expected.at(field.key()) != field.value())
                return gone("image dimensions, channels or depth changed", true);
    } else if (dimensions != expected)
        return gone("image dimensions, channels or depth changed", true);
    if (!use_cache) return true;
    std::size_t used = sampleBytes(*image);
    std::set<std::int64_t> records{id};
    for (auto it = record_cache.begin(); it != record_cache.end();) {
        if (!records.count(it->id) && records.size() >= 2) {
            it = record_cache.erase(it);
            continue;
        }
        records.insert(it->id);
        used += sampleBytes(it->image);
        ++it;
    }
    while (used > kMaxSampleImageBytes && !record_cache.empty()) {
        used -= sampleBytes(record_cache.back().image);
        record_cache.pop_back();
    }
    if (used <= kMaxSampleImageBytes)
        record_cache.push_front({id, input, file, stamp, bytes, *image});
    return true;
}

void StationServer::Impl::getRecord(const Request& req, Response& res, const Identity&) {
    std::int64_t id = 0;
    if (!parseRecordId(req.path_params.at("record"), &id))
        return sendError(res, {400, "InvalidArgument", "", "record id must be a positive integer"});
    Json row;
    const auto suffix = req.path.substr(req.path.rfind('/') + 1);
    bool region = suffix == "region";
    if (!region && suffix != "image") {
        if (queryRecords(res, nullptr, id, &row)) {
            Json body;
            body["record"] = std::move(row);
            sendJson(res, 200, body);
        }
        return;
    }
    int max_side = 0;
    RegionQuery q;
    if (region ? !parseRegionQuery(req, res, &q) : !parseMaxSide(req, res, &max_side)) return;
    Image image;
    if (!recordImage(res, id, &row, &image, &req)) return;
    auto header = [&](int x, int y, const Image& pixels) {
        auto h =
            imageMessageHeader(region ? "region" : "image", row.at("station").get<std::string>(),
                               row.at("seq").get<std::uint64_t>(),
                               row.at("frame_id").get<std::uint64_t>(), x, y, pixels, image);
        h["record"] = id;
        if (row.contains("input")) h["input"] = row["input"];
        return h;
    };
    if (region)
        sendRegion(res, image, q.x, q.y, q.w, q.h, header);
    else
        sendDownscaled(res, image, max_side,
                       [&](const Image& pixels) { return header(0, 0, pixels); });
}

void StationServer::Impl::getSamples(const Request&, Response& res, const Identity&) {
    Json list = Json::array();
    for (const auto& sample : samples.list()) list.push_back(sampleJson(sample));
    Json body;
    body["samples"] = std::move(list);
    sendJson(res, 200, body);
}

void StationServer::Impl::postSample(const Request& req, Response& res, const Identity& who) {
    std::string name;
    if (!parseNameQuery(req, res, &name)) return;
    Sample sample;
    {
        std::lock_guard<std::mutex> decoding(sample_decode_mutex);
        std::string reason;
        const Status st = decodeImageFile(req.body, kMaxSampleImageBytes, &sample.image, &reason);
        if (!st.ok()) {
            sendStatus(res, st, reason);
            return;
        }
    }
    sample.name = std::move(name);
    sample.uploaded_by = who.user;
    sample.time = formatLocalTime(now());
    Json body;
    body["sample"] = sampleJson(samples.add(std::move(sample)));
    sendJson(res, 200, body);
}

bool StationServer::Impl::lookupSample(const Request& req, Response& res, Sample* sample) {
    std::uint64_t id = 0;
    if (!parseSeq(req.path_params.at("sample"), &id) || id == 0) {
        sendError(res, {400, "InvalidArgument", "", "the sample id must be a positive integer"});
        return false;
    }
    if (samples.find(id, sample)) return true;
    sendError(res, {404, "NotFound", "sample_not_found",
                    "sample " + std::to_string(id) + " is not kept"});
    return false;
}

void StationServer::Impl::getSampleImage(const Request& req, Response& res, const Identity&) {
    int max_side = 0;
    if (!parseMaxSide(req, res, &max_side)) return;
    Sample sample;
    if (!lookupSample(req, res, &sample)) return;
    sendDownscaled(res, sample.image, max_side, [&](const Image& pixels) {
        return sampleMessageHeader("image", sample.id, 0, 0, pixels, sample.image);
    });
}

void StationServer::Impl::getSampleRegion(const Request& req, Response& res, const Identity&) {
    RegionQuery q;
    if (!parseRegionQuery(req, res, &q)) return;
    Sample sample;
    if (!lookupSample(req, res, &sample)) return;
    sendRegion(res, sample.image, q.x, q.y, q.w, q.h, [&](int x, int y, const Image& pixels) {
        return sampleMessageHeader("region", sample.id, x, y, pixels, sample.image);
    });
}

void StationServer::Impl::deleteSample(const Request& req, Response& res, const Identity&) {
    std::uint64_t id = 0;
    if (!parseSeq(req.path_params.at("sample"), &id) || id == 0) {
        sendError(res, {400, "InvalidArgument", "", "the sample id must be a positive integer"});
        return;
    }
    samples.remove(id);  // 本来就不在也返回 204
    res.status = 204;
}

void StationServer::Impl::postUpload(const Request& req, Response& res, const Identity& who,
                                     const httplib::ContentReader& reader) {
    std::string name;
    if (!parseNameQuery(req, res, &name)) return;
    const std::uint64_t size = req.get_header_value_u64("Content-Length");
    if (size == 0) {
        sendError(res, {400, "InvalidArgument", "", "the file is empty"});
        return;
    }
    if (options.data_dir.empty()) {
        sendError(res, {500, "Internal", "", "the service has no data directory for uploads"});
        return;
    }
    std::unique_ptr<UploadStore::Receiver> receiver;
    std::string reason;
    Status st = uploads.begin(name, who.user, size, &receiver, &reason);
    if (!st.ok()) {
        sendStatus(res, st, reason);
        return;
    }
    Status written;
    reader([&](const char* data, std::size_t n) {
        written = receiver->write(data, n);
        return written.ok();
    });
    // 没收全时（连接断了）finish 按长度不对报错，收了一半的文件跟着 receiver 删掉。
    Upload upload;
    st = written.ok() ? receiver->finish(&upload) : written;
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    Json j;
    j["id"] = upload.id;
    j["name"] = upload.name;
    j["size_bytes"] = upload.size_bytes;
    j["uploaded_by"] = upload.uploaded_by;
    j["time"] = formatLocalTime(upload.time);
    sendJson(res, 200, Json{{"upload", std::move(j)}});
}

void StationServer::Impl::deleteUpload(const Request& req, Response& res, const Identity&) {
    uploads.remove(req.path_params.at("upload"));  // 本来就不在也返回 204
    res.status = 204;
}

std::vector<FlowPaths> StationServer::Impl::flowPaths() const {
    StationFile file;
    if (!loadStationFile(options.station_file, &file).ok()) return {};
    return readFlowPaths(file);
}

void StationServer::Impl::getModels(const Request&, Response& res, const Identity&) {
    const std::vector<FlowPaths> flows = flowPaths();
    Json list = Json::array();
    for (const auto& model : models.list()) list.push_back(modelJson(model, flows));
    sendJson(res, 200, Json{{"models", std::move(list)}});
}

bool StationServer::Impl::lookupModel(const Request& req, Response& res, ModelInfo* model) {
    const std::string name = req.path_params.at("model");
    if (models.find(name, model)) return true;
    if (!isValidEntryName(name)) {
        sendError(res, {400, "InvalidArgument", "bad_name", "not a valid model name"});
    } else {
        sendError(res, {404, "NotFound", "model_not_found", "no model named '" + name + "'"});
    }
    return false;
}

void StationServer::Impl::getModel(const Request& req, Response& res, const Identity&) {
    ModelInfo model;
    if (!lookupModel(req, res, &model)) return;
    Json j = modelJson(model, flowPaths());
    j["report"] = std::move(model.report);
    sendJson(res, 200, Json{{"model", std::move(j)}});
}

void StationServer::Impl::getModelFile(const Request& req, Response& res, const Identity&) {
    ModelInfo model;
    if (!lookupModel(req, res, &model)) return;
    const std::string file = req.path_params.at("file");
    std::string path;
    if (!ModelLibrary::downloadPath(model, file, &path)) {
        sendError(res, {404, "NotFound", "file_not_found",
                        "model '" + model.name + "' has no file " + file + " to download"});
        return;
    }
    res.set_header("X-Content-Type-Options", "nosniff");
    res.set_file_content(path, "application/octet-stream");
}

void StationServer::Impl::postModel(const Request& req, Response& res, const Identity& who) {
    const auto bad = [&](const std::string& message) {
        sendError(res, {400, "InvalidArgument", "", message});
    };
    const Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("name") || !body["name"].is_string() ||
        !body.contains("files") || !body["files"].is_object()) {
        return bad("the request body must be {\"name\": \"...\", \"files\": {...}}");
    }
    const std::string name = body["name"].get<std::string>();
    std::map<std::string, std::string> ids;
    for (const auto& item : body["files"].items()) {
        if (item.key() != "model.onnx" && item.key() != "model.json" &&
            item.key() != "train_report.json") {
            return bad("a model has no file \"" + item.key() + "\"");
        }
        if (!item.value().is_string()) return bad("files must hold upload ids");
        ids[item.key()] = item.value().get<std::string>();
    }
    if (ids.count("model.onnx") == 0 || ids.count("model.json") == 0) {
        return bad("files needs model.onnx and model.json");
    }
    std::set<std::string> distinct;
    for (const auto& item : ids) distinct.insert(item.second);
    if (distinct.size() != ids.size()) return bad("each file needs its own upload");

    AuditRecord record = auditRecord(who, "model.import", name);
    std::map<std::string, std::string> files;
    for (const auto& item : ids) {
        Upload upload;
        if (!uploads.find(item.second, &upload)) {
            failReplace(res,
                        {404, "NotFound", "upload_not_found",
                         "the upload for " + item.first + " is not kept, upload the file again"},
                        &record);
            return;
        }
        files[item.first] = upload.path;
    }
    ModelInfo model;
    std::string reason;
    const Status st = models.import(name, files, &model, &reason);
    if (!st.ok()) {
        failReplace(res, errorFor(st, reason), &record);
        return;
    }
    for (const auto& item : ids) uploads.remove(item.second);  // 文件已经挪走，只去掉登记
    record.detail["size_bytes"] = model.size_bytes;
    record.detail["evaluation_only"] = model.evaluation_only;
    writeAudit(record);
    hub.modelsChanged(name, "added", who.user, now());
    sendJson(res, 200, Json{{"model", modelJson(model, flowPaths())}});
}

void StationServer::Impl::deleteModel(const Request& req, Response& res, const Identity& who) {
    // 查完“谁在用”到删完之间流程不能换；试跑和开始运行也等着。
    std::lock_guard<std::mutex> edit(edit_mutex);
    ModelInfo model;
    const std::string name = req.path_params.at("model");
    if (!models.find(name, &model)) {
        if (isValidEntryName(name)) {
            res.status = 204;  // 本来就不在
        } else {
            sendError(res, {400, "InvalidArgument", "bad_name", "not a valid model name"});
        }
        return;
    }
    AuditRecord record = auditRecord(who, "model.delete", name);
    const std::vector<std::string> used_by = stationsUsing(flowPaths(), model.dir);
    if (!used_by.empty()) {
        const std::string message = "the flow of " + joinComma(used_by) + " uses this model";
        record.result = "FailedPrecondition";
        record.detail["reason"] = "model_in_use";
        record.detail["message"] = message;
        writeAudit(record);
        Json body = errorBody("FailedPrecondition", "model_in_use", message);
        body["used_by"] = stringsJson(used_by);
        sendJson(res, 409, body);
        return;
    }
    releaseIdleTriedFlow();  // 它可能正开着这个模型的文件（没保存的流程不算在用）
    bool removed = false;
    const Status st = models.remove(name, &removed);
    if (!st.ok()) {
        const std::string reason =
            st.code() == StatusCode::kFailedPrecondition ? "model_in_use" : "";
        failReplace(res, errorFor(st, reason), &record);
        return;
    }
    if (removed) {
        writeAudit(record);
        hub.modelsChanged(name, "deleted", who.user, now());
    }
    res.status = 204;
}

void StationServer::Impl::getFonts(const Request&, Response& res, const Identity&) {
    const std::vector<FlowPaths> flows = flowPaths();
    Json list = Json::array();
    for (const auto& font : fonts.list()) list.push_back(fontJson(font, flows));
    sendJson(res, 200, Json{{"fonts", std::move(list)}});
}

void StationServer::Impl::getFont(const Request& req, Response& res, const Identity&) {
    const std::string name = req.path_params.at("font");
    FontInfo font;
    ConfigText file;
    if (!fonts.find(name, &font, &file)) {
        sendError(res, noSuchFont(name));
        return;
    }
    Json j;
    j["font"] = fontJson(font, flowPaths());
    j["content"] = font.problem.empty() ? Json::parse(file.bytes, nullptr, false) : Json(nullptr);
    setEtag(res, font.revision);
    sendJson(res, 200, j);
}

void StationServer::Impl::putFont(const Request& req, Response& res, const Identity& who) {
    std::lock_guard<std::mutex> edit(edit_mutex);
    const std::string name = req.path_params.at("font");
    const bool create = !req.has_header("If-Match") && req.has_header("If-None-Match");
    AuditRecord record = auditRecord(who, "font.save", name);
    FontInfo font;
    // Windows、macOS 上名字只差大小写的也打得开，所以换掉以前先看有没有完全一样的。
    if (!isValidEntryName(name) || (req.has_header("If-Match") && !fonts.find(name, &font))) {
        failReplace(res, noSuchFont(name), &record);
        return;
    }
    const std::string path = fonts.pathOf(name);
    const std::string what = "font '" + name + "'";
    ConfigText current;
    Json content;
    if (!checkRevision(req, res, path, what, create, &record, &current, &content)) return;
    if (create && fonts.taken(name)) {
        failReplace(res, {412, "FailedPrecondition", "file_exists", what + " already exists"},
                    &record);
        return;
    }
    content["name"] = name;
    const std::string text = configFileText(content);
    std::vector<OcrGlyph> glyphs;
    Status st = text.size() > kMaxConfigFileBytes
                    ? Status(StatusCode::kInvalidArgument, "would be larger than 8 MiB")
                    : parseOcrFont(text, &glyphs);
    if (!st.ok()) {
        failReplace(res, {400, "InvalidArgument", "bad_font", what + ": " + st.message()}, &record);
        return;
    }
    std::string backup;
    if (create) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(path).parent_path(), ec);
        if (ec) st = Status(StatusCode::kInternal, "cannot create the directory: " + ec.message());
    } else {
        st = backUpFont(name, current.bytes, &backup);
    }
    if (st.ok()) st = replaceFileDurably(path, text);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    releaseIdleTriedFlow();  // 下次试跑要用新的字模
    const Json backup_json = create ? Json(nullptr) : Json(backup);
    record.detail["glyphs"] = glyphs.size();
    record.detail["new_revision"] = contentRevision(text);
    record.detail["backup"] = backup_json;
    writeAudit(record);
    hub.fontsChanged(name, "saved", who.user, now());
    if (!fonts.find(name, &font)) {
        sendError(res, {500, "Internal", "", "cannot read " + what + " back"});
        return;
    }
    Json j;
    j["font"] = fontJson(font, flowPaths());
    j["backup"] = backup_json;
    setEtag(res, font.revision);
    sendJson(res, 200, j);
}

void StationServer::Impl::deleteFont(const Request& req, Response& res, const Identity& who) {
    // 查完“谁在用”到删完之间流程不能换。
    std::lock_guard<std::mutex> edit(edit_mutex);
    const std::string name = req.path_params.at("font");
    FontInfo font;
    if (!fonts.find(name, &font)) {
        if (isValidEntryName(name)) {
            res.status = 204;  // 本来就不在
        } else {
            sendError(res, noSuchFont(name));
        }
        return;
    }
    AuditRecord record = auditRecord(who, "font.delete", name);
    const std::vector<std::string> used_by = stationsUsingFile(flowPaths(), font.path);
    if (!used_by.empty()) {
        const std::string message = "the flow of " + joinComma(used_by) + " uses this font";
        record.result = "FailedPrecondition";
        record.detail["reason"] = "font_in_use";
        record.detail["message"] = message;
        writeAudit(record);
        Json body = errorBody("FailedPrecondition", "font_in_use", message);
        body["used_by"] = stringsJson(used_by);
        sendJson(res, 409, body);
        return;
    }
    ConfigText file;
    std::string backup;
    Status st = readConfigText(font.path, &file);
    if (st.ok()) st = backUpFont(name, file.bytes, &backup);
    if (st.ok()) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(font.path), ec);
        if (ec) st = Status(StatusCode::kInternal, "cannot delete the font: " + ec.message());
    }
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    record.detail["glyphs"] = font.glyphs;
    record.detail["old_revision"] = font.revision;
    record.detail["backup"] = backup;
    writeAudit(record);
    hub.fontsChanged(name, "deleted", who.user, now());
    res.status = 204;
}

Status StationServer::Impl::backUpFont(const std::string& name, const std::string& bytes,
                                       std::string* backup) {
    if (options.data_dir.empty()) {
        return Status(StatusCode::kInternal,
                      "the service has no data directory to keep backups in");
    }
    return writeBackup(options.data_dir, "font_" + name, bytes, now(), backup);
}

Json StationServer::Impl::pythonJson(const PythonScriptInfo& script,
                                     const std::vector<FlowPaths>& flows) const {
    const std::string op = "python." + script.name;
    Json j;
    j["name"] = script.name;
    j["op"] = op;
    j["label"] = script.label;
    j["revision"] = script.revision;
    j["problem"] = nullptr;
    if (!script.problem_code.empty()) {
        j["problem"] = {
            {"code", script.problem_code},
            {"message", script.problem.message},
            {"line", script.problem.line > 0 ? Json(script.problem.line) : Json(nullptr)}};
    }
    j["size_bytes"] = script.size_bytes;
    j["time"] = formatLocalTime(script.time);
    j["used_by"] = stringsJson(stationsUsingOperator(flows, op));
    j["running_old"] = stringsJson(run.stationsNotRunning(op, scripts.loadedRevision(op)));
    return j;
}

bool StationServer::Impl::lookupPython(const Request& req, Response& res, PythonScriptInfo* script,
                                       ConfigText* file) {
    scripts.waitLoaded();
    const std::string name = req.path_params.at("name");
    if (scripts.find(name, script, file)) return true;
    sendError(res, noSuchPythonOperator(name));
    return false;
}

Status StationServer::Impl::backUpPython(const std::string& name, const std::string& bytes,
                                         std::string* backup) {
    if (options.data_dir.empty()) {
        return Status(StatusCode::kInternal,
                      "the service has no data directory to keep backups in");
    }
    return writeBackup(options.data_dir, "python_" + name, bytes, now(), backup,
                       FileAccess::kInherit, ".py");
}

void StationServer::Impl::getPython(const Request&, Response& res, const Identity&) {
    scripts.waitLoaded();
    const PythonScripts::State state = scripts.state();
    Json j;
    j["state"] = state == PythonScripts::State::kReady    ? "ready"
                 : state == PythonScripts::State::kBroken ? "broken"
                                                          : "unavailable";
    j["error"] =
        state == PythonScripts::State::kBroken ? statusJson(scripts.error()) : Json(nullptr);
    j["versions"] = Json::object();
    if (state == PythonScripts::State::kReady) {
        const python::Versions versions = scripts.versions();
        j["versions"] = {
            {"python", versions.python},
            {"numpy", versions.numpy},
            {"opencv", versions.opencv.empty() ? Json(nullptr) : Json(versions.opencv)}};
    }
    j["dir"] = displayPath(scripts.dir());
    const std::vector<FlowPaths> flows = flowPaths();
    j["operators"] = Json::array();
    for (const auto& script : scripts.list()) j["operators"].push_back(pythonJson(script, flows));
    j["packages"] = Json::array();
    for (const python::Package& p : scripts.packages()) {
        j["packages"].push_back({{"name", p.name},
                                 {"version", p.version},
                                 {"file", p.file},
                                 {"size_bytes", p.size_bytes}});
    }
    sendJson(res, 200, j);
}

void StationServer::Impl::getPythonOperator(const Request& req, Response& res, const Identity&) {
    PythonScriptInfo script;
    ConfigText file;
    if (!lookupPython(req, res, &script, &file)) return;
    Json j;
    j["operator"] = pythonJson(script, flowPaths());
    j["source"] = isValidUtf8(file.bytes) ? Json(file.bytes) : Json(nullptr);
    setEtag(res, script.revision);
    sendJson(res, 200, j);
}

void StationServer::Impl::putPythonOperator(const Request& req, Response& res,
                                            const Identity& who) {
    std::lock_guard<std::mutex> one_at_a_time(python_mutex);
    scripts.waitLoaded();
    const std::string name = req.path_params.at("name");
    const bool create = !req.has_header("If-Match") && req.has_header("If-None-Match");
    AuditRecord record = auditRecord(who, "python.save", name);
    if (!python::isValidScriptName(name)) {
        failReplace(res,
                    {400, "InvalidArgument", "bad_name",
                     "the name must be lower-case letters, digits and underscores, start with a "
                     "letter, have at most 48 characters and not be a Python keyword"},
                    &record);
        return;
    }
    PythonScriptInfo script;
    if (req.has_header("If-Match") && !scripts.find(name, &script)) {
        failReplace(res, noSuchPythonOperator(name), &record);
        return;
    }
    ConfigText current;
    if (!checkFileRevision(req, res, scripts.pathOf(name), "Python operator '" + name + "'", create,
                           &record, &current)) {
        return;
    }
    Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("source") || !body["source"].is_string() ||
        body["source"].get_ref<const std::string&>().size() > kMaxPythonScriptBytes) {
        failReplace(
            res,
            {400, "InvalidArgument", "", "the body must be {\"source\": \"...\"}, at most 1 MiB"},
            &record);
        return;
    }

    // 检查的时候不拿 edit_mutex，照样能开始运行、改流程。
    const std::string source = std::move(body["source"].get_ref<std::string&>());
    std::shared_ptr<const python::Script> checked;
    python::ScriptProblem problem;
    Status st = scripts.check(name, source, &checked, &problem);
    if (st.code() == StatusCode::kInvalidArgument) {
        ApiError e{400, "InvalidArgument", "bad_script", problem.message};
        e.extra = {{"line", problem.line > 0 ? Json(problem.line) : Json(nullptr)},
                   {"traceback", problem.traceback}};
        failReplace(res, e, &record);
        return;
    }
    if (st.code() == StatusCode::kUnavailable) {
        failReplace(res, {409, "FailedPrecondition", "python_unavailable", st.message()}, &record);
        return;
    }

    std::string backup;
    bool interface_changed = false;
    {
        std::lock_guard<std::mutex> edit(edit_mutex);
        if (st.ok() && !create) st = backUpPython(name, current.bytes, &backup);
        if (st.ok()) st = scripts.save(checked, !create, &interface_changed);
        if (st.ok()) releaseIdleTriedFlow();  // 下次试跑要用新的脚本
    }
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    const Json backup_json = create ? Json(nullptr) : Json(backup);
    record.detail["new_revision"] = contentRevision(source);
    record.detail["backup"] = backup_json;
    writeAudit(record);
    hub.pythonChanged(name, "saved", who.user, now());
    if (!lookupPython(req, res, &script, nullptr)) return;
    Json j;
    j["operator"] = pythonJson(script, flowPaths());
    j["backup"] = backup_json;
    j["interface_changed"] = interface_changed;
    setEtag(res, script.revision);
    sendJson(res, 200, j);
}

void StationServer::Impl::deletePythonOperator(const Request& req, Response& res,
                                               const Identity& who) {
    std::lock_guard<std::mutex> one_at_a_time(python_mutex);
    scripts.waitLoaded();
    // 查完“谁在用”到删完之间流程不能换。
    std::lock_guard<std::mutex> edit(edit_mutex);
    const std::string name = req.path_params.at("name");
    PythonScriptInfo script;
    ConfigText file;
    if (!scripts.find(name, &script, &file)) {
        res.status = 204;  // 本来就不在
        return;
    }
    AuditRecord record = auditRecord(who, "python.delete", name);
    const std::vector<std::string> used_by = stationsUsingOperator(flowPaths(), "python." + name);
    if (!used_by.empty()) {
        const std::string message = "the flow of " + joinComma(used_by) + " uses this operator";
        record.result = "FailedPrecondition";
        record.detail["reason"] = "operator_in_use";
        record.detail["message"] = message;
        writeAudit(record);
        Json body = errorBody("FailedPrecondition", "operator_in_use", message);
        body["used_by"] = stringsJson(used_by);
        sendJson(res, 409, body);
        return;
    }
    std::string backup;
    Status st = backUpPython(name, file.bytes, &backup);
    if (st.ok()) st = scripts.remove(name);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    releaseIdleTriedFlow();
    record.detail["old_revision"] = script.revision;
    record.detail["backup"] = backup;
    writeAudit(record);
    hub.pythonChanged(name, "deleted", who.user, now());
    res.status = 204;
}

bool StationServer::Impl::changePythonPackages(Response& res, const Identity& who,
                                               const std::vector<python::PackageFile>& add,
                                               const std::string& remove, AuditRecord* record) {
    std::lock_guard<std::mutex> one_at_a_time(python_mutex);
    scripts.waitLoaded();
    const std::vector<python::Package> before = scripts.packages();
    python::PackageProblem problem;
    bool changed = false;
    const Status st = scripts.changePackages(add, remove, &problem, &changed);
    if (!st.ok()) {
        ApiError e = errorFor(st, problem.reason);
        if (st.code() == StatusCode::kUnavailable) {
            e = {409, "FailedPrecondition", "python_unavailable", st.message()};
        } else if (problem.reason == "missing_packages") {
            e.extra["missing"] = stringsJson(problem.names);
        } else if (problem.reason == "package_in_use") {
            e.extra["needed_by"] = stringsJson(problem.names);
        }
        failReplace(res, e, record);
        return false;
    }
    if (!changed) return true;  // 要删的本来就没装
    {
        std::lock_guard<std::mutex> edit(edit_mutex);
        scripts.registerRead();
        releaseIdleTriedFlow();  // 下次试跑要用新的包
    }
    scripts.sweepPackages();
    // 装的记新来的，删的记没了的。
    const std::vector<python::Package> after = scripts.packages();
    record->detail["packages"] =
        add.empty() ? packagesOnlyIn(before, after) : packagesOnlyIn(after, before);
    writeAudit(*record);
    hub.pythonChanged("", "packages", who.user, now());
    return true;
}

void StationServer::Impl::postPythonPackages(const Request& req, Response& res,
                                             const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    std::set<std::string> ids;
    bool valid = body.is_object() && body.contains("uploads") && body["uploads"].is_array() &&
                 !body["uploads"].empty();
    if (valid) {
        for (const Json& id : body["uploads"]) {
            valid = valid && id.is_string() && ids.insert(id.get<std::string>()).second;
        }
    }
    if (!valid) {
        sendError(res, {400, "InvalidArgument", "",
                        "the request body must be {\"uploads\": [...]} with different upload ids"});
        return;
    }
    AuditRecord record = auditRecord(who, "python.package_install", "");
    std::vector<python::PackageFile> files;
    for (const std::string& id : ids) {
        Upload upload;
        if (!uploads.find(id, &upload)) {
            failReplace(res,
                        {404, "NotFound", "upload_not_found",
                         "the upload " + id + " is not kept, upload the file again"},
                        &record);
            return;
        }
        files.push_back({upload.path, upload.name});
    }
    if (!changePythonPackages(res, who, files, "", &record)) return;
    for (const std::string& id : ids) uploads.remove(id);
    getPython(req, res, who);
}

void StationServer::Impl::deletePythonPackage(const Request& req, Response& res,
                                              const Identity& who) {
    const std::string name = req.path_params.at("package");
    AuditRecord record = auditRecord(who, "python.package_remove", name);
    if (changePythonPackages(res, who, {}, name, &record)) res.status = 204;
}

void StationServer::Impl::getPythonLog(const Request& req, Response& res, const Identity&) {
    std::size_t lines = 0;
    if (!parseTail(req, res, &lines)) return;
    PythonScriptInfo script;
    if (!lookupPython(req, res, &script, nullptr)) return;
    Json body;
    bool truncated = false;
    readLogTail(scripts.logPathOf(script.name), lines, &body["lines"], &truncated);
    body["truncated"] = truncated;
    sendJson(res, 200, body);
}

Json StationServer::Impl::accelerationJson(const Identity* who) {
    Json j = acceleration.toJson();
    std::lock_guard<std::mutex> lock(acceleration_mutex);
    const std::string state = j["state"].get<std::string>();
    const bool changed = !acceleration_state.empty() && state != acceleration_state;
    acceleration_state = state;
    if (changed || who != nullptr) {
        hub.accelerationChanged(j, who != nullptr ? who->user : "", now());
    }
    return j;
}

StationBusy StationServer::Impl::stationBusy() {
    if (run.state() != RunState::kStopped) return StationBusy::kRun;
    return acceleration_check.running() ? StationBusy::kGpuCheck : StationBusy::kNo;
}

bool StationServer::Impl::lockIdle(Response& res, AuditRecord* record,
                                   std::unique_lock<std::mutex>* trying,
                                   std::unique_lock<std::mutex>* edit) {
    *trying = std::unique_lock<std::mutex>(try_mutex, std::try_to_lock);
    bool replaying;
    {
        std::lock_guard<std::mutex> lock(replay_mutex);
        replaying = !replay.is_null() && replay["state"] == "running";
    }
    const bool idle = run.state() == RunState::kStopped;
    if (idle && (!trying->owns_lock() || replaying || acceleration_check.running())) {
        failReplace(
            res, {409, "FailedPrecondition", "busy", "another try, replay or GPU check is running"},
            record);
        return false;
    }
    if (idle) *edit = std::unique_lock<std::mutex>(edit_mutex);
    if (!idle || run.state() != RunState::kStopped) {
        failReplace(res,
                    {409, "FailedPrecondition", "running",
                     "stop the run before changing or checking GPU acceleration"},
                    record);
        return false;
    }
    // 试跑留着的流程用的还是改以前的推理后端。
    releaseTriedFlow();
    return true;
}

void StationServer::Impl::getAcceleration(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, accelerationJson());
}

void StationServer::Impl::putAcceleration(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("enabled") || !body["enabled"].is_boolean()) {
        return sendError(
            res, {400, "InvalidArgument", "", "the body must be {\"enabled\": true or false}"});
    }
    const bool enabled = body["enabled"].get<bool>();
    AuditRecord record = auditRecord(who, enabled ? "acceleration.enable" : "acceleration.disable",
                                     acceleration.gpuName());
    std::unique_lock<std::mutex> trying, edit;
    if (!lockIdle(res, &record, &trying, &edit)) return;
    bool changed = false;
    std::string reason;
    const Status st = acceleration.setEnabled(enabled, &changed, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    if (changed) writeAudit(record);
    sendJson(res, 200, accelerationJson(changed ? &who : nullptr));
}

void StationServer::Impl::postRuntime(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("upload") || !body["upload"].is_string()) {
        return sendError(res,
                         {400, "InvalidArgument", "",
                          "the body must be {\"upload\": \"<id>\", \"accept_license\": true}"});
    }
    AuditRecord record =
        auditRecord(who, "acceleration.runtime_install", options.runtime_package.version);
    if (!body.contains("accept_license") || body["accept_license"] != true) {
        return failReplace(res,
                           {400, "InvalidArgument", "license_not_accepted",
                            "the NVIDIA license agreement must be accepted (accept_license)"},
                           &record);
    }
    std::unique_lock<std::mutex> trying, edit;
    if (!lockIdle(res, &record, &trying, &edit)) return;
    std::string reason;
    const Status st = acceleration.install(body["upload"].get<std::string>(), who.user, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    record.detail["accept_license"] = true;
    writeAudit(record);
    sendJson(res, 200, accelerationJson(&who));
}

void StationServer::Impl::deleteRuntime(const Request&, Response& res, const Identity& who) {
    AuditRecord record = auditRecord(who, "acceleration.runtime_remove", "");
    std::unique_lock<std::mutex> trying, edit;
    if (!lockIdle(res, &record, &trying, &edit)) return;
    const Status st = acceleration.remove(&record.target);
    if (!st.ok()) return failReplace(res, errorFor(st), &record);
    if (!record.target.empty()) {
        writeAudit(record);
        accelerationJson(&who);
    }
    res.status = 204;
}

bool StationServer::Impl::parseCheck(const Json& body, Response& res, CheckRequest* out) {
    const auto bad = [&res](const std::string& why) {
        sendError(res, {400, "InvalidArgument", "", why});
        return false;
    };
    if (!body.is_object()) return bad("the body must be a JSON object");
    const auto integer = [&body](const char* name, int low, int high, int* value) {
        if (!body[name].is_number_integer()) return false;
        const auto v = body[name].get<std::int64_t>();
        if (v < low || v > high) return false;
        *value = static_cast<int>(v);
        return true;
    };
    if (body.contains("runs") && body.contains("minutes")) {
        return bad("runs and minutes cannot be used together");
    }
    if (body.contains("runs") && !integer("runs", 10, 1000, &out->runs)) {
        return bad("runs must be an integer 10..1000");
    }
    if (body.contains("minutes") && !integer("minutes", 1, 120, &out->minutes)) {
        return bad("minutes must be an integer 1..120");
    }
    std::set<std::int64_t> ids[2];
    const char* const kinds[2] = {"samples", "records"};
    if (body.contains("images")) {
        const Json& images = body["images"];
        if (!images.is_object()) return bad("images must be an object");
        for (int k = 0; k < 2; ++k) {
            if (!images.contains(kinds[k])) continue;
            const Json& list = images[kinds[k]];
            if (!list.is_array()) return bad(std::string(kinds[k]) + " must be an array");
            for (const auto& id : list) {
                if (!id.is_number_integer() || id.get<std::int64_t>() < 1) {
                    return bad(std::string(kinds[k]) + " must hold ids");
                }
                ids[k].insert(id.get<std::int64_t>());
            }
        }
    }
    if (ids[0].size() + ids[1].size() > kMaxCheckImages) {
        return bad("at most " + std::to_string(kMaxCheckImages) + " images");
    }
    if (body.contains("model") && !body["model"].is_null()) {
        if (!body["model"].is_string()) return bad("model must be a string");
        const std::string name = body["model"].get<std::string>();
        ModelInfo model;
        if (!models.find(name, &model)) {
            sendError(res, {404, "NotFound", "model_not_found", "no model named '" + name + "'"});
            return false;
        }
        if (!model.problem_code.empty()) return bad(model.problem_message);
        out->onnx_path = (fs::u8path(model.dir) / "model.onnx").u8string();
        out->task = model.meta["task"].get<std::string>();
        if (model.suggested_threshold) out->threshold = *model.suggested_threshold;
        out->request["model"] = name;
    }
    for (const std::int64_t id : ids[0]) {
        Sample sample;
        if (!samples.find(static_cast<std::uint64_t>(id), &sample)) {
            sendError(res, {404, "NotFound", "sample_not_found",
                            "sample " + std::to_string(id) + " is not kept"});
            return false;
        }
        out->images.push_back([image = sample.image](Image* to) {
            *to = image;
            return Status::Ok();
        });
    }
    if (!ids[1].empty() && !addCheckRecords(ids[1], res, out)) return false;
    if (!out->images.empty()) {
        for (int k = 0; k < 2; ++k) out->request["images"][kinds[k]] = ids[k];
    }
    if (out->minutes > 0) {
        out->request["minutes"] = out->minutes;
    } else {
        out->request["runs"] = out->runs;
    }
    return true;
}

bool StationServer::Impl::addCheckRecords(const std::set<std::int64_t>& ids, Response& res,
                                          CheckRequest* out) {
    std::vector<ReplayInput> rows;
    try {
        if (!run.recordsAvailable()) throw std::runtime_error("the database is not open");
        rows = RecordStore::selectReplay(fs::u8path(options.data_dir) / "records" / "records.db",
                                         RecordFilter{}, ids);
    } catch (const std::exception& e) {
        logError(std::string("[records] check: ") + e.what());
        sendError(res,
                  {503, "Unavailable", "records_unavailable", "record database is unavailable"});
        return false;
    }
    if (rows.size() != ids.size()) {
        sendError(res, {404, "NotFound", "record_not_found", "record not found"});
        return false;
    }
    for (const ReplayInput& row : rows) {
        std::error_code ec;
        if (row.path.empty() || !fs::is_regular_file(fs::u8path(row.path), ec)) {
            sendError(res, {404, "NotFound", "image_gone",
                            "record " + std::to_string(row.id) + " has no saved image"});
            return false;
        }
        out->images.push_back([this, row](Image* to) {
            std::string why;
            if (decodeRecord(row.id, row.path, row.image, to, &why, false)) return Status::Ok();
            return Status(StatusCode::kNotFound, why);
        });
    }
    return true;
}

void StationServer::Impl::finishCheck(const Json& check, const Identity& who) {
    AuditRecord record =
        auditRecord(who, "acceleration.check", check["request"].value("model", ""));
    record.detail["state"] = check["state"];
    writeAudit(record);
    // 通过以后就可以打开了（check_needed 变了）。
    if (check["state"] == "passed") accelerationJson(&who);
}

void StationServer::Impl::getCheck(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, Json{{"check", acceleration_check.latest()}});
}

void StationServer::Impl::postCheck(const Request& req, Response& res, const Identity& who) {
    if (acceleration.state() == "unavailable") {
        return sendError(res, {409, "FailedPrecondition", "acceleration_unavailable",
                               "GPU acceleration is not part of this installation"});
    }
    CheckRequest request;
    request.user = who.user;
    if (!parseCheck(Json::parse(req.body, nullptr, false), res, &request)) return;
    AuditRecord record = auditRecord(who, "acceleration.check", request.request.value("model", ""));
    std::unique_lock<std::mutex> trying, edit;
    if (!lockIdle(res, &record, &trying, &edit)) return;
    if (training.blocksRun()) {
        return failReplace(res,
                           {409, "FailedPrecondition", "job_running",
                            "a training job is running; wait for it or cancel it first"},
                           &record);
    }
    training.stopAssistant();  // 让出显卡
    request.on_finish = [this, who](const Json& check) { finishCheck(check, who); };
    sendJson(res, 202, Json{{"check", acceleration_check.start(std::move(request))}});
}

void StationServer::Impl::deleteCheck(const Request&, Response& res, const Identity&) {
    acceleration_check.cancel();
    res.status = 204;
}

void StationServer::Impl::getTraining(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, training.environmentJson());
}

void StationServer::Impl::postTrainingEnv(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    const bool check_only =
        body.is_object() && body.contains("check_only") && body["check_only"] == true;
    AuditRecord record = auditRecord(who, "training.env_install", "");
    Json job, check;
    std::string reason;
    // 只检查时要等网络，不拿锁；要装时拿着它，查完到任务开始之间不会开始运行。
    std::unique_lock<std::mutex> edit(edit_mutex, std::defer_lock);
    if (!check_only) edit.lock();
    const Status st =
        training.installEnvironment(body, who.user, stationBusy(), &job, &check, &reason);
    if (!st.ok() && check_only) return sendStatus(res, st, reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    if (check_only) return sendJson(res, 200, Json{{"check", std::move(check)}});
    record.target = std::to_string(job["id"].get<std::int64_t>());
    record.detail = job["request"];
    writeAudit(record);
    sendJson(res, 202, Json{{"job", std::move(job)}});
}

void StationServer::Impl::deleteTrainingEnv(const Request&, Response& res, const Identity& who) {
    AuditRecord record = auditRecord(who, "training.env_delete", "");
    bool removed = false;
    std::string reason;
    const Status st = training.removeEnvironment(&removed, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    if (removed) writeAudit(record);
    res.status = 204;
}

void StationServer::Impl::getDatasets(const Request&, Response& res, const Identity&) {
    Json body;
    std::string reason;
    const Status st = training.listDatasets(&body, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    sendJson(res, 200, body);
}

void StationServer::Impl::getDataset(const Request& req, Response& res, const Identity&) {
    Json body;
    std::string reason;
    const Status st = training.getDataset(req.path_params.at("dataset"), &body, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    sendJson(res, 200, body);
}

void StationServer::Impl::postDataset(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("name") || !body["name"].is_string() ||
        !body.contains("kind") || !body["kind"].is_string()) {
        sendError(res, {400, "InvalidArgument", "",
                        "the request body must be {\"name\": \"...\", \"kind\": \"...\"}"});
        return;
    }
    const std::string name = body["name"].get<std::string>();
    const std::string kind = body["kind"].get<std::string>();
    AuditRecord record = auditRecord(who, "training.dataset_create", name);
    record.detail["kind"] = kind;
    Json created;
    std::string reason;
    const Status st = training.createDataset(name, kind, &created, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    writeAudit(record);
    sendJson(res, 200, created);
}

void StationServer::Impl::getDatasetFile(const Request& req, Response& res, const Identity&) {
    const std::string path = req.get_param_value("path");
    std::string bytes, reason;
    const Status st =
        training.readDatasetImage(req.path_params.at("dataset"), path, &bytes, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    // PGM、PPM 浏览器不认，给的是 application/octet-stream，由界面自己解码。
    res.set_content(std::move(bytes), uiContentType(path));
}

void StationServer::Impl::getDatasetImages(const Request& req, Response& res, const Identity&) {
    std::shared_ptr<LabelStore> labels;
    Json body;
    std::string reason;
    Status st = training.labels(&labels, &reason);
    if (st.ok()) st = labels->images(req.path_params.at("dataset"), &body, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    sendJson(res, 200, body);
}

void StationServer::Impl::getLabels(const Request& req, Response& res, const Identity&) {
    std::shared_ptr<LabelStore> labels;
    Json body;
    std::string reason;
    Status st = training.labels(&labels, &reason);
    if (st.ok()) {
        st = labels->labels(req.path_params.at("dataset"), req.get_param_value("path"), &body,
                            &reason);
    }
    if (!st.ok()) return sendStatus(res, st, reason);
    setEtag(res, body["revision"]);
    sendJson(res, 200, body);
}

// 标一张存一次，不写审计日志。
void StationServer::Impl::putLabels(const Request& req, Response& res, const Identity&) {
    if (!req.has_header("If-Match")) return sendError(res, kNoIfMatch);
    std::shared_ptr<LabelStore> labels;
    Json body;
    int bad_object = -1;
    std::string reason;
    Status st = training.labels(&labels, &reason);
    if (st.ok()) {
        st = labels->putLabels(req.path_params.at("dataset"), req.get_param_value("path"),
                               ifMatchRevision(req), Json::parse(req.body, nullptr, false), &body,
                               &bad_object, &reason);
    }
    if (!st.ok()) {
        const ApiError e = labelsError(st, reason);
        if (bad_object < 0) return sendError(res, e);
        Json error = errorBody(e.code, e.reason, e.message);
        error["object"] = bad_object;
        return sendJson(res, e.http_status, error);
    }
    setEtag(res, body["revision"]);
    sendJson(res, 200, body);
}

void StationServer::Impl::deleteLabels(const Request& req, Response& res, const Identity&) {
    std::shared_ptr<LabelStore> labels;
    std::string reason;
    Status st = training.labels(&labels, &reason);
    if (st.ok()) {
        st = labels->clearLabels(req.path_params.at("dataset"), req.get_param_value("path"),
                                 &reason);
    }
    if (!st.ok()) return sendStatus(res, st, reason);
    res.status = 204;
}

void StationServer::Impl::putClasses(const Request& req, Response& res, const Identity& who) {
    const std::string dataset = req.path_params.at("dataset");
    AuditRecord record = auditRecord(who, "training.classes_replace", dataset);
    if (!req.has_header("If-Match")) return failReplace(res, kNoIfMatch, &record);
    std::shared_ptr<LabelStore> labels;
    Json body;
    std::string reason;
    Status st = training.labels(&labels, &reason);
    if (st.ok()) {
        st =
            labels->putClasses(dataset, ifMatchRevision(req), Json::parse(req.body, nullptr, false),
                               &body, &record.detail, &reason);
    }
    if (!st.ok()) return failReplace(res, labelsError(st, reason), &record);
    writeAudit(record);
    sendJson(res, 200, body);
}

void StationServer::Impl::putDatasetFile(const Request& req, Response& res, const Identity&) {
    std::string reason;
    const Status st = training.putDatasetFile(req.path_params.at("dataset"),
                                              req.get_param_value("path"), req.body, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    res.status = 204;
}

void StationServer::Impl::deleteDataset(const Request& req, Response& res, const Identity& who) {
    const std::string name = req.path_params.at("dataset");
    AuditRecord record = auditRecord(who, "training.dataset_delete", name);
    bool removed = false;
    std::string reason;
    const Status st = training.deleteDataset(name, &removed, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    if (removed) writeAudit(record);
    res.status = 204;
}

void StationServer::Impl::getWeights(const Request&, Response& res, const Identity&) {
    Json body;
    std::string reason;
    const Status st = training.listWeights(&body, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    sendJson(res, 200, body);
}

void StationServer::Impl::deleteWeights(const Request& req, Response& res, const Identity&) {
    std::string reason;
    const Status st = training.deleteWeights(req.path_params.at("weights"), &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    res.status = 204;
}

void StationServer::Impl::getJobs(const Request& req, Response& res, const Identity&) {
    std::uint64_t before = 0, limit = 20;
    if ((req.has_param("before") && !parseSeq(req.get_param_value("before"), &before)) ||
        (req.has_param("limit") && !parseSeq(req.get_param_value("limit"), &limit)) || limit < 1 ||
        limit > 100) {
        sendError(res, {400, "InvalidArgument", "", "before must be a job id, limit 1 to 100"});
        return;
    }
    bool more = false;
    const std::vector<Json> jobs =
        training.jobs().list(static_cast<std::int64_t>(before), limit, &more);
    Json body;
    body["jobs"] = jobs;
    body["more"] = more;
    sendJson(res, 200, body);
}

void StationServer::Impl::postJob(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    AuditRecord record = auditRecord(who, "training.job_start", "");
    if (body.is_object() && body.contains("kind") && body["kind"].is_string()) {
        record.detail["kind"] = truncateUtf8(body["kind"].get<std::string>(), kMaxAuditNameBytes);
    }
    Json job;
    std::string reason;
    // 拿着它，查完到任务开始之间不会开始运行。
    std::lock_guard<std::mutex> edit(edit_mutex);
    const Status st = training.startJob(body, who.user, stationBusy(), &job, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    record.target = std::to_string(job["id"].get<std::int64_t>());
    record.detail = job["request"];
    writeAudit(record);
    sendJson(res, 202, Json{{"job", std::move(job)}});
}

void StationServer::Impl::getAssistant(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, training.assistantJson());
}

void StationServer::Impl::postAssistant(const Request& req, Response& res, const Identity& who) {
    const Json body = Json::parse(req.body, nullptr, false);
    std::string reason;
    // 拿着它，查完到开起来之间不会开始运行。
    std::lock_guard<std::mutex> edit(edit_mutex);
    const Status st = training.startAssistant(body, who.user, stationBusy(), &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    sendJson(res, 202, training.assistantJson());
}

void StationServer::Impl::deleteAssistant(const Request&, Response& res, const Identity&) {
    training.stopAssistant();
    res.status = 204;
}

void StationServer::Impl::askAssistant(const Request& req, Response& res, const Identity&) {
    const std::string method = req.path.substr(req.path.rfind('/') + 1);
    Json result;
    std::string reason;
    const Status st =
        training.askAssistant(method, Json::parse(req.body, nullptr, false), &result, &reason);
    if (!st.ok()) return sendStatus(res, st, reason);
    if (method == "prepare") {
        res.status = 204;
        return;
    }
    sendJson(res, 200, result);
}

void StationServer::Impl::getJob(const Request& req, Response& res, const Identity&) {
    Json job, history;
    if (!training.jobs().find(jobIdOf(req), &job, &history)) return sendNoSuchJob(req, res);
    if (job["kind"] == "train") job["history"] = std::move(history);
    sendJson(res, 200, Json{{"job", std::move(job)}});
}

void StationServer::Impl::getJobLog(const Request& req, Response& res, const Identity&) {
    std::size_t lines = 0;
    if (!parseTail(req, res, &lines)) return;
    Json body;
    bool truncated = false;
    if (!training.jobs().log(jobIdOf(req), lines, &body["lines"], &truncated)) {
        return sendNoSuchJob(req, res);
    }
    body["truncated"] = truncated;
    sendJson(res, 200, body);
}

void StationServer::Impl::postJobStop(const Request& req, Response& res, const Identity& who) {
    AuditRecord record = auditRecord(who, "training.job_stop", req.path_params.at("job"));
    Json job;
    std::string reason;
    const Status st = training.jobs().stop(jobIdOf(req), &job, &reason);
    if (!st.ok()) return failReplace(res, errorFor(st, reason), &record);
    writeAudit(record);
    sendJson(res, 202, Json{{"job", std::move(job)}});
}

void StationServer::Impl::deleteJob(const Request& req, Response& res, const Identity& who) {
    Json job;
    if (training.jobs().find(jobIdOf(req), &job, nullptr) && job["kind"] == "install" &&
        who.user_role != Role::kAdmin) {
        sendError(res, {403, "PermissionDenied", "", "only an administrator can cancel this job"});
        return;
    }
    AuditRecord record = auditRecord(who, "training.job_cancel", req.path_params.at("job"));
    bool cancelled = false;
    if (!training.jobs().cancel(jobIdOf(req), &cancelled).ok()) return sendNoSuchJob(req, res);
    if (cancelled) writeAudit(record);
    res.status = 204;
}

void StationServer::Impl::sweepLocks() {
    std::unique_lock<std::mutex> lock(sweeper_mutex);
    while (!sweeper_stop) {
        sweeper_wake.wait_for(lock, options.lock_sweep_interval);
        if (sweeper_stop) break;
        lock.unlock();
        locks.sweep([this](const std::string& token) {
            TokenIdentity identity;
            return auth.check(token, &identity) == TokenCheck::kValid;
        });
        uploads.sweep();
        tuner.sweep();
        training.flush();
        lock.lock();
    }
}

void StationServer::Impl::getEvents(const Request&, Response& res, const Identity&) {
    sendError(res, {400, "InvalidArgument", "",
                    std::string(kEventsPath) + " is a WebSocket; connect with a WebSocket client"});
}

void StationServer::Impl::serveUiFile(const Request& req, Response& res) {
    // 文件不在、而且最后一段没有扩展名时给 index.html，让单页应用自己处理路由；有扩展名的、
    // 可能指到界面目录以外的路径返回 404。
    UiPath ui_path;
    if (parseUiPath(req.path, &ui_path)) {
        const fs::path root = fs::u8path(options.ui_dir);
        fs::path file = root;
        for (const auto& segment : ui_path.segments) file /= fs::u8path(segment);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec) && !ui_path.has_extension) file = root / "index.html";
        if (fs::is_regular_file(file, ec)) {
            // 不让浏览器按内容猜类型：不认识的扩展名给的是 application/octet-stream。
            res.set_header("X-Content-Type-Options", "nosniff");
            res.set_file_content(file.u8string(), uiContentType(file.filename().u8string()));
            return;
        }
    }
    sendError(res, {404, "NotFound", "", "no such file: " + req.path});
}

bool StationServer::Impl::checkEventsHandshake(const Request& req, Response& res) {
    // 3.10：带了 Origin 头（浏览器总会带）时要同源，挡别的网站的页面借浏览器连本机的服务。
    if (req.has_header("Origin") &&
        !isAllowedOrigin(req.get_header_value("Origin"), req.get_header_value("Host"),
                         isSecure(req), options.allowed_origins)) {
        sendError(res, {403, "PermissionDenied", "origin_not_allowed",
                        "the page's origin differs from the service (allow it at startup with "
                        "--allow-origin)"});
        return false;
    }
    if (hub.full()) {
        sendError(res, {503, "Unavailable", "too_many_connections",
                        "too many WebSocket connections, close one and try again"});
        return false;
    }
    return true;
}

void StationServer::Impl::serveEvents(const Request& req, httplib::ws::WebSocket& ws) {
    HttplibEventSocket socket(ws);
    EventClient client;
    client.address = req.remote_addr;
    client.local = isLocal(client.address);
    hub.serve(socket, client);
}

void StationServer::Impl::getIntegration(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, integration.toJson());
}

void StationServer::Impl::getIntegrationConfig(const Request&, Response& res, const Identity&) {
    if (options.data_dir.empty()) {
        sendError(res, kNoDataDir);
        return;
    }
    ConfigText file;
    Status st = readConfigText(integrationConfigPath(options.data_dir), &file);
    Json j;
    j["path"] = displayPath(integrationConfigPath(options.data_dir));
    j["revision"] = nullptr;
    j["content"] = nullptr;
    j["problem"] = nullptr;
    if (st.ok()) {
        j["revision"] = file.revision;
        res.set_header("ETag", "\"" + file.revision + "\"");
        IntegrationConfig parsed;
        st = parseIntegrationConfig(file.bytes, &parsed);
        if (st.ok()) {
            Json content = Json::parse(file.bytes);
            hideHeaderValues(&content);
            j["content"] = std::move(content);
        }
    }
    // 没有文件不算错。文件写错了不给原文：不知道口令写在哪。
    if (!st.ok() && st.code() != StatusCode::kNotFound)
        j["problem"] = {{"code", statusCodeName(st.code())}, {"message", st.message()}};
    sendJson(res, 200, j);
}

void StationServer::Impl::putIntegrationConfig(const Request& req, Response& res,
                                               const Identity& who) {
    std::lock_guard<std::mutex> edit(integration_mutex);
    if (options.data_dir.empty()) {
        sendError(res, kNoDataDir);
        return;
    }
    const std::string path = displayPath(integrationConfigPath(options.data_dir));
    AuditRecord record = auditRecord(who, "integration.replace", path);
    const bool create = !req.has_header("If-Match") && req.has_header("If-None-Match");
    ConfigText current;
    Json content;
    if (!checkRevision(req, res, path, "the integration settings", create, &record, &current,
                       &content))
        return;
    // 没改的口令沿用磁盘上的，再按要写的原文检查。
    Status st = fillHeaderValues(Json::parse(current.bytes, nullptr, false), &content);
    if (!st.ok()) {
        failReplace(res, errorFor(st, "header_value_missing"), &record);
        return;
    }
    const std::string text = configFileText(content);
    IntegrationConfig parsed;
    st = parseIntegrationConfig(text, &parsed);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    std::string backup;
    if (!create) {
        st = writeBackup(options.data_dir, "integration", current.bytes, now(), &backup,
                         FileAccess::kPrivate);
    }
    if (st.ok()) st = replaceFileDurably(path, text, FileAccess::kPrivate);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    const std::string revision = contentRevision(text);
    const Json backup_json = create ? Json(nullptr) : Json(backup);
    record.detail["new_revision"] = revision;
    record.detail["backup"] = backup_json;
    writeAudit(record);
    integration.apply(parsed);
    hub.configChanged("integration", {}, revision, who.user, now());
    res.set_header("ETag", "\"" + revision + "\"");
    Json j;
    j["revision"] = revision;
    j["backup"] = backup_json;
    sendJson(res, 200, j);
}

void StationServer::Impl::postIntegrationMesTest(const Request& req, Response& res,
                                                 const Identity& who) {
    if (options.data_dir.empty()) {
        sendError(res, kNoDataDir);
        return;
    }
    Json body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("content") || !body["content"].is_object() ||
        !body["content"].contains("mes")) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must be {\"content\": {...}} with the 'mes' settings"});
        return;
    }
    Json content = std::move(body["content"]);
    ConfigText saved;
    (void)readConfigText(integrationConfigPath(options.data_dir), &saved);  // 没有就是还没存过
    Status st = fillHeaderValues(Json::parse(saved.bytes, nullptr, false), &content);
    if (!st.ok()) {
        sendStatus(res, st, "header_value_missing");
        return;
    }
    if (content["mes"].is_object()) content["mes"].erase("enabled");  // 关着也能先试
    IntegrationConfig config;
    st = parseIntegrationConfig(configFileText(content), &config);
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    Json result;
    if (!integration.testMes(*config.mes, config.device, &result)) {
        sendError(res, {409, "FailedPrecondition", "test_running",
                        "another test message is waiting for its reply"});
        return;
    }
    AuditRecord record = auditRecord(who, "integration.test", config.mes->display_url);
    record.detail["outcome"] = result["outcome"];
    writeAudit(record);
    sendJson(res, 200, result);
}

void StationServer::Impl::postMesCertificate(const Request& req, Response& res, const Identity&) {
    if (!tlsSupported()) {
        sendError(res, kNoEncryption);
        return;
    }
    const Json body = Json::parse(req.body, nullptr, false);
    MesConfig mes;
    Status st(StatusCode::kInvalidArgument, "the body must be {\"url\": \"https://...\"}");
    if (body.is_object() && body.contains("url") && body["url"].is_string())
        st = parseMesUrl(body["url"].get<std::string>(), &mes);
    if (st.ok() && !mes.tls)
        st = Status(StatusCode::kInvalidArgument, "'url' must start with https://");
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    ServerCertificate found;
    st = readServerCertificate(mes.host, mes.port, std::chrono::seconds(5), &found);
    if (!st.ok()) {
        sendStatus(res, st, "mes_unreachable");
        return;
    }
    Json j;
    j["certificate"] = certificateJson(found.info);
    j["trusted_by_system"] = found.problem.empty();
    j["problem"] = found.problem.empty() ? Json(nullptr) : Json(found.problem);
    sendJson(res, 200, j);
}

void StationServer::Impl::getOpcUaCertificate(const Request&, Response& res, const Identity&) {
    const auto certificate = integration.opcuaSecurity().certificateJson();
    if (certificate) {
        sendJson(res, 200, *certificate);
    } else {
        sendError(res, kNoOpcUaCertificate);
    }
}

void StationServer::Impl::postOpcUaCertificate(const Request&, Response& res, const Identity& who) {
    std::lock_guard<std::mutex> edit(integration_mutex);
    OpcUaSecurity& security = integration.opcuaSecurity();
    const Status st = security.renew();
    if (st.code() == StatusCode::kNotFound) {
        sendError(res, kNoOpcUaCertificate);
        return;
    }
    AuditRecord record = auditRecord(who, "integration.opcua_certificate", "");
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    integration.restartOpcUa();
    const Json certificate = *security.certificateJson();
    record.target = certificate["sha256"].get<std::string>();
    writeAudit(record);
    sendJson(res, 200, certificate);
}

void StationServer::Impl::getOpcUaClients(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, integration.opcuaSecurity().clientsJson());
}

void StationServer::Impl::postOpcUaClient(const Request& req, Response& res, const Identity& who) {
    if (!tlsSupported()) {
        sendError(res, kNoEncryption);
        return;
    }
    if (options.data_dir.empty()) {
        sendError(res, kNoDataDir);
        return;
    }
    const Json body = Json::parse(req.body, nullptr, false);
    const auto given = [&body](const char* key) {
        return body.is_object() && body.contains(key) && body[key].is_string();
    };
    if (given("sha256") == given("certificate")) {
        sendError(res, {400, "InvalidArgument", "",
                        "the body must have either 'sha256' or 'certificate' as text"});
        return;
    }
    OpcUaSecurity& security = integration.opcuaSecurity();
    Json client;
    const Status st =
        given("sha256")
            ? security.trustRejected(body["sha256"].get<std::string>(), &client)
            : security.trustCertificate(body["certificate"].get<std::string>(), &client);
    if (!st.ok()) {
        sendStatus(res, st,
                   st.code() == StatusCode::kNotFound          ? "client_not_found"
                   : st.code() == StatusCode::kInvalidArgument ? "bad_certificate"
                                                               : "");
        return;
    }
    AuditRecord record = auditRecord(who, "integration.opcua_trust",
                                     client["certificate"]["sha256"].get<std::string>());
    record.detail["subject"] = client["certificate"]["subject"];
    record.detail["application_uri"] = client["application_uri"];
    writeAudit(record);
    sendJson(res, 200, client);
}

void StationServer::Impl::deleteOpcUaClient(const Request& req, Response& res,
                                            const Identity& who) {
    std::lock_guard<std::mutex> edit(integration_mutex);
    const std::string& sha256 = req.path_params.at("sha256");
    const Status st = integration.opcuaSecurity().forget(sha256);
    if (!st.ok()) {
        sendStatus(res, st, st.code() == StatusCode::kNotFound ? "client_not_found" : "");
        return;
    }
    integration.restartOpcUa();
    writeAudit(auditRecord(who, "integration.opcua_untrust", sha256));
    res.status = 204;
}

void StationServer::Impl::getHttps(const Request&, Response& res, const Identity&) {
    sendJson(res, 200, secure_web.toJson());
}

bool StationServer::Impl::parseHttpsBody(const Request& req, Response& res, Json* body) {
    if (!tlsSupported()) {
        sendError(res, kNoEncryption);
        return false;
    }
    if (options.data_dir.empty()) {
        sendError(res, kNoDataDir);
        return false;
    }
    *body = Json::parse(req.body, nullptr, false);
    if (body->is_object()) return true;
    sendError(res, {400, "InvalidArgument", "", "the body must be a JSON object"});
    return false;
}

void StationServer::Impl::finishHttps(Response& res, const Identity& who, AuditRecord* record) {
    writeAudit(*record);
    hub.configChanged("https", {}, "", who.user, now());
    sendJson(res, 200, secure_web.toJson());
}

void StationServer::Impl::putHttps(const Request& req, Response& res, const Identity& who) {
    std::lock_guard<std::mutex> edit(https_mutex);
    Json body;
    if (!parseHttpsBody(req, res, &body)) return;
    HttpsConfig next;
    Status st = parseHttpsConfig(body, &next);
    if (!st.ok()) {
        sendStatus(res, st);
        return;
    }
    AuditRecord record = auditRecord(who, "https.replace", secure_web.configPath());
    record.detail["enabled"] = next.enabled;
    record.detail["port"] = next.port;
    record.detail["http"] = body["http"];
    st = secure_web.apply(next);
    if (!st.ok()) {
        failReplace(res, errorFor(st), &record);
        return;
    }
    finishHttps(res, who, &record);
}

void StationServer::Impl::postHttpsCertificate(const Request& req, Response& res,
                                               const Identity& who) {
    std::lock_guard<std::mutex> edit(https_mutex);
    Json body;
    if (!parseHttpsBody(req, res, &body)) return;
    const ApiError bad_body = {400, "InvalidArgument", "",
                               "the body must have either 'generate' or 'import'"};
    const bool generate = body.contains("generate");
    if (generate == body.contains("import")) {
        sendError(res, bad_body);
        return;
    }
    const Json options_json = body[generate ? "generate" : "import"];
    if (!options_json.is_object()) {
        sendError(res, bad_body);
        return;
    }
    // 取一个字符串，没写时为空；写了别的类型时 *ok 为 false。
    bool ok = true;
    const auto text = [&options_json, &ok](const char* key) {
        const auto it = options_json.find(key);
        if (it == options_json.end() || it->is_null()) return std::string();
        ok = ok && it->is_string();
        return it->is_string() ? it->get<std::string>() : std::string();
    };
    AuditRecord record = auditRecord(who, "https.certificate", "");
    record.detail["source"] = generate ? "generated" : "imported";
    std::string reason;
    Status st;
    if (generate) {
        std::vector<std::string> names;
        const auto it = options_json.find("names");
        if (it == options_json.end()) {
            const Json suggested = secure_web.toJson()["suggested_names"];
            for (const auto& name : suggested) names.push_back(name.get<std::string>());
            if (names.empty()) names.push_back("localhost");
        } else if (it->is_array()) {
            for (const auto& name : *it) {
                ok = ok && name.is_string();
                if (name.is_string()) names.push_back(name.get<std::string>());
            }
        } else {
            ok = false;
        }
        if (!ok) {
            sendError(res,
                      {400, "InvalidArgument", "bad_names", "'names' must be a list of texts"});
            return;
        }
        st = secure_web.generate(std::move(names), &reason);
    } else {
        const std::string password = text("password");
        CertificateAndKey pem;
        if (options_json.contains("pkcs12")) {
            // 浏览器给的 Base64 带着补齐用的 '='。
            std::string encoded = text("pkcs12");
            while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
            std::vector<std::uint8_t> bytes;
            if (!ok || !decodeBase64(encoded, Base64Alphabet::kStandard, &bytes)) {
                sendError(res, {400, "InvalidArgument", "bad_certificate",
                                "'pkcs12' must be the file in Base64"});
                return;
            }
            st = importPkcs12(std::string(bytes.begin(), bytes.end()), password, now(), &pem,
                              &reason);
        } else {
            const std::string certificate = text("certificate");
            const std::string private_key = text("private_key");
            if (!ok) {
                sendError(res, bad_body);
                return;
            }
            st = importPemCertificate(certificate, private_key, password, now(), &pem, &reason);
        }
        if (st.ok()) st = secure_web.setCertificate(pem, "imported");
    }
    if (!st.ok()) {
        failReplace(res, errorFor(st, reason), &record);
        return;
    }
    if (const auto certificate = secure_web.certificate()) {
        record.target = certificate->sha256;
        record.detail["names"] = stringsJson(certificate->names);
    }
    finishHttps(res, who, &record);
}

// OPC UA 的登录：用同一份账号，不用令牌。库不给客户端的地址，失败次数都算在 "opcua" 上。
bool StationServer::Impl::loginOpcUa(const std::string& user, const std::string& password,
                                     UserAccount* account) {
    LoginResult result;
    const LoginOutcome outcome = auth.checkPassword("opcua", user, password, account, &result);
    // 核对过密码的才写审计日志，同 postLogin。
    if (outcome != LoginOutcome::kOk && outcome != LoginOutcome::kBadCredentials) return false;
    AuditRecord record;
    record.action = "auth.login";
    record.target = truncateUtf8(user, kMaxAuditNameBytes);
    record.client = "opcua";
    if (outcome == LoginOutcome::kOk) {
        record.user = account->name;
        record.role = account->role;
    } else {
        record.result = "Unauthenticated";
        record.detail["reason"] = "bad_credentials";
        if (result.locked_for_sec > 0) record.detail["locked_for_sec"] = result.locked_for_sec;
    }
    writeAudit(record);
    return outcome == LoginOutcome::kOk;
}

StationServer::StationServer(Registry& registry, StationServerOptions options)
    : impl_(std::make_unique<Impl>(registry, std::move(options))) {
    impl_->setup();
}

StationServer::~StationServer() { stop(); }

Status StationServer::start(const std::string& address, int port) {
    if (impl_->started) return Status(StatusCode::kFailedPrecondition, "server already started");
    if (port < 0 || port > 65535) {
        return Status(StatusCode::kInvalidArgument, "port must be 0..65535");
    }
    const std::string& ui_dir = impl_->options.ui_dir;
    std::error_code ec;
    if (!ui_dir.empty() && !fs::is_directory(fs::u8path(ui_dir), ec)) {
        return Status(StatusCode::kNotFound, "user interface directory not found: " + ui_dir);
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
    impl_->uploads.clear();
    impl_->models.cleanUp();
    impl_->training.cleanUp();
    impl_->acceleration.start();
    impl_->acceleration_check.open();
    impl_->started = true;
    impl_->integration.start();
    impl_->hub.start();
    Impl* impl = impl_.get();
    impl_->lock_sweeper = std::thread([impl] { impl->sweepLocks(); });
    // 读脚本可能要很久，不挡着服务启动。拿到了 edit_mutex 才往下走：开始运行、试跑和改流程都会等它。
    std::promise<void> python_locked;
    impl_->python_loader = std::thread([impl, &python_locked] {
        std::lock_guard<std::mutex> edit(impl->edit_mutex);
        python_locked.set_value();
        impl->scripts.load();
    });
    python_locked.get_future().wait();
    // 在 http:// 开始接请求以前：设了别的电脑只能用加密连接的，第一个请求就要查。
    impl_->secure_web.start(address, bound);
    impl_->thread = std::thread([impl] { impl->http.listen_after_bind(); });
    impl_->http.wait_until_ready();
    return Status::Ok();
}

int StationServer::port() const { return impl_->port; }

Status StationServer::startRun() {
    if (!impl_->started || impl_->stopped) {
        return Status(StatusCode::kFailedPrecondition, "the service is not running");
    }
    impl_->acceleration.waitForGpu(impl_->options.gpu_boot_wait);
    std::string conflict;
    return impl_->startRun(Identity{}, true, &conflict);
}

void StationServer::stop() {
    impl_->integration.stopTests();
    impl_->tuner.shutdown();  // 正在拍的请求马上返回，不用等曝光完
    impl_->scripts.cancel();
    if (impl_->python_loader.joinable()) impl_->python_loader.join();
    // HTTP 库停下时，WebSocket 连接都用 1001 断开；等处理请求的线程都退出了才返回。
    impl_->http.stop();
    impl_->secure_web.stop();
    if (impl_->thread.joinable()) impl_->thread.join();
    {
        std::lock_guard<std::mutex> edit(impl_->edit_mutex);
        impl_->stopReplay();
        impl_->releaseTriedFlow();
    }
    if (impl_->started && !impl_->stopped) {
        impl_->stopped = true;
        // 3.6：服务退出时先停止运行，等工位停下、存图队列写完。
        impl_->stopRun(Identity{}, true);
        impl_->integration.stop();
        impl_->training.shutdown();
        impl_->acceleration_check.cancel();
        AuditRecord record;
        record.action = "service.stop";
        record.target = impl_->options.station_file;
        impl_->writeAudit(record);
    }
    {
        std::lock_guard<std::mutex> lock(impl_->sweeper_mutex);
        impl_->sweeper_stop = true;
    }
    impl_->sweeper_wake.notify_all();
    if (impl_->lock_sweeper.joinable()) impl_->lock_sweeper.join();
    impl_->hub.stop();
}

}  // namespace station
}  // namespace oi
