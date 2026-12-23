// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "mes_sender.h"

#include <httplib.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <system_error>
#include <utility>

#include "recorder.h"
#include "station_log.h"
#include "time_text.h"
#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr const char* kCursorName = "mes";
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

Json mesMessage(const std::string& device, const Json& record) {
    Json j;
    j["device"] = device;
    j["record"] = record.at("id");
    for (const char* key : {"time", "station", "part_id", "seq", "outcome", "error"})
        j[key] = record.at(key);
    // 几个输出里的测量项接在一起，顺序同流程的 outputs。
    j["measurements"] = Json::array();
    for (const auto& item : record.at("outputs").items()) {
        if (item.value().at("type") != "std::vector<Measurement>") continue;
        for (const auto& m : item.value().at("value")) j["measurements"].push_back(m);
    }
    return j;
}

MesSender::MesSender(MesSenderOptions options) : options_(std::move(options)), created_(now()) {
    const MesConfig& config = options_.config;
    client_ = std::make_unique<httplib::Client>(config.host, config.port);
    client_->set_keep_alive(true);
    client_->set_tcp_nodelay(true);  // 头和正文分两次写，不关 Nagle 每条要多等几十毫秒
    client_->set_path_encode(false);  // 配置里已经是编码好的
    client_->set_connection_timeout(config.timeout);
    client_->set_read_timeout(config.timeout);
    client_->set_write_timeout(config.timeout);
    client_->set_max_timeout(config.timeout);  // 一条消息从头到尾最多这么久
    client_->set_payload_max_length(kMaxReplyBytes);
    httplib::Headers headers;
    for (const auto& header : config.headers) {
        if (sameHeader(header.first, "content-type"))
            content_type_ = header.second;
        else
            headers.emplace(header.first, header.second);
    }
    client_->set_default_headers(headers);
    secrets_ = secretsOf(config);
}

MesSender::~MesSender() { stop(); }

void MesSender::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (thread_.joinable() || stopping_) return;
    finished_ = false;
    thread_ = std::thread([this] { loop(); });
}

void MesSender::stop() {
    if (!thread_.joinable()) return;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        stopping_ = true;
        changed_.notify_all();
        // 请求刚要开始时中断不了，所以隔一会儿再试。
        while (!changed_.wait_for(lock, std::chrono::milliseconds(20), [&] { return finished_; })) {
            lock.unlock();
            client_->stop();
            lock.lock();
        }
    }
    thread_.join();
}

void MesSender::wake() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        woken_ = true;
    }
    changed_.notify_all();
}

std::chrono::system_clock::time_point MesSender::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

bool MesSender::stopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
}

void MesSender::loop() {
    auto retry = options_.first_retry;
    while (true) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            woken_ = false;  // 这以后写进来的，下面不一定读得到，要再来一遍
        }
        bool progress = false;
        const State state = drain(&progress);
        if (progress || state == State::kIdle) retry = options_.first_retry;

        std::unique_lock<std::mutex> lock(mutex_);
        state_ = state;
        // MES 没好时新记录不提前唤醒，按间隔重发；库打不开时有新记录就说明好了，马上再试。
        const auto ready = [&] { return stopping_ || (woken_ && state != State::kRetrying); };
        if (state == State::kIdle) {
            changed_.wait(lock, ready);
        } else {
            changed_.wait_for(lock, retry, ready);
            retry = std::min(retry * 2, options_.max_retry);
        }
        if (stopping_) break;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    changed_.notify_all();
}

