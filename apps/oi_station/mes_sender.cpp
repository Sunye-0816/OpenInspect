// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "mes_sender.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <utility>

#include "mes_client.h"
#include "output_json.h"
#include "recorder.h"
#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr const char* kCursorName = "mes";

}  // namespace

Json mesMessage(const std::string& device, const Json& record) {
    // 几个输出里的测量项接在一起，顺序同流程的 outputs。
    Json measurements = Json::array();
    Json texts = Json::array();
    for (const auto& item : record.at("outputs").items()) {
        const Json& type = item.value().at("type");
        const Json& value = item.value().at("value");
        if (type == "std::vector<Measurement>") {
            // 几台相机常用同样的算子，测量名一样，加上相机才分得开。
            // 一台相机的工位没有 input，消息不变。
            const auto input = item.value().find("input");
            for (const auto& m : value) {
                measurements.push_back(m);
                if (input != item.value().end()) measurements.back()["camera"] = *input;
            }
        } else if (type == "std::string") {
            texts.push_back(textJson(item.key(), value));
        }
    }
    return pieceMessage(device, record.at("id"), record, std::move(measurements), std::move(texts));
}

MesSender::MesSender(MesSenderOptions options)
    : options_(std::move(options)), created_(now()), client_(options_.config) {}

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
            client_.stop();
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
            MesClient::Reply reply = MesClient::Reply::kRejected;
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
                reply = client_.post(message, &problem);
                if (reply == MesClient::Reply::kFailed) {
                    if (!stopping()) setError(id, problem, false);
                    return State::kRetrying;
                }
                *progress = true;
            }
            if (reply == MesClient::Reply::kRejected) setError(id, "skipped: " + problem, true);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_ = State::kSending;
                position_ = id;  // 和下面的计数一起变，状态接口里两边才对得上
                if (reply == MesClient::Reply::kAccepted) {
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
