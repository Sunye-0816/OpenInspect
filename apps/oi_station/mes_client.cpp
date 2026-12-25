// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "mes_client.h"

#include <httplib.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <system_error>
#include <utility>

#include "output_json.h"
#include "tls_client.h"
#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

constexpr std::size_t kMaxReplyBytes = 1024 * 1024;
constexpr std::size_t kExcerptBytes = 200;
constexpr std::size_t kMinSecretBytes = 6;  // 更短的（比如产线编号）不当口令遮

bool sameHeader(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               const auto lower = [](char c) {
                   return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
               };
               return lower(x) == lower(y);
           });
}

// 请求头的值（"Bearer xxx" 还有后面那一段）和查询参数的值。
std::vector<std::string> secretsOf(const MesConfig& config) {
    std::vector<std::string> out;
    const auto add = [&](const std::string& s) {
        if (s.size() >= kMinSecretBytes) out.push_back(s);
    };
    for (const auto& header : config.headers) {
        add(header.second);
        const std::size_t space = header.second.rfind(' ');
        if (space != std::string::npos) add(header.second.substr(space + 1));
    }
    std::size_t at = config.target.find('?');
    while (at != std::string::npos) {
        const std::size_t end = config.target.find('&', at + 1);
        const std::string item = config.target.substr(at + 1, end - at - 1);
        add(item.substr(item.find('=') + 1));
        at = end;
    }
    return out;
}

// 按 JSON Pointer 找值，没有就返回空指针。不用库自带的 contains(pointer)、at(pointer)：
// Clang 编译它们会报库内部的弃用警告，警告即错误就编不过。
const Json* findByPointer(const Json& root, Json::json_pointer pointer) {
    std::vector<std::string> keys;
    for (; !pointer.empty(); pointer.pop_back()) keys.push_back(pointer.back());
    const Json* at = &root;
    for (auto key = keys.rbegin(); key != keys.rend(); ++key) {
        if (at->is_object()) {
            const auto it = at->find(*key);
            if (it == at->end()) return nullptr;
            at = &*it;
        } else if (at->is_array()) {
            std::size_t index = 0;
            const char* end = key->data() + key->size();
            const auto [stop, error] = std::from_chars(key->data(), end, index);
            const bool canonical = key->size() == 1 || key->compare(0, 1, "0") != 0;
            if (error != std::errc() || stop != end || !canonical || index >= at->size())
                return nullptr;
            at = &(*at)[index];
        } else {
            return nullptr;
        }
    }
    return at;
}

}  // namespace

MesClient::MesClient(MesConfig config) : config_(std::move(config)) {
    certificate_problem_ = std::make_shared<std::string>();
    client_ = config_.tls ? makeTlsClient(config_.host, config_.port, config_.certificate,
                                          certificate_problem_)
                          : std::make_unique<httplib::ClientImpl>(config_.host, config_.port);
    client_->set_keep_alive(true);
    client_->set_tcp_nodelay(true);  // 头和正文分两次写，不关 Nagle 每条要多等几十毫秒
    client_->set_path_encode(false);  // 配置里已经是编码好的
    client_->set_connection_timeout(config_.timeout);
    client_->set_read_timeout(config_.timeout);
    client_->set_write_timeout(config_.timeout);
    client_->set_max_timeout(config_.timeout);  // 一条消息从头到尾最多这么久
    client_->set_payload_max_length(kMaxReplyBytes);
    httplib::Headers headers;
    for (const auto& header : config_.headers) {
        if (sameHeader(header.first, "content-type"))
            content_type_ = header.second;
        else
            headers.emplace(header.first, header.second);
    }
    client_->set_default_headers(headers);
    secrets_ = secretsOf(config_);
}

MesClient::~MesClient() = default;

void MesClient::stop() { client_->stop(); }

MesClient::Reply MesClient::post(const Json& message, std::string* problem) {
    const auto res = client_->Post(config_.target, dumpJson(message), content_type_);
    if (!res) {
        *problem = res.error() == httplib::Error::SSLServerVerification
                       ? "the certificate of the MES is not trusted: " + *certificate_problem_
                       : "no reply: " + httplib::to_string(res.error());
        return Reply::kFailed;
    }
    return judge(res->status, res->body, problem);
}

MesClient::Reply MesClient::judge(int status, const std::string& body, std::string* problem) const {
    std::string what = "HTTP " + std::to_string(status);
    Reply reply = Reply::kFailed;
    if (status >= 200 && status < 300) {
        const auto& success = config_.success;
        if (!success) return Reply::kAccepted;
        const Json parsed = Json::parse(body, nullptr, false);
        const Json* value = parsed.is_discarded()
                                ? nullptr
                                : findByPointer(parsed, Json::json_pointer(success->pointer));
        // 正文不是说好的格式：多半是地址填错了，或者中间有代理。不能当成拒收跳过去，不然全丢了。
        if (value == nullptr) {
            what += " without " + success->pointer;
        } else if (*value == success->equals) {
            return Reply::kAccepted;
        } else {
            reply = Reply::kRejected;
            what += ", " + success->pointer + " is not " + dumpJson(success->equals);
        }
    } else if (status == 400 || status == 409 || status == 413 || status == 422) {
        reply = Reply::kRejected;
    }
    const std::string text = excerpt(body);
    *problem = text.empty() ? what : what + ": " + text;
    return reply;
}

std::string MesClient::excerpt(const std::string& body) const {
    std::string text = body.substr(0, 4096);
    for (const auto& secret : secrets_) {
        for (std::size_t at = 0; (at = text.find(secret, at)) != std::string::npos; at += 3)
            text.replace(at, secret.size(), "***");
    }
    for (char& c : text) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = ' ';
    }
    const bool cut = text.size() > kExcerptBytes;
    if (cut) text.resize(kExcerptBytes);
    // 从一个字中间断开的去掉；本来就不是 UTF-8（比如 GBK）的不给出来。
    for (int i = 0; i < 3 && cut && !text.empty() && !isValidUtf8(text); ++i) text.pop_back();
    if (!isValidUtf8(text)) return "(reply is not UTF-8)";
    return cut ? text + "..." : text;
}

Json mesTestMessage(const std::string& device, const std::string& time) {
    const Json fields = {{"time", time}, {"station", "test"}, {"part_id", "TEST"},
                         {"seq", 0},     {"outcome", "none"}, {"error", nullptr}};
    return pieceMessage(device, 0, fields, Json::array(), Json::array());
}

}  // namespace station
}  // namespace oi