MesSender::State MesSender::drain(bool* progress) {
    try {
        // 每次现开现关，不占着文件：库坏了要能改名换成新的（Windows 上打开着的文件改不了名）。
        RecordCursor cursor(fs::u8path(options_.database), kCursorName, created_);
        // 库换成新的以后编号从头来，以前没记下的编号就不算数了。
        if (unsaved_ > cursor.position() && unsaved_ <= cursor.lastId()) cursor.advance(unsaved_);
        unsaved_ = 0;
        while (true) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                position_ = cursor.position();
                if (stopping_) return State::kIdle;
            }
            std::int64_t id = 0;
            Json record;
            if (!cursor.next(&id, &record)) return State::kIdle;
            // 编号是连着的，跳过去的是停机太久、按保留天数删掉的。
            if (id > cursor.position() + 1) {
                logError("[mes] records " + std::to_string(cursor.position() + 1) + " to " +
                         std::to_string(id - 1) + " were deleted before they were sent");
            }
            std::string problem;
            Reply reply = Reply::kRejected;
            Json message;
            try {
                message = mesMessage(options_.device, record);
            } catch (const Json::exception&) {
                problem = "the record is damaged";
            }
            if (problem.empty()) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (state_ != State::kRetrying) state_ = State::kSending;
                }
                reply = post(message, &problem);
                if (reply == Reply::kRetry) {
                    if (!stopping()) setError(id, problem, false);
                    return State::kRetrying;
                }
                *progress = true;
            }
            if (reply == Reply::kRejected) setError(id, "skipped: " + problem, true);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_ = State::kSending;
                position_ = id;  // 和下面的计数一起变，状态接口里两边才对得上
                if (reply == Reply::kAccepted) {
                    ++sent_;
                    last_sent_at_ = formatLocalTime(now());
                    if (!logged_.empty()) logInfo("[mes] sending again");
                    logged_.clear();
                } else {
                    ++rejected_;
                }
            }
            unsaved_ = id;
            cursor.advance(id);
            unsaved_ = 0;
        }
    } catch (const std::exception& e) {
        setError(0, std::string("cannot use the record database: ") + e.what(), false);
        return State::kUnavailable;
    }
}

MesSender::Reply MesSender::post(const Json& message, std::string* problem) {
    const auto res = client_->Post(options_.config.target, dumpJson(message), content_type_);
    if (!res) {
        *problem = "no reply: " + httplib::to_string(res.error());
        return Reply::kRetry;
    }
    return judge(res->status, res->body, problem);
}

MesSender::Reply MesSender::judge(int status, const std::string& body, std::string* problem) const {
    std::string what = "HTTP " + std::to_string(status);
    Reply reply = Reply::kRetry;
    if (status >= 200 && status < 300) {
        const auto& success = options_.config.success;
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

std::string MesSender::excerpt(const std::string& body) const {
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

void MesSender::setError(std::int64_t record, const std::string& message, bool always_log) {
    const std::string at = record > 0 ? "record " + std::to_string(record) + ": " : "";
    std::lock_guard<std::mutex> lock(mutex_);
    last_error_ = Json();
    last_error_["time"] = formatLocalTime(now());
    last_error_["record"] = record > 0 ? Json(record) : Json(nullptr);
    last_error_["message"] = message;
    if (always_log || logged_ != message) logError("[mes] " + at + message);
    if (!always_log) logged_ = message;
}

Json MesSender::toJson() const {
    std::int64_t last = -1;
    try {
        last = RecordStore::lastId(fs::u8path(options_.database));
    } catch (const std::exception&) {
        // 库打不开：不知道还剩多少条，按 0 给，state 会是 unavailable。
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Json j;
    j["url"] = options_.config.display_url;
    switch (state_) {
        case State::kIdle:
            j["state"] = "idle";
            break;
        case State::kSending:
            j["state"] = "sending";
            break;
        case State::kRetrying:
            j["state"] = "retrying";
            break;
        case State::kUnavailable:
            j["state"] = "unavailable";
            break;
    }
    j["pending"] = position_ < 0 ? 0 : std::max<std::int64_t>(0, last - position_);
    j["sent"] = sent_;
    j["rejected"] = rejected_;
    j["last_sent_at"] = last_sent_at_.empty() ? Json(nullptr) : Json(last_sent_at_);
    j["last_error"] = last_error_;
    return j;
}

}  // namespace station
}  // namespace oi
