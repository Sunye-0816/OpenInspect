// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "annotation_assistant.h"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

#include "child_process.h"
#include "file_write.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr char kJobFile[] = "annotator.json";
constexpr char kLogFile[] = "log.txt";

std::string textOr(const Json& j, const char* name, const std::string& missing) {
    return j.contains(name) && j[name].is_string() ? j[name].get<std::string>() : missing;
}

Json errorJson(const std::string& code, const std::string& reason, const std::string& message) {
    Json error;
    error["code"] = code;
    if (!reason.empty()) error["reason"] = reason;
    error["message"] = message;
    return error;
}

Status assistantOff(std::string* reason) {
    *reason = "assistant_off";
    return Status(StatusCode::kFailedPrecondition, "the annotation assistant is not ready");
}

}  // namespace

struct AnnotationAssistant::Request {
    Json message;
    bool prepare = false;
    Clock::time_point sent;
    bool done = false;
    Status status;
    std::string reason;
    Json result;

    void fail(StatusCode code, const std::string& why, const std::string& text) {
        done = true;
        status = Status(code, text);
        reason = why;
    }
};

struct AnnotationAssistant::Process {
    AssistantStart start;
    std::string log_path;
    std::unique_ptr<ChildProcess> child;
    bool ready = false;
    bool closing = false;  // 是我们关的，或者已经退出了
    std::string device;
    Json error;  // 它自己说的
    std::int64_t last_id = 0;
    std::shared_ptr<Request> current;  // 正在做的
    std::list<std::shared_ptr<Request>> waiting;
};

AnnotationAssistant::AnnotationAssistant(AssistantOptions options) : options_(options) {}

AnnotationAssistant::~AnnotationAssistant() { shutdown(); }

Status AnnotationAssistant::start(const AssistantStart& start) {
    std::lock_guard<std::mutex> starting(start_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shut_down_) {
            return Status(StatusCode::kUnavailable, "the service is shutting down");
        }
        if (process_ != nullptr && !process_->closing) {
            if (process_->start.model == start.model) return Status::Ok();
            close(process_.get());
        }
    }
    if (thread_.joinable()) thread_.join();

    const fs::path dir = fs::u8path(start.dir);
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::remove(dir / kLogFile, ec);  // 只留这一次的日志；删不掉就接着写
    const Json job = {{"format", "openinspect.annotator"},
                      {"version", 1},
                      {"model", start.model},
                      {"weights", start.weights},
                      {"device", "auto"}};
    const std::string job_path = (dir / kJobFile).u8string();
    Status st = replaceFileDurably(job_path, dumpJson(job) + "\n");

    auto process = std::make_shared<Process>();
    process->start = start;
    process->log_path = (dir / kLogFile).u8string();
    ChildOptions options;
    options.program = start.program;
    options.args = start.args;
    options.args.push_back(job_path);
    options.work_dir = start.dir;
    // 权重就在本机，不许它自己上网找东西。
    options.env = {{"HF_HUB_OFFLINE", "1"}};
    options.log_path = process->log_path;
    // 一张图里几百个轮廓也装得下。
    options.max_line_bytes = std::size_t{16} << 20;
    // watch() 等读完输出才放掉 process，所以用指针就行。
    options.on_line = [this, p = process.get()](const std::string& line) { onLine(p, line); };

    // 一直拿着锁：它说 ready 的时候 child 要已经放好了。
    std::lock_guard<std::mutex> lock(mutex_);
    error_ = nullptr;
    if (st.ok()) st = ChildProcess::start(std::move(options), &process->child);
    if (!st.ok()) {
        error_ = errorJson(statusCodeName(st.code()), "", st.message());
        return st;
    }
    process_ = process;
    used_ = Clock::now();
    thread_ = std::thread([this, process] { watch(process); });
    return Status::Ok();
}

void AnnotationAssistant::close(Process* process) {
    process->closing = true;
    if (process->current != nullptr) process->waiting.push_back(std::move(process->current));
    process->current = nullptr;
    for (const auto& request : process->waiting) {
        request->fail(StatusCode::kFailedPrecondition, "assistant_off",
                      "the annotation assistant was closed");
    }
    process->waiting.clear();
    answered_.notify_all();
    process->child->kill();
}

void AnnotationAssistant::watch(const std::shared_ptr<Process>& process) {
    const ChildResult result = process->child->wait();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!process->closing) {
        error_ = process->error;
        if (error_.is_null()) {
            error_ = errorJson("Internal", "crashed",
                               "the annotation assistant exited with code " +
                                   std::to_string(result.exit_code) + ", see " + process->log_path);
        }
        close(process.get());
    }
    process_ = nullptr;
}

void AnnotationAssistant::stop() {
    std::lock_guard<std::mutex> starting(start_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (process_ != nullptr && !process_->closing) close(process_.get());
    }
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    error_ = nullptr;
}

void AnnotationAssistant::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shut_down_ = true;
    }
    stop();
}

void AnnotationAssistant::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (process_ == nullptr || process_->closing) return;
    if (Clock::now() - used_ > options_.idle) close(process_.get());
}

Json AnnotationAssistant::json() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Process* p = process_ != nullptr && !process_->closing ? process_.get() : nullptr;
    Json j;
    j["state"] = p == nullptr ? "off" : p->ready ? "ready" : "starting";
    j["model"] = p == nullptr ? Json() : Json(p->start.model);
    j["can_find"] = p != nullptr && p->start.can_find;
    j["device"] = p == nullptr || !p->ready ? Json() : Json(p->device);
    j["started_by"] = p == nullptr ? Json() : Json(p->start.started_by);
    j["error"] = error_;
    return j;
}

std::string AnnotationAssistant::model() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return process_ != nullptr && !process_->closing ? process_->start.model : "";
}

Status AnnotationAssistant::ask(Json message, Json* result, std::string* reason) {
    reason->clear();
    auto request = std::make_shared<Request>();
    request->prepare = message["method"] == "prepare";
    std::unique_lock<std::mutex> lock(mutex_);
    if (process_ == nullptr || process_->closing || !process_->ready) return assistantOff(reason);
    const std::shared_ptr<Process> process = process_;
    if (message["method"] == "find" && !process->start.can_find) {
        *reason = "not_supported";
        return Status(StatusCode::kInvalidArgument,
                      process->start.model + " cannot find similar objects");
    }
    request->message = std::move(message);
    used_ = Clock::now();

    auto& waiting = process->waiting;
    if (request->prepare) {
        const auto old =
            std::find_if(waiting.begin(), waiting.end(), [](const auto& r) { return r->prepare; });
        if (old != waiting.end()) {
            (*old)->fail(StatusCode::kFailedPrecondition, "superseded",
                         "another image is prepared instead");
            waiting.erase(old);
            answered_.notify_all();
        }
    }
    if (waiting.size() + (process->current != nullptr ? 1 : 0) >= options_.max_waiting) {
        *reason = "assistant_busy";
        return Status(StatusCode::kUnavailable, "too many requests are waiting");
    }
    waiting.push_back(request);
    sendNext(process.get());
    const bool done = answered_.wait_for(lock, options_.timeout, [&] { return request->done; });
    used_ = Clock::now();
    if (!done) {
        // 正在做的让它做完，结果不要了：特征算好了留着，再点就快了。
        waiting.remove(request);
        return Status(StatusCode::kDeadlineExceeded, "the annotation assistant takes too long");
    }
    *result = std::move(request->result);
    *reason = request->reason;
    return request->status;
}

void AnnotationAssistant::sendNext(Process* process) {
    auto& waiting = process->waiting;
    if (process->current != nullptr || waiting.empty()) return;
    auto next =
        std::find_if(waiting.begin(), waiting.end(), [](const auto& r) { return !r->prepare; });
    if (next == waiting.end()) next = waiting.begin();
    process->current = *next;
    waiting.erase(next);
    process->current->message["id"] = ++process->last_id;
    process->current->sent = Clock::now();
    // 写不进去就是它退出了，watch() 会告诉等着的人。
    process->child->writeLine(dumpJson(process->current->message));
}

void AnnotationAssistant::onLine(Process* process, const std::string& line) {
    const Json message = Json::parse(line, nullptr, false);
    if (!message.is_object()) return;
    const std::string type = textOr(message, "type", "");
    std::lock_guard<std::mutex> lock(mutex_);
    if (process->closing) return;
    if (type == "ready") {
        process->ready = true;
        process->device = textOr(message, "device", "");
        used_ = Clock::now();
    } else if (type == "error") {
        process->error = errorJson(textOr(message, "code", "Internal"),
                                   textOr(message, "reason", ""), textOr(message, "message", ""));
    } else if (type == "reply" && process->current != nullptr && message.contains("id") &&
               message["id"] == process->last_id) {
        Request& request = *process->current;
        if (message.contains("result") && message["result"].is_object()) {
            request.done = true;
            request.result = message["result"];
            request.result["elapsed_ms"] =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - request.sent)
                    .count();
        } else {
            const Json error = message.contains("error") ? message["error"] : Json::object();
            const std::string reason = textOr(error, "reason", "");
            const bool bad = reason == "bad_image" || reason == "not_supported";
            request.fail(bad ? StatusCode::kInvalidArgument : StatusCode::kInternal, reason,
                         textOr(error, "message", "the annotation assistant failed"));
        }
        process->current = nullptr;
        answered_.notify_all();
        sendNext(process);
    }
}

}  // namespace station
}  // namespace oi
